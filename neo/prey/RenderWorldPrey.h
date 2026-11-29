/*
===========================================================================
Doom 3 GPL Source Code (see ArbProgram.h for license header)
===========================================================================
*/

// DUDE: the Prey game library's render world (docs/prey-port.md 3.10, P5.3). Prey's render
// entities carry more than Doom 3's - a beam decl and its nodes, visibility in or out of spirit
// walk, a low-quality skip flag, a precomputed eye distance, a 13th shader parm - its lights a
// low-quality skip flag, its views whether they see the spirit-only entities, and its GUI traces
// the fraction along the trace. These are their own types here, which a facade converts to the
// engine's; Doom 3's renderEntity_t / renderLight_t / renderView_t, which dhewm3 game libraries
// compile against, stay as they are. The world itself is Doom 3's interface with Prey's
// signatures and its additions: game portals and the areas sound reaches through them.
//
// Written from Prey's game code (the names it uses) and the engine's own render world.

#ifndef __RENDERWORLDPREY_H__
#define __RENDERWORLDPREY_H__

#include "renderer/RenderWorld.h"
#include "renderer/Model.h"

class idDeclBeam;
class idMapFile;
class idDeclParticle;

// Prey has 13 entity and global shader parms where Doom 3 has 12. No Prey material reads the 13th
// (parm12 / global12); the game fills it from "shaderParm12" spawn args.
const int MAX_ENTITY_SHADER_PARMS_PREY	= 13;
const int MAX_GLOBAL_SHADER_PARMS_PREY	= 13;

// Prey's shader parms past Doom 3's
const int SHADERPARM_MISC					= 6;
const int SHADERPARM_ANY_DEFORM				= 9;	// the entity's deform (DEFORMTYPE_*), read by the renderer
const int SHADERPARM_ANY_DEFORM_PARM1		= 10;
const int SHADERPARM_ANY_DEFORM_PARM2		= 11;
const int SHADERPARM_DISTANCE				= 12;

// the entity deforms the game puts in SHADERPARM_ANY_DEFORM (renderer/tr_preydeform.cpp)
enum {
	DEFORMTYPE_NONE = 0,
	DEFORMTYPE_SCALE,
	DEFORMTYPE_VERTEXCOLOR,
	DEFORMTYPE_SPHERE,
	DEFORMTYPE_RIPPLE,
	DEFORMTYPE_PLANTSWAYX,
	DEFORMTYPE_PLANTSWAYY,
	DEFORMTYPE_FLATTEN,
	DEFORMTYPE_VIBRATE,
	DEFORMTYPE_SQUISH,
	DEFORMTYPE_TURBULENT,
	DEFORMTYPE_RAYS,
	DEFORMTYPE_ALPHAGLOW,
	DEFORMTYPE_FATTEN,
	DEFORMTYPE_RIPPLECENTER,
	DEFORMTYPE_MELT,
	DEFORMTYPE_POD,
	DEFORMTYPE_DEATHEFFECT,
	DEFORMTYPE_WINDBLAST,
	DEFORMTYPE_PINCHPOINT,
	DEFORMTYPE_PORTAL
};

// a beam system's nodes, one array per beam (idRenderWorld::SetPreyBeamNodes)
const int MAX_BEAM_NODES_PREY				= 32;
typedef struct beamNodesPrey_s {
	idVec3						nodes[MAX_BEAM_NODES_PREY];
} beamNodesPrey_t;

// Prey's fourth portal attribute: portals sound does not pass. The engine floods the same bit
// for Quake 4's gravity zones (PS_BLOCK_GRAVITY), so it is that bit.
const int NUM_PORTAL_ATTRIBUTES_PREY		= 4;
const int PS_BLOCK_SOUND_PREY				= PS_BLOCK_GRAVITY;
const int PS_BLOCK_ALL_PREY					= ( 1 << NUM_PORTAL_ATTRIBUTES_PREY ) - 1;

struct renderEntityPrey_s;
struct renderViewPrey_s;
typedef bool ( *deferredEntityCallbackPrey_t )( struct renderEntityPrey_s *, const struct renderViewPrey_s * );

