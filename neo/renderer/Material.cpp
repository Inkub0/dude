/*
===========================================================================

Doom 3 GPL Source Code
Copyright (C) 1999-2011 id Software LLC, a ZeniMax Media company.

This file is part of the Doom 3 GPL Source Code ("Doom 3 Source Code").

Doom 3 Source Code is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

Doom 3 Source Code is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with Doom 3 Source Code.  If not, see <http://www.gnu.org/licenses/>.

In addition, the Doom 3 Source Code is also subject to certain additional terms. You should have received a copy of these additional terms immediately following the terms and conditions of the GNU General Public License which accompanied the Doom 3 Source Code.  If not, please request a copy in writing from id Software at the address below.

If you have questions concerning this license or the applicable additional terms, you may contact in writing id Software LLC, c/o ZeniMax Media Inc., Suite 120, Rockville, Maryland 20850 USA.

===========================================================================
*/

#include "sys/platform.h"
#include "idlib/containers/HashTable.h"	// DUDE PBR per-material table
#include "idlib/math/Interpolate.h"
#include "renderer/Cinematic.h"
#include "renderer/tr_local.h"
#include "ui/Window.h"
#include "ui/UserInterface.h"
#include "sound/sound.h"
#include "framework/GameTitle.h"
#include "framework/DeclLenient.h"

#include "renderer/Material.h"

// DUDE: registers the engine reserves after dhewm3's predefined ones (time, parms, globals). They stay
// out of expRegister_t so every value in it is dhewm3's (tools/check_dhewm3_abi.py: a 1.5.5 game
// library sees the same enum), and the material code below starts its constants and temporaries at
// EXP_REG_NUM_RESERVED, not EXP_REG_NUM_PREDEFINED. Same register layout as when the distance term sat
// inside the enum: it is still register 21 (the Prey view filters follow it).
static const int EXP_REG_DISTANCE		= EXP_REG_NUM_PREDEFINED;		// Prey's "distance" term (eye to entity / light origin)
// Prey's view filters (a stage's scopeView / notScopeView, shuttleView, spiritWalk / notSpiritWalk tag,
// ANDed into its condition by ParseStage): 1 while the view is the rifle's zoom, the shuttle's cockpit
// (the game's SetScopeView / SetShuttleView), one that sees spirit entities (viewDef_t::viewSpiritEntities)
static const int EXP_REG_PREY_SCOPE		= EXP_REG_NUM_PREDEFINED + 1;
static const int EXP_REG_PREY_SHUTTLE	= EXP_REG_NUM_PREDEFINED + 2;
static const int EXP_REG_PREY_SPIRIT	= EXP_REG_NUM_PREDEFINED + 3;
static const int EXP_REG_NUM_RESERVED	= EXP_REG_NUM_PREDEFINED + 4;

/*

Any errors during parsing just set MF_DEFAULTED and return, rather than throwing
a hard error. This will cause the material to fall back to default material,
but otherwise let things continue.

Each material may have a set of calculations that must be evaluated before
drawing with it.

Every expression that a material uses can be evaluated at one time, which
will allow for perfect common subexpression removal when I get around to
writing it.

Without this, scrolling an entire surface could result in evaluating the
same texture matrix calculations a half dozen times.

  Open question: should I allow arbitrary per-vertex color, texCoord, and vertex
  calculations to be specified in the material code?

  Every stage will definately have a valid image pointer.

  We might want the ability to change the sort value based on conditionals,
  but it could be a hassle to implement,

*/

// keep all of these on the stack, when they are static it makes material parsing non-reentrant
typedef struct mtrParsingData_s {
	bool			registerIsTemporary[MAX_EXPRESSION_REGISTERS];
	float			shaderRegisters[MAX_EXPRESSION_REGISTERS];
	expOp_t			shaderOps[MAX_EXPRESSION_OPS];
	shaderStage_t	parseStages[MAX_SHADER_STAGES];
	shaderStageExtra_t	parseStageExtras[MAX_SHADER_STAGES];	// DUDE: in step with parseStages

	bool			registersAreConstant;
	bool			forceOverlays;
} mtrParsingData_t;


/*
=============
idMaterial::CommonInit
=============
*/
void idMaterial::CommonInit() {
	desc = "<none>";
	renderBump = "";
	contentFlags = CONTENTS_SOLID;
	surfaceFlags = SURFTYPE_NONE;
	materialFlags = 0;
	sort = SS_BAD;
	coverage = MC_BAD;
	cullType = CT_FRONT_SIDED;
	deform = DFRM_NONE;
	numOps = 0;
	ops = NULL;
	numRegisters = 0;
	expressionRegisters = NULL;
	constantRegisters = NULL;
	numStages = 0;
	numAmbientStages = 0;
	stages = NULL;
	stageExtras = NULL;
	tessListed = false;
	preyDirectPortal = -1;
	preySkyboxPortal = false;
	editorImage = NULL;
	lightFalloffImage = NULL;
	shouldCreateBackSides = false;
	entityGui = 0;
	fogLight = false;
	blendLight = false;
	ambientLight = false;
	noFog = false;
	hasSubview = false;
	allowOverlays = true;
	unsmoothedTangents = false;
	gui = NULL;
	memset( deformRegisters, 0, sizeof( deformRegisters ) );
	editorAlpha = 1.0;
	spectrum = 0;
	polygonOffset = 0;
	suppressInSubview = false;
	refCount = 0;
	portalSky = false;

	// DUDE: Quake 4
	materialType = NULL;
	materialImageName.Clear();
	portalImageName.Clear();
	portalDistanceNear = 0.0f;
	portalDistanceFar = 0.0f;

	decalInfo.stayTime = 10000;
	decalInfo.fadeTime = 4000;
	decalInfo.start[0] = 1;
	decalInfo.start[1] = 1;
	decalInfo.start[2] = 1;
	decalInfo.start[3] = 1;
	decalInfo.end[0] = 0;
	decalInfo.end[1] = 0;
	decalInfo.end[2] = 0;
	decalInfo.end[3] = 0;

	// DUDE PBR (docs/pbr-materials.md Phase B): -1 = no table entry / inherit
	pbrMetalness = -1.0f;
	pbrRoughness = -1.0f;
	pbrWetness = -1.0f;
	pbrEnv = -1.0f;
	pbrCategory = 0;	// PBR_CAT_NONE (enum defined below the class)
}

/*
=============
idMaterial::idMaterial
=============
*/
idMaterial::idMaterial() {
	CommonInit();

	// we put this here instead of in CommonInit, because
	// we don't want it cleared when a material is purged
	surfaceArea = 0;
}

/*
=============
idMaterial::~idMaterial
=============
*/
idMaterial::~idMaterial() {
}

/*
===============
idMaterial::FreeData
===============
*/
void idMaterial::FreeData() {
	int i;

	if ( stages ) {
		// delete any idCinematic textures
		for ( i = 0; i < numStages; i++ ) {
			if ( stages[i].texture.cinematic != NULL ) {
				delete stages[i].texture.cinematic;
				stages[i].texture.cinematic = NULL;
			}
			if ( stages[i].newStage != NULL ) {
				Mem_Free( stages[i].newStage );
				stages[i].newStage = NULL;
			}
		}
		R_StaticFree( stages );
		stages = NULL;
	}
	if ( stageExtras ) {
		R_StaticFree( stageExtras );
		stageExtras = NULL;
	}
	if ( expressionRegisters != NULL ) {
		R_StaticFree( expressionRegisters );
		expressionRegisters = NULL;
	}
	if ( constantRegisters != NULL ) {
		R_StaticFree( constantRegisters );
		constantRegisters = NULL;
	}
	if ( ops != NULL ) {
		R_StaticFree( ops );
		ops = NULL;
	}
}

/*
==============
idMaterial::GetEditorImage
==============
*/
idImage *idMaterial::GetEditorImage( void ) const {
	if ( editorImage ) {
		return editorImage;
	}

	// if we don't have an editorImageName, use the first stage image
	if ( !editorImageName.Length()) {
		// _D3XP :: First check for a diffuse image, then use the first
		if ( numStages && stages ) {
			int i;
			for( i = 0; i < numStages; i++ ) {
				if ( stages[i].lighting == SL_DIFFUSE ) {
					editorImage = stages[i].texture.image;
					break;
				}
			}
			if ( !editorImage ) {
				editorImage = stages[0].texture.image;
			}
		} else {
			editorImage = globalImages->defaultImage;
		}
	} else {
		// look for an explicit one
		editorImage = globalImages->ImageFromFile( editorImageName, TF_DEFAULT, true, TR_REPEAT, TD_DEFAULT );
	}

	if ( !editorImage ) {
		editorImage = globalImages->defaultImage;
	}

	return editorImage;
}


// info parms
typedef struct {
	const char	*name;
	int		clearSolid, surfaceFlags, contents;
} infoParm_t;

static const infoParm_t	infoParms[] = {
	// game relevant attributes
	{"solid",		0,	0,	CONTENTS_SOLID },		// may need to override a clearSolid
	{"water",		1,	0,	CONTENTS_WATER },		// used for water
	{"playerclip",	0,	0,	CONTENTS_PLAYERCLIP },	// solid to players
	{"monsterclip",	0,	0,	CONTENTS_MONSTERCLIP },	// solid to monsters
	{"moveableclip",0,	0,	CONTENTS_MOVEABLECLIP },// solid to moveable entities
	{"ikclip",		0,	0,	CONTENTS_IKCLIP },		// solid to IK
	{"blood",		0,	0,	CONTENTS_BLOOD },		// used to detect blood decals
	{"trigger",		0,	0,	CONTENTS_TRIGGER },		// used for triggers
	{"aassolid",	0,	0,	CONTENTS_AAS_SOLID },	// solid for AAS
	{"aasobstacle",	0,	0,	CONTENTS_AAS_OBSTACLE },// used to compile an obstacle into AAS that can be enabled/disabled
	{"flashlight_trigger",	0,	0,	CONTENTS_FLASHLIGHT_TRIGGER }, // used for triggers that are activated by the flashlight
	{"nonsolid",	1,	0,	0 },					// clears the solid flag
	{"nullNormal",	0,	SURF_NULLNORMAL,0 },		// renderbump will draw as 0x80 0x80 0x80

	// utility relevant attributes
	{"areaportal",	1,	0,	CONTENTS_AREAPORTAL },	// divides areas
	{"qer_nocarve",	1,	0,	CONTENTS_NOCSG},		// don't cut brushes in editor

	{"discrete",	1,	SURF_DISCRETE,	0 },		// surfaces should not be automatically merged together or
													// clipped to the world,
													// because they represent discrete objects like gui shaders
													// mirrors, or autosprites
	{"noFragment",	0,	SURF_NOFRAGMENT,	0 },

	{"slick",		0,	SURF_SLICK,		0 },
	{"collision",	0,	SURF_COLLISION,	0 },
	{"noimpact",	0,	SURF_NOIMPACT,	0 },		// don't make impact explosions or marks
	{"nodamage",	0,	SURF_NODAMAGE,	0 },		// no falling damage when hitting
	{"ladder",		0,	SURF_LADDER,	0 },		// climbable
	{"nosteps",		0,	SURF_NOSTEPS,	0 },		// no footsteps

	// DUDE: Quake 4 surface and content parms
	{"bounce",		0,	SURF_BOUNCE,	0 },		// projectiles bounce
	{"notfix",		0,	SURF_NO_T_FIX,	0 },		// dmap: merge but do not T-fix
	{"sightclip",			0,	0,	CONTENTS_SIGHTCLIP },
	{"largeshotclip",		0,	0,	CONTENTS_LARGESHOTCLIP },
	{"notacticalfeatures",	0,	0,	CONTENTS_NOTACTICALFEATURES },
	{"vehicleclip",			0,	0,	CONTENTS_VEHICLECLIP },
	{"flyclip",				0,	0,	CONTENTS_FLYCLIP },
	{"itemclip",			0,	0,	CONTENTS_ITEMCLIP },
	{"projectileclip",		0,	0,	CONTENTS_PROJECTILECLIP },
	{"shotclip",			0,	0,	CONTENTS_SHOTCLIP },		// textures/common/shot_clip, trigshotclip

	// material types for particle, sound, footstep feedback
	{"metal",		0,  SURFTYPE_METAL,		0 },	// metal
	{"stone",		0,  SURFTYPE_STONE,		0 },	// stone
	{"flesh",		0,  SURFTYPE_FLESH,		0 },	// flesh
	{"wood",		0,  SURFTYPE_WOOD,		0 },	// wood
	{"cardboard",	0,	SURFTYPE_CARDBOARD,	0 },	// cardboard
	{"liquid",		0,	SURFTYPE_LIQUID,	0 },	// liquid
	{"glass",		0,	SURFTYPE_GLASS,		0 },	// glass
	{"plastic",		0,	SURFTYPE_PLASTIC,	0 },	// plastic
	{"ricochet",	0,	SURFTYPE_RICOCHET,	0 },	// behaves like metal but causes a ricochet sound

	// unassigned surface types
	{"surftype10",	0,	SURFTYPE_10,	0 },
	{"surftype11",	0,	SURFTYPE_11,	0 },
	{"surftype12",	0,	SURFTYPE_12,	0 },
	{"surftype13",	0,	SURFTYPE_13,	0 },
	{"surftype14",	0,	SURFTYPE_14,	0 },
	{"surftype15",	0,	SURFTYPE_15,	0 },
};

static const int numInfoParms = sizeof(infoParms) / sizeof (infoParms[0]);

/*
================
DUDE: Prey (2006) material keywords (docs/prey-port.md 3.2)

Only for the Prey title: Doom 3 and Quake 4 parse exactly as before. Doom 3's parser defaults
the whole material on a keyword it does not know, and nearly every Prey material starts with
one (matter_metal, glowStage, decal_alphatest_macro, ...), so without these the world draws
nothing. Prey keywords DUDE does not act on yet are reported once per keyword and their values
skipped; keywords nobody knows follow decl_skipUnknown like every title's (below).
================
*/

// Prey's surface types (Prey SDK Material.h surfTypes_t): Doom 3's first eight, then its own.
// The game library reads them back with GetSurfaceType, so these are Prey's numbers.
static const struct {
	const char *	name;
	int				surfaceType;
} preySurfaceTypes[] = {
	{ "matter_metal",		1 },
	{ "matter_stone",		2 },
	{ "matter_flesh",		3 },
	{ "matter_wood",		4 },
	{ "matter_cardboard",	5 },
	{ "matter_liquid",		6 },
	{ "matter_glass",		7 },
	{ "glass_macro",		7 },
	{ "matter_tile",		8 },
	{ "wallwalk",			9 },
	{ "matter_altmetal",	10 },
	{ "matter_pipe",		12 },
	{ "pipe",				12 },
	{ "spirit",				13 },
};

static bool Mtr_IsPrey( void ) {
	return GameTitle::Get().title == GAME_TITLE_PREY;
}

/*
================
Mtr_PreyDecalMacro

DUDE: what Prey's decal macros (DECAL_MACRO, SCORCH_MACRO, OVERLAY_MACRO) set on top of Doom 3's
DECAL_MACRO, as openPREY reads PREY.exe: the material is translucent, takes no impacts and no
overlays. Translucent is what matters to the eye: a decal lit through a plain diffuse stage (34 of
them: the Keeper glyphs, warning signs, puddles, lotaa's cave paintings) has each light ADD its lit
picture onto the wall, so its black background adds nothing; Doom 3's rule drew it opaque, a black
panel. decal_alphatest_macro is the fourth (also translucent in retail): DUDE keeps it alpha tested,
the cut-out it draws, as its lit translucent surfaces have no alpha test (docs/prey-port.md 6.1).
================
*/
static void Mtr_PreyDecalMacro( int &surfaceFlags, materialCoverage_t &coverage, bool &allowOverlays ) {
	surfaceFlags |= SURF_NOIMPACT;
	coverage = MC_TRANSLUCENT;
	allowOverlays = false;
}

/*
DUDE r_preyLitFoliage (opt-in, Prey only): Prey's bushes (models/mapobjects/lota/shrub and its deathwalk twin
shrub_dw, the only two materials of this shape) are unlit by authoring - one alpha-blended stage tinted by the
entity colour ("colored"), noshadows, two-sided - and each bush's _color stands in for its light (lotaa: 84 of 97
bushes hand-tinted, about 0.3 to 0.77), so a bush keeps its brightness wherever the real shadows fall. With the
cvar on, idMaterial::ParseMaterial parses such a material as a lit cutout instead: a diffuse stage cut out at
alpha 0.35 (the blades cover 14% of the texture above 0.25, 11% above 0.5), lit and shadowed by every light. Its
blades are vertical cards, sideways to a high sun and half of them facing away: lit by their own normals the
bushes came out dark everywhere (user, 2026-11-23). So their surfaces take the ground's normal, straight up in
model space (idRenderModelStatic::FinishSurfaces, R_PreyFoliageUpNormals), both faces alike (no reversed back
faces): a bush is as lit as the ground it grows from, in the raster, G-buffer and ray-traced paths alike. It
keeps "noshadows": a stencil volume cannot test alpha and cast solid cards (r_shadowMapSun 0 leaves the sun on
stencil), while shadow maps and ray-traced shadows cast its blades through the perforated-caster override, as
for Doom 3's grates. Its tint keeps the hue of the mapper's colour but not its darkness (the colour over its
brightest channel), or a bush darkened for a shadow would be darkened twice, times 1.5 (PREY_FOLIAGE_GAIN, the
user's pick on lotaa: at 1 the shaded ones read too dark). The names are kept so the
reloadPreyFoliage command can re-parse just them, and reload the models that use them, when the cvar changes.
*/
static const int	MAX_PREY_FOLIAGE = 16;
static const float	PREY_FOLIAGE_GAIN = 1.5f;		// how strongly the lit bushes answer the light (user-tuned, 2026-11-23)
static const int	PREY_FOLIAGE_NAME = 256;
static char			preyFoliage[MAX_PREY_FOLIAGE][PREY_FOLIAGE_NAME];	// plain arrays: no static idStr teardown at exit
static int			numPreyFoliage = 0;

static void Mtr_NotePreyFoliage( const char *name ) {
	for ( int i = 0; i < numPreyFoliage; i++ ) {
		if ( !idStr::Icmp( preyFoliage[i], name ) ) {
			return;
		}
	}
	if ( numPreyFoliage < MAX_PREY_FOLIAGE ) {
		idStr::Copynz( preyFoliage[numPreyFoliage++], name, PREY_FOLIAGE_NAME );
	}
}

