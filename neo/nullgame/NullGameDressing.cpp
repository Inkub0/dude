/*
===========================================================================
Doom 3 GPL Source Code (see ArbProgram.h for license header)
===========================================================================
*/

// DUDE: null game map dressing - see NullGameDressing.h.

#include "sys/platform.h"
#include "idlib/Lexer.h"
#include "idlib/MapFile.h"
#include "idlib/geometry/JointTransform.h"
#include "idlib/math/Random.h"
#include "framework/Common.h"
#include "framework/CVarSystem.h"
#include "framework/FileSystem.h"
#include "framework/DeclManager.h"
#include "framework/DeclEntityDef.h"
#include "framework/DeclBeam.h"
#include "framework/DeclAF.h"
#include "idlib/geometry/TraceModel.h"
#include "cm/CollisionModel.h"
#include "renderer/Material.h"
#include "renderer/Model.h"
#include "renderer/ModelManager.h"
#include "renderer/RenderWorld.h"
#include "ui/UserInterface.h"
#include "nullgame/NullGameDressing.h"

static idCVar nullgame_dressing( "nullgame_dressing", "1", CVAR_GAME | CVAR_INTEGER,
	"null game, applied when a map loads: 0 = the world geometry alone; 1 = add the map's lights, "
	"models, MD5 models (frozen on their start animation) and entity GUIs as the game spawns them; "
	"2 = also what the game hides at spawn for its scripts to reveal (hidden or cinematic "
	"characters, switched-off lights and emitters)", 0, 2 );