typedef struct renderEntityPrey_s {
	idRenderModel *				hModel;					// NULL only with a callback
	int							entityNum;
	int							bodyId;
	idBounds					bounds;					// for deferred models and MD5s
	deferredEntityCallbackPrey_t	callback;			// creates the model when it is first seen
	void *						callbackData;
	int							suppressSurfaceInViewID;
	int							suppressShadowInViewID;
	int							suppressShadowInLightID;
	int							allowSurfaceInViewID;
	idVec3						origin;
	idMat3						axis;
	const idMaterial *			customShader;
	const idMaterial *			referenceShader;
	const idDeclSkin *			customSkin;
	class idSoundEmitterPrey *	referenceSound;
	float						shaderParms[MAX_ENTITY_SHADER_PARMS_PREY];
	class idUserInterface *		gui[MAX_RENDERENTITY_GUI];
	struct renderViewPrey_s *	remoteRenderView;
	int							numJoints;
	idJointMat *				joints;
	float						modelDepthHack;
	const idDeclBeam *			declBeam;				// a beam system's decl (its model is the beam model)
	beamNodesPrey_t *			beamNodes;				// one node array per beam of declBeam
	bool						notInRenderDemos;		// left out of render demos
	bool						weaponDepthHack;
	bool						forceUpdate;
	bool						noSelfShadow;
	bool						noShadow;
	bool						noDynamicInteractions;
	bool						onlyVisibleInSpirit;	// drawn only in views that see spirit entities
	bool						onlyInvisibleInSpirit;	// hidden in those views
	bool						lowSkippable;			// may be left out at low quality
	float						eyeDistance;			// distance to the eye, the game's own
	int							timeGroup;
} renderEntityPrey_t;

typedef struct renderLightPrey_s {
	idMat3						axis;
	idVec3						origin;
	int							suppressLightInViewID;
	int							allowLightInViewID;
	bool						noShadows;
	bool						noSpecular;
	bool						lowSkippable;			// may be left out at low quality
	bool						pointLight;
	bool						parallel;
	idVec3						lightRadius;
	idVec3						lightCenter;
	idVec3						target;
	idVec3						right;
	idVec3						up;
	idVec3						start;
	idVec3						end;
	idRenderModel *				prelightModel;
	int							lightId;
	const idMaterial *			shader;
	float						shaderParms[MAX_ENTITY_SHADER_PARMS_PREY];
	class idSoundEmitterPrey *	referenceSound;
} renderLightPrey_t;

typedef struct renderViewPrey_s {
	int							viewID;
	int							x, y, width, height;
	float						fov_x, fov_y;
	idVec3						vieworg;
	idMat3						viewaxis;
	bool						cramZNear;
	bool						forceUpdate;
	bool						viewSpiritEntities;		// sees the onlyVisibleInSpirit entities, not the onlyInvisible ones
	int							time;
	float						shaderParms[MAX_GLOBAL_SHADER_PARMS_PREY];
	const idMaterial *			globalMaterial;
} renderViewPrey_t;

// GuiTrace's result
typedef struct {
	float						x, y;					// 0..1 where the trace hit a GUI, -1 otherwise
	float						frac;					// fraction of the trace before the hit
	int							guiId;					// which of the entity's GUIs (0..2)
} guiPointPrey_t;

typedef struct modelTracePrey_s {
	float						fraction;
	idVec3						point;
	idVec3						normal;
	const idMaterial *			material;
	const renderEntityPrey_t *	entity;
	int							jointNumber;
} modelTracePrey_t;

// the engine's own render entity and view, by names the Prey game code can use (its renderEntity_t
// and renderView_t are the Prey ones): particleGen_t and the model calls below take these
typedef renderEntity_t renderEntityEngine_t;
typedef renderView_t renderViewEngine_t;

// a Prey view as the engine's (its 13th global parm, which no material reads, left out)
ID_INLINE void R_RenderViewPreyToEngine( const renderViewPrey_t &src, renderView_t &dst ) {
	memset( &dst, 0, sizeof( dst ) );
	dst.viewID = src.viewID;
	dst.x = src.x;
	dst.y = src.y;
	dst.width = src.width;
	dst.height = src.height;
	dst.fov_x = src.fov_x;
	dst.fov_y = src.fov_y;
	dst.vieworg = src.vieworg;
	dst.viewaxis = src.viewaxis;
	dst.cramZNear = src.cramZNear;
	dst.forceUpdate = src.forceUpdate;
	dst.time = src.time;
	memcpy( dst.shaderParms, src.shaderParms, sizeof( dst.shaderParms ) );
	dst.globalMaterial = src.globalMaterial;
}