// a Prey bush material (see above), whether r_preyLitFoliage is on or off
bool R_PreyFoliageCandidate( const idMaterial *material ) {
	if ( material == NULL ) {
		return false;
	}
	for ( int i = 0; i < numPreyFoliage; i++ ) {
		if ( !idStr::Icmp( preyFoliage[i], material->GetName() ) ) {
			return true;
		}
	}
	return false;
}

// a Prey bush material drawn lit (its surfaces take the ground's normal)
bool R_PreyFoliageLit( const idMaterial *material ) {
	return r_preyLitFoliage.GetBool() && Mtr_IsPrey() && R_PreyFoliageCandidate( material );
}

// the reloadPreyFoliage command's first half (ModelManager.cpp): re-parse the bush materials seen so far
int R_ReparsePreyFoliageMaterials( void ) {
	int reloaded = 0;
	for ( int i = 0; i < numPreyFoliage; i++ ) {
		const idMaterial *material = declManager->FindMaterial( preyFoliage[i], false );
		if ( material != NULL ) {
			material->base->Reload();
			reloaded++;
		}
	}
	return reloaded;
}

static int Mtr_PreySurfaceType( const char *token ) {
	for ( int i = 0; i < (int)( sizeof( preySurfaceTypes ) / sizeof( preySurfaceTypes[0] ) ); i++ ) {
		if ( !idStr::Icmp( token, preySurfaceTypes[i].name ) ) {
			return preySurfaceTypes[i].surfaceType;
		}
	}
	return -1;
}

// A Prey keyword DUDE parses but does not act on yet: once per keyword
static void Mtr_PreyReportOnce( const char *keyword, const char *material, const char *what ) {
	static idStrList reported;
	idStr key = keyword;
	key.ToLower();
	if ( reported.FindIndex( key ) >= 0 ) {
		return;
	}
	reported.Append( key );
	common->Printf( "material '%s': Prey keyword '%s' %s (docs/prey-port.md; reported once)\n", material, keyword, what );
}

// Prey material-level keywords parsed past for now (P3/P5 act on them)
static bool Mtr_PreyIgnoredKeyword( const char *token ) {
	static const char *ignored[] = {
		"skipClip", "lightWholeMesh", "detail"
	};
	for ( int i = 0; i < (int)( sizeof( ignored ) / sizeof( ignored[0] ) ); i++ ) {
		if ( !idStr::Icmp( token, ignored[i] ) ) {
			return true;
		}
	}
	return false;
}

/*
================
DUDE: a keyword the engine does not know, in a material's body or in one of its stages, for
every game title.

Retail Doom 3 (and Quake 4) stop parsing there and default the whole material, which then
draws nothing: one unknown word blanks a wall. That stays the default, so retail and mod
content looks as it always did. decl_skipUnknown 1 (opt-in) skips the keyword and its
values instead and keeps the rest of the material; a material that retail left blank can then
draw (a fidelity change, hence opt-in). Either way the warning names the keyword, the material,
the file and line, and what was done. Returns true when the parse goes on.
================
*/
static bool Mtr_UnknownKeyword( idLexer &src, const idToken &token, const idMaterial *material, bool inStage ) {
	const char *where = inStage ? "in a stage of" : "in";
	if ( decl_skipUnknown.GetBool() ) {
		common->Warning( "unknown material keyword '%s' %s '%s' (%s, line %d): SKIPPED, the rest of the material is kept "
			"(decl_skipUnknown 1)", token.c_str(), where, material->GetName(), material->GetFileName(), token.line );
		Decl_SkipValuesOnLine( src );
		return true;
	}
	common->Warning( "unknown material keyword '%s' %s '%s' (%s, line %d): the WHOLE MATERIAL IS DEFAULTED and draws "
		"nothing, as in retail - decl_skipUnknown 1 skips unknown keywords instead",
		token.c_str(), where, material->GetName(), material->GetFileName(), token.line );
	material->SetMaterialFlag( MF_DEFAULTED );
	return false;
}


/*
===============
idMaterial::CheckSurfaceParm

See if the current token matches one of the surface parm bit flags
===============
*/
bool idMaterial::CheckSurfaceParm( idToken *token ) {

	// DUDE: Prey's own content keywords, in Prey's numbering (Material.h PREY_CONTENTS_*): what its
	// materials use and its compiled .cm data shows them carrying - a "forcefield" brush is
	// "forcefield,block_radiusdamage,shootable" and not solid there, a "forcefield_nobullets" one
	// "forcefield" alone. Doom 3's own keywords (bits 0-15) are the same in Prey.
	if ( Mtr_IsPrey() ) {
		static const struct {
			const char *	name;
			bool			clearSolid;
			int				surfaceType;	// -1 = leaves it
			int				contents;
		} preyParms[] = {
			{ "forcefield",				true,	11,	PREY_CONTENTS_FORCEFIELD | PREY_CONTENTS_BLOCK_RADIUSDAMAGE | PREY_CONTENTS_SHOOTABLE },
			{ "forcefield_nobullets",	true,	11,	PREY_CONTENTS_FORCEFIELD },
			{ "areaportal",				true,	-1,	PREY_CONTENTS_AREAPORTAL },
			{ "qer_nocarve",			true,	-1,	PREY_CONTENTS_NOCSG },
			{ "vehicleclip",			false,	-1,	PREY_CONTENTS_VEHICLECLIP },
			{ "hunterclip",				false,	-1,	PREY_CONTENTS_HUNTERCLIP },
		};
		for ( int i = 0; i < (int)( sizeof( preyParms ) / sizeof( preyParms[0] ) ); i++ ) {
			if ( !token->Icmp( preyParms[i].name ) ) {
				if ( preyParms[i].surfaceType >= 0 ) {
					surfaceFlags = ( surfaceFlags & ~SURF_TYPE_MASK ) | preyParms[i].surfaceType;
				}
				contentFlags |= preyParms[i].contents;
				if ( preyParms[i].clearSolid ) {
					contentFlags &= ~CONTENTS_SOLID;
				}
				return true;
			}
		}
	}

	for ( int i = 0 ; i < numInfoParms ; i++ ) {
		if ( !token->Icmp( infoParms[i].name ) ) {
			if ( infoParms[i].surfaceFlags & SURF_TYPE_MASK ) {
				// ensure we only have one surface type set
				surfaceFlags &= ~SURF_TYPE_MASK;
			}
			surfaceFlags |= infoParms[i].surfaceFlags;
			contentFlags |= infoParms[i].contents;
			if ( infoParms[i].clearSolid ) {
				contentFlags &= ~CONTENTS_SOLID;
			}
			return true;
		}
	}
	return false;
}

/*
===============
idMaterial::MatchToken

Sets defaultShader and returns false if the next token doesn't match
===============
*/
bool idMaterial::MatchToken( idLexer &src, const char *match ) {
	if ( !src.ExpectTokenString( match ) ) {
		SetMaterialFlag( MF_DEFAULTED );
		return false;
	}
	return true;
}

/*
=================
idMaterial::ParseSort
=================
*/
void idMaterial::ParseSort( idLexer &src ) {
	idToken token;

	if ( !src.ReadTokenOnLine( &token ) ) {
		src.Warning( "missing sort parameter" );
		SetMaterialFlag( MF_DEFAULTED );
		return;
	}

	if ( !token.Icmp( "subview" ) ) {
		sort = SS_SUBVIEW;
	} else if ( !token.Icmp( "opaque" ) ) {
		sort = SS_OPAQUE;
	}else if ( !token.Icmp( "decal" ) ) {
		sort = SS_DECAL;
	} else if ( !token.Icmp( "far" ) ) {
		sort = SS_FAR;
	} else if ( !token.Icmp( "medium" ) ) {
		sort = SS_MEDIUM;
	} else if ( !token.Icmp( "close" ) ) {
		sort = SS_CLOSE;
	} else if ( !token.Icmp( "almostNearest" ) ) {
		sort = SS_ALMOST_NEAREST;
	} else if ( !token.Icmp( "nearest" ) ) {
		sort = SS_NEAREST;
	} else if ( !token.Icmp( "postProcess" ) ) {
		sort = SS_POST_PROCESS;
	} else if ( !token.Icmp( "portalSky" ) ) {
		sort = SS_PORTAL_SKY;
	} else {
		sort = atof( token );
	}
}

/*
=================
idMaterial::ParseDecalInfo
=================
*/
void idMaterial::ParseDecalInfo( idLexer &src ) {
	idToken token;

	decalInfo.stayTime = src.ParseFloat() * 1000;
	// DUDE: Quake 4 also writes "decalInfo <stay>" and "decalInfo <stay>, <fade>"; what it
	// leaves out keeps the defaults from CommonInit. Doom 3's full form parses as before.
	src.CheckTokenString( "," );
	if ( !src.PeekTokenType( TT_NUMBER, 0, &token ) ) {
		return;
	}
	decalInfo.fadeTime = src.ParseFloat() * 1000;
	if ( !src.PeekTokenString( "(" ) ) {
		return;
	}
	float	start[4], end[4];
	src.Parse1DMatrix( 4, start );
	src.Parse1DMatrix( 4, end );
	for ( int i = 0 ; i < 4 ; i++ ) {
		decalInfo.start[i] = start[i];
		decalInfo.end[i] = end[i];
	}
}

/*
=============
idMaterial::GetExpressionConstant
=============
*/
int idMaterial::GetExpressionConstant( float f ) {
	int		i;

	for ( i = EXP_REG_NUM_RESERVED ; i < numRegisters ; i++ ) {
		if ( !pd->registerIsTemporary[i] && pd->shaderRegisters[i] == f ) {
			return i;
		}
	}
	if ( numRegisters == MAX_EXPRESSION_REGISTERS ) {
		common->Warning( "GetExpressionConstant: material '%s' hit MAX_EXPRESSION_REGISTERS", GetName() );
		SetMaterialFlag( MF_DEFAULTED );
		return 0;
	}
	pd->registerIsTemporary[i] = false;
	pd->shaderRegisters[i] = f;
	numRegisters++;

	return i;
}

/*
=============
idMaterial::GetExpressionTemporary
=============
*/
int idMaterial::GetExpressionTemporary( void ) {
	if ( numRegisters == MAX_EXPRESSION_REGISTERS ) {
		common->Warning( "GetExpressionTemporary: material '%s' hit MAX_EXPRESSION_REGISTERS", GetName() );
		SetMaterialFlag( MF_DEFAULTED );
		return 0;
	}
	pd->registerIsTemporary[numRegisters] = true;
	numRegisters++;
	return numRegisters - 1;
}

/*
=============
idMaterial::GetExpressionOp
=============
*/
expOp_t	*idMaterial::GetExpressionOp( void ) {
	if ( numOps == MAX_EXPRESSION_OPS ) {
		common->Warning( "GetExpressionOp: material '%s' hit MAX_EXPRESSION_OPS", GetName() );
		SetMaterialFlag( MF_DEFAULTED );
		return &pd->shaderOps[0];
	}

	return &pd->shaderOps[numOps++];
}

/*
=================
idMaterial::EmitOp
=================
*/
int idMaterial::EmitOp( int a, int b, expOpType_t opType ) {
	expOp_t	*op;

	// optimize away identity operations
	if ( opType == OP_TYPE_ADD ) {
		if ( !pd->registerIsTemporary[a] && pd->shaderRegisters[a] == 0 ) {
			return b;
		}
		if ( !pd->registerIsTemporary[b] && pd->shaderRegisters[b] == 0 ) {
			return a;
		}
		if ( !pd->registerIsTemporary[a] && !pd->registerIsTemporary[b] ) {
			return GetExpressionConstant( pd->shaderRegisters[a] + pd->shaderRegisters[b] );
		}
	}
	if ( opType == OP_TYPE_MULTIPLY ) {
		if ( !pd->registerIsTemporary[a] && pd->shaderRegisters[a] == 1 ) {
			return b;
		}
		if ( !pd->registerIsTemporary[a] && pd->shaderRegisters[a] == 0 ) {
			return a;
		}
		if ( !pd->registerIsTemporary[b] && pd->shaderRegisters[b] == 1 ) {
			return a;
		}
		if ( !pd->registerIsTemporary[b] && pd->shaderRegisters[b] == 0 ) {
			return b;
		}
		if ( !pd->registerIsTemporary[a] && !pd->registerIsTemporary[b] ) {
			return GetExpressionConstant( pd->shaderRegisters[a] * pd->shaderRegisters[b] );
		}
	}

	op = GetExpressionOp();
	op->opType = opType;
	op->a = a;
	op->b = b;
	op->c = GetExpressionTemporary();

	return op->c;
}

/*
=================
idMaterial::ParseEmitOp
=================
*/
int idMaterial::ParseEmitOp( idLexer &src, int a, expOpType_t opType, int priority ) {
	int		b;

	b = ParseExpressionPriority( src, priority );
	return EmitOp( a, b, opType );
}

/*
=================
idMaterial::ParseTerm

Returns a register index
=================
*/
int idMaterial::ParseTerm( idLexer &src ) {
	idToken token;
	int		a, b;

	src.ReadToken( &token );

	if ( token == "(" ) {
		a = ParseExpression( src );
		MatchToken( src, ")" );
		return a;
	}

	if ( !token.Icmp( "time" ) ) {
		pd->registersAreConstant = false;
		return EXP_REG_TIME;
	}
	if ( !token.Icmp( "parm0" ) ) {
		pd->registersAreConstant = false;
		return EXP_REG_PARM0;
	}
	if ( !token.Icmp( "parm1" ) ) {
		pd->registersAreConstant = false;
		return EXP_REG_PARM1;
	}
	if ( !token.Icmp( "parm2" ) ) {
		pd->registersAreConstant = false;
		return EXP_REG_PARM2;
	}
	if ( !token.Icmp( "parm3" ) ) {
		pd->registersAreConstant = false;
		return EXP_REG_PARM3;
	}
	if ( !token.Icmp( "parm4" ) ) {
		pd->registersAreConstant = false;
		return EXP_REG_PARM4;
	}
	if ( !token.Icmp( "parm5" ) ) {
		pd->registersAreConstant = false;
		return EXP_REG_PARM5;
	}
	if ( !token.Icmp( "parm6" ) ) {
		pd->registersAreConstant = false;
		return EXP_REG_PARM6;
	}
	if ( !token.Icmp( "parm7" ) ) {
		pd->registersAreConstant = false;
		return EXP_REG_PARM7;
	}
	if ( !token.Icmp( "parm8" ) ) {
		pd->registersAreConstant = false;
		return EXP_REG_PARM8;
	}
	if ( !token.Icmp( "parm9" ) ) {
		pd->registersAreConstant = false;
		return EXP_REG_PARM9;
	}
	if ( !token.Icmp( "parm10" ) ) {
		pd->registersAreConstant = false;
		return EXP_REG_PARM10;
	}
	if ( !token.Icmp( "parm11" ) ) {
		pd->registersAreConstant = false;
		return EXP_REG_PARM11;
	}
	if ( !token.Icmp( "global0" ) ) {
		pd->registersAreConstant = false;
		return EXP_REG_GLOBAL0;
	}
	if ( !token.Icmp( "global1" ) ) {
		pd->registersAreConstant = false;
		return EXP_REG_GLOBAL1;
	}
	if ( !token.Icmp( "global2" ) ) {
		pd->registersAreConstant = false;
		return EXP_REG_GLOBAL2;
	}
	if ( !token.Icmp( "global3" ) ) {
		pd->registersAreConstant = false;
		return EXP_REG_GLOBAL3;
	}
	if ( !token.Icmp( "global4" ) ) {
		pd->registersAreConstant = false;
		return EXP_REG_GLOBAL4;
	}
	if ( !token.Icmp( "global5" ) ) {
		pd->registersAreConstant = false;
		return EXP_REG_GLOBAL5;
	}
	if ( !token.Icmp( "global6" ) ) {
		pd->registersAreConstant = false;
		return EXP_REG_GLOBAL6;
	}
	if ( !token.Icmp( "global7" ) ) {
		pd->registersAreConstant = false;
		return EXP_REG_GLOBAL7;
	}
	if ( !token.Icmp( "fragmentPrograms" ) ) {
		return GetExpressionConstant( (float) glConfig.ARBFragmentProgramAvailable );
	}

	// DUDE: Quake 4 terms (docs/quake4-port.md 1.3)
	if ( !token.Icmp( "glslPrograms" ) ) {
		// 0: Raven's GLSL stages are dropped, so the "glslPrograms == 0" fallback stages draw
		return GetExpressionConstant( 0.0f );
	}
	if ( !token.Icmp( "IsMultiplayer" ) ) {
		// single-player only until multiplayer lands (docs/quake4-port.md Q9)
		return GetExpressionConstant( 0.0f );
	}
	if ( !token.Icmp( "DecalLife" ) ) {
		// Raven feeds each decal's age (0 at spawn, 1 at death) here; decals use it as
		// "rgba decalFade[DecalLife]". Until the renderer tracks per-decal life, 0 keeps them
		// at full strength and Doom 3's vertex-colour decal fade (their stages are
		// vertexColor) still fades them out.
		return GetExpressionConstant( 0.0f );
	}
	if ( !token.Icmp( "VertexRandomizer" ) ) {
		// Raven's per-vertex random offset (one retail decal); no per-vertex source here
		return GetExpressionConstant( 0.0f );
	}

	if ( !token.Icmp( "sound" ) ) {
		pd->registersAreConstant = false;
		return EmitOp( 0, 0, OP_TYPE_SOUND );
	}

	// DUDE: Prey's "distance": from the eye to the entity's (a light's) origin, in map units -
	// near/far stage choices, distance fades, coronas. The renderer fills it (EvaluateRegisters'
	// distanceOrigin), as Prey's engine did through its 13th entity shader parm.
	if ( !token.Icmp( "distance" ) && Mtr_IsPrey() ) {
		pd->registersAreConstant = false;
		return EXP_REG_DISTANCE;
	}

	// parse negative numbers
	if ( token == "-" ) {
		src.ReadToken( &token );
		if ( token.type == TT_NUMBER || token == "." ) {
			return GetExpressionConstant( -(float) token.GetFloatValue() );
		}
		src.Warning( "Bad negative number '%s'", token.c_str() );
		SetMaterialFlag( MF_DEFAULTED );
		return 0;
	}

	if ( token.type == TT_NUMBER || token == "." || token == "-" ) {
		return GetExpressionConstant( (float) token.GetFloatValue() );
	}

	// see if it is a table name
	const idDeclTable *table = static_cast<const idDeclTable *>( declManager->FindType( DECL_TABLE, token.c_str(), false ) );
	if ( !table ) {
		// DUDE: an unknown word (framework/DeclLenient.h): retail defaults the material,
		// decl_skipUnknown 1 reads it as 0 - an unknown table's "[index]" with it
		if ( decl_skipUnknown.GetBool() ) {
			src.Warning( "unknown material expression term '%s' in '%s': read as 0, the rest of the material is kept "
				"(decl_skipUnknown 1)", token.c_str(), GetName() );
			idToken next;
			if ( src.ReadToken( &next ) ) {
				if ( next == "[" ) {
					ParseExpression( src );
					MatchToken( src, "]" );
				} else {
					src.UnreadToken( &next );
				}
			}
			return GetExpressionConstant( 0.0f );
		}
		src.Warning( "unknown material expression term '%s' in '%s': the WHOLE MATERIAL IS DEFAULTED and draws nothing, "
			"as in retail - decl_skipUnknown 1 reads unknown terms as 0 instead", token.c_str(), GetName() );
		SetMaterialFlag( MF_DEFAULTED );
		return 0;
	}

	// parse a table expression
	MatchToken( src, "[" );

	b = ParseExpression( src );

	MatchToken( src, "]" );

	return EmitOp( table->Index(), b, OP_TYPE_TABLE );
}

