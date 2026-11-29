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

#ifndef __MATERIAL_H__
#define __MATERIAL_H__

#include "idlib/containers/List.h"
#include "idlib/Lexer.h"
#include "framework/DeclManager.h"

/*
===============================================================================

	Material

===============================================================================
*/

class idImage;
class idCinematic;
class idUserInterface;
class idMegaTexture;

// moved from image.h for default parm
typedef enum {
	TF_LINEAR,
	TF_NEAREST,
	TF_DEFAULT				// use the user-specified r_textureFilter
} textureFilter_t;

typedef enum {
	TR_REPEAT,
	TR_CLAMP,
	TR_CLAMP_TO_BORDER,		// this should replace TR_CLAMP_TO_ZERO and TR_CLAMP_TO_ZERO_ALPHA,
							// but I don't want to risk changing it right now
	TR_CLAMP_TO_ZERO,		// guarantee 0,0,0,255 edge for projected textures,
	// set AFTER image format selection
	TR_CLAMP_TO_ZERO_ALPHA	// guarantee 0 alpha edge for projected textures,
	// set AFTER image format selection
} textureRepeat_t;

typedef struct {
	int		stayTime;		// msec for no change
	int		fadeTime;		// msec to fade vertex colors over
	float	start[4];		// vertex color at spawn (possibly out of 0.0 - 1.0 range, will clamp after calc)
	float	end[4];			// vertex color at fade-out (possibly out of 0.0 - 1.0 range, will clamp after calc)
} decalInfo_t;

typedef enum {
	DFRM_NONE,
	DFRM_SPRITE,
	DFRM_TUBE,
	DFRM_FLARE,
	DFRM_EXPAND,
	DFRM_MOVE,
	DFRM_EYEBALL,
	DFRM_PARTICLE,
	DFRM_PARTICLE2,
	DFRM_TURB,
	// DUDE: Prey (2006), appended (tr_deform.cpp)
	DFRM_CORONA,
	DFRM_JITTER,
	DFRM_BEAM
} deform_t;

typedef enum {
	DI_STATIC,
	DI_SCRATCH,		// video, screen wipe, etc
	DI_CUBE_RENDER,
	DI_MIRROR_RENDER,
	DI_XRAY_RENDER,
	DI_REMOTE_RENDER
} dynamicidImage_t;

// note: keep opNames[] in sync with changes
typedef enum {
	OP_TYPE_ADD,
	OP_TYPE_SUBTRACT,
	OP_TYPE_MULTIPLY,
	OP_TYPE_DIVIDE,
	OP_TYPE_MOD,
	OP_TYPE_TABLE,
	OP_TYPE_GT,
	OP_TYPE_GE,
	OP_TYPE_LT,
	OP_TYPE_LE,
	OP_TYPE_EQ,
	OP_TYPE_NE,
	OP_TYPE_AND,
	OP_TYPE_OR,
	OP_TYPE_SOUND
} expOpType_t;

typedef enum {
	EXP_REG_TIME,

	EXP_REG_PARM0,
	EXP_REG_PARM1,
	EXP_REG_PARM2,
	EXP_REG_PARM3,
	EXP_REG_PARM4,
	EXP_REG_PARM5,
	EXP_REG_PARM6,
	EXP_REG_PARM7,
	EXP_REG_PARM8,
	EXP_REG_PARM9,
	EXP_REG_PARM10,
	EXP_REG_PARM11,

	EXP_REG_GLOBAL0,
	EXP_REG_GLOBAL1,
	EXP_REG_GLOBAL2,
	EXP_REG_GLOBAL3,
	EXP_REG_GLOBAL4,
	EXP_REG_GLOBAL5,
	EXP_REG_GLOBAL6,
	EXP_REG_GLOBAL7,

	EXP_REG_NUM_PREDEFINED	// DUDE: keep every value dhewm3's (game ABI); the engine's own registers
							// past these are in Material.cpp (EXP_REG_DISTANCE, EXP_REG_NUM_RESERVED)
} expRegister_t;

typedef struct {
	expOpType_t		opType;
	int				a, b, c;
} expOp_t;

typedef struct {
	int				registers[4];
} colorStage_t;

typedef enum {
	TG_EXPLICIT,
	TG_DIFFUSE_CUBE,
	TG_REFLECT_CUBE,
	TG_SKYBOX_CUBE,
	TG_WOBBLESKY_CUBE,
	TG_SCREEN,			// screen aligned, for mirrorRenders and screen space temporaries
	TG_SCREEN2,
	TG_GLASSWARP
} texgen_t;

typedef struct {
	idCinematic *		cinematic;
	idImage *			image;
	texgen_t			texgen;
	bool				hasMatrix;
	int					matrix[2][3];	// we only allow a subset of the full projection matrix

	// dynamic image variables
	dynamicidImage_t	dynamic;
	int					width, height;
	int					dynamicFrameCount;
} textureStage_t;

// the order BUMP / DIFFUSE / SPECULAR is necessary for interactions to draw correctly on low end cards
// SL_OCCLUSION must stay last: SortInteractionStages() bubble-sorts a bump group by this
// enum's value, so a higher number keeps the occlusion stage after specular and leaves the
// low-end BUMP/DIFFUSE/SPECULAR ordering untouched. It's a non-vanilla enhancement stage
// (baked ambient-occlusion map); the legacy interaction/ambient passes ignore it (docs/occlusion-maps.md).
typedef enum {
	SL_AMBIENT,						// execute after lighting
	SL_BUMP,
	SL_DIFFUSE,
	SL_SPECULAR,
	SL_OCCLUSION					// DUDE: baked AO map, consumed only by the enhancement backends
} stageLighting_t;