namespace {

const int MAX_INHERIT_DEPTH = 16;

// the parts of a model def ("model <name> { mesh ... anim ... }") the dressing needs
struct modelDef_t {
				modelDef_t( void ) { offset.Zero(); }	// idVec3 does not clear itself; most defs give no offset
	idStr		mesh;
	idStr		skin;
	idVec3		offset;
	idDict		anims;			// anim name -> its first .md5anim file
};

struct counts_t {
	int			lights;
	int			models;
	int			posed;			// MD5 models on frame 0 of an animation
	int			bindPose;		// MD5 models with no usable animation
	int			ragdolls;		// articulated figures posed from the bodies their map saved (AFRestPose)
	int			heads;
	int			guis;
	int			missing;		// a model key that names nothing loadable
	int			dropped;		// moveables put on the floor (DropMoveables)
	int			dropStuck;		// moveables that started in solid or fell out of the world, left at their map origin
	int			portalViews;	// Prey's game portals given their camera target's view
	int			portalBlind;	// Prey's game portals naming no target, or one not in the map
	int			beams;			// Prey's beams (hhBeamSystem) drawn
};

idList<qhandle_t>		entityHandles;
idList<qhandle_t>		lightHandles;
idList<idJointMat *>	jointFrames;	// the renderer reads them every frame they are drawn
idList<renderView_t *>	remoteViews;	// Prey's game portals' camera views: render entities point at them

// Prey's beams (hhBeamSystem): what its game does every tic for each - run the beam decl's
// commands from the entity's origin toward its target, in world space - redone by Think
const int BEAM_SPLINE_CONTROLS = 6;			// the spline's control points, origin to target
const int BEAM_SPLINE_EXTRA = 2;			// copies of the last one, so the last segment can be read
struct preyBeam_t {
	qhandle_t			handle;
	renderEntity_t		re;					// kept for its bounds, updated every tic
	const idDeclBeam *	decl;
	idVec3				origin;				// world
	idMat3				axis;				// the beam's axis (X toward the target): the entity's
	idVec3				target;				// world
	int					beamTime;			// the game's random start, ms (desyncs the wobble)
	idRandom			random;				// NodeElectric's jitter
};
idList<preyBeam_t>		preyBeams;

// what listDressing reports: every MD5 entity placed and what happened to its head
struct dressedMd5_t {
	idStr		name;
	idStr		classname;
	idStr		model;
	idStr		anim;			// "" = bind pose
	idVec3		origin;
	idStr		head;			// "" = the entity has no head
};
idList<dressedMd5_t>	dressedMd5;

/*
================
ParseModelDef

Mirrors the keys idDeclModelDef::Parse (game/anim/Anim_Blend.cpp) acts on; "inherit"
copies the parent at that point, later keys override, as there.
================
*/
bool ParseModelDef( const char *name, modelDef_t &out, int depth ) {
	if ( depth > MAX_INHERIT_DEPTH ) {
		common->Warning( "null game: model def '%s' inherits too deep", name );
		return false;
	}
	const idDecl *decl = declManager->FindType( DECL_MODELDEF, name, false );
	if ( decl == NULL ) {
		return false;
	}
	const int length = decl->GetTextLength();
	idList<char> text;
	text.SetNum( length + 1 );
	decl->GetText( text.Ptr() );

	idLexer src;
	src.LoadMemory( text.Ptr(), length, decl->GetFileName(), decl->GetLineNum() );
	src.SetFlags( DECL_LEXER_FLAGS | LEXFL_NOFATALERRORS );
	if ( !src.SkipUntilString( "{" ) ) {
		return false;
	}

	idToken token, value;
	while ( src.ReadToken( &token ) && token != "}" ) {
		if ( !token.Icmp( "inherit" ) ) {
			if ( src.ReadToken( &value ) ) {
				ParseModelDef( value, out, depth + 1 );
			}
		} else if ( !token.Icmp( "mesh" ) ) {
			if ( src.ReadToken( &value ) ) {
				out.mesh = value;
			}
		} else if ( !token.Icmp( "skin" ) ) {
			if ( src.ReadToken( &value ) ) {
				out.skin = value;
			}
		} else if ( !token.Icmp( "offset" ) ) {
			src.Parse1DMatrix( 3, out.offset.ToFloatPtr() );
		} else if ( !token.Icmp( "channel" ) ) {
			src.ReadToken( &value );					// channel name, then ( joint list )
			if ( src.CheckTokenString( "(" ) ) {
				src.SkipUntilString( ")" );
			}
		} else if ( !token.Icmp( "anim" ) ) {
			idToken animName;
			if ( !src.ReadToken( &animName ) || !src.ReadToken( &value ) ) {
				break;
			}
			out.anims.Set( animName, value );
			while ( src.CheckTokenString( "," ) ) {		// alternates: the first one is enough here
				src.ReadToken( &value );
			}
			if ( src.PeekTokenString( "{" ) ) {			// frame commands, flags
				src.SkipBracedSection();
			}
		} else if ( token == "{" ) {
			src.UnreadToken( &token );
			src.SkipBracedSection();
		}
		// anything else (Quake 4 additions included) is not needed to draw the model
	}
	return true;
}

/*
================
ParseAnimFrame0

Frame 0 of an .md5anim (the format idMD5Anim::LoadAnim reads), written over pose in the
model's joint order. pose holds the model's default pose on entry, parent-relative like
idRenderModel::GetDefaultPose; joints are matched by name, so a joint the animation does
not have keeps it.
================
*/
bool ParseAnimFrame0( idLexer &src, const idRenderModel *model, idJointQuat *pose, idBounds &bounds ) {
	idToken token;
	if ( !src.ExpectTokenString( "MD5Version" ) || src.ParseInt() != 10 ) {
		return false;
	}
	if ( !src.ExpectTokenString( "commandline" ) || !src.ReadToken( &token ) ) {
		return false;
	}
	if ( !src.ExpectTokenString( "numFrames" ) ) {
		return false;
	}
	const int numFrames = src.ParseInt();
	if ( !src.ExpectTokenString( "numJoints" ) ) {
		return false;
	}
	const int numJoints = src.ParseInt();
	if ( !src.ExpectTokenString( "frameRate" ) ) {
		return false;
	}
	src.ParseInt();
	if ( !src.ExpectTokenString( "numAnimatedComponents" ) ) {
		return false;
	}
	const int numComponents = src.ParseInt();
	if ( numFrames < 1 || numJoints < 1 || numComponents < 0 ) {
		return false;
	}

	struct animJoint_t {
		int			modelJoint;
		int			flags;
		int			firstComponent;
	};
	idList<animJoint_t> joints;
	joints.SetNum( numJoints );
	if ( !src.ExpectTokenString( "hierarchy" ) || !src.ExpectTokenString( "{" ) ) {
		return false;
	}
	for ( int i = 0; i < numJoints; i++ ) {
		if ( !src.ReadToken( &token ) ) {
			return false;
		}
		joints[i].modelJoint = model->GetJointHandle( token );
		src.ParseInt();								// parent: the model's hierarchy is used
		joints[i].flags = src.ParseInt();
		joints[i].firstComponent = src.ParseInt();
	}
	if ( !src.ExpectTokenString( "}" ) ) {
		return false;
	}

	if ( !src.ExpectTokenString( "bounds" ) || !src.ExpectTokenString( "{" ) ) {
		return false;
	}
	src.Parse1DMatrix( 3, bounds[0].ToFloatPtr() );
	src.Parse1DMatrix( 3, bounds[1].ToFloatPtr() );
	src.SkipUntilString( "}" );						// the other frames' bounds

	idList<idJointQuat> base;
	base.SetNum( numJoints );
	if ( !src.ExpectTokenString( "baseframe" ) || !src.ExpectTokenString( "{" ) ) {
		return false;
	}
	for ( int i = 0; i < numJoints; i++ ) {
		src.Parse1DMatrix( 3, base[i].t.ToFloatPtr() );
		src.Parse1DMatrix( 3, base[i].q.ToFloatPtr() );
	}
	if ( !src.ExpectTokenString( "}" ) ) {
		return false;
	}

	idList<float> components;
	components.SetNum( numComponents );
	if ( !src.ExpectTokenString( "frame" ) || src.ParseInt() != 0 || !src.ExpectTokenString( "{" ) ) {
		return false;
	}
	for ( int i = 0; i < numComponents; i++ ) {
		components[i] = src.ParseFloat();
	}
	if ( src.HadError() ) {
		return false;
	}

	const int numModelJoints = model->NumJoints();
	for ( int i = 0; i < numJoints; i++ ) {
		const animJoint_t &j = joints[i];
		if ( j.modelJoint < 0 || j.modelJoint >= numModelJoints ) {
			continue;
		}
		idJointQuat q = base[i];
		int c = j.firstComponent;
		float *values[6] = { &q.t.x, &q.t.y, &q.t.z, &q.q.x, &q.q.y, &q.q.z };
		for ( int k = 0; k < 6; k++ ) {
			if ( j.flags & ( 1 << k ) ) {
				if ( c < 0 || c >= numComponents ) {
					return false;
				}
				*values[k] = components[c++];
			}
		}
		q.q.w = q.q.CalcW();
		pose[j.modelJoint] = q;
	}
	return true;
}

bool LoadAnimFrame0( const char *fileName, const idRenderModel *model, idJointQuat *pose, idBounds &bounds ) {
	char *buffer = NULL;
	const int length = fileSystem->ReadFile( fileName, (void **)&buffer );
	if ( length <= 0 || buffer == NULL ) {
		return false;
	}
	idLexer src( LEXFL_ALLOWPATHNAMES | LEXFL_NOSTRINGESCAPECHARS | LEXFL_NOSTRINGCONCAT | LEXFL_NOFATALERRORS );
	src.LoadMemory( buffer, length, fileName );
	const bool ok = ParseAnimFrame0( src, model, pose, bounds );
	fileSystem->FreeFile( buffer );
	return ok;
}

// a joint whose transform comes from elsewhere (a Quake 4 head's copy_joint, an articulated
// figure's body), the way idAnimator applies JOINTMOD_LOCAL_OVERRIDE (parent-relative, before the
// hierarchy) and JOINTMOD_WORLD_OVERRIDE (model space, children follow it); a model-space override
// can set only the axis or only the origin, as idAnimator::FinishAFPose's AF_JOINTMOD_AXIS /
// AF_JOINTMOD_ORIGIN do (the other part follows the parent)
const int OVERRIDE_AXIS		= 1;
const int OVERRIDE_ORIGIN	= 2;
const int OVERRIDE_BOTH		= OVERRIDE_AXIS | OVERRIDE_ORIGIN;
struct jointOverride_t {
				jointOverride_t( void ) : joint( -1 ), modelSpace( false ), parts( OVERRIDE_BOTH ) {}
	int			joint;
	bool		modelSpace;
	idMat3		axis;
	idVec3		origin;
	int			parts;			// model space: OVERRIDE_AXIS, OVERRIDE_ORIGIN or both
};

/*
================
PoseModel

Model-space joint matrices for an MD5 model on frame 0 of animFile (or its bind pose when
animFile is empty or unusable), the way idGameEdit::ANIM_CreateAnimFrame builds them with
remove_origin_offset: the root sits at the model def's offset, children follow their
parents. Fills the render entity's joints and bounds.
================
*/
bool PoseModel( idRenderModel *model, const char *animFile, const idVec3 &offset, renderEntity_t &re,
				const idList<jointOverride_t> *overrides = NULL ) {
	const int numJoints = model->NumJoints();
	const idMD5Joint *md5Joints = model->GetJoints();
	const idJointQuat *defaultPose = model->GetDefaultPose();
	if ( numJoints <= 0 || md5Joints == NULL || defaultPose == NULL ) {
		return false;
	}

	idList<idJointQuat> pose;
	pose.SetNum( numJoints );
	for ( int i = 0; i < numJoints; i++ ) {
		pose[i] = defaultPose[i];
	}
	idBounds animBounds;
	animBounds.Clear();
	bool posed = false;
	if ( animFile != NULL && animFile[0] != '\0' ) {
		posed = LoadAnimFrame0( animFile, model, pose.Ptr(), animBounds );
		if ( !posed ) {
			for ( int i = 0; i < numJoints; i++ ) {
				pose[i] = defaultPose[i];
			}
			animBounds.Clear();
		}
	}
	const idVec3 rootFrom = pose[0].t;

	idList<const jointOverride_t *> modelSpace;
	modelSpace.SetNum( numJoints );
	for ( int i = 0; i < numJoints; i++ ) {
		modelSpace[i] = NULL;
	}
	for ( int k = 0; overrides != NULL && k < overrides->Num(); k++ ) {
		const jointOverride_t &o = (*overrides)[k];
		if ( o.joint < 0 || o.joint >= numJoints ) {
			continue;
		}
		if ( o.modelSpace ) {
			modelSpace[o.joint] = &o;
		} else {
			pose[o.joint].q = o.axis.ToQuat();
			pose[o.joint].t = o.origin;
		}
	}

	idJointMat *mats = (idJointMat *)Mem_Alloc16( numJoints * sizeof( idJointMat ) );
	for ( int i = 0; i < numJoints; i++ ) {
		mats[i].SetRotation( pose[i].q.ToMat3() );
		mats[i].SetTranslation( pose[i].t );
	}
	mats[0].SetTranslation( offset );
	for ( int i = 0; i < numJoints; i++ ) {
		const int parent = ( i > 0 && md5Joints[i].parent != NULL ) ? (int)( md5Joints[i].parent - md5Joints ) : -1;
		const bool hasParent = parent >= 0 && parent < i;
		if ( modelSpace[i] != NULL ) {
			const jointOverride_t &o = *modelSpace[i];
			if ( o.parts == OVERRIDE_AXIS ) {
				// the joint's position follows its parent and its local offset
				if ( hasParent ) {
					mats[i].SetTranslation( mats[parent].ToVec3() + mats[i].ToVec3() * mats[parent].ToMat3() );
				}
				mats[i].SetRotation( o.axis );
			} else if ( o.parts == OVERRIDE_ORIGIN ) {
				if ( hasParent ) {
					mats[i].SetRotation( mats[i].ToMat3() * mats[parent].ToMat3() );
				}
				mats[i].SetTranslation( o.origin );
			} else {
				mats[i].SetRotation( o.axis );
				mats[i].SetTranslation( o.origin );
			}
		} else if ( hasParent ) {
			mats[i] *= mats[parent];
		}
	}
	jointFrames.Append( mats );

	re.numJoints = numJoints;
	re.joints = mats;
	// the reference pose's bounds, grown by the frame's (moved with the root), with a margin:
	// a generous box only costs a little culling
	idBounds bounds = model->Bounds( NULL );
	if ( !animBounds.IsCleared() ) {
		animBounds.TranslateSelf( offset - rootFrom );
		bounds.AddBounds( animBounds );
	}
	bounds.ExpandSelf( 8.0f );
	re.bounds = bounds;
	return posed;
}

/*
================
JointAxisOnFrame0

Model-space rotation of one joint on frame 0 of animFile, or in the bind pose without one: the
joint's local rotations from it up to the root, as PoseModel chains them.
================
*/
idMat3 JointAxisOnFrame0( idRenderModel *model, const char *animFile, int joint ) {
	const int numJoints = model->NumJoints();
	const idMD5Joint *md5Joints = model->GetJoints();
	const idJointQuat *defaultPose = model->GetDefaultPose();
	if ( joint < 0 || joint >= numJoints || md5Joints == NULL || defaultPose == NULL ) {
		return mat3_identity;
	}
	idList<idJointQuat> pose;
	pose.SetNum( numJoints );
	for ( int i = 0; i < numJoints; i++ ) {
		pose[i] = defaultPose[i];
	}
	if ( animFile != NULL && animFile[0] != '\0' ) {
		idBounds unused;
		unused.Clear();
		if ( !LoadAnimFrame0( animFile, model, pose.Ptr(), unused ) ) {
			for ( int i = 0; i < numJoints; i++ ) {
				pose[i] = defaultPose[i];
			}
		}
	}
	idMat3 axis = pose[joint].q.ToMat3();
	for ( const idMD5Joint *parent = md5Joints[joint].parent; parent != NULL; parent = parent->parent ) {
		axis = axis * pose[ parent - md5Joints ].q.ToMat3();
	}
	return axis;
}

/*
================
AnimFileFor

The animation an entity shows when it spawns: its "anim" key (func_animate), else idle,
else the articulated figure's pose.
================
*/
const char *AnimFileFor( const idDict &args, const modelDef_t &def ) {
	const char *names[] = { args.GetString( "anim" ), "idle", "af_pose" };
	for ( int i = 0; i < 3; i++ ) {
		if ( names[i][0] != '\0' ) {
			const char *file = def.anims.GetString( names[i], "" );
			if ( file[0] != '\0' ) {
				return file;
			}
		}
	}
	return "";
}

/*
================
UpdateGuiParms / AddRenderGui

As in game/Entity.cpp.
================
*/
void UpdateGuiParms( idUserInterface *gui, const idDict &args, int gameTime ) {
	if ( gui == NULL ) {
		return;
	}
	const idKeyValue *kv = args.MatchPrefix( "gui_parm", NULL );
	while ( kv ) {
		gui->SetStateString( kv->GetKey(), kv->GetValue() );
		kv = args.MatchPrefix( "gui_parm", kv );
	}
	gui->SetStateBool( "noninteractive", args.GetBool( "gui_noninteractive" ) );
	gui->StateChanged( gameTime );
}

void AddRenderGui( const char *name, idUserInterface **gui, const idDict &args, int gameTime ) {
	const idKeyValue *kv = args.MatchPrefix( "gui_parm", NULL );
	*gui = uiManager->FindGui( name, true, ( kv != NULL ) );
	UpdateGuiParms( *gui, args, gameTime );
}

/*
================
ParsePreyDeform

Prey's entity deform (its SDK's idEntity::ParseSpawnArgsToRenderEntity and
SetDeformationOnRenderEntity): "deformType", "deformParm1" and "deformParm2" into shaderParms 9-11,
the game's friendlier ranges translated as its SDK does; "scale" then makes it a scale deform,
whatever deformType said. The renderer draws the scale (R_EntityDeformScale); the other types
are kept in the parms for the renderer steps that will draw them.
================
*/
static void ParsePreyDeform( const idDict &args, renderEntity_t &re ) {
	enum { PREY_DEFORM_SCALE = 1, PREY_DEFORM_VERTEXCOLOR = 2, PREY_DEFORM_POD = 16 };
	if ( args.FindKey( "deformType" ) != NULL ) {
		const int type = args.GetInt( "deformType" );
		float parm1 = args.GetFloat( "deformParm1" );
		float parm2 = args.GetFloat( "deformParm2" );
		if ( type == PREY_DEFORM_SCALE ) {
			parm1 = Max( 0.0f, parm1 );
		} else if ( type == PREY_DEFORM_POD ) {
			parm2 = Max( 0.0f, parm2 );
		} else if ( type == PREY_DEFORM_VERTEXCOLOR ) {
			parm1 += 1.0f;		// [0..1] stored as [1..2]
		}
		re.shaderParms[ 9 ] = (float)type;
		re.shaderParms[ 10 ] = parm1;
		re.shaderParms[ 11 ] = parm2;
	}
	if ( args.FindKey( "scale" ) != NULL ) {
		re.shaderParms[ 9 ] = (float)PREY_DEFORM_SCALE;
		re.shaderParms[ 10 ] = args.GetFloat( "scale", "0" );
	}
}

/*
================
PreyScale

The scale an entity's Prey scale deform gives it (1 without one), as Prey's idEntity::GetScale
and IsScaled read it.
================
*/
static float PreyScale( const renderEntity_t &re ) {
	if ( (int)re.shaderParms[ 9 ] != 1 || !( re.shaderParms[ 10 ] > 0.0f ) ) {
		return 1.0f;
	}
	return re.shaderParms[ 10 ];
}

/*
================
SpawnAxis

An entity's orientation from its keys: "rotation", else a yaw "angle". Prey (its SDK's
idGameEdit::ParseSpawnArgsToRenderEntity, which its physics axis also comes from): "angle" -1
points the entity up and -2 down (the editor's buttons), else "pitch", "angle", "roll".
================
*/
idMat3 SpawnAxis( const idDict &args ) {
	idMat3 axis;
	if ( !args.GetMatrix( "rotation", "1 0 0 0 1 0 0 0 1", axis ) ) {
		const float angle = args.GetFloat( "angle" );
		if ( idStr::Icmp( cvarSystem->GetCVarString( "com_title" ), "prey" ) == 0 ) {
			idAngles angles( 0.0f, 0.0f, 0.0f );
			if ( angle == -1.0f ) {
				angles.pitch = -90.0f;
			} else if ( angle == -2.0f ) {
				angles.pitch = 90.0f;
			} else {
				angles.Set( args.GetFloat( "pitch" ), angle, args.GetFloat( "roll" ) );
			}
			return angles.ToMat3();
		}
		if ( angle != 0.0f ) {
			axis = idAngles( 0.0f, angle, 0.0f ).ToMat3();
		} else {
			axis.Identity();
		}
	}
	return axis;
}

/*
================
ParseRenderEntityParms

The non-model half of idGameEdit::ParseSpawnArgsToRenderEntity: placement, skin, shader,
shader parms, shadow flags and GUIs.
================
*/
void ParseRenderEntityParms( const idDict &args, const modelDef_t *def, renderEntity_t &re, counts_t &counts, int gameTime ) {
	const char *temp = args.GetString( "skin" );
	if ( temp[0] != '\0' ) {
		re.customSkin = declManager->FindSkin( temp );
	} else if ( def != NULL && def->skin.Length() ) {
		re.customSkin = declManager->FindSkin( def->skin );
	}
	temp = args.GetString( "shader" );
	if ( temp[0] != '\0' ) {
		re.customShader = declManager->FindMaterial( temp );
	}

	args.GetVector( "origin", "0 0 0", re.origin );
	re.axis = SpawnAxis( args );

	idVec3 color;
	args.GetVector( "_color", "1 1 1", color );
	re.shaderParms[ SHADERPARM_RED ]	= color[0];
	re.shaderParms[ SHADERPARM_GREEN ]	= color[1];
	re.shaderParms[ SHADERPARM_BLUE ]	= color[2];
	re.shaderParms[ 3 ] = args.GetFloat( "shaderParm3", "1" );
	for ( int i = 4; i < MAX_ENTITY_SHADER_PARMS; i++ ) {
		re.shaderParms[ i ] = args.GetFloat( va( "shaderParm%d", i ), "0" );
	}
	if ( idStr::Icmp( cvarSystem->GetCVarString( "com_title" ), "prey" ) == 0 ) {
		ParsePreyDeform( args, re );
	}
	re.noDynamicInteractions = args.GetBool( "noDynamicInteractions" );
	re.noShadow = args.GetBool( "noshadows" );
	re.noSelfShadow = args.GetBool( "noselfshadows" );

	for ( int i = 0; i < MAX_RENDERENTITY_GUI; i++ ) {
		temp = args.GetString( i == 0 ? "gui" : va( "gui%d", i + 1 ) );
		if ( temp[0] != '\0' ) {
			AddRenderGui( temp, &re.gui[i], args, gameTime );
			if ( re.gui[i] != NULL ) {
				counts.guis++;
			}
		}
	}
}

/*
================
FindModel

What idGameEdit::ParseSpawnArgsToRenderEntity resolves a model key to: a model def's mesh,
else a model file or a .proc brush model of that name. NULL when nothing loads (instead of
the default model, which would draw a red box).
================
*/
idRenderModel *FindModel( const char *modelName, modelDef_t &def, bool &haveDef ) {
	haveDef = ParseModelDef( modelName, def, 0 );
	idRenderModel *model = NULL;
	if ( haveDef && def.mesh.Length() ) {
		model = renderModelManager->CheckModel( def.mesh );
	}
	if ( model == NULL ) {
		model = renderModelManager->CheckModel( modelName );
	}
	if ( model != NULL && model->IsDefaultModel() ) {
		model = NULL;
	}
	return model;
}

/*
================
AddModel

One render entity for an entity's model key; for an actor with "def_head", the head too,
placed on the body's head joint as idActor::SetupHead does.
================
*/
/*
================
AFJointTransform

idDeclAF::Finish's joint lookup (idAF's GetJointTransform): the model's joint of that name in frame.
================
*/
bool AFJointTransform( void *model, const idJointMat *frame, const char *jointName, idVec3 &origin, idMat3 &axis ) {
	const int joint = static_cast<idRenderModel *>( model )->GetJointHandle( jointName );
	if ( joint < 0 ) {
		return false;
	}
	origin = frame[joint].ToVec3();
	axis = frame[joint].ToMat3();
	return true;
}

/*
================
AFRestPose

An articulated figure (Doom 3's idAFEntity_*, Prey's hhAFEntity*: ragdolled bodies) as its map
left it. The editor saves each body's world position and angles ("body <name>" "x y z pitch yaw
roll"), idAF::LoadState puts the bodies there, and the game's physics carries on from that pose;
the null game has no physics, so it poses the skeleton from those bodies as idAF does each frame:
- idAF::Load: the model def's "af_pose" animation, frame 0, places the figure's bodies (the
  figure's vectors resolved on that frame, idDeclAF::Finish); LoadBody puts each body at its
  trace model's centre of mass; AddBody keeps each body's offset to its joint; the body on the
  "origin" joint is the base (SetBase), which turns the first child of "origin" by its axis;
- idAF::UpdateAnimation: the render origin and axis follow the base body, and each joint takes
  the axis and/or origin its body gives (in model space; applied as idAnimator::FinishAFPose).
False when the entity saves no body or misses one, or its figure, its af_pose or a joint is missing:
it is then posed as any other MD5 entity.
================
*/
bool AFRestPose( idRenderModel *model, const modelDef_t &def, const idDict &args, idList<jointOverride_t> &overrides,
				 idVec3 &renderOrigin, idMat3 &renderAxis ) {
	if ( args.MatchPrefix( "body ", NULL ) == NULL ) {
		return false;
	}
	idStr afName = args.GetString( "articulatedFigure" );
	afName.StripFileExtension();
	const idDeclAF *af = afName.IsEmpty() ? NULL : static_cast<const idDeclAF *>( declManager->FindType( DECL_AF, afName, false ) );
	const char *afPose = def.anims.GetString( "af_pose" );
	if ( af == NULL || af->bodies.Num() == 0 || af->bodies[0]->jointName != "origin" || afPose[0] == '\0' ) {
		return false;
	}
	const idMD5Joint *md5Joints = model->GetJoints();
	int originChild = -1;
	for ( int j = 1; j < model->NumJoints() && originChild < 0; j++ ) {
		if ( md5Joints[j].parent == &md5Joints[0] ) {
			originChild = j;
		}
	}

	// the af_pose frame, model space with the model def's offset (idAF::Load's ANIM_CreateAnimFrame)
	renderEntity_t poseRe;
	memset( &poseRe, 0, sizeof( poseRe ) );
	if ( !PoseModel( model, afPose, def.offset, poseRe ) ) {
		return false;
	}
	const idJointMat *frame = poseRe.joints;
	af->Finish( AFJointTransform, frame, model );

	struct afJointMod_t {
		int		joint;
		int		parts;
		idVec3	jointBodyOrigin;	// the body relative to its joint, in the joint's space (AddBody)
		idMat3	jointBodyAxis;
		idVec3	bodyOrigin;			// where the map saved the body
		idMat3	bodyAxis;
	};
	idList<afJointMod_t> mods;
	bool haveBase = false;
	idVec3 baseOrigin, baseWorldOrigin;
	idMat3 baseAxis, baseWorldAxis;
	for ( int b = 0; b < af->bodies.Num(); b++ ) {
		const idDeclAF_Body *fb = af->bodies[b];
		const idKeyValue *saved = args.FindKey( va( "body %s", fb->name.c_str() ) );
		if ( saved == NULL ) {
			return false;
		}
		idVec3 worldOrigin;
		idAngles worldAngles;
		if ( sscanf( saved->GetValue(), "%f %f %f %f %f %f", &worldOrigin.x, &worldOrigin.y, &worldOrigin.z,
					 &worldAngles.pitch, &worldAngles.yaw, &worldAngles.roll ) != 6 ) {
			return false;
		}

		// LoadBody: the body on the af_pose frame, moved to its trace model's centre of mass
		idVec3 origin = fb->origin.ToVec3();
		idMat3 axis = fb->angles.ToMat3();
		idBounds bounds( fb->v1.ToVec3(), fb->v2.ToVec3() );
		idTraceModel trm;
		switch ( fb->modelType ) {
			case TRM_BOX:			trm.SetupBox( bounds ); break;
			case TRM_OCTAHEDRON:	trm.SetupOctahedron( bounds ); break;
			case TRM_DODECAHEDRON:	trm.SetupDodecahedron( bounds ); break;
			case TRM_CYLINDER:		trm.SetupCylinder( bounds, fb->numSides ); break;
			case TRM_CONE:
				bounds[0].z -= bounds[1].z;		// the apex at the origin
				bounds[1].z = 0.0f;
				trm.SetupCone( bounds, fb->numSides );
				break;
			case TRM_BONE: {
				axis[2] = fb->v2.ToVec3() - fb->v1.ToVec3();
				const float length = axis[2].Normalize();
				axis[2].NormalVectors( axis[0], axis[1] );
				axis[1] = -axis[1];
				trm.SetupBone( length, fb->width );
				break;
			}
			default:
				return false;
		}
		float mass;
		idVec3 centerOfMass;
		idMat3 inertiaTensor;
		trm.GetMassProperties( 1.0f, mass, centerOfMass, inertiaTensor );
		origin += centerOfMass * axis;

		afJointMod_t m;
		if ( fb->jointName == "origin" ) {
			// SetBase
			haveBase = true;
			baseOrigin = origin;
			baseAxis = axis;
			baseWorldOrigin = worldOrigin;
			baseWorldAxis = worldAngles.ToMat3();
			m.joint = originChild;
			m.parts = OVERRIDE_AXIS;
		} else {
			m.joint = model->GetJointHandle( fb->jointName );
			m.parts = ( fb->jointMod == DECLAF_JOINTMOD_ORIGIN ) ? OVERRIDE_ORIGIN
					: ( fb->jointMod == DECLAF_JOINTMOD_BOTH ) ? OVERRIDE_BOTH : OVERRIDE_AXIS;
		}
		if ( m.joint < 0 ) {
			return false;
		}
		if ( m.joint == 0 ) {
			continue;		// UpdateAnimation leaves the origin joint alone
		}
		const idMat3 jointAxisT = frame[m.joint].ToMat3().Transpose();
		m.jointBodyOrigin = ( origin - frame[m.joint].ToVec3() ) * jointAxisT;
		m.jointBodyAxis = axis * jointAxisT;
		m.bodyOrigin = worldOrigin;
		m.bodyAxis = worldAngles.ToMat3();
		mods.Append( m );
	}
	if ( !haveBase ) {
		return false;
	}

	// UpdateAnimation, term for term
	renderAxis = baseAxis.Transpose() * baseWorldAxis;
	renderOrigin = baseWorldOrigin - baseOrigin * renderAxis;
	const idMat3 renderAxisT = renderAxis.Transpose();
	for ( int i = 0; i < mods.Num(); i++ ) {
		const afJointMod_t &m = mods[i];
		jointOverride_t o;
		o.joint = m.joint;
		o.modelSpace = true;
		o.parts = m.parts;
		o.axis = m.jointBodyAxis.Transpose() * ( m.bodyAxis * renderAxisT );
		o.origin = ( m.bodyOrigin - m.jointBodyOrigin * o.axis - renderOrigin ) * renderAxisT;
		overrides.Append( o );
	}
	return true;
}

void AddModel( idRenderWorld *rw, int entityNum, const idDict &args, const idMaterial *referenceShader, bool quake4, counts_t &counts, int gameTime,
			   renderView_t *remoteView = NULL ) {
	const char *modelName = args.GetString( "model" );
	modelDef_t def;
	bool haveDef = false;
	idRenderModel *model = FindModel( modelName, def, haveDef );
	if ( model == NULL ) {
		counts.missing++;
		return;
	}

	renderEntity_t re;
	memset( &re, 0, sizeof( re ) );
	re.hModel = model;
	ParseRenderEntityParms( args, haveDef ? &def : NULL, re, counts, gameTime );
	re.referenceShader = referenceShader;
	re.entityNum = entityNum;
	re.remoteRenderView = remoteView;

	if ( model->NumJoints() > 0 ) {
		// an actor's visual model sits at its "offsetModel" from the entity origin
		const idVec3 modelOffset = args.GetVector( "offsetModel" );
		re.origin += modelOffset * re.axis;
		idList<jointOverride_t> afPose;
		idVec3 afOrigin;
		idMat3 afAxis;
		if ( haveDef && AFRestPose( model, def, args, afPose, afOrigin, afAxis ) ) {
			// a ragdoll lies as its map saved it, its frame following its base body
			re.origin = afOrigin;
			re.axis = afAxis;
			PoseModel( model, def.anims.GetString( "af_pose" ), def.offset, re, &afPose );
			// the bodies can reach past the reference pose's box
			for ( int j = 0; j < re.numJoints; j++ ) {
				re.bounds.AddPoint( re.joints[j].ToVec3() );
			}
			re.bounds.ExpandSelf( 24.0f );
			counts.ragdolls++;
		} else if ( PoseModel( model, AnimFileFor( args, def ), def.offset, re ) ) {
			counts.posed++;
		} else if ( re.joints != NULL ) {
			counts.bindPose++;
		} else {
			counts.missing++;
			return;
		}
		// Prey's scale deform: the game hands the renderer scaled bounds (its idAnimator::GetBounds,
		// through hhUtils::ScaleBounds, which also moves the box's centre onto the model origin;
		// here scaled about the model origin, as the mesh is)
		const float scale = PreyScale( re );
		re.bounds[0] *= scale;
		re.bounds[1] *= scale;
	} else {
		re.bounds = model->Bounds( &re );
	}
	entityHandles.Append( rw->AddEntityDef( &re ) );
	counts.models++;
	dressedMd5_t *record = NULL;
	if ( re.joints != NULL ) {
		record = &dressedMd5.Alloc();
		record->name = args.GetString( "name" );
		record->classname = args.GetString( "classname" );
		record->model = modelName;
		record->anim = AnimFileFor( args, def );
		record->origin = re.origin;
	}

	// the head, frozen the same way on the body's head joint. Doom 3 (idActor::SetupHead,
	// idAFAttachment::SetBody): "def_head" names the head's model, at "head_joint", on the
	// body's axis, as a fresh entity with only sound keys. Quake 4: "override_head" or
	// "def_head" names an entity def spawned as the head (its "model", skin, colour), at
	// "joint_head", bound with the joint's orientation.
	// Prey (its SDK's idActor::SetupHead): "model_head" names the head's model, at "head_joint"
	// plus "head_offset", on the body's axis, wearing the body's skin.
	const bool prey = idStr::Icmp( cvarSystem->GetCVarString( "com_title" ), "prey" ) == 0;
	const char *headName = quake4 ? args.GetString( "override_head", args.GetString( "def_head" ) )
						 : prey ? args.GetString( "model_head" ) : args.GetString( "def_head" );
	if ( headName[0] == '\0' || re.joints == NULL ) {
		return;
	}
	const char *jointName = args.GetString( quake4 ? "joint_head" : "head_joint" );
	const jointHandle_t joint = model->GetJointHandle( jointName );
	if ( joint < 0 || joint >= re.numJoints ) {
		record->head = va( "%s: no joint '%s' on the body", headName, jointName );
		return;
	}
	idDict headArgs;
	if ( quake4 ) {
		const idDeclEntityDef *headDef = static_cast<const idDeclEntityDef *>( declManager->FindType( DECL_ENTITYDEF, headName, false ) );
		if ( headDef == NULL ) {
			record->head = va( "%s: no such entity def", headName );
			counts.missing++;
			return;
		}
		headArgs = headDef->dict;
		headName = headArgs.GetString( "model" );
	}
	modelDef_t headModelDef;
	bool haveHeadDef = false;
	idRenderModel *headModel = FindModel( headName, headModelDef, haveHeadDef );
	if ( headModel == NULL || headModel->NumJoints() <= 0 ) {
		record->head = va( "head model '%s' did not load as an MD5", headName );
		counts.missing++;
		return;
	}
	renderEntity_t head;
	memset( &head, 0, sizeof( head ) );
	head.hModel = headModel;
	head.entityNum = entityNum;
	// the head entity's own keys (none for Doom 3's): skin, shader, colour, shadow flags
	ParseRenderEntityParms( headArgs, haveHeadDef ? &headModelDef : NULL, head, counts, gameTime );
	// re.origin already carries offsetModel; the joints are model-space
	head.origin = re.origin + re.joints[joint].ToVec3() * re.axis;
	if ( quake4 ) {
		head.axis = re.joints[joint].ToMat3() * re.axis;
	} else {
		// Doom 3 and Prey (idActor::Spawn, SetupHead): the body stands on its "ik_pose" frame
		// (the bind pose without one) when the head is bound to the joint with orientation, so
		// from there the head turns with the joint. A body posed on an anim that turns its neck
		// (Prey's rh_idle_chuck, about 154 degrees) needs that turn, or the head faces away.
		const idMat3 bindAxis = JointAxisOnFrame0( model, def.anims.GetString( "ik_pose", "" ), joint );
		head.axis = bindAxis.Transpose() * re.joints[joint].ToMat3() * re.axis;
	}
	float headScale = 1.0f;
	if ( prey ) {
		// the body's scale deform moves the head joint out with the mesh, and the head wears it too
		// (Prey's idActor::SetupHead)
		headScale = PreyScale( re );
		head.origin = re.origin + ( re.joints[joint].ToVec3() + args.GetVector( "head_offset" ) ) * re.axis * headScale;
		if ( headScale != 1.0f ) {
			head.shaderParms[ 9 ] = 1.0f;
			head.shaderParms[ 10 ] = headScale;
		}
		if ( head.customSkin == NULL ) {
			head.customSkin = re.customSkin;
		}
	}

	// Quake 4 drives the head's listed joints from the body (idAFAttachment::InitCopyJoints /
	// CopyJointsFromBody): "copy_joint*" on the head names a head joint; it takes the body
	// joint of that name ("copy_joint <name>" on the body renames it) parent-relative, or, when
	// the body has "copy_joint_world <name>", in world space
	idList<jointOverride_t> copies;
	if ( quake4 ) {
		const idMD5Joint *bodyJoints = model->GetJoints();
		for ( const idKeyValue *kv = headArgs.MatchPrefix( "copy_joint", NULL ); kv != NULL; kv = headArgs.MatchPrefix( "copy_joint", kv ) ) {
			const char *headJoint = kv->GetValue();
			if ( headJoint[0] == '\0' ) {
				continue;
			}
			const char *bodyJoint = NULL;
			const bool world = args.GetString( va( "copy_joint_world %s", headJoint ), headJoint, &bodyJoint );
			if ( !world ) {
				args.GetString( va( "copy_joint %s", headJoint ), headJoint, &bodyJoint );
			}
			jointOverride_t o;
			o.joint = headModel->GetJointHandle( headJoint );
			const int from = model->GetJointHandle( bodyJoint );
			if ( o.joint < 0 || from < 0 || from >= re.numJoints ) {
				continue;
			}
			o.modelSpace = world;
			const idMat3 fromAxis = re.joints[from].ToMat3();
			const idVec3 fromOrigin = re.joints[from].ToVec3();
			if ( world ) {
				// the body joint in world space, into the head's model space
				const idMat3 headAxisT = head.axis.Transpose();
				o.origin = ( re.origin + fromOrigin * re.axis - head.origin ) * headAxisT;
				o.axis = fromAxis * re.axis * headAxisT;
			} else if ( bodyJoints[from].parent != NULL ) {
				// the body joint relative to its parent (idAnimator::GetJointLocalTransform)
				const int parent = bodyJoints[from].parent - bodyJoints;
				const idMat3 parentAxisT = re.joints[parent].ToMat3().Transpose();
				o.origin = ( fromOrigin - re.joints[parent].ToVec3() ) * parentAxisT;
				o.axis = fromAxis * parentAxisT;
			} else {
				o.origin = fromOrigin;
				o.axis = fromAxis;
			}
			copies.Append( o );
		}
	}
	const bool headPosed = PoseModel( headModel, AnimFileFor( headArgs, headModelDef ), headModelDef.offset, head, &copies );
	head.bounds[0] *= headScale;
	head.bounds[1] *= headScale;
	entityHandles.Append( rw->AddEntityDef( &head ) );
	counts.heads++;
	const idVec3 local = ( head.origin - re.origin ) * re.axis.Transpose();
	record->head = va( "%s (%s) on '%s' at body-local (%s), %s, %d copied joints, bounds (%s)-(%s)", headName, headModel->Name(), jointName,
		local.ToString( 1 ), headPosed ? "posed" : "bind pose", copies.Num(), head.bounds[0].ToString( 0 ), head.bounds[1].ToString( 0 ) );
}

/*
================
AddLight

idGameEdit::ParseSpawnArgsToRenderLight plus what idLight::Spawn adds for drawing (the
precomputed shadow model); returns the light's material for its model's referenceShader.
================
*/
const idMaterial *AddLight( idRenderWorld *rw, const idDict &args, counts_t &counts, int gameTime ) {
	renderLight_t rl;
	memset( &rl, 0, sizeof( rl ) );

	if ( !args.GetVector( "light_origin", "", rl.origin ) ) {
		args.GetVector( "origin", "", rl.origin );
	}
	const bool gotTarget = args.GetVector( "light_target", "", rl.target );
	const bool gotUp = args.GetVector( "light_up", "", rl.up );
	const bool gotRight = args.GetVector( "light_right", "", rl.right );
	args.GetVector( "light_start", "0 0 0", rl.start );
	if ( !args.GetVector( "light_end", "", rl.end ) ) {
		rl.end = rl.target;
	}
	if ( ( gotTarget || gotUp || gotRight ) != ( gotTarget && gotUp && gotRight ) ) {
		common->Printf( "null game: light at (%s) has bad target info\n", rl.origin.ToString( 0 ) );
		return NULL;
	}
	if ( !gotTarget ) {
		rl.pointLight = true;
		args.GetVector( "light_center", "0 0 0", rl.lightCenter );
		if ( !args.GetVector( "light_radius", "300 300 300", rl.lightRadius ) ) {
			float radius;
			args.GetFloat( "light", "300", radius );
			rl.lightRadius[0] = rl.lightRadius[1] = rl.lightRadius[2] = radius;
		}
	}

	idMat3 mat;
	if ( !args.GetMatrix( "light_rotation", "1 0 0 0 1 0 0 0 1", mat ) ) {
		if ( !args.GetMatrix( "rotation", "1 0 0 0 1 0 0 0 1", mat ) ) {
			idAngles angles( 0.0f, idMath::AngleNormalize360( args.GetFloat( "angle", "0" ) ), 0.0f );
			mat = angles.ToMat3();
		}
	}
	mat[0].FixDegenerateNormal();
	mat[1].FixDegenerateNormal();
	mat[2].FixDegenerateNormal();
	rl.axis = mat;

	idVec3 color;
	args.GetVector( "_color", "1 1 1", color );
	rl.shaderParms[ SHADERPARM_RED ]	= color[0];
	rl.shaderParms[ SHADERPARM_GREEN ]	= color[1];
	rl.shaderParms[ SHADERPARM_BLUE ]	= color[2];
	args.GetFloat( "shaderParm3", "1", rl.shaderParms[ SHADERPARM_TIMESCALE ] );
	if ( !args.GetFloat( "shaderParm4", "0", rl.shaderParms[ SHADERPARM_TIMEOFFSET ] ) ) {
		rl.shaderParms[ SHADERPARM_TIMEOFFSET ] = -MS2SEC( gameTime );
	}
	args.GetFloat( "shaderParm5", "0", rl.shaderParms[5] );
	args.GetFloat( "shaderParm6", "0", rl.shaderParms[6] );
	args.GetFloat( "shaderParm7", "0", rl.shaderParms[ SHADERPARM_MODE ] );
	args.GetBool( "noshadows", "0", rl.noShadows );
	args.GetBool( "nospecular", "0", rl.noSpecular );
	args.GetBool( "parallel", "0", rl.parallel );
	rl.shader = declManager->FindMaterial( args.GetString( "texture", "lights/squarelight1" ), false );

	const char *name = args.GetString( "name" );
	if ( name[0] != '\0' ) {
		rl.prelightModel = renderModelManager->CheckModel( va( "_prelight_%s", name ) );
	}

	lightHandles.Append( rw->AddLightDef( &rl ) );
	counts.lights++;
	return rl.shader;
}

/*
===============================================================================

	Moveables on the floor

Doom 3's, Quake 4's and Prey's idMoveable::Spawn (Prey's hhMoveable and hhBarrel build on it)
put a moveable without "nodrop" on the floor on its first frame:
idPhysics_RigidBody::DropToFloorAndRest sweeps its collision model ("clipmodel", else the
visual model, as a trace model) straight down in 128-unit steps until it touches what stops a
moveable and leaves it at rest there; one that starts in solid stays where it is. Maps place
them a few units up and count on that. The null game has no physics, so the dressing does the
sweep once, against the world's collision model, the solid statics and movers, and the
moveables already down (lowest first, so a stack settles in order). idMoveableItem too: Doom 3
and Quake 4 drop it the same way, and Prey's falls under gravity onto the same spot. Not done:
what a bound moveable does ("bind": it follows its master), Prey's mines, spheres and eggs
(their own gravity and hover rules) and gravity zones.

===============================================================================
*/

// what a moveable can land on besides the world
struct dropSolid_t {
	idStr		cmName;			// its collision model: a brush model, a model file, or a moveable's clip model
	idVec3		origin;
	idMat3		axis;
	idBounds	bounds;			// world space, from the visual model of that name
	int			contentMask;	// what of it stops a moveable: the moveable clip mask, or -1 for a moveable (solid all over)
	cmHandle_t	handle;			// 0 until a sweep first passes it (the collision model loads then), -1 = none loads
};

// a moveable waiting for its drop
struct dropper_t {
	int			entity;
	idDict		args;
	idTraceModel trm;
	idMat3		axis;
	float		bottom;			// the lowest point of its clip model at the map origin
	bool		solid;			// the ones dropped after it can land on it
};

// the spawn classes whose Spawn drops the entity: idMoveable and the classes built on it
bool DropsAtSpawn( const char *spawnclass ) {
	static const char * const classes[] = { "idMoveable", "idBarrel", "idExplodingBarrel", "idMoveableItem", "hhMoveable", "hhBarrel" };
	for ( int i = 0; i < (int)( sizeof( classes ) / sizeof( classes[0] ) ); i++ ) {
		if ( idStr::Icmp( spawnclass, classes[i] ) == 0 ) {
			return true;
		}
	}
	return false;
}

// what stops a moveable (idMoveable::Spawn's clip mask, less the actors' CONTENTS_BODY and CONTENTS_CORPSE): MASK_SOLID
// - in Prey CONTENTS_SOLID and its CONTENTS_FORCEFIELD, bit 16 there - and CONTENTS_MOVEABLECLIP
int MoveableClipMask( bool prey ) {
	return CONTENTS_SOLID | CONTENTS_MOVEABLECLIP | ( prey ? PREY_CONTENTS_FORCEFIELD : 0 );
}

// whether a collision model of this name can load here, and its bounds: a model file or brush model the renderer
// knows. Not an MD5, and never a missing one, which the collision manager would convert from the default box.
bool CollisionModelLoads( const char *name, idBounds &bounds ) {
	if ( name[0] == '\0' ) {
		return false;
	}
	idRenderModel *model = renderModelManager->CheckModel( name );
	if ( model == NULL || model->IsDefaultModel() || model->NumJoints() > 0 ) {
		return false;
	}
	bounds = model->Bounds();
	return true;
}

// an entity's clip model name, as idEntity::InitDefaultPhysics and idMoveable::Spawn pick it: "clipmodel", else the
// visual model
const char *ClipModelName( const idDict &args ) {
	const char *name = args.GetString( "clipmodel" );
	return name[0] != '\0' ? name : args.GetString( "model" );
}

// whether the entity is solid to a moveable once spawned, as its class makes it: idStaticEntity::Spawn ("solid"; an
// inline one is never spawned), idMover::Spawn ("solid", on by default), idMoveable::Spawn (solid unless "nonsolid";
// Prey's "walkthrough" makes it a trigger). "noclipmodel" keeps it from having one (idEntity::InitDefaultPhysics), and
// a "mins"/"maxs" or "size" box is left out.
bool SolidAtSpawn( const char *spawnclass, const idDict &args ) {
	if ( args.GetBool( "noclipmodel" ) ) {
		return false;
	}
	if ( args.GetString( "clipmodel" )[0] == '\0' && ( args.FindKey( "mins" ) != NULL || args.FindKey( "size" ) != NULL ) ) {
		return false;
	}
	if ( idStr::Icmp( spawnclass, "idStaticEntity" ) == 0 ) {
		return args.GetBool( "solid" ) && args.GetInt( "inline" ) == 0;
	}
	const int len = idStr::Length( spawnclass );
	if ( len >= 5 && idStr::Icmp( spawnclass + len - 5, "Mover" ) == 0 ) {
		return args.GetBool( "solid", "1" );
	}
	if ( DropsAtSpawn( spawnclass ) ) {
		return !args.GetBool( "nonsolid" ) && !args.GetBool( "walkthrough" );
	}
	return false;
}

void AddDropSolid( idList<dropSolid_t> &solids, const char *cmName, const idVec3 &origin, const idMat3 &axis, int contentMask ) {
	idBounds local;
	if ( !CollisionModelLoads( cmName, local ) ) {
		return;
	}
	dropSolid_t &s = solids.Alloc();
	s.cmName = cmName;
	s.origin = origin;
	s.axis = axis;
	s.bounds.FromTransformedBounds( local, origin, axis );
	s.contentMask = contentMask;
	s.handle = 0;
}

// a solid's collision model, loaded the first time a sweep passes it; false when it has none
bool DropSolidLoaded( dropSolid_t &s ) {
	if ( s.handle == 0 ) {
		// 0 is also what LoadModel returns when nothing loads (the world's handle, never a model of this name)
		s.handle = collisionModelManager->LoadModel( s.cmName, false );
		if ( s.handle == 0 ) {
			s.handle = -1;
		}
	}
	return s.handle > 0;
}

// the trace model's sweep from start to end against the world and every solid along it: the earliest hit
void DropSweep( trace_t &best, const idVec3 &start, const idVec3 &end, const idTraceModel &trm, const idMat3 &axis, int clipMask,
				cmHandle_t world, idList<dropSolid_t> &solids ) {
	collisionModelManager->Translation( &best, start, end, &trm, axis, clipMask, world, vec3_origin, mat3_identity );
	idBounds sweep, atEnd;
	sweep.FromTransformedBounds( trm.bounds, start, axis );
	atEnd.FromTransformedBounds( trm.bounds, end, axis );
	sweep.AddBounds( atEnd );
	sweep.ExpandSelf( CM_BOX_EPSILON );
	for ( int i = 0; i < solids.Num(); i++ ) {
		dropSolid_t &s = solids[i];
		if ( s.handle < 0 || !s.bounds.IntersectsBounds( sweep ) || !DropSolidLoaded( s ) ) {
			continue;
		}
		trace_t tr;
		collisionModelManager->Translation( &tr, start, end, &trm, axis, s.contentMask, s.handle, s.origin, s.axis );
		if ( tr.fraction < best.fraction ) {
			best = tr;
		}
	}
}

// idPhysics_RigidBody::DropToFloorAndRest, run until the moveable rests: true with origin on what it landed on; false
// when it starts in solid (the game leaves it there) or falls out of the world (the game leaves it out there; here it
// stays at its map origin)
bool DropToFloor( idVec3 &origin, const idMat3 &axis, const idTraceModel &trm, int clipMask, cmHandle_t world, idList<dropSolid_t> &solids ) {
	idBounds here;
	here.FromTransformedBounds( trm.bounds, origin, axis );
	if ( collisionModelManager->Contents( origin, &trm, axis, clipMask, world, vec3_origin, mat3_identity ) != 0 ) {
		return false;
	}
	for ( int i = 0; i < solids.Num(); i++ ) {
		dropSolid_t &s = solids[i];
		if ( s.handle >= 0 && s.bounds.IntersectsBounds( here ) && DropSolidLoaded( s )
			 && collisionModelManager->Contents( origin, &trm, axis, s.contentMask, s.handle, s.origin, s.axis ) != 0 ) {
			return false;
		}
	}
	idBounds worldBounds;
	collisionModelManager->GetModelBounds( world, worldBounds );
	worldBounds.ExpandSelf( 128.0f );		// idPhysics_RigidBody::IsOutsideWorld
	idVec3 pos = origin;
	for ( int step = 0; step < 1024; step++ ) {
		trace_t tr;
		DropSweep( tr, pos, pos - idVec3( 0.0f, 0.0f, 128.0f ), trm, axis, clipMask, world, solids );
		if ( tr.fraction < 1.0f ) {
			// the game's next step from here moves 0 and puts it to rest
			origin = tr.endpos;
			return true;
		}
		pos = tr.endpos;
		here.FromTransformedBounds( trm.bounds, pos, axis );
		if ( !worldBounds.IntersectsBounds( here ) ) {
			break;
		}
	}
	return false;
}

// a moveable that drops: its clip model as a trace model (idMoveable::Spawn, with "clipshrink"); a box around the
// visual model when that does not make one (the game stops with an error there)
bool PrepareDrop( dropper_t &d, int entityNum, const idDict &args, const char *spawnclass ) {
	idBounds local;
	const char *clipName = ClipModelName( args );
	if ( !CollisionModelLoads( clipName, local ) || !collisionModelManager->TrmFromModel( clipName, d.trm ) ) {
		modelDef_t def;
		bool haveDef;
		idRenderModel *model = FindModel( args.GetString( "model" ), def, haveDef );
		if ( model == NULL || model->NumJoints() > 0 ) {
			return false;
		}
		d.trm.SetupBox( model->Bounds() );
	}
	const int clipShrink = args.GetInt( "clipshrink" );
	if ( clipShrink != 0 ) {
		d.trm.Shrink( clipShrink * CM_CLIP_EPSILON );
	}
	d.entity = entityNum;
	d.args = args;
	d.axis = SpawnAxis( args );
	idBounds atOrigin;
	atOrigin.FromTransformedBounds( d.trm.bounds, args.GetVector( "origin" ), d.axis );
	d.bottom = atOrigin[0].z;
	d.solid = SolidAtSpawn( spawnclass, args );
	return true;
}

// drops the moveables, lowest first, each onto the world, the solids and the moveables already down; then adds them
void DropMoveables( idRenderWorld *rw, idList<dropper_t> &droppers, idList<dropSolid_t> &solids, bool prey, bool quake4,
					counts_t &counts, int gameTime ) {
	idList<int> order;
	order.SetNum( droppers.Num() );
	for ( int i = 0; i < droppers.Num(); i++ ) {
		int j = i;
		for ( ; j > 0 && droppers[ order[j - 1] ].bottom > droppers[i].bottom; j-- ) {
			order[j] = order[j - 1];
		}
		order[j] = i;
	}
	const cmHandle_t world = collisionModelManager->LoadModel( "worldMap", false );
	const int clipMask = MoveableClipMask( prey );
	for ( int i = 0; i < order.Num(); i++ ) {
		dropper_t &d = droppers[ order[i] ];
		idVec3 origin = d.args.GetVector( "origin" );
		if ( DropToFloor( origin, d.axis, d.trm, clipMask, world, solids ) ) {
			d.args.SetVector( "origin", origin );
			counts.dropped++;
		} else {
			counts.dropStuck++;
		}
		AddModel( rw, d.entity, d.args, NULL, quake4, counts, gameTime );
		if ( d.solid ) {
			AddDropSolid( solids, ClipModelName( d.args ), origin, d.axis, -1 );
		}
	}
}

/*
================
PreyTriggerShowsMesh

Prey's triggers do not hide themselves (hhTrigger): one whose model is a mesh - a model file or a
model def, not its own brush volume, which dmap names after the entity - shows it, like the
organic pod walls (trigger_pod_gack), the gravity switches' shoot targets and the sphere boss's
force-field panels.
================
*/
bool PreyTriggerShowsMesh( const idDict &args ) {
	const char *model = args.GetString( "model" );
	if ( model[0] == '\0' || idStr::Icmp( model, args.GetString( "name" ) ) == 0 ) {
		return false;
	}
	return idStr::FindChar( model, '.' ) >= 0 || declManager->FindType( DECL_MODELDEF, model, false ) != NULL;
}

/*
================
SpawnArgsOf

An entity's spawn args as its game sees them: the map's keys over its entity def's
================
*/
idDict SpawnArgsOf( const idMapEntity *ent ) {
	idDict args = ent->epairs;
	const idDeclEntityDef *def = static_cast<const idDeclEntityDef *>( declManager->FindType( DECL_ENTITYDEF, args.GetString( "classname" ), false ) );
	if ( def != NULL ) {
		args.SetDefaults( &def->dict );
	}
	return args;
}

/*
================
PreyPortalTargets

Prey: the camera target of each game portal (hhPortal) - the entity whose view it shows - as
its game picks them: the portal's "partner" (deprecated) or "buddy" key, else its own
"cameraTarget" (idEntity::Spawn); a buddy that is itself a portal looks back at the portal
naming it (hhPortal::CheckForBuddy), unless that one is a monster portal closing on a delay.
Fills targets (portal name -> target name) and entityIndex (entity name -> map entity index).
================
*/
void PreyPortalTargets( const idMapFile &mapFile, idDict &targets, idDict &entityIndex ) {
	idList<int> portals;
	for ( int i = 1; i < mapFile.GetNumEntities(); i++ ) {
		const idDict args = SpawnArgsOf( mapFile.GetEntity( i ) );
		entityIndex.SetInt( args.GetString( "name" ), i );
		if ( idStr::Icmp( args.GetString( "spawnclass" ), "hhPortal" ) != 0 ) {
			continue;
		}
		portals.Append( i );
		const char *own = args.GetString( "cameraTarget" );
		if ( own[0] != '\0' ) {
			targets.Set( args.GetString( "name" ), own );
		}
	}
	for ( int k = 0; k < portals.Num(); k++ ) {
		const idDict args = SpawnArgsOf( mapFile.GetEntity( portals[k] ) );
		const char *name = args.GetString( "name" );
		const char *buddyName = args.FindKey( "partner" ) != NULL ? args.GetString( "partner" ) : args.GetString( "buddy" );
		const int buddyIndex = buddyName[0] != '\0' ? entityIndex.GetInt( buddyName, "-1" ) : -1;
		if ( buddyIndex < 0 ) {
			continue;		// as CheckForBuddy: the portal keeps its own cameraTarget, if any
		}
		const idDict buddy = SpawnArgsOf( mapFile.GetEntity( buddyIndex ) );
		if ( idStr::Icmp( buddy.GetString( "spawnclass" ), "hhPortal" ) == 0 ) {
			if ( buddy.FindKey( "buddy" ) != NULL ) {
				// a map error Prey's game stops on
				common->Printf( "null game: portals '%s' and '%s' both name a \"buddy\"\n", name, buddyName );
				continue;
			}
			if ( !args.GetBool( "monsterportal" ) || args.GetFloat( "closeDelay" ) == 0.0f ) {
				targets.Set( buddyName, name );
			}
		}
		targets.Set( name, buddyName );
	}
}

/*
================
PreyPortalView

The view a Prey game portal shows (idEntity::Present: its camera target's GetRenderView - the
target's origin and axis, a 120 degree field of view), kept as long as the dressing stands;
NULL when the portal names no target, or one that is not in the map (it then shows nothing).
================
*/
renderView_t *PreyPortalView( const idMapFile &mapFile, const char *name, const idDict &targets, const idDict &entityIndex,
							  counts_t &counts, int gameTime ) {
	const char *targetName = targets.GetString( name );
	const int index = targetName[0] != '\0' ? entityIndex.GetInt( targetName, "-1" ) : -1;
	if ( index < 0 ) {
		if ( targetName[0] != '\0' ) {
			common->Printf( "null game: portal '%s' shows nothing: its camera target '%s' is not in the map\n", name, targetName );
		}
		counts.portalBlind++;
		return NULL;
	}
	const idDict target = SpawnArgsOf( mapFile.GetEntity( index ) );
	renderView_t *view = new renderView_t;
	memset( view, 0, sizeof( *view ) );
	view->vieworg = target.GetVector( "origin" );
	view->viewaxis = SpawnAxis( target );
	view->fov_x = 120.0f;
	view->fov_y = 120.0f;
	view->time = gameTime;
	remoteViews.Append( view );
	counts.portalViews++;
	return view;
}

/*
================
PreyBeamSplinePoint

A point on a beam's spline, alpha in control points (0 = the first): Catmull-Rom through the
points, straight between two that are within 4 units of each other (Prey's beam splines)
================
*/
idVec3 PreyBeamSplinePoint( const idVec3 *p, int count, float alpha ) {
	const int i2 = (int)alpha;
	const int i1 = ( i2 == 0 ) ? i2 : i2 - 1;
	const int i3 = i2 + 1;
	const int i4 = ( i3 == count - 1 ) ? i3 : i3 + 1;
	const float t = alpha - i2;
	if ( ( p[i3] - p[i2] ).LengthSqr() <= 16.0f ) {
		return p[i2] + ( p[i3] - p[i2] ) * t;
	}
	const float t2 = t * t;
	const float t3 = t2 * t;
	return 0.5f * ( ( -p[i1] + 3.0f * p[i2] - 3.0f * p[i3] + p[i4] ) * t3
				  + ( 2.0f * p[i1] - 5.0f * p[i2] + 4.0f * p[i3] - p[i4] ) * t2
				  + ( -p[i1] + p[i3] ) * t + 2.0f * p[i2] );
}

/*
================
PreyBeamNodes

One tic of a Prey beam, as its game runs it (hhBeamSystem::Think): every beam's decl commands,
in world space - a straight spline to the target, its control points pushed by fixed offsets
(world axes) and sine waves of the time (the beam's axes), read off as the nodes, or the nodes
straight to the target, then the electric jitter on all but the end nodes (world axes) - and the
nodes into the entity's space. Writes numBeams x numNodes nodes; bounds gets them, padded by
the thickness and end quads.
================
*/
void PreyBeamNodes( preyBeam_t &beam, int gameTime, idVec3 *out, idBounds &bounds ) {
	const idDeclBeam *decl = beam.decl;
	const int numNodes = decl->numNodes;
	const float t = ( gameTime - beam.beamTime ) * 0.01f;	// the game's sine clock (its phase and offset scales are 1)
	bounds.Clear();
	for ( int b = 0; b < decl->numBeams; b++ ) {
		const beamDef_t &def = decl->beams[b];
		idVec3 *node = &out[b * numNodes];
		idVec3 spline[BEAM_SPLINE_CONTROLS + BEAM_SPLINE_EXTRA];
		for ( int i = 0; i < BEAM_SPLINE_CONTROLS + BEAM_SPLINE_EXTRA; i++ ) {
			spline[i] = beam.origin;
		}
		for ( int i = 0; i < numNodes; i++ ) {
			node[i] = beam.origin;
		}
		for ( int c = 0; c < def.commands.Num(); c++ ) {
			const beamCommand_t &cmd = def.commands[c];
			const int k = idMath::ClampInt( 0, BEAM_SPLINE_CONTROLS - 1, cmd.index );
			switch ( cmd.type ) {
			case BEAMCMD_SPLINE_LINEAR_TO_TARGET:
			case BEAMCMD_SPLINE_ARC_TO_TARGET:		// the arc bends toward a vector only the game sets: straight here
				for ( int i = 0; i < BEAM_SPLINE_CONTROLS; i++ ) {
					spline[i] = beam.origin + ( beam.target - beam.origin ) * ( (float)i / ( BEAM_SPLINE_CONTROLS - 1 ) );
				}
				break;
			case BEAMCMD_SPLINE_ADD:
				spline[k] += cmd.offset;
				break;
			case BEAMCMD_SPLINE_ADD_SIN: {				// the game's SplineAddSin: the sine at the phase itself
				const idVec3 wave( cmd.offset.x * idMath::Sin( cmd.phase.x ), cmd.offset.y * idMath::Sin( cmd.phase.y ),
								   cmd.offset.z * idMath::Sin( cmd.phase.z ) );
				spline[k] += wave * beam.axis;
				break;
			}
			case BEAMCMD_SPLINE_ADD_SIN_TIME:
			case BEAMCMD_SPLINE_ADD_SIN_TIME_SCALED: {
				const idVec3 wave( cmd.offset.x * idMath::Sin( cmd.phase.x * t ), cmd.offset.y * idMath::Sin( cmd.phase.y * t ),
								   cmd.offset.z * idMath::Sin( cmd.phase.z * t ) );
				spline[k] += wave * beam.axis;
				break;
			}
			case BEAMCMD_CONVERT_SPLINE_TO_NODES: {
				for ( int i = 0; i < BEAM_SPLINE_EXTRA; i++ ) {
					spline[BEAM_SPLINE_CONTROLS + i] = spline[BEAM_SPLINE_CONTROLS - 1];
				}
				const float step = (float)BEAM_SPLINE_CONTROLS / numNodes;
				for ( int i = 0; i < numNodes; i++ ) {
					node[i] = PreyBeamSplinePoint( spline, BEAM_SPLINE_CONTROLS + BEAM_SPLINE_EXTRA, i * step );
				}
				break;
			}
			case BEAMCMD_NODE_LINEAR_TO_TARGET:
				for ( int i = 0; i < numNodes; i++ ) {
					node[i] = beam.origin + ( beam.target - beam.origin ) * ( (float)i / ( numNodes - 1 ) );
				}
				break;
			case BEAMCMD_NODE_ELECTRIC:
				for ( int i = 1; i < numNodes - 1; i++ ) {
					node[i].x += beam.random.CRandomFloat() * cmd.offset.x;
					node[i].y += beam.random.CRandomFloat() * cmd.offset.y;
					node[i].z += beam.random.CRandomFloat() * cmd.offset.z;
				}
				break;
			}
		}
		float pad = def.thickness * 0.5f;
		for ( int e = 0; e < 2; e++ ) {
			if ( def.quadMaterial[e] != NULL ) {
				pad = Max( pad, def.quadSize[e] * 0.5f );
			}
		}
		for ( int i = 0; i < numNodes; i++ ) {
			node[i] = ( node[i] - beam.origin ) * beam.axis.Transpose();		// into the entity's space
			bounds.AddBounds( idBounds( node[i] ).Expand( pad ) );
		}
	}
}

/*
================
AddPreyBeam

A Prey beam that is on at spawn (hhBeamSystem: not "start_off"): its decl from the model key, its
target the first "target" entity's origin, else (or with "rigidBeamLength") "lengthBeam" along
its own axis. A beam bound with "bindOrientated" keeps its own axis; any other turns X toward the
target, as its game sets it. Think moves it from then on.
================
*/
void AddPreyBeam( idRenderWorld *rw, int entityNum, const idDict &args, const idMapFile &mapFile, const idDict &entityIndex,
				  counts_t &counts, int gameTime ) {
	idStr declName = args.GetString( "model" );
	declName.StripFileExtension();
	const idDeclBeam *decl = static_cast<const idDeclBeam *>( declManager->FindType( DECL_BEAM, declName.c_str(), false ) );
	idRenderModel *model = renderModelManager->FindModel( args.GetString( "model" ) );
	if ( decl == NULL || model == NULL || decl->numBeams < 1 ) {
		counts.missing++;
		return;
	}

	preyBeam_t &beam = preyBeams.Alloc();
	memset( &beam.re, 0, sizeof( beam.re ) );
	beam.decl = decl;
	beam.origin = args.GetVector( "origin" );
	const idMat3 spawnAxis = SpawnAxis( args );
	const char *targetName = args.GetString( "target" );
	const int targetIndex = targetName[0] != '\0' ? entityIndex.GetInt( targetName, "-1" ) : -1;
	if ( targetIndex >= 0 && !args.GetBool( "rigidBeamLength" ) ) {
		beam.target = SpawnArgsOf( mapFile.GetEntity( targetIndex ) ).GetVector( "origin" );
	} else {
		beam.target = beam.origin + spawnAxis[0] * args.GetFloat( "lengthBeam" );
	}
	idVec3 dir = beam.target - beam.origin;
	if ( ( args.FindKey( "bind" ) != NULL && args.GetBool( "bindOrientated" ) ) || dir.Normalize() <= 0.0f ) {
		beam.axis = spawnAxis;
	} else {
		beam.axis = dir.ToMat3();
	}
	beam.random.SetSeed( gameTime + entityNum );
	beam.beamTime = gameTime + beam.random.RandomInt( 5000 );

	ParseRenderEntityParms( args, NULL, beam.re, counts, gameTime );
	beam.re.hModel = model;
	beam.re.origin = beam.origin;
	beam.re.axis = beam.axis;
	beam.re.entityNum = entityNum;
	beam.re.bounds = idBounds( vec3_origin ).Expand( 16.0f );
	beam.handle = rw->AddEntityDef( &beam.re );
	entityHandles.Append( beam.handle );
	counts.beams++;
}

}	// anonymous namespace