/*
=================
idMaterial::ParseExpressionPriority

Returns a register index
=================
*/
#define	TOP_PRIORITY 4
int idMaterial::ParseExpressionPriority( idLexer &src, int priority ) {
	idToken token;
	int		a;

	if ( priority == 0 ) {
		return ParseTerm( src );
	}

	a = ParseExpressionPriority( src, priority - 1 );

	if ( TestMaterialFlag( MF_DEFAULTED ) ) {	// we have a parse error
		return 0;
	}

	if ( !src.ReadToken( &token ) ) {
		// we won't get EOF in a real file, but we can
		// when parsing from generated strings
		return a;
	}

	if ( priority == 1 && token == "*" ) {
		return ParseEmitOp( src, a, OP_TYPE_MULTIPLY, priority );
	}
	if ( priority == 1 && token == "/" ) {
		return ParseEmitOp( src, a, OP_TYPE_DIVIDE, priority );
	}
	if ( priority == 1 && token == "%" ) {	// implied truncate both to integer
		return ParseEmitOp( src, a, OP_TYPE_MOD, priority );
	}
	if ( priority == 2 && token == "+" ) {
		return ParseEmitOp( src, a, OP_TYPE_ADD, priority );
	}
	if ( priority == 2 && token == "-" ) {
		return ParseEmitOp( src, a, OP_TYPE_SUBTRACT, priority );
	}
	if ( priority == 3 && token == ">" ) {
		return ParseEmitOp( src, a, OP_TYPE_GT, priority );
	}
	if ( priority == 3 && token == ">=" ) {
		return ParseEmitOp( src, a, OP_TYPE_GE, priority );
	}
	if ( priority == 3 && token == "<" ) {
		return ParseEmitOp( src, a, OP_TYPE_LT, priority );
	}
	if ( priority == 3 && token == "<=" ) {
		return ParseEmitOp( src, a, OP_TYPE_LE, priority );
	}
	if ( priority == 3 && token == "==" ) {
		return ParseEmitOp( src, a, OP_TYPE_EQ, priority );
	}
	if ( priority == 3 && token == "!=" ) {
		return ParseEmitOp( src, a, OP_TYPE_NE, priority );
	}
	if ( priority == 4 && token == "&&" ) {
		return ParseEmitOp( src, a, OP_TYPE_AND, priority );
	}
	if ( priority == 4 && token == "||" ) {
		return ParseEmitOp( src, a, OP_TYPE_OR, priority );
	}

	// assume that anything else terminates the expression
	// not too robust error checking...

	src.UnreadToken( &token );

	return a;
}

/*
=================
idMaterial::ParseExpression

Returns a register index
=================
*/
int idMaterial::ParseExpression( idLexer &src ) {
	return ParseExpressionPriority( src, TOP_PRIORITY );
}


/*
===============
idMaterial::ClearStage
===============
*/
void idMaterial::ClearStage( shaderStage_t *ss ) {
	ss->drawStateBits = 0;
	ss->conditionRegister = GetExpressionConstant( 1 );
	ss->color.registers[0] =
	ss->color.registers[1] =
	ss->color.registers[2] =
	ss->color.registers[3] = GetExpressionConstant( 1 );
	// DUDE: parseStages[] is reused across every material, and ClearStage does not memset,
	// so the stage's enhancement data must be reset explicitly or it inherits a stale height
	// pointer from a previously parsed material (docs/parallax.md, docs/tessellation.md).
	memset( &pd->parseStageExtras[ ss - pd->parseStages ], 0, sizeof( shaderStageExtra_t ) );
}

/*
===============
idMaterial::NameToSrcBlendMode
===============
*/
int idMaterial::NameToSrcBlendMode( const idStr &name ) {
	if ( !name.Icmp( "GL_ONE" ) ) {
		return GLS_SRCBLEND_ONE;
	} else if ( !name.Icmp( "GL_ZERO" ) ) {
		return GLS_SRCBLEND_ZERO;
	} else if ( !name.Icmp( "GL_DST_COLOR" ) ) {
		return GLS_SRCBLEND_DST_COLOR;
	} else if ( !name.Icmp( "GL_ONE_MINUS_DST_COLOR" ) ) {
		return GLS_SRCBLEND_ONE_MINUS_DST_COLOR;
	} else if ( !name.Icmp( "GL_SRC_ALPHA" ) ) {
		return GLS_SRCBLEND_SRC_ALPHA;
	} else if ( !name.Icmp( "GL_ONE_MINUS_SRC_ALPHA" ) ) {
		return GLS_SRCBLEND_ONE_MINUS_SRC_ALPHA;
	} else if ( !name.Icmp( "GL_DST_ALPHA" ) ) {
		return GLS_SRCBLEND_DST_ALPHA;
	} else if ( !name.Icmp( "GL_ONE_MINUS_DST_ALPHA" ) ) {
		return GLS_SRCBLEND_ONE_MINUS_DST_ALPHA;
	} else if ( !name.Icmp( "GL_SRC_ALPHA_SATURATE" ) ) {
		return GLS_SRCBLEND_ALPHA_SATURATE;
	} else if ( !name.Icmp( "GL_SRC_COLOR" ) ) {		// DUDE: Quake 4's napalm gun glass
		return GLS_SRCBLEND_SRC_COLOR;
	}

	common->Warning( "unknown blend mode '%s' in material '%s'", name.c_str(), GetName() );
	SetMaterialFlag( MF_DEFAULTED );

	return GLS_SRCBLEND_ONE;
}

/*
===============
idMaterial::NameToDstBlendMode
===============
*/
int idMaterial::NameToDstBlendMode( const idStr &name ) {
	if ( !name.Icmp( "GL_ONE" ) ) {
		return GLS_DSTBLEND_ONE;
	} else if ( !name.Icmp( "GL_ZERO" ) ) {
		return GLS_DSTBLEND_ZERO;
	} else if ( !name.Icmp( "GL_SRC_ALPHA" ) ) {
		return GLS_DSTBLEND_SRC_ALPHA;
	} else if ( !name.Icmp( "GL_ONE_MINUS_SRC_ALPHA" ) ) {
		return GLS_DSTBLEND_ONE_MINUS_SRC_ALPHA;
	} else if ( !name.Icmp( "GL_DST_ALPHA" ) ) {
		return GLS_DSTBLEND_DST_ALPHA;
	} else if ( !name.Icmp( "GL_ONE_MINUS_DST_ALPHA" ) ) {
		return GLS_DSTBLEND_ONE_MINUS_DST_ALPHA;
	} else if ( !name.Icmp( "GL_SRC_COLOR" ) ) {
		return GLS_DSTBLEND_SRC_COLOR;
	} else if ( !name.Icmp( "GL_ONE_MINUS_SRC_COLOR" ) ) {
		return GLS_DSTBLEND_ONE_MINUS_SRC_COLOR;
	}

	common->Warning( "unknown blend mode '%s' in material '%s'", name.c_str(), GetName() );
	SetMaterialFlag( MF_DEFAULTED );

	return GLS_DSTBLEND_ONE;
}

/*
================
idMaterial::ParseBlend
================
*/
void idMaterial::ParseBlend( idLexer &src, shaderStage_t *stage ) {
	idToken token;
	int		srcBlend, dstBlend;

	if ( !src.ReadToken( &token ) ) {
		return;
	}

	// blending combinations
	if ( !token.Icmp( "blend" ) ) {
		stage->drawStateBits = GLS_SRCBLEND_SRC_ALPHA | GLS_DSTBLEND_ONE_MINUS_SRC_ALPHA;
		return;
	}
	if ( !token.Icmp( "add" ) ) {
		stage->drawStateBits = GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE;
		return;
	}
	if ( !token.Icmp( "filter" ) || !token.Icmp( "modulate" ) ) {
		stage->drawStateBits = GLS_SRCBLEND_DST_COLOR | GLS_DSTBLEND_ZERO;
		return;
	}
	if (  !token.Icmp( "none" ) ) {
		// none is used when defining an alpha mask that doesn't draw
		stage->drawStateBits = GLS_SRCBLEND_ZERO | GLS_DSTBLEND_ONE;
		return;
	}
	if ( !token.Icmp( "bumpmap" ) ) {
		stage->lighting = SL_BUMP;
		return;
	}
	if ( !token.Icmp( "diffusemap" ) ) {
		stage->lighting = SL_DIFFUSE;
		return;
	}
	if ( !token.Icmp( "specularmap" ) ) {
		stage->lighting = SL_SPECULAR;
		return;
	}
	// DUDE: baked ambient-occlusion map (non-vanilla enhancement). Tagged as its own
	// lighting stage so the ambient/interaction passes can ignore it the same way they
	// ignore the other lighting maps; only the GL3/Vulkan backends actually sample it.
	if ( !token.Icmp( "occlusionmap" ) ) {
		stage->lighting = SL_OCCLUSION;
		return;
	}

	srcBlend = NameToSrcBlendMode( token );

	MatchToken( src, "," );
	if ( !src.ReadToken( &token ) ) {
		return;
	}
	dstBlend = NameToDstBlendMode( token );

	stage->drawStateBits = srcBlend | dstBlend;
}

/*
================
idMaterial::ParseVertexParm

If there is a single value, it will be repeated across all elements
If there are two values, 3 = 0.0, 4 = 1.0
if there are three values, 4 = 1.0
================
*/
void idMaterial::ParseVertexParm( idLexer &src, newShaderStage_t *newStage ) {
	idToken				token;

	src.ReadTokenOnLine( &token );
	int	parm = token.GetIntValue();
	if ( !token.IsNumeric() || parm < 0 || parm >= MAX_VERTEX_PARMS ) {
		common->Warning( "bad vertexParm number\n" );
		SetMaterialFlag( MF_DEFAULTED );
		return;
	}
	if ( parm >= newStage->numVertexParms ) {
		newStage->numVertexParms = parm+1;
	}

	newStage->vertexParms[parm][0] = ParseExpression( src );

	src.ReadTokenOnLine( &token );
	if ( !token[0] || token.Icmp( "," ) ) {
		newStage->vertexParms[parm][1] =
		newStage->vertexParms[parm][2] =
		newStage->vertexParms[parm][3] = newStage->vertexParms[parm][0];
		return;
	}

	newStage->vertexParms[parm][1] = ParseExpression( src );

	src.ReadTokenOnLine( &token );
	if ( !token[0] || token.Icmp( "," ) ) {
		newStage->vertexParms[parm][2] = GetExpressionConstant( 0 );
		newStage->vertexParms[parm][3] = GetExpressionConstant( 1 );
		return;
	}

	newStage->vertexParms[parm][2] = ParseExpression( src );

	src.ReadTokenOnLine( &token );
	if ( !token[0] || token.Icmp( "," ) ) {
		newStage->vertexParms[parm][3] = GetExpressionConstant( 1 );
		return;
	}

	newStage->vertexParms[parm][3] = ParseExpression( src );
}


/*
================
R_ShippedDdsIsRxgb

DUDE: true when the game ships this image's precompressed copy (dds/<name>.dds, the path
idImage::ImageProgramStringToCompressedFileName builds) in the RXGB layout: a normal map with its
x in alpha. Custom fragment programs written against those files read x from alpha themselves
(heatHaze: MOV localNormal.x, localNormal.a; Prey's deformInteraction: localNormal.wyzx), and the
engine only gives a .tga that layout when it loads as TD_BUMP - vanilla does that for fragmentMap
unit 1 alone. Retail always read the .dds; with the uncompressed sources (DUDE's default, vanilla's
Ultra) a normal map on any other unit reached the program with x = alpha = 1. Plain names only
(an image program has no single shipped file); a missing or unreadable file is false.
================
*/
static bool R_ShippedDdsIsRxgb( const char *imageName ) {
	if ( imageName == NULL || imageName[0] == '\0' || imageName[0] == '_' || strchr( imageName, '(' ) != NULL ) {
		return false;
	}
	idStr name = imageName;
	name.Replace( ".tga", "" );
	name.BackSlashesToSlashes();
	idStr path = "dds/";
	for ( int i = 0; i < name.Length(); i++ ) {
		const char c = name[i];
		// the precompressed-name mapping of ImageProgramStringToCompressedFileName for a plain name
		path += ( c == '<' || c == '>' || c == ':' || c == '|' || c == '"' || c == '.' ) ? '_' : c;
	}
	path += ".dds";
	idFile *f = fileSystem->OpenFileRead( path.c_str() );
	if ( f == NULL ) {
		return false;
	}
	byte header[88];
	const bool ok = f->Read( header, sizeof( header ) ) == (int)sizeof( header );
	fileSystem->CloseFile( f );
	return ok && memcmp( header, "DDS ", 4 ) == 0 && memcmp( header + 84, "RXGB", 4 ) == 0;
}

/*
================
idMaterial::ParseFragmentMap
================
*/
void idMaterial::ParseFragmentMap( idLexer &src, newShaderStage_t *newStage ) {
	const char			*str;
	textureFilter_t		tf;
	textureRepeat_t		trp;
	textureDepth_t		td;
	cubeFiles_t			cubeMap;
	bool				allowPicmip;
	idToken				token;

	tf = TF_DEFAULT;
	trp = TR_REPEAT;
	td = TD_DEFAULT;
	allowPicmip = true;
	cubeMap = CF_2D;

	src.ReadTokenOnLine( &token );
	int	unit = token.GetIntValue();
	if ( !token.IsNumeric() || unit < 0 || unit >= MAX_FRAGMENT_IMAGES ) {
		common->Warning( "bad fragmentMap number\n" );
		SetMaterialFlag( MF_DEFAULTED );
		return;
	}

	// unit 1 is the normal map.. make sure it gets flagged as the proper depth
	if ( unit == 1 ) {
		td = TD_BUMP;
	}

	if ( unit >= newStage->numFragmentProgramImages ) {
		newStage->numFragmentProgramImages = unit+1;
	}

	while( 1 ) {
		src.ReadTokenOnLine( &token );

		if ( !token.Icmp( "cubeMap" ) ) {
			cubeMap = CF_NATIVE;
			continue;
		}
		if ( !token.Icmp( "cameraCubeMap" ) ) {
			cubeMap = CF_CAMERA;
			continue;
		}
		if ( !token.Icmp( "nearest" ) ) {
			tf = TF_NEAREST;
			continue;
		}
		if ( !token.Icmp( "linear" ) ) {
			tf = TF_LINEAR;
			continue;
		}
		if ( !token.Icmp( "clamp" ) ) {
			trp = TR_CLAMP;
			continue;
		}
		if ( !token.Icmp( "noclamp" ) ) {
			trp = TR_REPEAT;
			continue;
		}
		if ( !token.Icmp( "zeroclamp" ) ) {
			trp = TR_CLAMP_TO_ZERO;
			continue;
		}
		if ( !token.Icmp( "alphazeroclamp" ) ) {
			trp = TR_CLAMP_TO_ZERO_ALPHA;
			continue;
		}
		if ( !token.Icmp( "forceHighQuality" ) ) {
			td = TD_HIGH_QUALITY;
			continue;
		}

		if ( !token.Icmp( "uncompressed" ) || !token.Icmp( "highquality" ) ) {
			if ( !globalImages->image_ignoreHighQuality.GetInteger() ) {
				td = TD_HIGH_QUALITY;
			}
			continue;
		}
		if ( !token.Icmp( "nopicmip" ) ) {
			allowPicmip = false;
			continue;
		}

		// assume anything else is the image name
		src.UnreadToken( &token );
		break;
	}
	str = R_ParsePastImageProgram( src );

	// DUDE: a normal map the game ships as RXGB loads in that layout on every unit, not only unit 1
	// (Prey's deformInteraction reads textures/glass/vp1 on unit 7 as .wyzx). See R_ShippedDdsIsRxgb.
	if ( td == TD_DEFAULT && R_ShippedDdsIsRxgb( str ) ) {
		td = TD_BUMP;
	}

	newStage->fragmentProgramImages[unit] =
		globalImages->ImageFromFile( str, tf, allowPicmip, trp, td, cubeMap );
	if ( !newStage->fragmentProgramImages[unit] ) {
		newStage->fragmentProgramImages[unit] = globalImages->defaultImage;
	}
}

/*
===============
idMaterial::MultiplyTextureMatrix
===============
*/
void idMaterial::MultiplyTextureMatrix( textureStage_t *ts, int registers[2][3] ) {
	int		old[2][3];

	if ( !ts->hasMatrix ) {
		ts->hasMatrix = true;
		memcpy( ts->matrix, registers, sizeof( ts->matrix ) );
		return;
	}

	memcpy( old, ts->matrix, sizeof( old ) );

	// multiply the two maticies
	ts->matrix[0][0] = EmitOp(
							EmitOp( old[0][0], registers[0][0], OP_TYPE_MULTIPLY ),
							EmitOp( old[0][1], registers[1][0], OP_TYPE_MULTIPLY ), OP_TYPE_ADD );
	ts->matrix[0][1] = EmitOp(
							EmitOp( old[0][0], registers[0][1], OP_TYPE_MULTIPLY ),
							EmitOp( old[0][1], registers[1][1], OP_TYPE_MULTIPLY ), OP_TYPE_ADD );
	ts->matrix[0][2] = EmitOp(
							EmitOp(
								EmitOp( old[0][0], registers[0][2], OP_TYPE_MULTIPLY ),
								EmitOp( old[0][1], registers[1][2], OP_TYPE_MULTIPLY ), OP_TYPE_ADD ),
							old[0][2], OP_TYPE_ADD );

	ts->matrix[1][0] = EmitOp(
							EmitOp( old[1][0], registers[0][0], OP_TYPE_MULTIPLY ),
							EmitOp( old[1][1], registers[1][0], OP_TYPE_MULTIPLY ), OP_TYPE_ADD );
	ts->matrix[1][1] = EmitOp(
							EmitOp( old[1][0], registers[0][1], OP_TYPE_MULTIPLY ),
							EmitOp( old[1][1], registers[1][1], OP_TYPE_MULTIPLY ), OP_TYPE_ADD );
	ts->matrix[1][2] = EmitOp(
							EmitOp(
								EmitOp( old[1][0], registers[0][2], OP_TYPE_MULTIPLY ),
								EmitOp( old[1][1], registers[1][2], OP_TYPE_MULTIPLY ), OP_TYPE_ADD ),
							old[1][2], OP_TYPE_ADD );

}