// cross-blended terrain textures need to modulate the color by
// the vertex color to smoothly blend between two textures
typedef enum {
	SVC_IGNORE,
	SVC_MODULATE,
	SVC_INVERSE_MODULATE
} stageVertexColor_t;

static const int	MAX_FRAGMENT_IMAGES = 8;
static const int	MAX_VERTEX_PARMS = 4;

typedef struct {
	int					vertexProgram;
	int					numVertexParms;
	int					vertexParms[MAX_VERTEX_PARMS][4];	// evaluated register indexes

	int					fragmentProgram;
	int					numFragmentProgramImages;
	idImage *			fragmentProgramImages[MAX_FRAGMENT_IMAGES];

	idMegaTexture		*megaTexture;		// handles all the binding and parameter setting
} newShaderStage_t;

typedef struct {
	int					conditionRegister;	// if registers[conditionRegister] == 0, skip stage
	stageLighting_t		lighting;			// determines which passes interact with lights
	int					drawStateBits;
	colorStage_t		color;
	bool				hasAlphaTest;
	int					alphaTestRegister;
	textureStage_t		texture;
	stageVertexColor_t	vertexColor;
	bool				ignoreAlphaTest;	// this stage should act as translucent, even
											// if the surface is alpha tested
	float				privatePolygonOffset;	// a per-stage polygon offset

	newShaderStage_t	*newStage;			// vertex / fragment program based stage
} shaderStage_t;

// DUDE: per-stage data of the enhancement backends, kept OUT of shaderStage_t: a game library
// built for dhewm3 walks idMaterial::GetStage()'s array with dhewm3's sizeof( shaderStage_t ),
// so that struct must keep its layout (tools/check_dhewm3_abi.py). Read through
// idMaterial::GetStageExtra().
typedef struct {
	// parallax occlusion mapping height source (non-vanilla; Vulkan enhancement). On the
	// SL_BUMP stage: auto-captured from a `heightmap(x, N)` operand in the bump's image
	// program, or set explicitly via the `parallaxmap` keyword. NULL unless r_parallax was set
	// when the material was parsed (off = zero extra resident textures); docs/parallax.md.
	idImage *			parallaxImage;
	float				parallaxScale;

	// SIGNED height source for tessellation displacement (docs/tessellation.md), also on the
	// SL_BUMP stage. 0.5 = flat, >0.5 raised, <0.5 recessed -- unlike parallaxImage this is
	// re-centred to a zero mean, so the tess shader uses a fixed zero point. Prefers the
	// authored `_h`; otherwise integrated from the normal map. NULL unless r_tessellation was
	// set when the material was parsed.
	idImage *			tessHeightImage;

	// an additive "_add" highlight painted over a darkening decal (r_decalLitHighlights),
	// classified once at parse (R_DecalClassifyLitHighlightStage); read per draw
	bool				decalLitHighlight;

	// Prey's glowStage: also drawn into the glow overlay's glow-only view (RB_RHI_PreyGlowOverlay)
	bool				preyGlowStage;
} shaderStageExtra_t;

typedef enum {
	MC_BAD,
	MC_OPAQUE,			// completely fills the triangle, will have black drawn on fillDepthBuffer
	MC_PERFORATED,		// may have alpha tested holes
	MC_TRANSLUCENT		// blended with background
} materialCoverage_t;

typedef enum {
	SS_SUBVIEW = -3,	// mirrors, viewscreens, etc
	SS_GUI = -2,		// guis
	SS_BAD = -1,
	SS_OPAQUE,			// opaque

	SS_PORTAL_SKY,

	SS_DECAL,			// scorch marks, etc.

	SS_FAR,
	SS_MEDIUM,			// normal translucent
	SS_CLOSE,

	SS_ALMOST_NEAREST,	// gun smoke puffs

	SS_NEAREST,			// screen blood blobs

	SS_POST_PROCESS = 100	// after a screen copy to texture
} materialSort_t;

typedef enum {
	CT_FRONT_SIDED,
	CT_BACK_SIDED,
	CT_TWO_SIDED
} cullType_t;

// these don't effect per-material storage, so they can be very large
const int MAX_SHADER_STAGES			= 256;

const int MAX_TEXGEN_REGISTERS		= 4;

const int MAX_ENTITY_SHADER_PARMS	= 12;

// material flags
typedef enum {
	MF_DEFAULTED				= BIT(0),
	MF_POLYGONOFFSET			= BIT(1),
	MF_NOSHADOWS				= BIT(2),
	MF_FORCESHADOWS				= BIT(3),
	MF_NOSELFSHADOW				= BIT(4),
	MF_NOPORTALFOG				= BIT(5),	// this fog volume won't ever consider a portal fogged out
	MF_EDITOR_VISIBLE			= BIT(6),	// in use (visible) per editor
	// DUDE: Quake 4 (Raven's bit numbers)
	MF_SKY						= BIT(7),	// "sky": portal-sky surface (skycaulk)
	MF_NEED_CURRENT_RENDER		= BIT(8)	// "needCurrentRender": a HUD material that samples _currentRender
} materialFlags_t;