// a Prey render entity as the engine's, for the engine calls the game makes with it directly
// (model bounds and instances, particle stages). The emitter is the engine's business: left out.
ID_INLINE void R_RenderEntityPreyToEngine( const renderEntityPrey_t &src, renderEntity_t &dst ) {
	memset( &dst, 0, sizeof( dst ) );
	dst.hModel = src.hModel;
	dst.entityNum = src.entityNum;
	dst.bodyId = src.bodyId;
	dst.bounds = src.bounds;
	dst.callbackData = src.callbackData;
	dst.suppressSurfaceInViewID = src.suppressSurfaceInViewID;
	dst.suppressShadowInViewID = src.suppressShadowInViewID;
	dst.suppressShadowInLightID = src.suppressShadowInLightID;
	dst.allowSurfaceInViewID = src.allowSurfaceInViewID;
	dst.origin = src.origin;
	dst.axis = src.axis;
	dst.customShader = src.customShader;
	dst.referenceShader = src.referenceShader;
	dst.customSkin = src.customSkin;
	memcpy( dst.shaderParms, src.shaderParms, sizeof( dst.shaderParms ) );	// the first 12: no material reads parm12
	for ( int i = 0; i < MAX_RENDERENTITY_GUI; i++ ) {
		dst.gui[i] = src.gui[i];
	}
	dst.numJoints = src.numJoints;
	dst.joints = src.joints;
	dst.modelDepthHack = src.modelDepthHack;
	dst.noSelfShadow = src.noSelfShadow;
	dst.noShadow = src.noShadow;
	dst.noDynamicInteractions = src.noDynamicInteractions;
	dst.weaponDepthHack = src.weaponDepthHack;
	dst.forceUpdate = src.forceUpdate;
	dst.timeGroup = src.timeGroup;
}

// a model's bounds for a Prey render entity (dynamic models size themselves from it)
ID_INLINE idBounds R_ModelBoundsPrey( const idRenderModel *model, const renderEntityPrey_t *re ) {
	if ( re == NULL ) {
		return model->Bounds( NULL );
	}
	renderEntity_t engineEntity;
	R_RenderEntityPreyToEngine( *re, engineEntity );
	return model->Bounds( &engineEntity );
}

// a model posed for a Prey render entity (the game's gibs and animation tools); the caller frees it
ID_INLINE idRenderModel *R_InstantiateDynamicModelPrey( idRenderModel *model, const renderEntityPrey_t *re ) {
	renderEntity_t engineEntity;
	R_RenderEntityPreyToEngine( *re, engineEntity );
	return model->InstantiateDynamicModel( &engineEntity, NULL, NULL );
}

/*
===============================================================================

	idRenderWorldPrey - a render world as Prey's game sees it

===============================================================================
*/

class idRenderWorldPrey {
public:
	virtual					~idRenderWorldPrey( void ) {}

	virtual bool			InitFromMap( const char *mapName ) = 0;

	// entities and lights
	virtual qhandle_t		AddEntityDef( const renderEntityPrey_t *re ) = 0;
	virtual void			UpdateEntityDef( qhandle_t entityHandle, const renderEntityPrey_t *re ) = 0;
	virtual void			FreeEntityDef( qhandle_t entityHandle ) = 0;
	virtual const renderEntityPrey_t *GetRenderEntity( qhandle_t entityHandle ) const = 0;

	virtual qhandle_t		AddLightDef( const renderLightPrey_t *rlight ) = 0;
	virtual void			UpdateLightDef( qhandle_t lightHandle, const renderLightPrey_t *rlight ) = 0;
	virtual void			FreeLightDef( qhandle_t lightHandle ) = 0;
	virtual const renderLightPrey_t *GetRenderLight( qhandle_t lightHandle ) const = 0;

	virtual void			GenerateAllInteractions( void ) = 0;
	virtual bool			CheckAreaForPortalSky( int areaNum ) = 0;

	// decals and overlays
	virtual void			ProjectDecalOntoWorld( const idFixedWinding &winding, const idVec3 &projectionOrigin, const bool parallel, const float fadeDepth, const idMaterial *material, const int startTime ) = 0;
	virtual void			ProjectDecal( qhandle_t entityHandle, const idFixedWinding &winding, const idVec3 &projectionOrigin, const bool parallel, const float fadeDepth, const idMaterial *material, const int startTime ) = 0;
	virtual void			ProjectOverlay( qhandle_t entityHandle, const idPlane localTextureAxis[2], const idMaterial *material ) = 0;
	virtual void			RemoveDecals( qhandle_t entityHandle ) = 0;

	// views
	virtual void			SetRenderView( const renderViewPrey_t *renderView ) = 0;
	virtual void			RenderScene( const renderViewPrey_t *renderView ) = 0;

	// portals and areas
	virtual int				NumPortals( void ) const = 0;
	virtual qhandle_t		FindPortal( const idBounds &b ) const = 0;
	virtual void			SetPortalState( qhandle_t portal, int blockingBits ) = 0;
	virtual int				GetPortalState( qhandle_t portal ) = 0;
	virtual bool			AreasAreConnected( int areaNum1, int areaNum2, portalConnection_t connection ) = 0;
	virtual int				NumAreas( void ) const = 0;
	virtual int				PointInArea( const idVec3 &point ) const = 0;
	virtual int				BoundsInAreas( const idBounds &bounds, int *areas, int maxAreas ) const = 0;
	virtual int				NumPortalsInArea( int areaNum ) = 0;
	virtual exitPortal_t	GetPortal( int areaNum, int portalNum, bool fromAsync = false ) = 0;