/*
===============
R_BumpHeightScale

DUDE (docs/parallax.md): read the bake magnitude N out of a `heightmap( <program>, N )`
sub-expression in a bump stage's image program, used as the per-material parallax
height scale. Returns false when the program carries no heightmap() operand (a plain
normal map), in which case the caller applies a default.

When outSource is given and the heightmap operand is a plain file path (not a nested
image program), it also hands back that path: the *authored* height map the normals
were baked from, which the parallax generator can blend back in instead of relying
only on the height it integrates out of the combined normal.
===============
*/
static bool R_BumpHeightScale( const char *imageProgram, float &outScale, idStr *outSource = NULL ) {
	idLexer src;
	src.LoadMemory( imageProgram, strlen( imageProgram ), "heightmapScan" );
	src.SetFlags( LEXFL_NOFATALERRORS | LEXFL_NOSTRINGCONCAT | LEXFL_NOSTRINGESCAPECHARS | LEXFL_ALLOWPATHNAMES );

	idToken token;
	while ( src.ReadToken( &token ) ) {
		if ( token.Icmp( "heightmap" ) ) {
			continue;
		}
		// found 'heightmap' -- skip '(' <operand...> ',' then read <scale>
		if ( !src.ExpectTokenString( "(" ) ) {
			return false;
		}
		int depth = 0;
		int operandTokens = 0;
		idStr firstOperand;
		while ( src.ReadToken( &token ) ) {
			if ( token == "," && depth == 0 ) {
				break;
			}
			if ( token == "(" ) {
				depth++;
			} else if ( token == ")" ) {
				if ( depth == 0 ) {
					return false;		// unbalanced: ')' before the operand's comma
				}
				depth--;
			}
			if ( operandTokens == 0 ) {
				firstOperand = token;
			}
			operandTokens++;
		}
		// a lone token is a plain file path -- the authored height map. Anything else
		// (invertColor(x), a nested program) is not a file we can load on its own.
		if ( outSource && operandTokens == 1 && depth == 0 ) {
			*outSource = firstOperand;
		}
		if ( !src.ReadToken( &token ) ) {
			return false;
		}
		outScale = token.GetFloatValue();
		return true;
	}
	return false;
}

/*
===============
R_MaterialTessHeightImage

DUDE (docs/tessellation.md): the signed displacement height for a bump stage's image program.
Same source rule the parallax path uses (docs/parallax.md), and for the same reason. An `_h`
inside addnormals( _local, heightmap( _h, N ) ) is only a COARSE SECONDARY layer -- the real
surface detail lives in the authored `_local`. On the stock skeleton's skull the `_h` is nearly
featureless (std 6.8/255, deepest pockets 0.06 below flat) while the height integrated out of
the COMBINED normal carries 2.7x the variation and 3.3x deeper pockets (std 18.4, 0.21 below
flat). Displacing from the `_h` there barely moves anything. Only when the normal was generated
from a height map ALONE is the authored `_h` the ground truth -- integrating a height back out
of a normal that was built from it is a lossy round trip.
===============
*/
static idImage *R_MaterialTessHeightImage( const char *imageName ) {
	float tessBake = 0.0f;
	idStr tessAuthored;
	if ( imageName[0] ) {
		R_BumpHeightScale( imageName, tessBake, &tessAuthored );
	}
	const bool generatedNormal = imageName[0]
		&& idStr::FindText( imageName, "heightmap", false ) >= 0
		&& idStr::FindText( imageName, "addnormals", false ) < 0;
	return R_CreateTessHeightImage( imageName, generatedNormal ? tessAuthored.c_str() : "" );
}

// Vulkan only: the GL3 backend's 3.3 core context has no tessellation stages, and the presets
// set r_tessellation from High up on both backends, so GL3 would solve height fields for a
// feature it never draws.
static bool R_TessHeightBackend( void ) {
	return r_tessellation.GetBool() && glConfig.rhiBackend && !glConfig.coreProfile;
}

static bool R_TessHeightWanted( const char *materialName ) {
	return R_TessHeightBackend() && R_TessListContains( materialName );
}

/*
===============
idMaterial::ApplyTessList

DUDE tessellation hard list (docs/tessellation.md "Hard list"). A listed material the renderer
cannot tessellate is refused here, once, with a warning naming why, instead of being skipped
silently per draw:
  - a material that is never drawn (no stages: textures/common/shadow, the shadow-only hull some
    monsters carry, clip surfaces) only casts shadows or blocks traces;
  - a GUI surface is drawn by the GUI path, never through the tessellation stages;
  - a per-view CPU deform (sprite, tube, flare, expand, move, turbulent, eyeBall) replaces the
    surface with new geometry every view; a particle deform only emits particles from the
    surface, which draws as it is, so it may be listed;
  - an opaque surface with no lit stage is drawn only by the stage pass's helpers (custom /
    built-in ARB programs, texgen), which draw the flat mesh: its depth would disagree with a
    tessellated prepass under depth-EQUAL.
===============
*/
void idMaterial::ApplyTessList( void ) {
	tessListed = false;
	if ( !R_TessListContains( GetName() ) ) {
		return;
	}
	const char *why = NULL;
	if ( !IsDrawn() ) {
		why = "it is never drawn (a shadow-only or clip surface)";
	} else if ( HasGui() ) {
		why = "it is a GUI surface";
	} else if ( deform != DFRM_NONE && deform != DFRM_PARTICLE && deform != DFRM_PARTICLE2 ) {
		why = "its deform rebuilds the surface every view";
	} else if ( coverage != MC_TRANSLUCENT && !ReceivesLighting() ) {
		why = "it is opaque with no lit stage";
	}
	if ( why ) {
		common->Warning( "tessellation list: '%s' is listed but %s - left flat", GetName(), why );
		return;
	}
	tessListed = true;
	// listed after the parse (reloadTessList, tessListAdd): build the height the parse skipped
	if ( R_TessHeightBackend() && stageExtras ) {
		for ( int i = 0; i < numStages; i++ ) {
			if ( stages[i].lighting == SL_BUMP && stageExtras[i].tessHeightImage == NULL && stages[i].texture.image ) {
				stageExtras[i].tessHeightImage = R_MaterialTessHeightImage( stages[i].texture.image->imgName );
			}
		}
	}
}