// contents flags, NOTE: make sure to keep the defines in doom_defs.script up to date with these!
typedef enum {
	CONTENTS_SOLID				= BIT(0),	// an eye is never valid in a solid
	CONTENTS_OPAQUE				= BIT(1),	// blocks visibility (for ai)
	CONTENTS_WATER				= BIT(2),	// used for water
	CONTENTS_PLAYERCLIP			= BIT(3),	// solid to players
	CONTENTS_MONSTERCLIP		= BIT(4),	// solid to monsters
	CONTENTS_MOVEABLECLIP		= BIT(5),	// solid to moveable entities
	CONTENTS_IKCLIP				= BIT(6),	// solid to IK
	CONTENTS_BLOOD				= BIT(7),	// used to detect blood decals
	CONTENTS_BODY				= BIT(8),	// used for actors
	CONTENTS_PROJECTILE			= BIT(9),	// used for projectiles
	CONTENTS_CORPSE				= BIT(10),	// used for dead bodies
	CONTENTS_RENDERMODEL		= BIT(11),	// used for render models for collision detection
	CONTENTS_TRIGGER			= BIT(12),	// used for triggers
	CONTENTS_AAS_SOLID			= BIT(13),	// solid for AAS
	CONTENTS_AAS_OBSTACLE		= BIT(14),	// used to compile an obstacle into AAS that can be enabled/disabled
	CONTENTS_FLASHLIGHT_TRIGGER	= BIT(15),	// used for triggers that are activated by the flashlight

	// DUDE: Quake 4 contents (Raven's bit numbers, all free in Doom 3's layout)
	CONTENTS_SIGHTCLIP			= BIT(16),	// blocks sight for actors and cameras
	CONTENTS_LARGESHOTCLIP		= BIT(17),	// blocks large shots (a fence that lets bullets through but not rockets)
	CONTENTS_NOTACTICALFEATURES	= BIT(18),	// AAS places no tactical features here
	CONTENTS_VEHICLECLIP		= BIT(19),	// solid to vehicles

	// contents used by utils
	CONTENTS_AREAPORTAL			= BIT(20),	// portal separating renderer areas
	CONTENTS_NOCSG				= BIT(21),	// don't cut this brush with CSG operations in the editor
	CONTENTS_FLYCLIP			= BIT(22),	// DUDE: Quake 4 - solid to flying vehicles and creatures
	CONTENTS_ITEMCLIP			= BIT(23),	// DUDE: Quake 4 - solid to items
	CONTENTS_PROJECTILECLIP		= BIT(24),	// DUDE: Quake 4 - solid to projectiles but not hitscans
	CONTENTS_SHOTCLIP			= BIT(25),	// DUDE: Quake 4 - blocks shots but not players or monsters

	CONTENTS_REMOVE_UTIL		= ~(CONTENTS_AREAPORTAL|CONTENTS_NOCSG)
} contentsFlags_t;

// DUDE: Prey (2006) numbers its content bits from 16 up its own way (its SDK's Material.h; bits 0-15
// are Doom 3's). Its compiled .cm / .aas data and its game library use these, so a Prey material and
// Prey's collision data carry them (docs/prey-port.md 3.8 step 9); the names above stay Doom 3's and
// Quake 4's.
enum {
	PREY_CONTENTS_FORCEFIELD			= BIT(16),	// force field: solid to all but the spirit
	PREY_CONTENTS_SPIRITBRIDGE			= BIT(17),	// solid only to the spirit
	PREY_CONTENTS_AREAPORTAL			= BIT(18),
	PREY_CONTENTS_NOCSG					= BIT(19),
	PREY_CONTENTS_BLOCK_RADIUSDAMAGE	= BIT(20),
	PREY_CONTENTS_SHOOTABLE				= BIT(21),	// bullets hit it, players and monsters pass
	PREY_CONTENTS_DEATHVOLUME			= BIT(22),
	PREY_CONTENTS_VEHICLECLIP			= BIT(23),
	PREY_CONTENTS_OWNER_TO_OWNER		= BIT(24),
	PREY_CONTENTS_GAME_PORTAL			= BIT(25),
	PREY_CONTENTS_SHOOTABLEBYARROW		= BIT(26),
	PREY_CONTENTS_HUNTERCLIP			= BIT(27),
	PREY_CONTENTS_REMOVE_UTIL			= ~( PREY_CONTENTS_AREAPORTAL | PREY_CONTENTS_NOCSG )
};

// surface types
const int NUM_SURFACE_BITS		= 4;
const int MAX_SURFACE_TYPES		= 1 << NUM_SURFACE_BITS;

typedef enum {
	SURFTYPE_NONE,					// default type
	SURFTYPE_METAL,
	SURFTYPE_STONE,
	SURFTYPE_FLESH,
	SURFTYPE_WOOD,
	SURFTYPE_CARDBOARD,
	SURFTYPE_LIQUID,
	SURFTYPE_GLASS,
	SURFTYPE_PLASTIC,
	SURFTYPE_RICOCHET,
	SURFTYPE_10,
	SURFTYPE_11,
	SURFTYPE_12,
	SURFTYPE_13,
	SURFTYPE_14,
	SURFTYPE_15
} surfTypes_t;