	// game portals: map entities that show, and let the player walk to, another place
	virtual qhandle_t		FindGamePortal( const char *name ) = 0;
	virtual void			RegisterGamePortals( idMapFile *mapFile ) = 0;
	virtual void			DrawGamePortals( int mode, const idMat3 &viewAxis ) = 0;
	virtual bool			IsGamePortal( qhandle_t handle ) = 0;
	virtual idVec3			GetGamePortalSrc( qhandle_t handle ) = 0;
	virtual idVec3			GetGamePortalDst( qhandle_t handle ) = 0;

	// the areas sound reaches, through ordinary and game portals
	virtual int				NumSoundPortalsInArea( int areaNum ) = 0;
	virtual int				NumGamePortalsInArea( int areaNum ) = 0;
	virtual exitPortal_t	GetSoundPortal( int areaNum, int portalNum ) = 0;
	virtual void			LevelInitSoundAreas( void ) = 0;
	virtual void			LevelShutdownSoundAreas( void ) = 0;
	virtual void			PrecalculateValidSoundAreas( const idVec3 listenerPosition, const int listenerArea ) = 0;
	virtual bool			ValidSoundArea( const int area ) = 0;
	virtual float			DistanceToSoundArea( const int area ) = 0;
	virtual float			MaxSoundAreaExtents( const int area ) = 0;
	virtual void			DrawValidSoundAreas( const idVec3 &source, const idMat3 &viewAxis ) = 0;

	// traces; GuiTrace only hits GUIs whose interactive flag is in interactiveMask
	virtual guiPointPrey_t	GuiTrace( qhandle_t entityHandle, const idVec3 start, const idVec3 end, int interactiveMask ) const = 0;
	virtual bool			ModelTrace( modelTracePrey_t &trace, qhandle_t entityHandle, const idVec3 &start, const idVec3 &end, const float radius ) const = 0;
	virtual bool			Trace( modelTracePrey_t &trace, const idVec3 &start, const idVec3 &end, const float radius, bool skipDynamic = true, bool skipPlayer = false ) const = 0;
	virtual bool			FastWorldTrace( modelTracePrey_t &trace, const idVec3 &start, const idVec3 &end ) const = 0;

	// render demos
	virtual void			StartWritingDemo( idDemoFile *demo ) = 0;
	virtual void			StopWritingDemo( void ) = 0;
	virtual bool			ProcessDemoCommand( idDemoFile *readDemo, renderViewPrey_t *demoRenderView, int *demoTimeOffset ) = 0;
	virtual void			DemoSmokeEvent( const idDeclParticle *smoke, const int systemTimeOffset, const float diversity, const idVec3 &origin, const idMat3 &axis ) = 0;

	virtual void			RegenerateWorld( void ) = 0;

	// debug drawing
	virtual void			DebugClearLines( int time ) = 0;
	virtual void			DebugLine( const idVec4 &color, const idVec3 &start, const idVec3 &end, const int lifetime = 0, const bool depthTest = false ) = 0;
	virtual void			DebugArrow( const idVec4 &color, const idVec3 &start, const idVec3 &end, int size, const int lifetime = 0 ) = 0;
	virtual void			DebugWinding( const idVec4 &color, const idWinding &w, const idVec3 &origin, const idMat3 &axis, const int lifetime = 0, const bool depthTest = false ) = 0;
	virtual void			DebugCircle( const idVec4 &color, const idVec3 &origin, const idVec3 &dir, const float radius, const int numSteps, const int lifetime = 0, const bool depthTest = false ) = 0;
	virtual void			DebugSphere( const idVec4 &color, const idSphere &sphere, const int lifetime = 0, bool depthTest = false ) = 0;
	virtual void			DebugBounds( const idVec4 &color, const idBounds &bounds, const idVec3 &org = vec3_origin, const int lifetime = 0 ) = 0;
	virtual void			DebugBox( const idVec4 &color, const idBox &box, const int lifetime = 0 ) = 0;
	virtual void			DebugFrustum( const idVec4 &color, const idFrustum &frustum, const bool showFromOrigin = false, const int lifetime = 0 ) = 0;
	virtual void			DebugCone( const idVec4 &color, const idVec3 &apex, const idVec3 &dir, float radius1, float radius2, const int lifetime = 0 ) = 0;
	virtual void			DebugAxis( const idVec3 &origin, const idMat3 &axis ) = 0;
	virtual void			DebugClearPolygons( int time ) = 0;
	virtual void			DebugPolygon( const idVec4 &color, const idWinding &winding, const int lifeTime = 0, const bool depthTest = false ) = 0;
	virtual void			DrawText( const char *text, const idVec3 &origin, float scale, const idVec4 &color, const idMat3 &viewAxis, const int align = 1, const int lifetime = 0, bool depthTest = false ) = 0;
};

#endif /* !__RENDERWORLDPREY_H__ */