/*
=================
idMaterial::ParseStage

An open brace has been parsed


{
	if <expression>
	map <imageprogram>
	"nearest" "linear" "clamp" "zeroclamp" "uncompressed" "highquality" "nopicmip"
	scroll, scale, rotate
}

=================
*/
void idMaterial::ParseStage( idLexer &src, const textureRepeat_t trpDefault ) {
	idToken				token;
	const char			*str;
	shaderStage_t		*ss;
	textureStage_t		*ts;
	textureFilter_t		tf;
	textureRepeat_t		trp;
	textureDepth_t		td;
	cubeFiles_t			cubeMap;
	bool				allowPicmip;
	char				imageName[MAX_IMAGE_NAME];
	char				parallaxName[MAX_IMAGE_NAME];	// DUDE: explicit `parallaxmap` height override
	int					a, b;
	int					matrix[2][3];
	newShaderStage_t	newStage;
	bool				glslStage = false;	// DUDE: Quake 4 glslProgram stage, dropped after parsing
	// DUDE: Prey's view tags on this stage (see the Prey keywords below)
	enum { VIEW_SCOPE = 1, VIEW_NOT_SCOPE = 2, VIEW_SHUTTLE = 4, VIEW_NOT_SHUTTLE = 8, VIEW_SPIRIT = 16, VIEW_NOT_SPIRIT = 32 };
	int					preyViewTags = 0;
	bool				preyGlowStage = false;

	if ( numStages >= MAX_SHADER_STAGES ) {
		SetMaterialFlag( MF_DEFAULTED );
		common->Warning( "material '%s' exceeded %i stages", GetName(), MAX_SHADER_STAGES );
	}

	tf = TF_DEFAULT;
	trp = trpDefault;
	td = TD_DEFAULT;
	allowPicmip = true;
	cubeMap = CF_2D;

	imageName[0] = 0;
	parallaxName[0] = 0;

	memset( &newStage, 0, sizeof( newStage ) );

	ss = &pd->parseStages[numStages];
	ts = &ss->texture;

	ClearStage( ss );

	while ( 1 ) {
		if ( TestMaterialFlag( MF_DEFAULTED ) ) {	// we have a parse error
			return;
		}
		if ( !src.ExpectAnyToken( &token ) ) {
			SetMaterialFlag( MF_DEFAULTED );
			return;
		}

		// the close brace for the entire material ends the draw block
		if ( token == "}" ) {
			break;
		}

		//BSM Nerve: Added for stage naming in the material editor
		if( !token.Icmp( "name") ) {
			src.SkipRestOfLine();
			continue;
		}

		// image options
		if ( !token.Icmp( "blend" ) ) {
			ParseBlend( src, ss );
			continue;
		}

		if (  !token.Icmp( "map" ) ) {
			str = R_ParsePastImageProgram( src );
			idStr::Copynz( imageName, str, sizeof( imageName ) );
			continue;
		}

		// DUDE: explicit parallax height override (non-vanilla; docs/parallax.md). Attaches
		// a height map to this bump stage for parallax occlusion mapping, overriding the
		// heightmap() auto-capture. Inert unless r_parallax is set at parse time.
		if ( !token.Icmp( "parallaxmap" ) ) {
			str = R_ParsePastImageProgram( src );
			idStr::Copynz( parallaxName, str, sizeof( parallaxName ) );
			continue;
		}

		if (  !token.Icmp( "remoteRenderMap" ) ) {
			ts->dynamic = DI_REMOTE_RENDER;
			ts->width = src.ParseInt();
			ts->height = src.ParseInt();
			continue;
		}

		if (  !token.Icmp( "mirrorRenderMap" ) ) {
			ts->dynamic = DI_MIRROR_RENDER;
			ts->width = src.ParseInt();
			ts->height = src.ParseInt();
			ts->texgen = TG_SCREEN;
			continue;
		}

		if (  !token.Icmp( "xrayRenderMap" ) ) {
			ts->dynamic = DI_XRAY_RENDER;
			ts->width = src.ParseInt();
			ts->height = src.ParseInt();
			ts->texgen = TG_SCREEN;
			continue;
		}
		if (  !token.Icmp( "screen" ) ) {
			ts->texgen = TG_SCREEN;
			continue;
		}
		if (  !token.Icmp( "screen2" ) ) {
			ts->texgen = TG_SCREEN2;
			continue;
		}
		if (  !token.Icmp( "glassWarp" ) ) {
			ts->texgen = TG_GLASSWARP;
			continue;
		}

		if ( !token.Icmp( "videomap" ) ) {
			// note that videomaps will always be in clamp mode, so texture
			// coordinates had better be in the 0 to 1 range
			if ( !src.ReadToken( &token ) ) {
				common->Warning( "missing parameter for 'videoMap' keyword in material '%s'", GetName() );
				continue;
			}
			bool loop = false;
			if ( !token.Icmp( "loop" ) ) {
				loop = true;
				if ( !src.ReadToken( &token ) ) {
					common->Warning( "missing parameter for 'videoMap' keyword in material '%s'", GetName() );
					continue;
				}
			}
			ts->cinematic = idCinematic::Alloc();
			ts->cinematic->InitFromFile( token.c_str(), loop );
			continue;
		}

		if ( !token.Icmp( "soundmap" ) ) {
			if ( !src.ReadToken( &token ) ) {
				common->Warning( "missing parameter for 'soundmap' keyword in material '%s'", GetName() );
				continue;
			}
			ts->cinematic = new idSndWindow();
			ts->cinematic->InitFromFile( token.c_str(), true );
			continue;
		}

		if ( !token.Icmp( "cubeMap" ) ) {
			str = R_ParsePastImageProgram( src );
			idStr::Copynz( imageName, str, sizeof( imageName ) );
			cubeMap = CF_NATIVE;
			continue;
		}

		if ( !token.Icmp( "cameraCubeMap" ) ) {
			str = R_ParsePastImageProgram( src );
			idStr::Copynz( imageName, str, sizeof( imageName ) );
			cubeMap = CF_CAMERA;
			continue;
		}

		if ( !token.Icmp( "ignoreAlphaTest" ) ) {
			ss->ignoreAlphaTest = true;
			continue;
		}
		if ( !token.Icmp( "nearest" ) ) {
			tf = TF_NEAREST;
			continue;
		}
		if ( !token.Icmp( "linear" ) ) {
			tf = TF_LINEAR;
			continue;
		}
		if ( !token.Icmp( "clamp" ) ) {
			trp = TR_CLAMP;
			continue;
		}
		if ( !token.Icmp( "noclamp" ) ) {
			trp = TR_REPEAT;
			continue;
		}
		if ( !token.Icmp( "zeroclamp" ) ) {
			trp = TR_CLAMP_TO_ZERO;
			continue;
		}
		if ( !token.Icmp( "alphazeroclamp" ) ) {
			trp = TR_CLAMP_TO_ZERO_ALPHA;
			continue;
		}
		if ( !token.Icmp( "uncompressed" ) || !token.Icmp( "highquality" ) ) {
			if ( !globalImages->image_ignoreHighQuality.GetInteger() ) {
				td = TD_HIGH_QUALITY;
			}
			continue;
		}
		if ( !token.Icmp( "forceHighQuality" ) ) {
			td = TD_HIGH_QUALITY;
			continue;
		}
		if ( !token.Icmp( "nopicmip" ) ) {
			allowPicmip = false;
			continue;
		}
		if ( !token.Icmp( "nomips" ) ) {		// DUDE: Quake 4 - sample without mipmaps, as "linear" does
			tf = TF_LINEAR;
			continue;
		}
		// DUDE: Quake 4 GLSL stages. Raven's glslProgram stages always come with a fallback
		// stage gated on "glslPrograms == 0", and most of the .glsl files they name are not
		// even in the retail paks, so the whole stage is parsed and then dropped (below):
		// glslPrograms is 0 here and the fallbacks draw. The values are skipped unevaluated,
		// since they use terms (viewOrigin, POTCorrectionX) only Raven's GLSL path defines.
		if ( !token.Icmp( "glslProgram" ) ) {
			glslStage = true;
			src.SkipRestOfLine();
			continue;
		}
		if ( !token.Icmp( "shaderParm" ) || !token.Icmp( "shaderTexture" ) ) {
			glslStage = true;
			src.SkipRestOfLine();
			continue;
		}
		if ( !token.Icmp( "vertexColor" ) ) {
			ss->vertexColor = SVC_MODULATE;
			continue;
		}
		if ( !token.Icmp( "inverseVertexColor" ) ) {
			ss->vertexColor = SVC_INVERSE_MODULATE;
			continue;
		}

		// privatePolygonOffset
		else if ( !token.Icmp( "privatePolygonOffset" ) ) {
			if ( !src.ReadTokenOnLine( &token ) ) {
				ss->privatePolygonOffset = 1;
				continue;
			}
			// explict larger (or negative) offset
			src.UnreadToken( &token );
			ss->privatePolygonOffset = src.ParseFloat();
			continue;
		}

		// texture coordinate generation
		if ( !token.Icmp( "texGen" ) ) {
			src.ExpectAnyToken( &token );
			if ( !token.Icmp( "normal" ) ) {
				ts->texgen = TG_DIFFUSE_CUBE;
			} else if ( !token.Icmp( "reflect" ) ) {
				ts->texgen = TG_REFLECT_CUBE;
			} else if ( !token.Icmp( "skybox" ) ) {
				ts->texgen = TG_SKYBOX_CUBE;
			} else if ( !token.Icmp( "wobbleSky" ) ) {
				ts->texgen = TG_WOBBLESKY_CUBE;
				texGenRegisters[0] = ParseExpression( src );
				texGenRegisters[1] = ParseExpression( src );
				texGenRegisters[2] = ParseExpression( src );
			} else if ( !token.Icmp( "screen" ) && Mtr_IsPrey() ) {
				// DUDE: Prey - screen-aligned coordinates (scope and shuttle views, screen overlays)
				ts->texgen = TG_SCREEN;
			} else if ( decl_skipUnknown.GetBool() ) {
				// DUDE: an unknown texGen (framework/DeclLenient.h): retail defaults the material
				src.Warning( "unknown texGen '%s' in a stage of '%s': IGNORED, the stage keeps its own coordinates "
					"(decl_skipUnknown 1)", token.c_str(), GetName() );
			} else {
				src.Warning( "unknown texGen '%s' in a stage of '%s': the WHOLE MATERIAL IS DEFAULTED and draws nothing, "
					"as in retail - decl_skipUnknown 1 ignores unknown texGens instead", token.c_str(), GetName() );
				SetMaterialFlag( MF_DEFAULTED );
			}
			continue;
		}
		if ( !token.Icmp( "scroll" ) || !token.Icmp( "translate" ) ) {
			a = ParseExpression( src );
			MatchToken( src, "," );
			b = ParseExpression( src );
			matrix[0][0] = GetExpressionConstant( 1 );
			matrix[0][1] = GetExpressionConstant( 0 );
			matrix[0][2] = a;
			matrix[1][0] = GetExpressionConstant( 0 );
			matrix[1][1] = GetExpressionConstant( 1 );
			matrix[1][2] = b;

			MultiplyTextureMatrix( ts, matrix );
			continue;
		}
		if ( !token.Icmp( "scale" ) ) {
			a = ParseExpression( src );
			MatchToken( src, "," );
			b = ParseExpression( src );
			// this just scales without a centering
			matrix[0][0] = a;
			matrix[0][1] = GetExpressionConstant( 0 );
			matrix[0][2] = GetExpressionConstant( 0 );
			matrix[1][0] = GetExpressionConstant( 0 );
			matrix[1][1] = b;
			matrix[1][2] = GetExpressionConstant( 0 );

			MultiplyTextureMatrix( ts, matrix );
			continue;
		}
		if ( !token.Icmp( "centerScale" ) ) {
			a = ParseExpression( src );
			MatchToken( src, "," );
			b = ParseExpression( src );
			// this subtracts 0.5, then scales, then adds 0.5
			matrix[0][0] = a;
			matrix[0][1] = GetExpressionConstant( 0 );
			matrix[0][2] = EmitOp( GetExpressionConstant( 0.5 ), EmitOp( GetExpressionConstant( 0.5 ), a, OP_TYPE_MULTIPLY ), OP_TYPE_SUBTRACT );
			matrix[1][0] = GetExpressionConstant( 0 );
			matrix[1][1] = b;
			matrix[1][2] = EmitOp( GetExpressionConstant( 0.5 ), EmitOp( GetExpressionConstant( 0.5 ), b, OP_TYPE_MULTIPLY ), OP_TYPE_SUBTRACT );

			MultiplyTextureMatrix( ts, matrix );
			continue;
		}
		if ( !token.Icmp( "shear" ) ) {
			a = ParseExpression( src );
			MatchToken( src, "," );
			b = ParseExpression( src );
			// this subtracts 0.5, then shears, then adds 0.5
			matrix[0][0] = GetExpressionConstant( 1 );
			matrix[0][1] = a;
			matrix[0][2] = EmitOp( GetExpressionConstant( -0.5 ), a, OP_TYPE_MULTIPLY );
			matrix[1][0] = b;
			matrix[1][1] = GetExpressionConstant( 1 );
			matrix[1][2] = EmitOp( GetExpressionConstant( -0.5 ), b, OP_TYPE_MULTIPLY );

			MultiplyTextureMatrix( ts, matrix );
			continue;
		}
		if ( !token.Icmp( "rotate" ) ) {
			const idDeclTable *table;
			int		sinReg, cosReg;

			// in cycles
			a = ParseExpression( src );

			table = static_cast<const idDeclTable *>( declManager->FindType( DECL_TABLE, "sinTable", false ) );
			if ( !table ) {
				common->Warning( "no sinTable for rotate defined" );
				SetMaterialFlag( MF_DEFAULTED );
				return;
			}
			sinReg = EmitOp( table->Index(), a, OP_TYPE_TABLE );

			table = static_cast<const idDeclTable *>( declManager->FindType( DECL_TABLE, "cosTable", false ) );
			if ( !table ) {
				common->Warning( "no cosTable for rotate defined" );
				SetMaterialFlag( MF_DEFAULTED );
				return;
			}
			cosReg = EmitOp( table->Index(), a, OP_TYPE_TABLE );

			// this subtracts 0.5, then rotates, then adds 0.5
			matrix[0][0] = cosReg;
			matrix[0][1] = EmitOp( GetExpressionConstant( 0 ), sinReg, OP_TYPE_SUBTRACT );
			matrix[0][2] = EmitOp( EmitOp( EmitOp( GetExpressionConstant( -0.5 ), cosReg, OP_TYPE_MULTIPLY ),
										EmitOp( GetExpressionConstant( 0.5 ), sinReg, OP_TYPE_MULTIPLY ), OP_TYPE_ADD ),
										GetExpressionConstant( 0.5 ), OP_TYPE_ADD );

			matrix[1][0] = sinReg;
			matrix[1][1] = cosReg;
			matrix[1][2] = EmitOp( EmitOp( EmitOp( GetExpressionConstant( -0.5 ), sinReg, OP_TYPE_MULTIPLY ),
										EmitOp( GetExpressionConstant( -0.5 ), cosReg, OP_TYPE_MULTIPLY ), OP_TYPE_ADD ),
										GetExpressionConstant( 0.5 ), OP_TYPE_ADD );

			MultiplyTextureMatrix( ts, matrix );
			continue;
		}

		// color mask options
		if ( !token.Icmp( "maskRed" ) ) {
			ss->drawStateBits |= GLS_REDMASK;
			continue;
		}
		if ( !token.Icmp( "maskGreen" ) ) {
			ss->drawStateBits |= GLS_GREENMASK;
			continue;
		}
		if ( !token.Icmp( "maskBlue" ) ) {
			ss->drawStateBits |= GLS_BLUEMASK;
			continue;
		}
		if ( !token.Icmp( "maskAlpha" ) ) {
			ss->drawStateBits |= GLS_ALPHAMASK;
			continue;
		}
		if ( !token.Icmp( "maskColor" ) ) {
			ss->drawStateBits |= GLS_COLORMASK;
			continue;
		}
		if ( !token.Icmp( "maskDepth" ) ) {
			ss->drawStateBits |= GLS_DEPTHMASK;
			continue;
		}
		if ( !token.Icmp( "ignoreDepth" ) ) { // Added in #3877.
			ss->drawStateBits |= GLS_DEPTHFUNC_ALWAYS;
			continue;
		}
		if ( !token.Icmp( "alphaTest" ) ) {
			ss->hasAlphaTest = true;
			ss->alphaTestRegister = ParseExpression( src );
			coverage = MC_PERFORATED;
			continue;
		}

		// shorthand for 2D modulated
		if ( !token.Icmp( "colored" ) ) {
			ss->color.registers[0] = EXP_REG_PARM0;
			ss->color.registers[1] = EXP_REG_PARM1;
			ss->color.registers[2] = EXP_REG_PARM2;
			ss->color.registers[3] = EXP_REG_PARM3;
			pd->registersAreConstant = false;
			continue;
		}

		if ( !token.Icmp( "color" ) ) {
			ss->color.registers[0] = ParseExpression( src );
			MatchToken( src, "," );
			ss->color.registers[1] = ParseExpression( src );
			MatchToken( src, "," );
			ss->color.registers[2] = ParseExpression( src );
			MatchToken( src, "," );
			ss->color.registers[3] = ParseExpression( src );
			continue;
		}
		if ( !token.Icmp( "red" ) ) {
			ss->color.registers[0] = ParseExpression( src );
			continue;
		}
		if ( !token.Icmp( "green" ) ) {
			ss->color.registers[1] = ParseExpression( src );
			continue;
		}
		if ( !token.Icmp( "blue" ) ) {
			ss->color.registers[2] = ParseExpression( src );
			continue;
		}
		if ( !token.Icmp( "alpha" ) ) {
			ss->color.registers[3] = ParseExpression( src );
			continue;
		}
		if ( !token.Icmp( "rgb" ) ) {
			ss->color.registers[0] = ss->color.registers[1] =
				ss->color.registers[2] = ParseExpression( src );
			continue;
		}
		if ( !token.Icmp( "rgba" ) ) {
			ss->color.registers[0] = ss->color.registers[1] =
				ss->color.registers[2] = ss->color.registers[3] = ParseExpression( src );
			continue;
		}

		if ( !token.Icmp( "if" ) ) {
			ss->conditionRegister = ParseExpression( src );
			continue;
		}
		if ( !token.Icmp( "program" ) ) {
			if ( src.ReadTokenOnLine( &token ) ) {
				newStage.vertexProgram = R_FindARBProgram( GL_VERTEX_PROGRAM_ARB, token.c_str() );
				newStage.fragmentProgram = R_FindARBProgram( GL_FRAGMENT_PROGRAM_ARB, token.c_str() );
			}
			continue;
		}
		if ( !token.Icmp( "fragmentProgram" ) ) {
			if ( src.ReadTokenOnLine( &token ) ) {
				newStage.fragmentProgram = R_FindARBProgram( GL_FRAGMENT_PROGRAM_ARB, token.c_str() );
			}
			continue;
		}
		if ( !token.Icmp( "vertexProgram" ) ) {
			if ( src.ReadTokenOnLine( &token ) ) {
				newStage.vertexProgram = R_FindARBProgram( GL_VERTEX_PROGRAM_ARB, token.c_str() );
			}
			continue;
		}
		if ( !token.Icmp( "megaTexture" ) ) {
			if ( src.ReadTokenOnLine( &token ) ) {
				newStage.megaTexture = new idMegaTexture;
				if ( !newStage.megaTexture->InitFromMegaFile( token.c_str() ) ) {
					delete newStage.megaTexture;
					SetMaterialFlag( MF_DEFAULTED );
					continue;
				}
				newStage.vertexProgram = R_FindARBProgram( GL_VERTEX_PROGRAM_ARB, "megaTexture.vfp" );
				newStage.fragmentProgram = R_FindARBProgram( GL_FRAGMENT_PROGRAM_ARB, "megaTexture.vfp" );
				continue;
			}
		}


		if ( !token.Icmp( "vertexParm" ) ) {
			ParseVertexParm( src, &newStage );
			continue;
		}

		if (  !token.Icmp( "fragmentMap" ) ) {
			ParseFragmentMap( src, &newStage );
			continue;
		}

		// DUDE: Prey (2006) stage keywords (see Mtr_IsPrey)
		if ( Mtr_IsPrey() ) {
			// Stages DUDE does not keep: Prey's shader levels 1-3 draw with its own ARB programs
			// (P9, opt-in; every one comes with a shaderFallback twin, or is an extra effect). The
			// rest of the stage is skipped unparsed: the tag leads its stage (its "blend shader" and
			// program lines are never read).
			if ( !token.Icmpn( "shaderLevel", 11 ) ) {
				src.SkipBracedSection( false );
				return;		// the slot is reused, as for a Quake 4 GLSL stage
			}
			// shaderFallback: the default (decision 3)
			if ( !token.Icmpn( "shaderFallback", 14 ) ) {
				continue;
			}
			// the views a stage is limited to, anywhere in the stage: the rifle's zoom (9 stages, the
			// scope's glowing blood and gibs; 3 hidden there), the shuttle's cockpit (61), spirit walk
			// (31; 15 hidden there). Applied to the stage's condition once it is parsed.
			if ( !token.Icmp( "scopeView" ) ) { preyViewTags |= VIEW_SCOPE; continue; }
			if ( !token.Icmp( "notScopeView" ) ) { preyViewTags |= VIEW_NOT_SCOPE; continue; }
			if ( !token.Icmp( "shuttleView" ) ) { preyViewTags |= VIEW_SHUTTLE; continue; }
			if ( !token.Icmp( "notShuttleView" ) ) { preyViewTags |= VIEW_NOT_SHUTTLE; continue; }
			if ( !token.Icmp( "spiritWalk" ) ) { preyViewTags |= VIEW_SPIRIT; continue; }
			if ( !token.Icmp( "notSpiritWalk" ) ) { preyViewTags |= VIEW_NOT_SPIRIT; continue; }
			// a stage that also draws into the glow overlay (RB_RHI_PreyGlowOverlay); the scene draws it too
			if ( !token.Icmp( "glowStage" ) ) {
				preyGlowStage = true;
				continue;
			}
			if ( !token.Icmp( "highres" ) || !token.Icmp( "specularExp" ) || !token.Icmp( "fragmentParm" ) ) {
				Mtr_PreyReportOnce( token, GetName(), "ignored for now" );
				Decl_SkipValuesOnLine( src );
				continue;
			}
		}

		// DUDE: unknown keyword - retail defaults the material, decl_skipUnknown 1 skips it
		if ( Mtr_UnknownKeyword( src, token, this, true ) ) {
			continue;
		}
		return;
	}


	// DUDE: a Quake 4 GLSL stage is not kept (see glslProgram above); its slot is reused
	if ( glslStage ) {
		return;
	}

	// DUDE: Prey's view tags - the stage draws only while its condition holds and the view is (or is
	// not) the one the tag names: its condition ANDed with that view register (EvaluateRegisters)
	if ( preyViewTags != 0 ) {
		const struct { int tag; int reg; bool want; } filters[] = {
			{ VIEW_SCOPE, EXP_REG_PREY_SCOPE, true }, { VIEW_NOT_SCOPE, EXP_REG_PREY_SCOPE, false },
			{ VIEW_SHUTTLE, EXP_REG_PREY_SHUTTLE, true }, { VIEW_NOT_SHUTTLE, EXP_REG_PREY_SHUTTLE, false },
			{ VIEW_SPIRIT, EXP_REG_PREY_SPIRIT, true }, { VIEW_NOT_SPIRIT, EXP_REG_PREY_SPIRIT, false },
		};
		for ( int i = 0; i < (int)( sizeof( filters ) / sizeof( filters[0] ) ); i++ ) {
			if ( preyViewTags & filters[i].tag ) {
				const int test = filters[i].want ? filters[i].reg : EmitOp( filters[i].reg, GetExpressionConstant( 0 ), OP_TYPE_EQ );
				ss->conditionRegister = EmitOp( ss->conditionRegister, test, OP_TYPE_AND );
			}
		}
		pd->registersAreConstant = false;
	}

	if ( preyGlowStage ) {
		pd->parseStageExtras[ ss - pd->parseStages ].preyGlowStage = true;
	}

	// if we are using newStage, allocate a copy of it
	if ( newStage.fragmentProgram || newStage.vertexProgram ) {
		ss->newStage = (newShaderStage_t *)Mem_Alloc( sizeof( newStage ) );
		*(ss->newStage) = newStage;
	}

	// successfully parsed a stage
	numStages++;

	// select a compressed depth based on what the stage is
	if ( td == TD_DEFAULT ) {
		switch( ss->lighting ) {
		case SL_BUMP:
			td = TD_BUMP;
			break;
		case SL_DIFFUSE:
			td = TD_DIFFUSE;
			break;
		case SL_SPECULAR:
			td = TD_SPECULAR;
			break;
		default:
			break;
		}
	}

	// now load the image with all the parms we parsed
	if ( imageName[0] ) {
		ts->image = globalImages->ImageFromFile( imageName, tf, allowPicmip, trp, td, cubeMap );
		if ( !ts->image ) {
			ts->image = globalImages->defaultImage;
		}
	} else if ( !ts->cinematic && !ts->dynamic && !ss->newStage ) {
		common->Warning( "material '%s' had stage with no image", GetName() );
		ts->image = globalImages->defaultImage;
	}

	// DUDE: parallax occlusion mapping height source (non-vanilla; opengl3/Vulkan). Only resolved
	// when r_parallax is enabled at parse time, so "off" stays bit-for-bit vanilla with no
	// extra resident textures. The height texture is loaded uncompressed (TD_MONO, single-channel R8)
	// to avoid the stepping a DXT'd height field would produce under the POM march. Toggling
	// r_parallax takes effect on the next reloadDecls/map load. See docs/parallax.md.
	if ( r_parallax.GetBool() && ss->lighting == SL_BUMP ) {
		// One scan of the bump program yields the heightmap() bake magnitude N (the
		// per-material scale) and, when that operand is a plain file, the authored height
		// map `_h` the normals were baked from.
		float bakeScale = 0.0f;
		idStr authoredHeight;
		const bool hasBake = imageName[0] && R_BumpHeightScale( imageName, bakeScale, &authoredHeight );

		// Which height source to march (docs/parallax.md). When the bump program carries a
		// real authored normal map -- addnormals( _local, heightmap(...) ) or a plain _local
		// file -- the fine relief lives in that normal, so we integrate the height field out
		// of the *combined* normal map. But when the normal is generated purely from a height
		// map (a lone heightmap(_h,N) with no _local), integrating a height back out of it is
		// a lossy round-trip of _h; the authored _h *is* the ground truth, so march it
		// directly. The file system already resolves an HD pack's _h over the stock one, so
		// "use the custom height if present, else the stock one" falls out for free.
		const bool generatedNormal = imageName[0]
			&& idStr::FindText( imageName, "heightmap", false ) >= 0
			&& idStr::FindText( imageName, "addnormals", false ) < 0;

		idImage *height = NULL;
		if ( parallaxName[0] ) {
			// explicit `parallaxmap` override: author-supplied height, loaded as a file
			height = globalImages->ImageFromFile( parallaxName, TF_DEFAULT, allowPicmip, trp, TD_MONO, CF_2D );
			if ( height == globalImages->defaultImage ) {
				height = NULL;
			}
		} else if ( generatedNormal && authoredHeight[0] ) {
			// normal came from _h alone: march the authored height map itself, not a field
			// re-derived from a normal that was made from it.
			height = globalImages->ImageFromFile( authoredHeight, TF_DEFAULT, allowPicmip, trp, TD_MONO, CF_2D );
			if ( height == globalImages->defaultImage ) {
				height = NULL;			// _h referenced but not shipped
			}
			if ( !height && imageName[0] ) {
				height = R_CreateParallaxHeightImage( imageName );	// fall back to the derived field
			}
		} else if ( imageName[0] ) {
			// authored normal present: integrate the height from this bump stage's *combined*
			// normal map (the detailed map SSAO shows), where the real relief lives.
			height = R_CreateParallaxHeightImage( imageName );
		}
		if ( height ) {
			shaderStageExtra_t &extra = pd->parseStageExtras[ ss - pd->parseStages ];
			extra.parallaxImage = height;
			// heightmap() bake magnitude if the bump carried one, else a sane default; the
			// per-material knob feeding r_parallaxScale in the interaction pass.
			extra.parallaxScale = hasBake ? bakeScale : 5.0f;
		}
	}

	// DUDE: signed height source for tessellation displacement (docs/tessellation.md).
	// Resolved independently of the parallax block above: the two want DIFFERENT
	// normalization (parallax marches a [min,max]-stretched, wrap-blurred field tuned for
	// tiling world textures; tessellation needs a zero-mean field so 0.5 is the flat level
	// on a character UV atlas), so they do not share an image even when both are on.
	// Gated at parse time like parallax, so off = no extra resident textures and
	// bit-for-bit vanilla; toggling r_tessellation takes effect on the next map load.
	// Only where a backend can tessellate (R_TessHeightBackend), and only for a material
	// the tessellation hard list names: nothing else is ever displaced, so the world's
	// bump materials no longer each solve a height field at level load for nothing.
	if ( ss->lighting == SL_BUMP && R_TessHeightWanted( GetName() ) ) {
		pd->parseStageExtras[ ss - pd->parseStages ].tessHeightImage = R_MaterialTessHeightImage( imageName );
	}
}