// surface flags
typedef enum {
	SURF_TYPE_BIT0				= BIT(0),	// encodes the material type (metal, flesh, concrete, etc.)
	SURF_TYPE_BIT1				= BIT(1),	// "
	SURF_TYPE_BIT2				= BIT(2),	// "
	SURF_TYPE_BIT3				= BIT(3),	// "
	SURF_TYPE_MASK				= ( 1 << NUM_SURFACE_BITS ) - 1,

	SURF_NODAMAGE				= BIT(4),	// never give falling damage
	SURF_SLICK					= BIT(5),	// effects game physics
	SURF_COLLISION				= BIT(6),	// collision surface
	SURF_LADDER					= BIT(7),	// player can climb up this surface
	SURF_NOIMPACT				= BIT(8),	// don't make missile explosions
	SURF_NOSTEPS				= BIT(9),	// no footstep sounds
	SURF_DISCRETE				= BIT(10),	// not clipped or merged by utilities
	SURF_NOFRAGMENT				= BIT(11),	// dmap won't cut surface at each bsp boundary
	SURF_NULLNORMAL				= BIT(12),	// renderbump will draw this surface as 0x80 0x80 0x80, which
											// won't collect light from any angle
	// DUDE: Quake 4 (Raven's bit numbers)
	SURF_BOUNCE					= BIT(13),	// "bounce": projectiles bounce off this surface
	SURF_NO_T_FIX				= BIT(14)	// "notfix": dmap merges these surfaces but does not T-fix them
} surfaceFlags_t;

class idSoundEmitter;
class idVec3;

class idMaterial : public idDecl {
public:
						idMaterial();
	virtual				~idMaterial();

	virtual size_t		Size( void ) const;
	virtual bool		SetDefaultText( void );
	virtual const char *DefaultDefinition( void ) const;
	virtual bool		Parse( const char *text, const int textLength );
	virtual void		FreeData( void );
	virtual void		Print( void ) const;

	//BSM Nerve: Added for material editor
	bool				Save( const char *fileName = NULL );

						// returns the internal image name for stage 0, which can be used
						// for the renderer CaptureRenderToImage() call
						// I'm not really sure why this needs to be virtual...
	virtual const char	*ImageName( void ) const;

	void				ReloadImages( bool force ) const;

						// returns number of stages this material contains
	const int			GetNumStages( void ) const { return numStages; }

						// get a specific stage
	const shaderStage_t *GetStage( const int index ) const { assert(index >= 0 && index < numStages); return &stages[index]; }

						// get the first bump map stage, or NULL if not present.
						// used for bumpy-specular
	const shaderStage_t *GetBumpStage( void ) const;

						// DUDE: first baked ambient-occlusion (SL_OCCLUSION) stage, or NULL.
						// A non-vanilla enhancement; only the GL3/Vulkan interaction+ambient
						// passes read it (docs/occlusion-maps.md). NULL on all stock assets.
	const shaderStage_t *GetOcclusionStage( void ) const;

						// DUDE: first bump stage carrying a captured parallax height source, or
						// NULL. Non-vanilla; the Vulkan interaction pass marches it for parallax
						// occlusion mapping. NULL on stock assets / with r_parallax off
						// (docs/parallax.md).
	const shaderStage_t *GetParallaxStage( void ) const;

						// DUDE: the enhancement data of one of this material's stages (all NULL /
						// 0 for a stage that is not one of them)
	const shaderStageExtra_t &GetStageExtra( const shaderStage_t *stage ) const;

						// DUDE: decal classes the draw-time sheen / highlight rules read (classified
						// once at parse by R_DecalClassifyBlood and the glass rule; see R_DecalSheenScale)
	bool				IsBloodDecal( void ) const { return decalBlood; }
	bool				IsGlassDecal( void ) const { return decalGlass; }

						// DUDE PBR (docs/pbr-materials.md Phase B): per-material metalness /
						// roughness from the generated pbr/pbr_materials.cfg table (merged
						// with the hand-authored pbr/pbr_overrides.cfg, which wins). -1 = no
						// table entry -> the backend falls back to the r_pbr* globals.
						// Only read when r_pbr is on; inert otherwise.
	float				GetPbrMetalness( void ) const { return pbrMetalness; }
	float				GetPbrRoughness( void ) const { return pbrRoughness; }
						// per-material specular-energy (wetness) and metal env-glow
						// multipliers from the override file's 5th/6th columns; -1 = inherit
						// (wetness -> the per-category wetness cvar or 1.0; env -> 1.0). A
						// number pins the knob for this one material. Only read under r_pbr.
	float				GetPbrWetness( void ) const { return pbrWetness; }
	float				GetPbrEnv( void ) const { return pbrEnv; }
						// material class from the table's category column (pbrCategory_t); a
						// tagged material tracks its class's live preset row (@cat, the
						// Categories sliders), which supersedes the baked numbers above.
						// Category "none" reports PBR_CAT_NONE and its explicit numbers
						// stand, so a hand-pinned material always wins.
	int					GetPbrCategory( void ) const { return pbrCategory; }
						// (re)runs the table lookup for this material; called at parse time
						// and by the reloadPbrTable console command
	void				ApplyPbrTable( void );