/*
================
NullGameDressing::EntityFilteredOut
================
*/
bool NullGameDressing::EntityFilteredOut( const idDict &spawnArgs, const char *entityFilter ) {
	return entityFilter != NULL && entityFilter[0] != '\0' && spawnArgs.MatchPrefix( "filter_" ) != NULL
		&& !spawnArgs.GetBool( va( "filter_%s", entityFilter ) );
}

/*
================
NullGameDressing::Spawn
================
*/
void NullGameDressing::Spawn( const idMapFile &mapFile, idRenderWorld *rw, int gameTime, const char *entityFilter ) {
	Clear( NULL );
	if ( rw == NULL || nullgame_dressing.GetInteger() <= 0 || mapFile.GetNumEntities() == 0 ) {
		return;
	}
	// 2: include what the scripts reveal later - with no scripts, it never would be
	const bool revealHidden = nullgame_dressing.GetInteger() >= 2;

	counts_t counts;
	memset( &counts, 0, sizeof( counts ) );
	// a game library cannot ask GameTitle; the resolved title is in com_title
	const bool quake4 = idStr::Icmp( cvarSystem->GetCVarString( "com_title" ), "quake4" ) == 0;
	const bool prey = idStr::Icmp( cvarSystem->GetCVarString( "com_title" ), "prey" ) == 0;
	const bool inlineAllStatics = mapFile.GetEntity( 0 )->epairs.GetBool( "inlineAllStatics" );
	idList<dropper_t> droppers;		// moveables that fall at spawn
	idList<dropSolid_t> solids;		// what they can land on besides the world
	idDict portalTargets, entityIndex;	// Prey's game portals: whose view each shows
	if ( prey ) {
		PreyPortalTargets( mapFile, portalTargets, entityIndex );
	}

	for ( int i = 1; i < mapFile.GetNumEntities(); i++ ) {		// 0 is worldspawn
		// the spawn args the game sees: the map's keys over the entity def's
		idDict args = mapFile.GetEntity( i )->epairs;
		const char *classname = args.GetString( "classname" );
		const idDeclEntityDef *def = static_cast<const idDeclEntityDef *>( declManager->FindType( DECL_ENTITYDEF, classname, false ) );
		if ( def != NULL ) {
			args.SetDefaults( &def->dict );
		}
		const char *spawnclass = args.GetString( "spawnclass" );

		// another of the levels this .map holds (Quake 4's entity filter)
		if ( EntityFilteredOut( args, entityFilter ) ) {
			continue;
		}
		// what does not show when it spawns: hidden until triggered (idEntity::Spawn), AI
		// waiting for a cinematic, a trigger or a teleport (each title's idAI::Spawn),
		// switched off, triggers, statics dmap merged into the world (idStaticEntity::Spawn)
		if ( revealHidden ) {
			// keep only the rules below that are not about being hidden at spawn
		} else if ( args.GetBool( "hide" ) ) {
			continue;
		} else if ( quake4 ) {
			// Quake 4's actors: idAI and Raven's rvAI* / rvMonster* classes; any trigger_anim hides
			const bool isAI = idStr::Icmpn( spawnclass, "idAI", 4 ) == 0 || idStr::Icmpn( spawnclass, "rvAI", 4 ) == 0
							|| idStr::Icmpn( spawnclass, "rvMonster", 9 ) == 0;
			if ( isAI && args.FindKey( "trigger_anim" ) != NULL ) {
				continue;
			}
		} else if ( idStr::Icmpn( spawnclass, "idAI", 4 ) == 0
					&& ( args.GetInt( "num_cinematics" ) || args.GetBool( "hide" ) || args.GetBool( "teleport" ) || args.GetBool( "trigger_anim" ) ) ) {
			continue;
		}
		// Quake 4 keeps func_group in its .map; dmap merged its brushes into the world
		if ( idStr::Icmp( classname, "func_group" ) == 0 ) {
			continue;
		}
		// Prey: the null game's view is never in spirit walk, so what only the spirit sees stays
		// hidden ("onlyInvisibleInSpirit" things show, as they do outside it)
		if ( prey && args.GetBool( "onlyVisibleInSpirit" ) ) {
			continue;
		}
		// Prey: a game portal that does not start open is hidden until triggered (hhPortal::Spawn)
		const bool preyPortal = prey && idStr::Icmp( spawnclass, "hhPortal" ) == 0;
		if ( preyPortal && !revealHidden && !args.GetBool( "startActive" ) ) {
			continue;
		}
		// Prey: classes whose Spawn ends in an unconditional Hide() (SDK) - Talon's perch spots and Talon himself,
		// the game-drawn sun corona, track movers, debris spawners, hands; their models are editor markers or
		// shown only when the game calls for them
		if ( prey && !revealHidden ) {
			static const char *hiddenAtSpawn[] = {
				"hhTalonTarget", "hhTalon", "hhSunCorona", "hhTrackMover", "hhDebrisSpawner", "hhHand"
			};
			bool hidden = false;
			for ( int h = 0; h < (int)( sizeof( hiddenAtSpawn ) / sizeof( hiddenAtSpawn[0] ) ) && !hidden; h++ ) {
				hidden = idStr::Icmp( spawnclass, hiddenAtSpawn[h] ) == 0;
			}
			if ( hidden ) {
				continue;
			}
		}
		if ( ( idStr::Icmpn( spawnclass, "idTrigger", 9 ) == 0 || idStr::Icmpn( classname, "trigger_", 8 ) == 0 )
			 && !( prey && PreyTriggerShowsMesh( args ) ) ) {
			continue;
		}
		if ( idStr::Icmp( spawnclass, "idPlayerStart" ) == 0 || idStr::Icmpn( classname, "info_player_", 12 ) == 0 ) {
			continue;
		}
		if ( idStr::Icmp( spawnclass, "idStaticEntity" ) == 0 && ( args.GetBool( "inline" ) || inlineAllStatics ) ) {
			// Prey: "inline" "1" keeps the static's own .proc model, which the game draws as a
			// world render entity (its SDK's hhGameLocal::InhibitEntitySpawn); other values were
			// merged into the world by dmap
			if ( !( prey && args.GetInt( "inline" ) == 1 && !args.GetBool( "neverInline" ) ) ) {
				continue;
			}
		}

		const idMaterial *lightShader = NULL;
		const bool isLight = idStr::Icmp( spawnclass, "idLight" ) == 0 || idStr::Icmp( classname, "light" ) == 0;
		const bool startOff = args.GetBool( "start_off" ) && !revealHidden;
		if ( isLight && !startOff ) {
			lightShader = AddLight( rw, args, counts, gameTime );
		}
		if ( !isLight && startOff ) {		// emitters, smoke
			continue;
		}
		if ( prey && idStr::Icmp( spawnclass, "hhBeamSystem" ) == 0 ) {
			AddPreyBeam( rw, i, args, mapFile, entityIndex, counts, gameTime );
			continue;
		}
		if ( args.GetString( "model" )[0] != '\0' ) {
			// a moveable that falls at spawn: added below, once all it can land on is known
			dropper_t drop;
			if ( !isLight && DropsAtSpawn( spawnclass ) && !args.GetBool( "nodrop" ) && args.FindKey( "bind" ) == NULL
				 && PrepareDrop( drop, i, args, spawnclass ) ) {
				droppers.Append( drop );
				continue;
			}
			renderView_t *remoteView = preyPortal
				? PreyPortalView( mapFile, args.GetString( "name" ), portalTargets, entityIndex, counts, gameTime ) : NULL;
			AddModel( rw, i, args, lightShader, quake4, counts, gameTime, remoteView );
			if ( SolidAtSpawn( spawnclass, args ) ) {
				AddDropSolid( solids, ClipModelName( args ), args.GetVector( "origin" ), SpawnAxis( args ),
							  DropsAtSpawn( spawnclass ) ? -1 : MoveableClipMask( prey ) );
			}
		}
	}
	if ( droppers.Num() > 0 ) {
		DropMoveables( rw, droppers, solids, prey, quake4, counts, gameTime );
		common->Printf( "null game: %d moveables put on the floor as their spawn does, %d left at their map origin (in solid, or nothing under them)\n",
			counts.dropped, counts.dropStuck );
	}

	common->Printf( "null game: dressed the map with %d lights, %d models (%d MD5 on an animation frame, %d ragdolls in their saved pose, %d in bind pose, %d heads), %d GUIs; %d model keys found nothing to load\n",
		counts.lights, counts.models + counts.heads, counts.posed, counts.ragdolls, counts.bindPose, counts.heads, counts.guis, counts.missing );
	if ( counts.beams > 0 ) {
		common->Printf( "null game: %d beams on\n", counts.beams );
		Think( rw, gameTime );
	}
	if ( counts.portalViews + counts.portalBlind > 0 ) {
		common->Printf( "null game: %d game portals show their camera target's view, %d show nothing (no target, or one not in the map)\n",
			counts.portalViews, counts.portalBlind );
	}
}