/*
===============
idMaterial::ParseDeform
===============
*/
void idMaterial::ParseDeform( idLexer &src ) {
	idToken token;

	if ( !src.ExpectAnyToken( &token ) ) {
		return;
	}

	// DUDE: Quake 4's rectSprite (two multiplayer materials) keeps the quad's aspect; until
	// multiplayer (docs/quake4-port.md Q9) it billboards like sprite instead of defaulting
	if ( !token.Icmp( "sprite" ) || !token.Icmp( "rectSprite" ) ) {
		deform = DFRM_SPRITE;
		cullType = CT_TWO_SIDED;
		SetMaterialFlag( MF_NOSHADOWS );
		return;
	}
	if ( !token.Icmp( "tube" ) ) {
		deform = DFRM_TUBE;
		cullType = CT_TWO_SIDED;
		SetMaterialFlag( MF_NOSHADOWS );
		return;
	}
	if ( !token.Icmp( "flare" ) ) {
		deform = DFRM_FLARE;
		cullType = CT_TWO_SIDED;
		deformRegisters[0] = ParseExpression( src );
		SetMaterialFlag( MF_NOSHADOWS );
		return;
	}
	if ( !token.Icmp( "expand" ) ) {
		deform = DFRM_EXPAND;
		deformRegisters[0] = ParseExpression( src );
		return;
	}
	if ( !token.Icmp( "move" ) ) {
		deform = DFRM_MOVE;
		deformRegisters[0] = ParseExpression( src );
		return;
	}
	if ( !token.Icmp( "turbulent" ) ) {
		deform = DFRM_TURB;

		if ( !src.ExpectAnyToken( &token ) ) {
			src.Warning( "deform particle missing particle name" );
			SetMaterialFlag( MF_DEFAULTED );
			return;
		}
		deformDecl = declManager->FindType( DECL_TABLE, token.c_str(), true );

		deformRegisters[0] = ParseExpression( src );
		deformRegisters[1] = ParseExpression( src );
		deformRegisters[2] = ParseExpression( src );
		return;
	}
	if ( !token.Icmp( "eyeBall" ) ) {
		deform = DFRM_EYEBALL;
		return;
	}
	if ( !token.Icmp( "particle" ) ) {
		deform = DFRM_PARTICLE;
		if ( !src.ExpectAnyToken( &token ) ) {
			src.Warning( "deform particle missing particle name" );
			SetMaterialFlag( MF_DEFAULTED );
			return;
		}
		deformDecl = declManager->FindType( DECL_PARTICLE, token.c_str(), true );
		return;
	}
	if ( !token.Icmp( "particle2" ) ) {
		deform = DFRM_PARTICLE2;
		if ( !src.ExpectAnyToken( &token ) ) {
			src.Warning( "deform particle missing particle name" );
			SetMaterialFlag( MF_DEFAULTED );
			return;
		}
		deformDecl = declManager->FindType( DECL_PARTICLE, token.c_str(), true );
		return;
	}
	// DUDE: Prey's corona: each quad becomes a view-facing glow (tr_deform.cpp R_CoronaDeform);
	// its size factor is optional, 1 when the line ends there
	if ( Mtr_IsPrey() && !token.Icmp( "corona" ) ) {
		deform = DFRM_CORONA;
		cullType = CT_TWO_SIDED;
		SetMaterialFlag( MF_NOSHADOWS );
		idToken next;
		if ( src.ReadTokenOnLine( &next ) ) {
			src.UnreadToken( &next );
			deformRegisters[0] = ParseExpression( src );
		} else {
			deformRegisters[0] = GetExpressionConstant( 1.0f );
		}
		return;
	}
	// DUDE: Prey's jitter: the whole surface shifted and stretched by a code its expression
	// picks each frame (tr_deform.cpp R_JitterDeform)
	if ( Mtr_IsPrey() && !token.Icmp( "jitter" ) ) {
		deform = DFRM_JITTER;
		deformRegisters[0] = ParseExpression( src );
		return;
	}
	// DUDE: Prey's beam deform: a beam render model's ribbon turned to show the viewer its broad side
	// (tr_deform.cpp R_BeamDeform, Model_preybeam.cpp); two-sided, shadowless
	if ( Mtr_IsPrey() && !token.Icmp( "beam" ) ) {
		deform = DFRM_BEAM;
		cullType = CT_TWO_SIDED;
		SetMaterialFlag( MF_NOSHADOWS );
		Decl_SkipValuesOnLine( src );
		return;
	}
	// DUDE: an unknown deform blanks the material in retail (framework/DeclLenient.h)
	if ( decl_skipUnknown.GetBool() ) {
		src.Warning( "unknown deform '%s' in '%s': IGNORED, the surface draws undeformed (decl_skipUnknown 1)",
			token.c_str(), GetName() );
		Decl_SkipValuesOnLine( src );
		return;
	}
	src.Warning( "unknown deform '%s' in '%s': the WHOLE MATERIAL IS DEFAULTED and draws nothing, as in retail - "
		"decl_skipUnknown 1 ignores unknown deforms instead", token.c_str(), GetName() );
	SetMaterialFlag( MF_DEFAULTED );
}


/*
==============
idMaterial::AddImplicitStages

If a material has diffuse or specular stages without any
bump stage, add an implicit _flat bumpmap stage.

If a material has a bump stage but no diffuse or specular
stage, add a _white diffuse stage.

It is valid to have either a diffuse or specular without the other.

It is valid to have a reflection map and a bump map for bumpy reflection
==============
*/
void idMaterial::AddImplicitStages( const textureRepeat_t trpDefault /* = TR_REPEAT  */ ) {
	char	buffer[1024];
	idLexer		newSrc;
	bool hasDiffuse = false;
	bool hasSpecular = false;
	bool hasBump = false;
	bool hasReflection = false;

	for ( int i = 0 ; i < numStages ; i++ ) {
		if ( pd->parseStages[i].lighting == SL_BUMP ) {
			hasBump = true;
		}
		if ( pd->parseStages[i].lighting == SL_DIFFUSE ) {
			hasDiffuse = true;
		}
		if ( pd->parseStages[i].lighting == SL_SPECULAR ) {
			hasSpecular = true;
		}
		if ( pd->parseStages[i].texture.texgen == TG_REFLECT_CUBE ) {
			hasReflection = true;
		}
	}

	// if it doesn't have an interaction at all, don't add anything
	if ( !hasBump && !hasDiffuse && !hasSpecular ) {
		return;
	}

	if ( numStages == MAX_SHADER_STAGES ) {
		return;
	}

	if ( !hasBump ) {
		idStr::snPrintf( buffer, sizeof( buffer ), "blend bumpmap\nmap _flat\n}\n" );
		newSrc.LoadMemory( buffer, strlen(buffer), "bumpmap" );
		newSrc.SetFlags( LEXFL_NOFATALERRORS | LEXFL_NOSTRINGCONCAT | LEXFL_NOSTRINGESCAPECHARS | LEXFL_ALLOWPATHNAMES );
		ParseStage( newSrc, trpDefault );
		newSrc.FreeSource();
	}

	if ( !hasDiffuse && !hasSpecular && !hasReflection ) {
		idStr::snPrintf( buffer, sizeof( buffer ), "blend diffusemap\nmap _white\n}\n" );
		newSrc.LoadMemory( buffer, strlen(buffer), "diffusemap" );
		newSrc.SetFlags( LEXFL_NOFATALERRORS | LEXFL_NOSTRINGCONCAT | LEXFL_NOSTRINGESCAPECHARS | LEXFL_ALLOWPATHNAMES );
		ParseStage( newSrc, trpDefault );
		newSrc.FreeSource();
	}

	// DUDE emissive sidecar (docs/emissive-sidecars.md): if a loose/packed <diffuse>_emit mask exists, add an ADDITIVE
	// glow stage for it, so a material whose neon is only a decorative sprite self-illuminates through the stock glow
	// path - the forward pass draws it (correct depth / parallax / HDR, no bespoke pass) and R_RtEmissiveStage picks it
	// up as an ordinary glow stage for the RT emissive table. The mask's own texels carry the colour (grayscale = white).
	if ( numStages < MAX_SHADER_STAGES ) {
		const idImage *difImg = NULL;
		for ( int i = 0 ; i < numStages ; i++ ) {
			if ( pd->parseStages[i].lighting == SL_DIFFUSE && pd->parseStages[i].texture.image != NULL ) {
				difImg = pd->parseStages[i].texture.image;
				break;
			}
		}
		if ( difImg != NULL && difImg != globalImages->defaultImage && strchr( difImg->imgName.c_str(), '(' ) == NULL ) {
			idStr base = difImg->imgName;
			base.StripFileExtension();
			idStr stems[2];
			int nStems = 0;
			stems[nStems++] = base;
			if ( base.Length() > 2 && idStr::Icmp( base.Right( 2 ).c_str(), "_d" ) == 0 ) {
				stems[nStems++] = base.Left( base.Length() - 2 );	// foo_d -> foo_emit
			}
			static const char *exts[] = { ".tga", ".jpg", ".dds" };
			idStr emitName;
			for ( int s = 0 ; s < nStems && emitName.IsEmpty() ; s++ ) {
				const idStr cand = stems[s] + "_emit";
				for ( int x = 0 ; x < 3 ; x++ ) {
					if ( fileSystem->ReadFile( ( cand + exts[x] ).c_str(), NULL ) != -1 ) {
						emitName = cand;
						break;
					}
				}
			}
			if ( !emitName.IsEmpty() ) {
				// map the mask uncompressed (packed emission, no DXT bleed), at the diffuse's wrap mode
				idStr::snPrintf( buffer, sizeof( buffer ), "blend add\nforceHighQuality\nmap %s\nrgb 1\n}\n", emitName.c_str() );
				newSrc.LoadMemory( buffer, strlen( buffer ), "emitsidecar" );
				newSrc.SetFlags( LEXFL_NOFATALERRORS | LEXFL_NOSTRINGCONCAT | LEXFL_NOSTRINGESCAPECHARS | LEXFL_ALLOWPATHNAMES );
				ParseStage( newSrc, trpDefault );
				newSrc.FreeSource();
			}
		}
	}

}

/*
===============
idMaterial::SortInteractionStages

The renderer expects bump, then diffuse, then specular
There can be multiple bump maps, followed by additional
diffuse and specular stages, which allows cross-faded bump mapping.

Ambient stages can be interspersed anywhere, but they are
ignored during interactions, and all the interaction
stages are ignored during ambient drawing.
===============
*/
void idMaterial::SortInteractionStages() {
	int		j;

	for ( int i = 0 ; i < numStages ; i = j ) {
		// find the next bump map
		for ( j = i + 1 ; j < numStages ; j++ ) {
			if ( pd->parseStages[j].lighting == SL_BUMP ) {
				// if the very first stage wasn't a bumpmap,
				// this bumpmap is part of the first group
				if ( pd->parseStages[i].lighting != SL_BUMP ) {
					continue;
				}
				break;
			}
		}

		// bubble sort everything bump / diffuse / specular
		for ( int l = 1 ; l < j-i ; l++ ) {
			for ( int k = i ; k < j-l ; k++ ) {
				if ( pd->parseStages[k].lighting > pd->parseStages[k+1].lighting ) {
					shaderStage_t	temp;

					temp = pd->parseStages[k];
					pd->parseStages[k] = pd->parseStages[k+1];
					pd->parseStages[k+1] = temp;

					const shaderStageExtra_t tempExtra = pd->parseStageExtras[k];
					pd->parseStageExtras[k] = pd->parseStageExtras[k+1];
					pd->parseStageExtras[k+1] = tempExtra;
				}
			}
		}
	}
}