						// DUDE tessellation hard list (docs/tessellation.md "Hard list"): this material
						// is named in a tess/*.cfg list, so a surface drawing it on an animated md5
						// model is tessellated (Vulkan, r_tessellation). The list is the only thing that
						// decides. A listed material the renderer cannot tessellate (never drawn, a GUI
						// surface, a per-view CPU deform, an opaque surface with no lit stage) is refused with a
						// warning and reports false.
	bool				IsTessListed( void ) const { return tessListed; }
						// DUDE: Prey's directPortal - the register holding its distance expression, -1 when
						// the material is not one (docs/prey-port.md 3.8 step 7)
	int					GetPreyDirectPortal( void ) const { return preyDirectPortal; }
						// DUDE: Prey's skyboxPortal - a window onto the sky camera's view that, as in retail, keeps
						// that view's colour while writing its own depth (not a far-plane sky: RB_RHI_IsSkyMaterial)
	bool				IsPreySkyboxPortal( void ) const { return preySkyboxPortal; }
						// (re)runs the list lookup for this material, and builds the displacement height
						// the parse skipped if it is newly listed; at parse time, by reloadTessList and
						// by the in-game list edits (tessListAdd / tessListRemove)
	void				ApplyTessList( void );
						// in-game material editor (Com_DrawPbrMaterialEditor): push params
						// straight onto the material for real-time preview, bypassing the
						// table. -1 = inherit, as in the table.
	void				SetPbrLive( float metal, float rough, float wet, float env, int cat ) {
							pbrMetalness = metal; pbrRoughness = rough;
							pbrWetness = wet; pbrEnv = env; pbrCategory = cat;
						}

						// returns true if the material will draw anything at all.  Triggers, portals,
						// etc, will not have anything to draw.  A not drawn surface can still castShadow,
						// which can be used to make a simplified shadow hull for a complex object set
						// as noShadow
	bool				IsDrawn( void ) const { return ( numStages > 0 || entityGui != 0 || gui != NULL ); }

						// returns true if the material will draw any non light interaction stages
	bool				HasAmbient( void ) const { return ( numAmbientStages > 0 ); }

						// returns true if material has a gui
	bool				HasGui( void ) const { return ( entityGui != 0 || gui != NULL ); }

						// returns true if the material will generate another view, either as
						// a mirror or dynamic rendered image
	bool				HasSubview( void ) const { return hasSubview; }

						// returns true if the material will generate shadows, not making a
						// distinction between global and no-self shadows
	bool				SurfaceCastsShadow( void ) const { return TestMaterialFlag( MF_FORCESHADOWS ) || !TestMaterialFlag( MF_NOSHADOWS ); }

						// returns true if the material will generate interactions with fog/blend lights
						// All non-translucent surfaces receive fog unless they are explicitly noFog
	bool				ReceivesFog( void ) const { return ( IsDrawn() && !noFog && coverage != MC_TRANSLUCENT ); }

						// returns true if the material will generate interactions with normal lights
						// Many special effect surfaces don't have any bump/diffuse/specular
						// stages, and don't interact with lights at all
	bool				ReceivesLighting( void ) const { return numAmbientStages != numStages; }

						// returns true if the material should generate interactions on sides facing away
						// from light centers, as with noshadow and noselfshadow options
	bool				ReceivesLightingOnBackSides( void ) const { return ( materialFlags & (MF_NOSELFSHADOW|MF_NOSHADOWS) ) != 0; }

						// Standard two-sided triangle rendering won't work with bump map lighting, because
						// the normal and tangent vectors won't be correct for the back sides.  When two
						// sided lighting is desired. typically for alpha tested surfaces, this is
						// addressed by having CleanupModelSurfaces() create duplicates of all the triangles
						// with apropriate order reversal.
	bool				ShouldCreateBackSides( void ) const { return shouldCreateBackSides; }

						// characters and models that are created by a complete renderbump can use a faster
						// method of tangent and normal vector generation than surfaces which have a flat
						// renderbump wrapped over them.
	bool				UseUnsmoothedTangents( void ) const { return unsmoothedTangents; }

						// by default, monsters can have blood overlays placed on them, but this can
						// be overrided on a per-material basis with the "noOverlays" material command.
						// This will always return false for translucent surfaces
	bool				AllowOverlays( void ) const { return allowOverlays; }

						// MC_OPAQUE, MC_PERFORATED, or MC_TRANSLUCENT, for interaction list linking and
						// dmap flood filling
						// The depth buffer will not be filled for MC_TRANSLUCENT surfaces
						// FIXME: what do nodraw surfaces return?
	materialCoverage_t	Coverage( void ) const { return coverage; }

						// returns true if this material takes precedence over other in coplanar cases
	bool				HasHigherDmapPriority( const idMaterial &other ) const { return ( IsDrawn() && !other.IsDrawn() ) ||
																						( Coverage() < other.Coverage() ); }

						// returns a idUserInterface if it has a global gui, or NULL if no gui
	idUserInterface	*	GlobalGui( void ) const { return gui; }

						// a discrete surface will never be merged with other surfaces by dmap, which is
						// necessary to prevent mutliple gui surfaces, mirrors, autosprites, and some other
						// special effects from being combined into a single surface
						// guis, merging sprites or other effects, mirrors and remote views are always discrete
	bool				IsDiscrete( void ) const { return ( entityGui || gui || deform != DFRM_NONE || (int)sort == SS_SUBVIEW ||
												( surfaceFlags & SURF_DISCRETE ) != 0 ); }