/*
================
NullGameDressing::Clear
================
*/
void NullGameDressing::Clear( idRenderWorld *rw ) {
	if ( rw != NULL ) {
		for ( int i = 0; i < entityHandles.Num(); i++ ) {
			rw->FreeEntityDef( entityHandles[i] );
		}
		for ( int i = 0; i < lightHandles.Num(); i++ ) {
			rw->FreeLightDef( lightHandles[i] );
		}
	}
	entityHandles.Clear();
	lightHandles.Clear();
	for ( int i = 0; i < remoteViews.Num(); i++ ) {		// after the entities pointing at them
		delete remoteViews[i];
	}
	remoteViews.Clear();
	preyBeams.Clear();									// their entities went with entityHandles
	for ( int i = 0; i < jointFrames.Num(); i++ ) {
		Mem_Free16( jointFrames[i] );
	}
	jointFrames.Clear();
	dressedMd5.Clear();
}

/*
================
NullGameDressing::List

The listDressing command: every MD5 entity the dressing placed, the animation it is frozen
on, and its head - where it sits relative to the body, or why there is none.
================
*/
void NullGameDressing::List( void ) {
	for ( int i = 0; i < dressedMd5.Num(); i++ ) {
		const dressedMd5_t &d = dressedMd5[i];
		common->Printf( "%s (%s) model %s, %s, at (%s)\n", d.name.c_str(), d.classname.c_str(), d.model.c_str(),
			d.anim.Length() ? d.anim.c_str() : "bind pose", d.origin.ToString( 0 ) );
		if ( d.head.Length() ) {
			common->Printf( "    head %s\n", d.head.c_str() );
		}
	}
	common->Printf( "%d MD5 entities, %d entities and %d lights dressed\n", dressedMd5.Num(), entityHandles.Num(), lightHandles.Num() );
}

/*
================
NullGameDressing::Think
================
*/
void NullGameDressing::Think( idRenderWorld *rw, int gameTime ) {
	if ( rw == NULL ) {
		return;
	}
	idVec3 nodes[BEAM_MAX_BEAMS * BEAM_MAX_NODES];
	for ( int i = 0; i < preyBeams.Num(); i++ ) {
		preyBeam_t &beam = preyBeams[i];
		idBounds bounds;
		PreyBeamNodes( beam, gameTime, nodes, bounds );
		rw->SetPreyBeamNodes( beam.handle, nodes, beam.decl->numBeams * beam.decl->numNodes );
		beam.re.bounds = bounds;
		rw->UpdateEntityDef( beam.handle, &beam.re );
	}
}