/*
=================
idMaterial::ParseMaterial

The current text pointer is at the explicit text definition of the
Parse it into the global material variable. Later functions will optimize it.

If there is any error during parsing, defaultShader will be set.
=================
*/
void idMaterial::ParseMaterial( idLexer &src ) {
	idToken		token;
	char		buffer[1024];
	const char	*str;
	idLexer		newSrc;
	int			i;

	numOps = 0;
	numRegisters = EXP_REG_NUM_RESERVED;	// leave space for the parms to be copied in
	for ( i = 0 ; i < numRegisters ; i++ ) {
		pd->registerIsTemporary[i] = true;		// they aren't constants that can be folded
	}

	numStages = 0;

	textureRepeat_t	trpDefault = TR_REPEAT;		// allow a global setting for repeat
	bool preySkyboxPortal = false;				// DUDE: Prey's skyboxPortal (see below)
	bool preyLitFoliage = false;				// DUDE: r_preyLitFoliage rewrote this material (see below)

	while ( 1 ) {
		if ( TestMaterialFlag( MF_DEFAULTED ) ) {	// we have a parse error
			return;
		}
		if ( !src.ExpectAnyToken( &token ) ) {
			SetMaterialFlag( MF_DEFAULTED );
			return;
		}

		// end of material definition
		if ( token == "}" ) {
			break;
		}
		else if ( !token.Icmp( "qer_editorimage") ) {
			src.ReadTokenOnLine( &token );
			editorImageName = token.c_str();
			src.SkipRestOfLine();
			continue;
		}
		// description
		else if ( !token.Icmp( "description") ) {
			src.ReadTokenOnLine( &token );
			desc = token.c_str();
			continue;
		}
		// DUDE: Quake 4 material keywords (docs/quake4-port.md 1.3)
		else if ( !token.Icmp( "materialType" ) ) {
			// the surface's material type decl (materials/types/*.mtt): impacts, footsteps
			src.ReadTokenOnLine( &token );
			if ( GameTitle::Get().title != GAME_TITLE_QUAKE4 ) {
				// the decl type exists only for Quake 4: elsewhere (Quake 4 data under Doom 3)
				// FindType would be a fatal "bad type", so the keyword is skipped
				static bool warned = false;
				if ( !warned ) {
					warned = true;
					common->Warning( "material '%s': Quake 4 materialType keyword under %s, ignored",
						GetName(), GameTitle::Get().displayName );
				}
				continue;
			}
			materialType = declManager->FindType( DECL_MATERIALTYPE, token, false );
			if ( materialType == NULL ) {
				common->Warning( "material '%s': unknown materialType '%s'", GetName(), token.c_str() );
			}
			continue;
		}
		else if ( !token.Icmp( "materialImage" ) ) {
			// Raven's per-texel hit map (<name>_hit.tga), an image program like a stage's map
			// ("downsize( x_hit.tga, 2 )"); loaded by whoever queries it
			materialImageName = R_ParsePastImageProgram( src );
			continue;
		}
		else if ( !token.Icmp( "portalImage" ) ) {
			portalImageName = R_ParsePastImageProgram( src );
			continue;
		}
		else if ( !token.Icmp( "portalDistanceNear" ) ) {
			portalDistanceNear = src.ParseFloat();
			continue;
		}
		else if ( !token.Icmp( "portalDistanceFar" ) ) {
			portalDistanceFar = src.ParseFloat();
			continue;
		}
		else if ( !token.Icmp( "sky" ) ) {
			SetMaterialFlag( MF_SKY );
			continue;
		}
		else if ( !token.Icmp( "needCurrentRender" ) ) {
			SetMaterialFlag( MF_NEED_CURRENT_RENDER );
			continue;
		}
		// check for the surface / content bit flags
		else if ( CheckSurfaceParm( &token ) ) {
			continue;
		}


		// polygonOffset
		else if ( !token.Icmp( "polygonOffset" ) ) {
			SetMaterialFlag( MF_POLYGONOFFSET );
			if ( !src.ReadTokenOnLine( &token ) ) {
				polygonOffset = 1;
				continue;
			}
			// explict larger (or negative) offset
			polygonOffset = token.GetFloatValue();
			continue;
		}
		// noshadow
		else if ( !token.Icmp( "noShadows" ) ) {
			SetMaterialFlag( MF_NOSHADOWS );
			continue;
		}
		else if ( !token.Icmp( "suppressInSubview" ) ) {
			suppressInSubview = true;
			continue;
		}
		else if ( !token.Icmp( "portalSky" ) ) {
			portalSky = true;
			continue;
		}
		// noSelfShadow
		else if ( !token.Icmp( "noSelfShadow" ) ) {
			SetMaterialFlag( MF_NOSELFSHADOW );
			continue;
		}
		// noPortalFog
		else if ( !token.Icmp( "noPortalFog" ) ) {
			SetMaterialFlag( MF_NOPORTALFOG );
			continue;
		}
		// forceShadows allows nodraw surfaces to cast shadows
		else if ( !token.Icmp( "forceShadows" ) ) {
			SetMaterialFlag( MF_FORCESHADOWS );
			continue;
		}
		// overlay / decal suppression
		else if ( !token.Icmp( "noOverlays" ) ) {
			allowOverlays = false;
			continue;
		}
		// moster blood overlay forcing for alpha tested or translucent surfaces
		else if ( !token.Icmp( "forceOverlays" ) ) {
			pd->forceOverlays = true;
			continue;
		}
		// translucent
		else if ( !token.Icmp( "translucent" ) ) {
			coverage = MC_TRANSLUCENT;
			continue;
		}
		// global zero clamp
		else if ( !token.Icmp( "zeroclamp" ) ) {
			trpDefault = TR_CLAMP_TO_ZERO;
			continue;
		}
		// global clamp
		else if ( !token.Icmp( "clamp" ) ) {
			trpDefault = TR_CLAMP;
			continue;
		}
		// global clamp
		else if ( !token.Icmp( "alphazeroclamp" ) ) {
			trpDefault = TR_CLAMP_TO_ZERO;
			continue;
		}
		// forceOpaque is used for skies-behind-windows
		else if ( !token.Icmp( "forceOpaque" ) ) {
			coverage = MC_OPAQUE;
			continue;
		}
		// twoSided
		else if ( !token.Icmp( "twoSided" ) ) {
			cullType = CT_TWO_SIDED;
			// twoSided implies no-shadows, because the shadow
			// volume would be coplanar with the surface, giving depth fighting
			// we could make this no-self-shadows, but it may be more important
			// to receive shadows from no-self-shadow monsters
			SetMaterialFlag( MF_NOSHADOWS );
		}
		// backSided
		else if ( !token.Icmp( "backSided" ) ) {
			cullType = CT_BACK_SIDED;
			// the shadow code doesn't handle this, so just disable shadows.
			// We could fix this in the future if there was a need.
			SetMaterialFlag( MF_NOSHADOWS );
		}
		// foglight
		else if ( !token.Icmp( "fogLight" ) ) {
			fogLight = true;
			continue;
		}
		// blendlight
		else if ( !token.Icmp( "blendLight" ) ) {
			blendLight = true;
			continue;
		}
		// ambientLight
		else if ( !token.Icmp( "ambientLight" ) ) {
			ambientLight = true;
			continue;
		}
		// mirror
		else if ( !token.Icmp( "mirror" ) ) {
			sort = SS_SUBVIEW;
			coverage = MC_OPAQUE;
			continue;
		}
		// noFog
		else if ( !token.Icmp( "noFog" ) ) {
			noFog = true;
			continue;
		}
		// unsmoothedTangents
		else if ( !token.Icmp( "unsmoothedTangents" ) ) {
			unsmoothedTangents = true;
			continue;
		}
		// lightFallofImage <imageprogram>
		// specifies the image to use for the third axis of projected
		// light volumes
		else if ( !token.Icmp( "lightFalloffImage" ) ) {
			str = R_ParsePastImageProgram( src );
			idStr	copy;

			copy = str;	// so other things don't step on it
			lightFalloffImage = globalImages->ImageFromFile( copy, TF_DEFAULT, false, TR_CLAMP /* TR_CLAMP_TO_ZERO */, TD_DEFAULT );
			continue;
		}
		// guisurf <guifile> | guisurf entity
		// an entity guisurf must have an idUserInterface
		// specified in the renderEntity
		else if ( !token.Icmp( "guisurf" ) ) {
			src.ReadTokenOnLine( &token );
			if ( !token.Icmp( "entity" ) ) {
				entityGui = 1;
			} else if ( !token.Icmp( "entity2" ) ) {
				entityGui = 2;
			} else if ( !token.Icmp( "entity3" ) ) {
				entityGui = 3;
			} else {
				gui = uiManager->FindGui( token.c_str(), true );
			}
			continue;
		}
		// sort
		else if ( !token.Icmp( "sort" ) ) {
			ParseSort( src );
			continue;
		}
		// spectrum <integer>
		else if ( !token.Icmp( "spectrum" ) ) {
			src.ReadTokenOnLine( &token );
			spectrum = atoi( token.c_str() );
			continue;
		}
		// deform < sprite | tube | flare >
		else if ( !token.Icmp( "deform" ) ) {
			ParseDeform( src );
			continue;
		}
		// decalInfo <staySeconds> <fadeSeconds> ( <start rgb> ) ( <end rgb> )
		else if ( !token.Icmp( "decalInfo" ) ) {
			ParseDecalInfo( src );
			continue;
		}
		// renderbump <args...>
		else if ( !token.Icmp( "renderbump") ) {
			src.ParseRestOfLine( renderBump );
			continue;
		}
		// diffusemap for stage shortcut
		else if ( !token.Icmp( "diffusemap" ) ) {
			str = R_ParsePastImageProgram( src );
			idStr::snPrintf( buffer, sizeof( buffer ), "blend diffusemap\nmap %s\n}\n", str );
			newSrc.LoadMemory( buffer, strlen(buffer), "diffusemap" );
			newSrc.SetFlags( LEXFL_NOFATALERRORS | LEXFL_NOSTRINGCONCAT | LEXFL_NOSTRINGESCAPECHARS | LEXFL_ALLOWPATHNAMES );
			ParseStage( newSrc, trpDefault );
			newSrc.FreeSource();
			continue;
		}
		// specularmap for stage shortcut
		else if ( !token.Icmp( "specularmap" ) ) {
			str = R_ParsePastImageProgram( src );
			idStr::snPrintf( buffer, sizeof( buffer ), "blend specularmap\nmap %s\n}\n", str );
			newSrc.LoadMemory( buffer, strlen(buffer), "specularmap" );
			newSrc.SetFlags( LEXFL_NOFATALERRORS | LEXFL_NOSTRINGCONCAT | LEXFL_NOSTRINGESCAPECHARS | LEXFL_ALLOWPATHNAMES );
			ParseStage( newSrc, trpDefault );
			newSrc.FreeSource();
			continue;
		}
		// normalmap for stage shortcut
		else if ( !token.Icmp( "bumpmap" ) ) {
			str = R_ParsePastImageProgram( src );
			idStr::snPrintf( buffer, sizeof( buffer ), "blend bumpmap\nmap %s\n}\n", str );
			newSrc.LoadMemory( buffer, strlen(buffer), "bumpmap" );
			newSrc.SetFlags( LEXFL_NOFATALERRORS | LEXFL_NOSTRINGCONCAT | LEXFL_NOSTRINGESCAPECHARS | LEXFL_ALLOWPATHNAMES );
			ParseStage( newSrc, trpDefault );
			newSrc.FreeSource();
			continue;
		}
		// DUDE: occlusionmap shortcut (non-vanilla enhancement; baked ambient occlusion).
		// Mirrors the diffuse/specular shortcuts above. Inert on the legacy backend and
		// on stock assets, which never declare it (docs/occlusion-maps.md).
		else if ( !token.Icmp( "occlusionmap" ) ) {
			str = R_ParsePastImageProgram( src );
			idStr::snPrintf( buffer, sizeof( buffer ), "blend occlusionmap\nmap %s\n}\n", str );
			newSrc.LoadMemory( buffer, strlen(buffer), "occlusionmap" );
			newSrc.SetFlags( LEXFL_NOFATALERRORS | LEXFL_NOSTRINGCONCAT | LEXFL_NOSTRINGESCAPECHARS | LEXFL_ALLOWPATHNAMES );
			ParseStage( newSrc, trpDefault );
			newSrc.FreeSource();
			continue;
		}
		// DECAL_MACRO for backwards compatibility with the preprocessor macros
		else if ( !token.Icmp( "DECAL_MACRO" ) ) {
			// polygonOffset
			SetMaterialFlag( MF_POLYGONOFFSET );
			polygonOffset = 1;

			// discrete
			surfaceFlags |= SURF_DISCRETE;
			contentFlags &= ~CONTENTS_SOLID;

			// sort decal
			sort = SS_DECAL;

			// noShadows
			SetMaterialFlag( MF_NOSHADOWS );

			// DUDE: Prey's own DECAL_MACRO (see Mtr_PreyDecalMacro)
			if ( Mtr_IsPrey() ) {
				Mtr_PreyDecalMacro( surfaceFlags, coverage, allowOverlays );
			}
			continue;
		}
		else if ( token == "{" ) {
			// create the new stage
			ParseStage( src, trpDefault );
			continue;
		}
		// DUDE: Prey (2006) material keywords (see Mtr_IsPrey)
		else if ( Mtr_IsPrey() && Mtr_PreySurfaceType( token ) >= 0 ) {
			surfaceFlags = ( surfaceFlags & ~SURF_TYPE_MASK ) | Mtr_PreySurfaceType( token );
			continue;
		}
		else if ( Mtr_IsPrey() && ( !token.Icmp( "decal_alphatest_macro" ) || !token.Icmp( "scorch_macro" )
		                            || !token.Icmp( "overlay_macro" ) ) ) {
			// Prey's other decal macros: Doom 3's DECAL_MACRO, then Prey's state (Mtr_PreyDecalMacro).
			// decal_alphatest_macro keeps the polygon offset retail drops: it stays an alpha-tested
			// (perforated) surface here, whose depth prepass needs it against the wall
			SetMaterialFlag( MF_POLYGONOFFSET );
			polygonOffset = 1;
			surfaceFlags |= SURF_DISCRETE;
			contentFlags &= ~CONTENTS_SOLID;
			sort = SS_DECAL;
			SetMaterialFlag( MF_NOSHADOWS );
			if ( token.Icmp( "decal_alphatest_macro" ) ) {
				Mtr_PreyDecalMacro( surfaceFlags, coverage, allowOverlays );
			} else {
				surfaceFlags |= SURF_NOIMPACT;
				allowOverlays = false;
			}
			continue;
		}
		else if ( Mtr_IsPrey() && !token.Icmp( "skybox_macro" ) ) {
			// skybox surfaces: no fragments, decals or shadows, drawn opaque
			surfaceFlags |= SURF_NOFRAGMENT;
			coverage = MC_OPAQUE;
			allowOverlays = false;
			SetMaterialFlag( MF_NOSHADOWS );
			continue;
		}
		else if ( Mtr_IsPrey() && ( !token.Icmp( "seeThru" ) || !token.Icmp( "noSeeThru" ) ) ) {
			// seeThru: AI sight (P5)
			continue;
		}
		else if ( Mtr_IsPrey() && !token.Icmp( "skyboxPortal" ) ) {
			preySkyboxPortal = true;
			continue;
		}
		// DUDE: Prey's game portals (docs/prey-port.md 3.8 step 7): the surface shows the view from
		// its entity's remoteRenderView, drawn straight into this view as Doom 3's mirrors are
		// (R_PreyPortalViewBySurface). The expression is the farthest the eye may be from the
		// portal for the view to draw (below 0 never, 0 always).
		else if ( Mtr_IsPrey() && !token.Icmp( "directPortal" ) ) {
			preyDirectPortal = ParseExpression( src );
			sort = SS_SUBVIEW;
			coverage = MC_OPAQUE;
			SetMaterialFlag( MF_NOSHADOWS );
			continue;
		}
		else if ( Mtr_IsPrey() && Mtr_PreyIgnoredKeyword( token ) ) {
			Mtr_PreyReportOnce( token, GetName(), "ignored for now" );
			Decl_SkipValuesOnLine( src );
			continue;
		}
		// DUDE: unknown keyword - retail defaults the material, decl_skipUnknown 1 skips it
		else if ( Mtr_UnknownKeyword( src, token, this, false ) ) {
			continue;
		}
		else {
			return;
		}
	}

	// DUDE: Prey's skyboxPortal surfaces (func_skybox_portal brushes) are windows onto the sky
	// camera's view: retail draws that view first and the surface keeps its colour while writing
	// depth. DUDE renders the view as the portal sky subview, captured into _currentRender before
	// this view's surfaces draw (R_PortalSkyRender), so the surface shows it in screen space as
	// RoE's textures/smf/portal_sky does - in place of its "blend add _black" stage, opaque, sorted
	// first so nothing has overwritten the capture yet.
	if ( preySkyboxPortal ) {
		numStages = 0;
		idLexer skySrc;
		const char *skyStage = "map _currentRender\nclamp\nscreen\n}\n";
		skySrc.LoadMemory( skyStage, strlen( skyStage ), "skyboxPortal" );
		skySrc.SetFlags( LEXFL_NOFATALERRORS | LEXFL_NOSTRINGCONCAT | LEXFL_NOSTRINGESCAPECHARS | LEXFL_ALLOWPATHNAMES );
		ParseStage( skySrc, trpDefault );
		skySrc.FreeSource();
		sort = SS_PORTAL_SKY;
		coverage = MC_OPAQUE;
		this->preySkyboxPortal = true;
	}

	// DUDE r_preyLitFoliage: Prey's unlit, hand-tinted bushes as lit cutouts (see Mtr_NotePreyFoliage)
	if ( Mtr_IsPrey() && numStages == 1 && !idStr::Icmpn( GetName(), "models/", 7 ) ) {
		const shaderStage_t &stage = pd->parseStages[0];
		if ( stage.lighting == SL_AMBIENT && stage.texture.image != NULL && stage.texture.texgen == TG_EXPLICIT
			 && !stage.texture.hasMatrix && !stage.hasAlphaTest
			 && ( stage.drawStateBits & ( GLS_SRCBLEND_BITS | GLS_DSTBLEND_BITS ) ) == ( GLS_SRCBLEND_SRC_ALPHA | GLS_DSTBLEND_ONE_MINUS_SRC_ALPHA )
			 && stage.color.registers[0] == EXP_REG_PARM0 && stage.color.registers[1] == EXP_REG_PARM1
			 && stage.color.registers[2] == EXP_REG_PARM2
			 && TestMaterialFlag( MF_NOSHADOWS ) && cullType == CT_TWO_SIDED ) {
			Mtr_NotePreyFoliage( GetName() );
			if ( r_preyLitFoliage.GetBool() ) {
				// the brightest channel of the entity colour (a tiny floor keeps a black _color finite)
				const char *m01 = "( ( ( parm0 > parm1 ) * parm0 ) + ( ( parm0 <= parm1 ) * parm1 ) )";
				const idStr maxRgb = va( "( ( ( %s > parm2 ) * %s ) + ( ( %s <= parm2 ) * parm2 ) + 0.001 )", m01, m01, m01 );
				// times PREY_FOLIAGE_GAIN, how strongly the bushes answer the light (parenthesised: the expression parser
				// groups equal operators from the right, so "a / b * c" would be a / ( b * c ))
				const float gain = PREY_FOLIAGE_GAIN;
				const idStr text = va( "blend diffusemap\nmap %s\nalphatest 0.35\nred ( ( parm0 / %s ) * %g )\ngreen ( ( parm1 / %s ) * %g )\n"
					"blue ( ( parm2 / %s ) * %g )\n}\n", stage.texture.image->imgName.c_str(), maxRgb.c_str(), gain, maxRgb.c_str(), gain,
					maxRgb.c_str(), gain );
				numStages = 0;
				idLexer litSrc;
				litSrc.LoadMemory( text.c_str(), text.Length(), "r_preyLitFoliage" );
				litSrc.SetFlags( LEXFL_NOFATALERRORS | LEXFL_NOSTRINGCONCAT | LEXFL_NOSTRINGESCAPECHARS | LEXFL_ALLOWPATHNAMES );
				ParseStage( litSrc, trpDefault );
				litSrc.FreeSource();
				sort = SS_BAD;			// its "sort far" was for the blended stage; a cutout sorts as opaque
				preyLitFoliage = true;	// "noshadows" stays: see above
			}
		}
	}

	// add _flat or _white stages if needed
	AddImplicitStages();

	// order the diffuse / bump / specular stages properly
	SortInteractionStages();

	// if we need to do anything with normals (lighting or environment mapping)
	// and two sided lighting was asked for, flag
	// shouldCreateBackSides() and change culling back to single sided,
	// so we get proper tangent vectors on both sides

	// we can't just call ReceivesLighting(), because the stages are still
	// in temporary form
	// DUDE: not Prey's lit bushes, whose faces all take the ground's normal (R_PreyFoliageUpNormals): a reversed
	// back face would turn it down
	if ( cullType == CT_TWO_SIDED && !preyLitFoliage ) {
		for ( i = 0 ; i < numStages ; i++ ) {
			if ( pd->parseStages[i].lighting != SL_AMBIENT || pd->parseStages[i].texture.texgen != TG_EXPLICIT ) {
				cullType = CT_FRONT_SIDED;
				shouldCreateBackSides = true;

				break;
			}
		}
	}

	// currently a surface can only have one unique texgen for all the stages on old hardware
	texgen_t firstGen = TG_EXPLICIT;
	for ( i = 0; i < numStages; i++ ) {
		if ( pd->parseStages[i].texture.texgen != TG_EXPLICIT ) {
			if ( firstGen == TG_EXPLICIT ) {
				firstGen = pd->parseStages[i].texture.texgen;
			} else if ( firstGen != pd->parseStages[i].texture.texgen ) {
				common->Warning( "material '%s' has multiple stages with a texgen", GetName() );
				break;
			}
		}
	}
}

/*
=========================
idMaterial::SetGui
=========================
*/
void idMaterial::SetGui( const char *_gui ) const {
	gui = uiManager->FindGui( _gui, true, false, true );
}

/*
=========================
idMaterial::Parse

Parses the current material definition and finds all necessary images.
=========================
*/
bool idMaterial::Parse( const char *text, const int textLength ) {
	idLexer	src;
	idToken	token;
	mtrParsingData_t parsingData;

	src.LoadMemory( text, textLength, GetFileName(), GetLineNum() );
	src.SetFlags( DECL_LEXER_FLAGS );
	src.SkipUntilString( "{" );

	// reset to the unparsed state
	CommonInit();

	memset( &parsingData, 0, sizeof( parsingData ) );

	pd = &parsingData;	// this is only valid during parse

	// parse it
	ParseMaterial( src );

	// if we are doing an fs_copyfiles, also reference the editorImage
	if ( cvarSystem->GetCVarInteger( "fs_copyFiles" ) ) {
		GetEditorImage();
	}

	//
	// count non-lit stages
	numAmbientStages = 0;
	int i;
	for ( i = 0 ; i < numStages ; i++ ) {
		if ( pd->parseStages[i].lighting == SL_AMBIENT ) {
			numAmbientStages++;
		}
	}

	// see if there is a subview stage
	if ( sort == SS_SUBVIEW ) {
		hasSubview = true;
	} else {
		hasSubview = false;
		for ( i = 0 ; i < numStages ; i++ ) {
			if ( pd->parseStages[i].texture.dynamic ) {
				hasSubview = true;
			}
		}
	}

	// automatically determine coverage if not explicitly set
	if ( coverage == MC_BAD ) {
		// automatically set MC_TRANSLUCENT if we don't have any interaction stages and
		// the first stage is blended and not an alpha test mask or a subview
		if ( !numStages ) {
			// non-visible
			coverage = MC_TRANSLUCENT;
		} else if ( numStages != numAmbientStages ) {
			// we have an interaction draw
			coverage = MC_OPAQUE;
		} else if (
			( pd->parseStages[0].drawStateBits & GLS_DSTBLEND_BITS ) != GLS_DSTBLEND_ZERO ||
			( pd->parseStages[0].drawStateBits & GLS_SRCBLEND_BITS ) == GLS_SRCBLEND_DST_COLOR ||
			( pd->parseStages[0].drawStateBits & GLS_SRCBLEND_BITS ) == GLS_SRCBLEND_ONE_MINUS_DST_COLOR ||
			( pd->parseStages[0].drawStateBits & GLS_SRCBLEND_BITS ) == GLS_SRCBLEND_DST_ALPHA ||
			( pd->parseStages[0].drawStateBits & GLS_SRCBLEND_BITS ) == GLS_SRCBLEND_ONE_MINUS_DST_ALPHA
			) {
			// blended with the destination
				coverage = MC_TRANSLUCENT;
		} else {
			coverage = MC_OPAQUE;
		}
	}

	// translucent automatically implies noshadows
	if ( coverage == MC_TRANSLUCENT ) {
		SetMaterialFlag( MF_NOSHADOWS );
	} else {
		// mark the contents as opaque
		contentFlags |= CONTENTS_OPAQUE;
	}

	// if we are translucent, draw with an alpha in the editor
	if ( coverage == MC_TRANSLUCENT ) {
		editorAlpha = 0.5;
	} else {
		editorAlpha = 1.0;
	}

	// the sorts can make reasonable defaults
	if ( sort == SS_BAD ) {
		if ( TestMaterialFlag(MF_POLYGONOFFSET) ) {
			sort = SS_DECAL;
		} else if ( coverage == MC_TRANSLUCENT ) {
			sort = SS_MEDIUM;
		} else {
			sort = SS_OPAQUE;
		}
	}

	// anything that references _currentRender will automatically get sort = SS_POST_PROCESS
	// and coverage = MC_TRANSLUCENT

	for ( i = 0 ; i < numStages ; i++ ) {
		shaderStage_t	*pStage = &pd->parseStages[i];
		if ( pStage->texture.image == globalImages->currentRenderImage ) {
			if ( sort != SS_PORTAL_SKY ) {
				sort = SS_POST_PROCESS;
				coverage = MC_TRANSLUCENT;
			}
			break;
		}
		if ( pStage->newStage ) {
			for ( int j = 0 ; j < pStage->newStage->numFragmentProgramImages ; j++ ) {
				if ( pStage->newStage->fragmentProgramImages[j] == globalImages->currentRenderImage ) {
					if ( sort != SS_PORTAL_SKY ) {
						sort = SS_POST_PROCESS;
						coverage = MC_TRANSLUCENT;
					}
					i = numStages;
					break;
				}
			}
		}
	}

	// set the drawStateBits depth flags
	for ( i = 0 ; i < numStages ; i++ ) {
		shaderStage_t	*pStage = &pd->parseStages[i];
		if ( sort == SS_POST_PROCESS ) {
			// post-process effects fill the depth buffer as they draw, so only the
			// topmost post-process effect is rendered
			pStage->drawStateBits |= GLS_DEPTHFUNC_LESS;
		} else if ( coverage == MC_TRANSLUCENT || pStage->ignoreAlphaTest ) {
			// translucent surfaces can extend past the exactly marked depth buffer
			pStage->drawStateBits |= GLS_DEPTHFUNC_LESS | GLS_DEPTHMASK;
		} else {
			// opaque and perforated surfaces must exactly match the depth buffer,
			// which gets alpha test correct
			pStage->drawStateBits |= GLS_DEPTHFUNC_EQUAL | GLS_DEPTHMASK;
		}
	}

	// determine if this surface will accept overlays / decals

	if ( pd->forceOverlays ) {
		// explicitly flaged in material definition
		allowOverlays = true;
	} else {
		if ( !IsDrawn() ) {
			allowOverlays = false;
		}
		if ( Coverage() != MC_OPAQUE ) {
			allowOverlays = false;
		}
		if ( GetSurfaceFlags() & SURF_NOIMPACT ) {
			allowOverlays = false;
		}
	}

	// add a tiny offset to the sort orders, so that different materials
	// that have the same sort value will at least sort consistantly, instead
	// of flickering back and forth
/* this messed up in-game guis
	if ( sort != SS_SUBVIEW ) {
		int	hash, l;

		l = name.Length();
		hash = 0;
		for ( int i = 0 ; i < l ; i++ ) {
			hash ^= name[i];
		}
		sort += hash * 0.01;
	}
*/

	if (numStages) {
		stages = (shaderStage_t *)R_StaticAlloc( numStages * sizeof( stages[0] ) );
		memcpy( stages, pd->parseStages, numStages * sizeof( stages[0] ) );
		stageExtras = (shaderStageExtra_t *)R_StaticAlloc( numStages * sizeof( stageExtras[0] ) );
		memcpy( stageExtras, pd->parseStageExtras, numStages * sizeof( stageExtras[0] ) );
	}

	if ( numOps ) {
		ops = (expOp_t *)R_StaticAlloc( numOps * sizeof( ops[0] ) );
		memcpy( ops, pd->shaderOps, numOps * sizeof( ops[0] ) );
	}

	if ( numRegisters ) {
		expressionRegisters = (float *)R_StaticAlloc( numRegisters * sizeof( expressionRegisters[0] ) );
		memcpy( expressionRegisters, pd->shaderRegisters, numRegisters * sizeof( expressionRegisters[0] ) );
	}

	// see if the registers are completely constant, and don't need to be evaluated
	// per-surface
	CheckForConstantRegisters();

	pd = NULL;	// the pointer will be invalid after exiting this function

	// DUDE PBR (docs/pbr-materials.md Phase B): pick up this material's
	// metalness/roughness from the pbr table, if it has an entry
	ApplyPbrTable();

	// DUDE tessellation hard list (docs/tessellation.md "Hard list"): listed or not
	ApplyTessList();

	// finish things up
	if ( TestMaterialFlag( MF_DEFAULTED ) ) {
		MakeDefault();
		return false;
	}
	return true;
}