						// Normally, dmap chops each surface by every BSP boundary, then reoptimizes.
						// For gigantic polygons like sky boxes, this can cause a huge number of planar
						// triangles that make the optimizer take forever to turn back into a single
						// triangle.  The "noFragment" option causes dmap to only break the polygons at
						// area boundaries, instead of every BSP boundary.  This has the negative effect
						// of not automatically fixing up interpenetrations, so when this is used, you
						// should manually make the edges of your sky box exactly meet, instead of poking
						// into each other.
	bool				NoFragment( void ) const { return ( surfaceFlags & SURF_NOFRAGMENT ) != 0; }

	//------------------------------------------------------------------
	// light shader specific functions, only called for light entities

						// lightshader option to fill with fog from viewer instead of light from center
	bool				IsFogLight() const { return fogLight; }

						// perform simple blending of the projection, instead of interacting with bumps and textures
	bool				IsBlendLight() const { return blendLight; }

						// an ambient light has non-directional bump mapping and no specular
	bool				IsAmbientLight() const { return ambientLight; }

						// implicitly no-shadows lights (ambients, fogs, etc) will never cast shadows
						// but individual light entities can also override this value
	bool				LightCastsShadows() const { return TestMaterialFlag( MF_FORCESHADOWS ) ||
								( !fogLight && !ambientLight && !blendLight && !TestMaterialFlag( MF_NOSHADOWS ) ); }

						// fog lights, blend lights, ambient lights, etc will all have to have interaction
						// triangles generated for sides facing away from the light as well as those
						// facing towards the light.  It is debatable if noshadow lights should effect back
						// sides, making everything "noSelfShadow", but that would make noshadow lights
						// potentially slower than normal lights, which detracts from their optimization
						// ability, so they currently do not.
	bool				LightEffectsBackSides() const { return fogLight || ambientLight || blendLight; }

						// NULL unless an image is explicitly specified in the shader with "lightFalloffShader <image>"
	idImage	*			LightFalloffImage() const { return lightFalloffImage; }

	//------------------------------------------------------------------

						// returns the renderbump command line for this shader, or an empty string if not present
	const char *		GetRenderBump() const { return renderBump; };

						// set specific material flag(s)
	void				SetMaterialFlag( const int flag ) const { materialFlags |= flag; }

						// clear specific material flag(s)
	void				ClearMaterialFlag( const int flag ) const { materialFlags &= ~flag; }

						// test for existance of specific material flag(s)
	bool				TestMaterialFlag( const int flag ) const { return ( materialFlags & flag ) != 0; }

						// get content flags
	const int			GetContentFlags( void ) const { return contentFlags; }

						// get surface flags
	const int			GetSurfaceFlags( void ) const { return surfaceFlags; }

						// gets name for surface type (stone, metal, flesh, etc.)
	const surfTypes_t	GetSurfaceType( void ) const { return static_cast<surfTypes_t>( surfaceFlags & SURF_TYPE_MASK ); }

						// get material description
	const char *		GetDescription( void ) const { return desc; }

						// get sort order
	const float			GetSort( void ) const { return sort; }
						// this is only used by the gui system to force sorting order
						// on images referenced from tga's instead of materials.
						// this is done this way as there are 2000 tgas the guis use
	void				SetSort( float s ) const { sort = s; };

						// DFRM_NONE, DFRM_SPRITE, etc
	deform_t			Deform( void ) const { return deform; }

						// flare size, expansion size, etc
	const int			GetDeformRegister( int index ) const { return deformRegisters[index]; }

						// particle system to emit from surface and table for turbulent
	const idDecl		*GetDeformDecl( void ) const { return deformDecl; }

						// currently a surface can only have one unique texgen for all the stages
	texgen_t			Texgen() const;

						// wobble sky parms
	const int *			GetTexGenRegisters( void ) const { return texGenRegisters; }

						// get cull type
	const cullType_t	GetCullType( void ) const { return cullType; }

	float				GetEditorAlpha( void ) const { return editorAlpha; }

	int					GetEntityGui( void ) const { return entityGui; }

	decalInfo_t			GetDecalInfo( void ) const { return decalInfo; }

						// spectrums are used for "invisible writing" that can only be
						// illuminated by a light of matching spectrum
	int					Spectrum( void ) const { return spectrum; }

	float				GetPolygonOffset( void ) const { return polygonOffset; }

	float				GetSurfaceArea( void ) const { return surfaceArea; }
	void				AddToSurfaceArea( float area ) { surfaceArea += area; }

	//------------------------------------------------------------------

						// returns the length, in milliseconds, of the videoMap on this material,
						// or zero if it doesn't have one
	int					CinematicLength( void ) const;

	void				CloseCinematic( void ) const;

	void				ResetCinematicTime( int time ) const;

	void				UpdateCinematic( int time ) const;

	//------------------------------------------------------------------

						// gets an image for the editor to use
	idImage *			GetEditorImage( void ) const;
	int					GetImageWidth( void ) const;
	int					GetImageHeight( void ) const;

	void				SetGui( const char *_gui ) const;

						// just for resource tracking
	void				SetImageClassifications( int tag ) const;

	//------------------------------------------------------------------

						// returns number of registers this material contains
	const int			GetNumRegisters() const { return numRegisters; }