/*
===================
idMaterial::Print
===================
*/
static const char *opNames[] = {
	"OP_TYPE_ADD",
	"OP_TYPE_SUBTRACT",
	"OP_TYPE_MULTIPLY",
	"OP_TYPE_DIVIDE",
	"OP_TYPE_MOD",
	"OP_TYPE_TABLE",
	"OP_TYPE_GT",
	"OP_TYPE_GE",
	"OP_TYPE_LT",
	"OP_TYPE_LE",
	"OP_TYPE_EQ",
	"OP_TYPE_NE",
	"OP_TYPE_AND",
	"OP_TYPE_OR"
};

void idMaterial::Print() const {
	int			i;

	for ( i = EXP_REG_NUM_RESERVED ; i < GetNumRegisters() ; i++ ) {
		common->Printf( "register %i: %f\n", i, expressionRegisters[i] );
	}
	common->Printf( "\n" );
	for ( i = 0 ; i < numOps ; i++ ) {
		const expOp_t *op = &ops[i];
		if ( op->opType == OP_TYPE_TABLE ) {
			common->Printf( "%i = %s[ %i ]\n", op->c, declManager->DeclByIndex( DECL_TABLE, op->a )->GetName(), op->b );
		} else {
			common->Printf( "%i = %i %s %i\n", op->c, op->a, opNames[ op->opType ], op->b );
		}
	}
}

/*
===============
idMaterial::Save
===============
*/
bool idMaterial::Save( const char *fileName ) {
	return ReplaceSourceFileText();
}

/*
===============
idMaterial::AddReference
===============
*/
void idMaterial::AddReference() {
	refCount++;

	for ( int i = 0; i < numStages; i++ ) {
		shaderStage_t *s = &stages[i];

		if ( s->texture.image ) {
			s->texture.image->AddReference();
		}
	}
}

/*
===============
idMaterial::EvaluateRegisters

Parameters are taken from the localSpace and the renderView,
then all expressions are evaluated, leaving the material registers
set to their apropriate values.
===============
*/
void idMaterial::EvaluateRegisters( float *registers, const float shaderParms[MAX_ENTITY_SHADER_PARMS],
									const viewDef_t *view, idSoundEmitter *soundEmitter, const idVec3 *distanceOrigin ) const {
	int		i, b;
	expOp_t	*op;

	// copy the material constants
	for ( i = EXP_REG_NUM_RESERVED ; i < numRegisters ; i++ ) {
		registers[i] = expressionRegisters[i];
	}

	// copy the local and global parameters
	registers[EXP_REG_TIME] = view->floatTime;
	registers[EXP_REG_PARM0] = shaderParms[0];
	registers[EXP_REG_PARM1] = shaderParms[1];
	registers[EXP_REG_PARM2] = shaderParms[2];
	registers[EXP_REG_PARM3] = shaderParms[3];
	registers[EXP_REG_PARM4] = shaderParms[4];
	registers[EXP_REG_PARM5] = shaderParms[5];
	registers[EXP_REG_PARM6] = shaderParms[6];
	registers[EXP_REG_PARM7] = shaderParms[7];
	registers[EXP_REG_PARM8] = shaderParms[8];
	registers[EXP_REG_PARM9] = shaderParms[9];
	registers[EXP_REG_PARM10] = shaderParms[10];
	registers[EXP_REG_PARM11] = shaderParms[11];
	registers[EXP_REG_GLOBAL0] = view->renderView.shaderParms[0];
	registers[EXP_REG_GLOBAL1] = view->renderView.shaderParms[1];
	registers[EXP_REG_GLOBAL2] = view->renderView.shaderParms[2];
	registers[EXP_REG_GLOBAL3] = view->renderView.shaderParms[3];
	registers[EXP_REG_GLOBAL4] = view->renderView.shaderParms[4];
	registers[EXP_REG_GLOBAL5] = view->renderView.shaderParms[5];
	registers[EXP_REG_GLOBAL6] = view->renderView.shaderParms[6];
	registers[EXP_REG_GLOBAL7] = view->renderView.shaderParms[7];
	// DUDE: Prey's distance term (only Prey materials read it)
	registers[EXP_REG_DISTANCE] = ( distanceOrigin != NULL ) ? ( view->renderView.vieworg - *distanceOrigin ).Length() : 0.0f;
	// DUDE: Prey's view filters (ParseStage)
	registers[EXP_REG_PREY_SCOPE] = tr.scopeView ? 1.0f : 0.0f;
	registers[EXP_REG_PREY_SHUTTLE] = tr.shuttleView ? 1.0f : 0.0f;
	registers[EXP_REG_PREY_SPIRIT] = view->viewSpiritEntities ? 1.0f : 0.0f;

	op = ops;
	for ( i = 0 ; i < numOps ; i++, op++ ) {
		switch( op->opType ) {
		case OP_TYPE_ADD:
			registers[op->c] = registers[op->a] + registers[op->b];
			break;
		case OP_TYPE_SUBTRACT:
			registers[op->c] = registers[op->a] - registers[op->b];
			break;
		case OP_TYPE_MULTIPLY:
			registers[op->c] = registers[op->a] * registers[op->b];
			break;
		case OP_TYPE_DIVIDE:
			registers[op->c] = registers[op->a] / registers[op->b];
			break;
		case OP_TYPE_MOD:
			b = (int)registers[op->b];
			b = b != 0 ? b : 1;
			registers[op->c] = (int)registers[op->a] % b;
			break;
		case OP_TYPE_TABLE:
			{
				const idDeclTable *table = static_cast<const idDeclTable *>( declManager->DeclByIndex( DECL_TABLE, op->a ) );
				registers[op->c] = table->TableLookup( registers[op->b] );
			}
			break;
		case OP_TYPE_SOUND:
			if ( soundEmitter ) {
				registers[op->c] = soundEmitter->CurrentAmplitude();
			} else {
				registers[op->c] = 0;
			}
			break;
		case OP_TYPE_GT:
			registers[op->c] = registers[ op->a ] > registers[op->b];
			break;
		case OP_TYPE_GE:
			registers[op->c] = registers[ op->a ] >= registers[op->b];
			break;
		case OP_TYPE_LT:
			registers[op->c] = registers[ op->a ] < registers[op->b];
			break;
		case OP_TYPE_LE:
			registers[op->c] = registers[ op->a ] <= registers[op->b];
			break;
		case OP_TYPE_EQ:
			registers[op->c] = registers[ op->a ] == registers[op->b];
			break;
		case OP_TYPE_NE:
			registers[op->c] = registers[ op->a ] != registers[op->b];
			break;
		case OP_TYPE_AND:
			registers[op->c] = registers[ op->a ] && registers[op->b];
			break;
		case OP_TYPE_OR:
			registers[op->c] = registers[ op->a ] || registers[op->b];
			break;
		default:
			common->FatalError( "R_EvaluateExpression: bad opcode" );
		}
	}

}

/*
=============
idMaterial::Texgen
=============
*/
texgen_t idMaterial::Texgen() const {
	if ( stages ) {
		for ( int i = 0; i < numStages; i++ ) {
			if ( stages[ i ].texture.texgen != TG_EXPLICIT ) {
				return stages[ i ].texture.texgen;
			}
		}
	}

	return TG_EXPLICIT;
}

/*
=============
idMaterial::GetImageWidth
=============
*/
int idMaterial::GetImageWidth( void ) const {
	assert( GetStage(0) && GetStage(0)->texture.image );
	R_EnsureImageLoaded( GetStage(0)->texture.image );	// DUDE: queued by r_parallelImageLoadLive -> load it now
	return GetStage(0)->texture.image->uploadWidth;
}

/*
=============
idMaterial::GetImageHeight
=============
*/
int idMaterial::GetImageHeight( void ) const {
	assert( GetStage(0) && GetStage(0)->texture.image );
	R_EnsureImageLoaded( GetStage(0)->texture.image );	// DUDE: queued by r_parallelImageLoadLive -> load it now
	return GetStage(0)->texture.image->uploadHeight;
}

/*
=============
idMaterial::CinematicLength
=============
*/
int	idMaterial::CinematicLength() const {
	if ( !stages || !stages[0].texture.cinematic ) {
		return 0;
	}
	return stages[0].texture.cinematic->AnimationLength();
}

/*
=============
idMaterial::UpdateCinematic
=============
*/
void idMaterial::UpdateCinematic( int time ) const {
	if ( !stages || !stages[0].texture.cinematic || !backEnd.viewDef ) {
		return;
	}
	stages[0].texture.cinematic->ImageForTime( tr.primaryRenderView.time );
}

/*
=============
idMaterial::CloseCinematic
=============
*/
void idMaterial::CloseCinematic( void ) const {
	for( int i = 0; i < numStages; i++ ) {
		if ( stages[i].texture.cinematic ) {
			stages[i].texture.cinematic->Close();
			delete stages[i].texture.cinematic;
			stages[i].texture.cinematic = NULL;
		}
	}
}

/*
=============
idMaterial::ResetCinematicTime
=============
*/
void idMaterial::ResetCinematicTime( int time ) const {
	for( int i = 0; i < numStages; i++ ) {
		if ( stages[i].texture.cinematic ) {
			stages[i].texture.cinematic->ResetTime( time );
		}
	}
}

/*
=============
idMaterial::ConstantRegisters
=============
*/
const float *idMaterial::ConstantRegisters() const {
	if ( !r_useConstantMaterials.GetBool() ) {
		return NULL;
	}
	return constantRegisters;
}

/*
==================
idMaterial::CheckForConstantRegisters

As of 5/2/03, about half of the unique materials loaded on typical
maps are constant, but 2/3 of the surface references are.
This is probably an optimization of dubious value.
==================
*/
void idMaterial::CheckForConstantRegisters() {
	if ( !pd->registersAreConstant ) {
		return;
	}

	// evaluate the registers once, and save them
	constantRegisters = (float *)R_ClearedStaticAlloc( GetNumRegisters() * sizeof( float ) );

	float shaderParms[MAX_ENTITY_SHADER_PARMS];
	memset( shaderParms, 0, sizeof( shaderParms ) );
	viewDef_t	viewDef;
	memset( &viewDef, 0, sizeof( viewDef ) );

	EvaluateRegisters( constantRegisters, shaderParms, &viewDef, 0 );
}

/*
===================
idMaterial::ImageName
===================
*/
const char *idMaterial::ImageName( void ) const {
	if ( numStages == 0 ) {
		return "_scratch";
	}
	idImage	*image = stages[0].texture.image;
	if ( image ) {
		return image->imgName;
	}
	return "_scratch";
}

/*
===================
idMaterial::SetImageClassifications

Just for image resource tracking.
===================
*/
void idMaterial::SetImageClassifications( int tag ) const {
	for ( int i = 0 ; i < numStages ; i++ ) {
		idImage	*image = stages[i].texture.image;
		if ( image ) {
			image->SetClassification( tag );
		}
	}
}

/*
=================
idMaterial::Size
=================
*/
size_t idMaterial::Size( void ) const {
	return sizeof( idMaterial );
}

/*
===================
idMaterial::SetDefaultText
===================
*/
bool idMaterial::SetDefaultText( void ) {
	// if there exists an image with the same name
	if ( 1 ) { //fileSystem->ReadFile( GetName(), NULL ) != -1 ) {
		char generated[2048];
		idStr::snPrintf( generated, sizeof( generated ),
						"material %s // IMPLICITLY GENERATED\n"
						"{\n"
						"{\n"
						"blend blend\n"
						"colored\n"
						"map \"%s\"\n"
						"clamp\n"
						"}\n"
						"}\n", GetName(), GetName() );
		SetText( generated );
		return true;
	} else {
		return false;
	}
}

/*
===================
idMaterial::DefaultDefinition
===================
*/
const char *idMaterial::DefaultDefinition() const {
	return
		"{\n"
	"\t"	"{\n"
	"\t\t"		"blend\tblend\n"
	"\t\t"		"map\t\t_default\n"
	"\t"	"}\n"
		"}";
}


/*
===================
idMaterial::GetBumpStage
===================
*/
const shaderStage_t *idMaterial::GetBumpStage( void ) const {
	for ( int i = 0 ; i < numStages ; i++ ) {
		if ( stages[i].lighting == SL_BUMP ) {
			return &stages[i];
		}
	}
	return NULL;
}

/*
===================
idMaterial::GetOcclusionStage

DUDE: first baked ambient-occlusion (SL_OCCLUSION) stage, or NULL. Non-vanilla; the
GL3/Vulkan interaction+ambient passes multiply the ambient (and, scaled, direct-light
diffuse) by this map, reusing the SSAO application path. Returns NULL on every stock
material, so the feature is inert on the base game (docs/occlusion-maps.md).
===================
*/
const shaderStage_t *idMaterial::GetOcclusionStage( void ) const {
	for ( int i = 0 ; i < numStages ; i++ ) {
		if ( stages[i].lighting == SL_OCCLUSION ) {
			return &stages[i];
		}
	}
	return NULL;
}

/*
===================
idMaterial::GetParallaxStage

DUDE: first bump stage that captured a parallax height source, or NULL. Non-vanilla; the
Vulkan interaction pass marches this height map to offset the surface UVs (parallax
occlusion mapping). Only populated when r_parallax was set at parse time, so this returns
NULL on stock assets and with the feature off (docs/parallax.md).
===================
*/
const shaderStage_t *idMaterial::GetParallaxStage( void ) const {
	for ( int i = 0 ; i < numStages ; i++ ) {
		if ( stages[i].lighting == SL_BUMP && stageExtras != NULL && stageExtras[i].parallaxImage ) {
			return &stages[i];
		}
	}
	return NULL;
}

/*
===================
idMaterial::GetStageExtra

DUDE: the enhancement data of one of this material's stages (shaderStageExtra_t, kept out of
shaderStage_t for dhewm3's layout). A stage that is not one of this material's gets zeros.
===================
*/
const shaderStageExtra_t &idMaterial::GetStageExtra( const shaderStage_t *stage ) const {
	static const shaderStageExtra_t none = {};
	if ( stage == NULL || stages == NULL || stageExtras == NULL || stage < stages || stage >= stages + numStages ) {
		return none;
	}
	return stageExtras[ stage - stages ];
}

/*
===================
idMaterial::ReloadImages
===================
*/
void idMaterial::ReloadImages( bool force ) const
{
	for ( int i = 0 ; i < numStages ; i++ ) {
		if ( stages[i].newStage ) {
			for ( int j = 0 ; j < stages[i].newStage->numFragmentProgramImages ; j++ ) {
				if ( stages[i].newStage->fragmentProgramImages[j] ) {
					stages[i].newStage->fragmentProgramImages[j]->Reload( false, force );
				}
			}
		} else if ( stages[i].texture.image ) {
			stages[i].texture.image->Reload( false, force );
		}
	}
}