						// regs should point to a float array large enough to hold GetNumRegisters() floats
						// DUDE: distanceOrigin feeds Prey's "distance" term (0 without one)
	void				EvaluateRegisters( float *regs, const float entityParms[MAX_ENTITY_SHADER_PARMS],
											const struct viewDef_s *view, idSoundEmitter *soundEmitter = NULL,
											const idVec3 *distanceOrigin = NULL ) const;

						// if a material only uses constants (no entityParm or globalparm references), this
						// will return a pointer to an internal table, and EvaluateRegisters will not need
						// to be called.  If NULL is returned, EvaluateRegisters must be used.
	const float *		ConstantRegisters() const;

	bool				SuppressInSubview() const				{ return suppressInSubview; };
	bool				IsPortalSky() const						{ return portalSky; };
	void				AddReference();

	// DUDE: Quake 4 material data (docs/quake4-port.md 1.3). The material type names what a
	// trace hit (impacts, footsteps, effect variants); the material image is Raven's per-texel
	// hit map, a colour-coded image whose colours name material types, loaded by whoever
	// queries it; the portal fields are the visportal fade a map's .proc also carries.
	const idDecl *		GetMaterialType( void ) const			{ return materialType; }
	const char *		GetMaterialImageName( void ) const		{ return materialImageName.c_str(); }
	const char *		GetPortalImageName( void ) const		{ return portalImageName.c_str(); }
	float				GetPortalDistanceNear( void ) const		{ return portalDistanceNear; }
	float				GetPortalDistanceFar( void ) const		{ return portalDistanceFar; }

private:
	// parse the entire material
	void				CommonInit();
	void				ParseMaterial( idLexer &src );
	bool				MatchToken( idLexer &src, const char *match );
	void				ParseSort( idLexer &src );
	void				ParseBlend( idLexer &src, shaderStage_t *stage );
	void				ParseVertexParm( idLexer &src, newShaderStage_t *newStage );
	void				ParseFragmentMap( idLexer &src, newShaderStage_t *newStage );
	void				ParseStage( idLexer &src, const textureRepeat_t trpDefault = TR_REPEAT );
	void				ParseDeform( idLexer &src );
	void				ParseDecalInfo( idLexer &src );
	bool				CheckSurfaceParm( idToken *token );
	int					GetExpressionConstant( float f );
	int					GetExpressionTemporary( void );
	expOp_t	*			GetExpressionOp( void );
	int					EmitOp( int a, int b, expOpType_t opType );
	int					ParseEmitOp( idLexer &src, int a, expOpType_t opType, int priority );
	int					ParseTerm( idLexer &src );
	int					ParseExpressionPriority( idLexer &src, int priority );
	int					ParseExpression( idLexer &src );
	void				ClearStage( shaderStage_t *ss );
	int					NameToSrcBlendMode( const idStr &name );
	int					NameToDstBlendMode( const idStr &name );
	void				MultiplyTextureMatrix( textureStage_t *ts, int registers[2][3] );	// FIXME: for some reason the const is bad for gcc and Mac
	void				SortInteractionStages();
	void				AddImplicitStages( const textureRepeat_t trpDefault = TR_REPEAT );
	void				CheckForConstantRegisters();

private:
	idStr				desc;				// description
	idStr				renderBump;			// renderbump command options, without the "renderbump" at the start

	idImage	*			lightFalloffImage;

	int					entityGui;			// draw a gui with the idUserInterface from the renderEntity_t
											// non zero will draw gui, gui2, or gui3 from renderEnitty_t
	mutable idUserInterface	*gui;			// non-custom guis are shared by all users of a material

	bool				noFog;				// surface does not create fog interactions

	int					spectrum;			// for invisible writing, used for both lights and surfaces

	float				polygonOffset;

	int					contentFlags;		// content flags
	int					surfaceFlags;		// surface flags
	mutable int			materialFlags;		// material flags

	decalInfo_t			decalInfo;


	mutable	float		sort;				// lower numbered shaders draw before higher numbered
	deform_t			deform;
	int					deformRegisters[4];		// numeric parameter for deforms
	const idDecl		*deformDecl;			// for surface emitted particle deforms and tables

	int					texGenRegisters[MAX_TEXGEN_REGISTERS];	// for wobbleSky

	materialCoverage_t	coverage;
	cullType_t			cullType;			// CT_FRONT_SIDED, CT_BACK_SIDED, or CT_TWO_SIDED
	bool				shouldCreateBackSides;

	bool				fogLight;
	bool				blendLight;
	bool				ambientLight;
	bool				unsmoothedTangents;
	bool				hasSubview;			// mirror, remote render, etc
	bool				allowOverlays;

	int					numOps;
	expOp_t *			ops;				// evaluate to make expressionRegisters

	int					numRegisters;																			//
	float *				expressionRegisters;

	float *				constantRegisters;	// NULL if ops ever reference globalParms or entityParms

	int					numStages;
	int					numAmbientStages;

	shaderStage_t *		stages;

	struct mtrParsingData_s	*pd;			// only used during parsing

	float				surfaceArea;		// only for listSurfaceAreas

	// we defer loading of the editor image until it is asked for, so the game doesn't load up
	// all the invisible and uncompressed images.
	// If editorImage is NULL, it will atempt to load editorImageName, and set editorImage to that or defaultImage
	idStr				editorImageName;
	mutable idImage *	editorImage;		// image used for non-shaded preview
	float				editorAlpha;

	bool				suppressInSubview;
	bool				portalSky;
	int					refCount;

	// DUDE PBR (docs/pbr-materials.md Phase B): per-material shading parameters
	// from the pbr table files; -1 = no entry / inherit (backend uses the r_pbr*
	// globals or the per-category cvar)
	float				pbrMetalness;
	float				pbrRoughness;
	float				pbrWetness;		// specular-energy multiplier; -1 = inherit
	float				pbrEnv;			// metal env-glow multiplier; -1 = inherit
	int					pbrCategory;	// pbrCategory_t (below)

	// DUDE: Quake 4 (appended: existing members keep their offsets)
	const idDecl *		materialType;		// DECL_MATERIALTYPE, NULL = none
	idStr				materialImageName;
	idStr				portalImageName;
	float				portalDistanceNear;
	float				portalDistanceFar;

	shaderStageExtra_t *stageExtras;		// DUDE: numStages entries next to stages (GetStageExtra)
	bool				decalBlood;			// DUDE: a blood decal (content flag or a blood-like name)
	bool				decalGlass;			// DUDE: a glass pane / glass-named decal (its sheen stays)
	bool				tessListed;			// DUDE: named in the tessellation hard list (IsTessListed)
	int					preyDirectPortal;	// DUDE: Prey's directPortal register, -1 = none (GetPreyDirectPortal)
	bool				preySkyboxPortal;	// DUDE: Prey's skyboxPortal (IsPreySkyboxPortal)

	void				ClassifyDecal( void );	// DUDE: fills the three decal classes above after a parse
};

// DUDE PBR: the material classes the table tags entries with, one vocabulary for every
// title (docs/pbr-materials.md). Quake 4's own materialType classes (materials/types/
// types.mtt) keep Raven's names; DUDE's additions refine one of them (skin/eyes refine
// flesh, rust refines the metals, ceramic refines concrete) or cover what Quake 4 has no
// type for (wood, cloth, cardboard). Every class tracks its live preset row (@cat).
// PBR_CAT_NONE = untagged / category "none": the entry's explicit values stand (pinned).
// The first nine keep their historical values; new classes are appended.
typedef enum {
	PBR_CAT_NONE = 0,
	PBR_CAT_SKIN,			// faces/heads (refines flesh)
	PBR_CAT_EYES,			// eyes + teeth (cornea/enamel: hardest, wettest face surfaces)
	PBR_CAT_FLESH,
	PBR_CAT_SOLIDMETAL,		// heavy, bare metal: girders, pipes, grates, machined steel
	PBR_CAT_HOLLOWMETAL,	// thin metal plate: station panelling, ducts, computer covers
	PBR_CAT_CERAMIC,		// ceramic sheen: painted floors + tile on floors and walls (refines concrete)
	PBR_CAT_RUST,			// rusted/corroded metal (refines the metals)
	PBR_CAT_CONCRETE,		// construction stone: concrete, brick, plaster
	PBR_CAT_ROCK,			// natural rock, caves, ice, lava rock
	PBR_CAT_DIRT,
	PBR_CAT_SAND,
	PBR_CAT_GRAVEL,
	PBR_CAT_MONSTERMETAL,	// metal grafted onto monsters (Strogg)
	PBR_CAT_ARMOR,			// worn armour plates (kevlar / composite)
	PBR_CAT_ELECTRONICS,	// consoles, monitors, computer housings
	PBR_CAT_PLASTIC,
	PBR_CAT_RUBBER,
	PBR_CAT_GLASS,
	PBR_CAT_BPGLASS,		// bulletproof glass
	PBR_CAT_WATER,
	PBR_CAT_OIL,
	PBR_CAT_GELATINOUSFLUID,
	PBR_CAT_WOOD,
	PBR_CAT_CLOTH,
	PBR_CAT_CARDBOARD,
	PBR_CAT_COUNT			// number of categories (array sizing); not a real category
} pbrCategory_t;

// one row per class for the editor UIs, in display order (grouped)
struct pbrCategoryInfo_t {
	int				cat;		// pbrCategory_t
	const char *	token;		// table / config name (Quake 4's materialType name where one exists)
	const char *	label;		// UI label
	const char *	group;		// UI group heading
};
int							R_PbrNumCategoryInfos( void );
const pbrCategoryInfo_t &	R_PbrCategoryInfo( int i );		// i in display order, 0 .. R_PbrNumCategoryInfos() - 1
const char *				R_PbrCategoryToken( int cat );	// pbrCategory_t -> table token ("none" for PBR_CAT_NONE)

// DUDE per-category PBR defaults (docs/pbr-materials.md): each category is a preset of
// four values every material tagged with it tracks live. Persisted as "@cat <name> m r
// w e" rows in the pbr config; a material either follows its category or is pinned NONE.
// wetness = specular-energy multiplier (1 = neutral); env = metal env-glow multiplier
// over the global r_pbrEnvScale (1 = neutral). Accessors in Material.cpp.
struct pbrCatDefaults_t {
	float	metalness;
	float	roughness;
	float	wetness;
	float	env;
};
void	R_PbrCategoryDefaults( int cat, float &metal, float &rough, float &wet, float &env );
void	R_PbrSetCategoryDefault( int cat, float metal, float rough, float wet, float env );
bool	R_PbrWriteCategoryDefaults( void );		// persist the @cat rows to pbr_overrides.cfg

typedef idList<const idMaterial *> idMatList;

#endif /* !__MATERIAL_H__ */
