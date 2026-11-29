/*
===========================================================================
Doom 3 GPL Source Code (see ArbProgram.h for license header)
===========================================================================
*/

// DUDE: the Prey game's render world (prey/RenderWorldPrey.h) over an engine render world
// (docs/prey-port.md 3.10, P5.4). Entities keep the game's own renderEntityPrey_t (GetRenderEntity
// hands it back, a deferred callback is called with it) and reach the renderer converted; the engine
// calls a trampoline in place of the game's callback, which calls the game's on its own copy and
// converts the result. Emitters become the engine's, a beam system's nodes go to the engine's beam
// model (SetPreyBeamNodes), GUI traces take the game's interactive mask and report their fraction.
//
// Not carried over yet (P5.5):
// - lowSkippable, eyeDistance, the 13th shader parm (no material reads it), render demos.

#include "sys/platform.h"
#include "framework/Common.h"
#include "framework/DeclBeam.h"
#include "renderer/Material.h"
#include "renderer/tr_local.h"
#include "renderer/RenderWorld_local.h"

#include "prey/EnginePrey.h"

/*
===============
R_RenderLightPreyToEngine
===============
*/
void R_RenderLightPreyToEngine( const renderLightPrey_t &src, renderLight_t &dst ) {
	memset( &dst, 0, sizeof( dst ) );
	dst.axis = src.axis;
	dst.origin = src.origin;
	dst.suppressLightInViewID = src.suppressLightInViewID;
	dst.allowLightInViewID = src.allowLightInViewID;
	dst.noShadows = src.noShadows;
	dst.noSpecular = src.noSpecular;
	dst.pointLight = src.pointLight;
	dst.parallel = src.parallel;
	dst.lightRadius = src.lightRadius;
	dst.lightCenter = src.lightCenter;
	dst.target = src.target;
	dst.right = src.right;
	dst.up = src.up;
	dst.start = src.start;
	dst.end = src.end;
	dst.prelightModel = src.prelightModel;
	dst.lightId = src.lightId;
	dst.shader = src.shader;
	memcpy( dst.shaderParms, src.shaderParms, sizeof( dst.shaderParms ) );
	dst.referenceSound = SoundEmitterEnginePrey( src.referenceSound );
}

/*
===============
R_RenderViewEngineToPrey

A view the engine hands back to the game (a deferred entity's callback): the game's 13th global
parm, which the engine has no slot for, is 0.
===============
*/
void R_RenderViewEngineToPrey( const renderView_t &src, renderViewPrey_t &dst ) {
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
	memcpy( dst.shaderParms, src.shaderParms, sizeof( src.shaderParms ) );
	dst.globalMaterial = src.globalMaterial;
}

/*
===============================================================================

	idRenderWorldPreyLocal

===============================================================================
*/

class idRenderWorldPreyLocal : public idRenderWorldPrey {
public:
							idRenderWorldPreyLocal( idRenderWorld *renderWorld ) : renderWorld( renderWorld ) {}
	virtual					~idRenderWorldPreyLocal( void ) { entities.DeleteContents( true ); lights.DeleteContents( true ); }

	virtual bool			InitFromMap( const char *mapName ) { ClearDefs(); return renderWorld->InitFromMap( mapName ); }

	virtual qhandle_t		AddEntityDef( const renderEntityPrey_t *re );
	virtual void			UpdateEntityDef( qhandle_t entityHandle, const renderEntityPrey_t *re );
	virtual void			FreeEntityDef( qhandle_t entityHandle );
	virtual const renderEntityPrey_t *GetRenderEntity( qhandle_t entityHandle ) const;

	virtual qhandle_t		AddLightDef( const renderLightPrey_t *rlight );
	virtual void			UpdateLightDef( qhandle_t lightHandle, const renderLightPrey_t *rlight );
	virtual void			FreeLightDef( qhandle_t lightHandle );
	virtual const renderLightPrey_t *GetRenderLight( qhandle_t lightHandle ) const;

	virtual void			GenerateAllInteractions( void ) { renderWorld->GenerateAllInteractions(); }
	virtual bool			CheckAreaForPortalSky( int areaNum ) { return renderWorld->CheckAreaForPortalSky( areaNum ); }

	virtual void			ProjectDecalOntoWorld( const idFixedWinding &winding, const idVec3 &projectionOrigin, const bool parallel, const float fadeDepth, const idMaterial *material, const int startTime ) {
								renderWorld->ProjectDecalOntoWorld( winding, projectionOrigin, parallel, fadeDepth, material, startTime );
							}
	virtual void			ProjectDecal( qhandle_t entityHandle, const idFixedWinding &winding, const idVec3 &projectionOrigin, const bool parallel, const float fadeDepth, const idMaterial *material, const int startTime ) {
								renderWorld->ProjectDecal( entityHandle, winding, projectionOrigin, parallel, fadeDepth, material, startTime );
							}
	virtual void			ProjectOverlay( qhandle_t entityHandle, const idPlane localTextureAxis[2], const idMaterial *material ) { renderWorld->ProjectOverlay( entityHandle, localTextureAxis, material ); }
	virtual void			RemoveDecals( qhandle_t entityHandle ) { renderWorld->RemoveDecals( entityHandle ); }

	virtual void			SetRenderView( const renderViewPrey_t *renderView ) {
								renderView_t view;
								R_RenderViewPreyToEngine( *renderView, view );
								renderWorld->SetRenderView( &view );
							}
	virtual void			RenderScene( const renderViewPrey_t *renderView ) {
								renderView_t view;
								R_RenderViewPreyToEngine( *renderView, view );
								// spirit visibility (SyncSpirit): whether this view sees the spirit entities
								idRenderWorldLocal *world = static_cast<idRenderWorldLocal *>( renderWorld );
								world->nextViewSpiritEntities = renderView->viewSpiritEntities;
								renderWorld->RenderScene( &view );
								world->nextViewSpiritEntities = false;
							}

	// game portals follow the ordinary ones in the game's portal list (RegisterPreyGamePortals)
	virtual int				NumPortals( void ) const { return renderWorld->NumPortals() + World()->preyGamePortals.Num(); }
	virtual qhandle_t		FindPortal( const idBounds &b ) const { return renderWorld->FindPortal( b ); }
	virtual void			SetPortalState( qhandle_t portal, int blockingBits ) { renderWorld->SetPortalState( portal, blockingBits ); }
	virtual int				GetPortalState( qhandle_t portal ) { return renderWorld->GetPortalState( portal ); }
	virtual bool			AreasAreConnected( int areaNum1, int areaNum2, portalConnection_t connection ) { return renderWorld->AreasAreConnected( areaNum1, areaNum2, connection ); }
	virtual int				NumAreas( void ) const { return renderWorld->NumAreas(); }
	virtual int				PointInArea( const idVec3 &point ) const { return renderWorld->PointInArea( point ); }
	virtual int				BoundsInAreas( const idBounds &bounds, int *areas, int maxAreas ) const { return renderWorld->BoundsInAreas( bounds, areas, maxAreas ); }
	virtual int				NumPortalsInArea( int areaNum ) { return renderWorld->NumPortalsInArea( areaNum ) + World()->NumPreyGamePortalsInArea( areaNum ); }
	virtual exitPortal_t	GetPortal( int areaNum, int portalNum, bool fromAsync );

	// game portals: the engine's list (RegisterPreyGamePortals); the game's PVS floods through them
	virtual qhandle_t		FindGamePortal( const char *name ) { return World()->FindPreyGamePortal( name ); }
	virtual void			RegisterGamePortals( idMapFile *mapFile ) { World()->RegisterPreyGamePortals( mapFile ); }
	virtual void			DrawGamePortals( int mode, const idMat3 &viewAxis ) { World()->DrawPreyGamePortals( mode, viewAxis ); }
	virtual bool			IsGamePortal( qhandle_t handle ) { return World()->PreyGamePortal( handle ) != NULL; }
	virtual idVec3			GetGamePortalSrc( qhandle_t handle ) { const idRenderWorldLocal::preyGamePortal_t *p = World()->PreyGamePortal( handle ); return p != NULL ? p->src : vec3_origin; }
	virtual idVec3			GetGamePortalDst( qhandle_t handle ) { const idRenderWorldLocal::preyGamePortal_t *p = World()->PreyGamePortal( handle ); return p != NULL ? p->dst : vec3_origin; }

	// the areas sound reaches. DUDE's sound world walks the game portals itself (snd_world.cpp
	// ResolveOrigin, R_PreyGamePortalsFromArea); the game asks only for them here: the monsters that
	// shoot through a portal at an enemy in its destination area (game_monster_ai.cpp, ai_hunter_simple.cpp)
	// loop over NumGamePortalsInArea and read GetSoundPortal's areas[0] as that destination, so an
	// area's game portals come first, destination in areas[0], then its ordinary portals as GetPortal has them
	virtual int				NumSoundPortalsInArea( int areaNum ) { return NumPortalsInArea( areaNum ); }
	virtual int				NumGamePortalsInArea( int areaNum ) { return World()->NumPreyGamePortalsInArea( areaNum ); }
	virtual exitPortal_t	GetSoundPortal( int areaNum, int portalNum );
	virtual void			LevelInitSoundAreas( void ) {}
	virtual void			LevelShutdownSoundAreas( void ) {}
	virtual void			PrecalculateValidSoundAreas( const idVec3 listenerPosition, const int listenerArea ) {}
	virtual bool			ValidSoundArea( const int area ) { return true; }
	virtual float			DistanceToSoundArea( const int area ) { return 0.0f; }
	virtual float			MaxSoundAreaExtents( const int area ) { return idMath::INFINITY; }
	virtual void			DrawValidSoundAreas( const idVec3 &source, const idMat3 &viewAxis ) {}

	virtual guiPointPrey_t	GuiTrace( qhandle_t entityHandle, const idVec3 start, const idVec3 end, int interactiveMask ) const;
	virtual bool			ModelTrace( modelTracePrey_t &trace, qhandle_t entityHandle, const idVec3 &start, const idVec3 &end, const float radius ) const;
	virtual bool			Trace( modelTracePrey_t &trace, const idVec3 &start, const idVec3 &end, const float radius, bool skipDynamic, bool skipPlayer ) const;
	virtual bool			FastWorldTrace( modelTracePrey_t &trace, const idVec3 &start, const idVec3 &end ) const;

	virtual void			StartWritingDemo( idDemoFile *demo ) { renderWorld->StartWritingDemo( demo ); }
	virtual void			StopWritingDemo( void ) { renderWorld->StopWritingDemo(); }
	virtual bool			ProcessDemoCommand( idDemoFile *readDemo, renderViewPrey_t *demoRenderView, int *demoTimeOffset ) {
								renderView_t view;
								memset( &view, 0, sizeof( view ) );
								const bool done = renderWorld->ProcessDemoCommand( readDemo, &view, demoTimeOffset );
								if ( done && demoRenderView != NULL ) {
									R_RenderViewEngineToPrey( view, *demoRenderView );
								}
								return done;
							}
	virtual void			DemoSmokeEvent( const idDeclParticle *smoke, const int systemTimeOffset, const float diversity, const idVec3 &origin, const idMat3 &axis ) {}

	virtual void			RegenerateWorld( void ) { renderWorld->RegenerateWorld(); }

	virtual void			DebugClearLines( int time ) { renderWorld->DebugClearLines( time ); }
	virtual void			DebugLine( const idVec4 &color, const idVec3 &start, const idVec3 &end, const int lifetime, const bool depthTest ) { renderWorld->DebugLine( color, start, end, lifetime, depthTest ); }
	virtual void			DebugArrow( const idVec4 &color, const idVec3 &start, const idVec3 &end, int size, const int lifetime ) { renderWorld->DebugArrow( color, start, end, size, lifetime ); }
	virtual void			DebugWinding( const idVec4 &color, const idWinding &w, const idVec3 &origin, const idMat3 &axis, const int lifetime, const bool depthTest ) { renderWorld->DebugWinding( color, w, origin, axis, lifetime, depthTest ); }
	virtual void			DebugCircle( const idVec4 &color, const idVec3 &origin, const idVec3 &dir, const float radius, const int numSteps, const int lifetime, const bool depthTest ) { renderWorld->DebugCircle( color, origin, dir, radius, numSteps, lifetime, depthTest ); }
	virtual void			DebugSphere( const idVec4 &color, const idSphere &sphere, const int lifetime, bool depthTest ) { renderWorld->DebugSphere( color, sphere, lifetime, depthTest ); }
	virtual void			DebugBounds( const idVec4 &color, const idBounds &bounds, const idVec3 &org, const int lifetime ) { renderWorld->DebugBounds( color, bounds, org, lifetime ); }
	virtual void			DebugBox( const idVec4 &color, const idBox &box, const int lifetime ) { renderWorld->DebugBox( color, box, lifetime ); }
	virtual void			DebugFrustum( const idVec4 &color, const idFrustum &frustum, const bool showFromOrigin, const int lifetime ) { renderWorld->DebugFrustum( color, frustum, showFromOrigin, lifetime ); }
	virtual void			DebugCone( const idVec4 &color, const idVec3 &apex, const idVec3 &dir, float radius1, float radius2, const int lifetime ) { renderWorld->DebugCone( color, apex, dir, radius1, radius2, lifetime ); }
	virtual void			DebugAxis( const idVec3 &origin, const idMat3 &axis ) { renderWorld->DebugAxis( origin, axis ); }
	virtual void			DebugClearPolygons( int time ) { renderWorld->DebugClearPolygons( time ); }
	virtual void			DebugPolygon( const idVec4 &color, const idWinding &winding, const int lifeTime, const bool depthTest ) { renderWorld->DebugPolygon( color, winding, lifeTime, depthTest ); }
	virtual void			DrawText( const char *text, const idVec3 &origin, float scale, const idVec4 &color, const idMat3 &viewAxis, const int align, const int lifetime, bool depthTest ) {
								renderWorld->DrawText( text, origin, scale, color, viewAxis, align, lifetime, depthTest );
							}

	idRenderWorld *			renderWorld;

private:
	// a game entity: its own description, under the engine handle
	struct entityPrey_t {
		renderEntityPrey_t	parms;
		renderView_t		remoteView;		// the engine's copy of parms.remoteRenderView (the engine keeps the pointer)
	};

	entityPrey_t *			Entity( qhandle_t entityHandle ) const {
								return ( entityHandle >= 0 && entityHandle < entities.Num() ) ? entities[entityHandle] : NULL;
							}
	static void				ToEngine( entityPrey_t *ent, renderEntity_t &out );
	static bool				EntityCallback( renderEntity_s *engineEntity, const renderView_s *view );
	void					SyncBeam( qhandle_t entityHandle, const entityPrey_t *ent );
	void					SyncPortalSky( qhandle_t entityHandle, const entityPrey_t *ent );
	void					SyncSpirit( qhandle_t entityHandle, const entityPrey_t *ent );
	idRenderWorldLocal *	World( void ) const { return static_cast<idRenderWorldLocal *>( renderWorld ); }
	exitPortal_t			GamePortalExit( qhandle_t handle, bool destinationFirst ) const;
	const renderEntityPrey_t *GameEntityFor( const renderEntity_t *engineEntity ) const;
	void					TraceToPrey( const modelTrace_t &src, modelTracePrey_t &dst ) const;
	void					ClearDefs( void ) { entities.DeleteContents( true ); lights.DeleteContents( true ); }

	template< class type >
	static void				Store( idList<type *> &list, qhandle_t handle, type *item ) {
								if ( handle >= list.Num() ) {
									const int oldNum = list.Num();
									list.SetNum( handle + 1 );
									for ( int i = oldNum; i < list.Num(); i++ ) {
										list[i] = NULL;
									}
								}
								delete list[handle];
								list[handle] = item;
							}

	idList<entityPrey_t *>	entities;			// by engine entity handle
	idList<renderLightPrey_t *> lights;			// by engine light handle
};

/*
===============
idRenderWorldPreyLocal::ToEngine

The engine's render entity for a game entity: the trampoline stands in for the game's callback.
===============
*/
void idRenderWorldPreyLocal::ToEngine( entityPrey_t *ent, renderEntity_t &out ) {
	R_RenderEntityPreyToEngine( ent->parms, out );
	if ( ent->parms.callback != NULL ) {
		out.callback = EntityCallback;
		out.callbackData = ent;
	}
	out.referenceSound = SoundEmitterEnginePrey( ent->parms.referenceSound );
	// remote camera surfaces (a hhSkybox's camera, security monitors) look through this view
	if ( ent->parms.remoteRenderView != NULL ) {
		R_RenderViewPreyToEngine( *ent->parms.remoteRenderView, ent->remoteView );
		out.remoteRenderView = &ent->remoteView;
	}
	// spirit-only things (death wraiths, spirit bridges) cast no shadow into the views that can't see
	// them; the renderer decides per view whether they are drawn (SyncSpirit)
	if ( ent->parms.onlyVisibleInSpirit ) {
		out.noShadow = true;
	}
}

/*
===============
idRenderWorldPreyLocal::EntityCallback

The engine asks for a deferred entity's model: the game's callback updates the game's copy, and the
engine's is made again from it.
===============
*/
bool idRenderWorldPreyLocal::EntityCallback( renderEntity_s *engineEntity, const renderView_s *view ) {
	entityPrey_t *ent = static_cast<entityPrey_t *>( engineEntity->callbackData );
	if ( ent == NULL || ent->parms.callback == NULL ) {
		return false;
	}
	renderViewPrey_t gameView;
	if ( view != NULL ) {
		R_RenderViewEngineToPrey( *view, gameView );
	}
	const bool changed = ent->parms.callback( &ent->parms, view != NULL ? &gameView : NULL );
	if ( changed ) {
		ToEngine( ent, *engineEntity );
		if ( ent->parms.callback == NULL ) {
			// the game dropped its callback: the entity is no longer deferred
			engineEntity->callback = NULL;
		}
	}
	return changed;
}

/*
===============
idRenderWorldPreyLocal::SyncBeam

A beam system's nodes, one array per beam (numNodes of MAX_BEAM_NODES_PREY used), as the engine's beam
model takes them: numNodes per beam, beam after beam.
===============
*/
void idRenderWorldPreyLocal::SyncBeam( qhandle_t entityHandle, const entityPrey_t *ent ) {
	const idDeclBeam *decl = ent->parms.declBeam;
	if ( decl == NULL || ent->parms.beamNodes == NULL ) {
		return;
	}
	const int numBeams = idMath::ClampInt( 0, BEAM_MAX_BEAMS, decl->numBeams );
	const int numNodes = idMath::ClampInt( 0, Min( BEAM_MAX_NODES, MAX_BEAM_NODES_PREY ), decl->numNodes );
	idVec3 nodes[BEAM_MAX_BEAMS * BEAM_MAX_NODES];
	for ( int b = 0; b < numBeams; b++ ) {
		for ( int n = 0; n < numNodes; n++ ) {
			nodes[b * numNodes + n] = ent->parms.beamNodes[b].nodes[n];
		}
	}
	renderWorld->SetPreyBeamNodes( entityHandle, nodes, numBeams * numNodes );
}

/*
===============
entities
===============
*/
qhandle_t idRenderWorldPreyLocal::AddEntityDef( const renderEntityPrey_t *re ) {
	entityPrey_t *ent = new entityPrey_t;
	ent->parms = *re;

	renderEntity_t engineEntity;
	ToEngine( ent, engineEntity );
	const qhandle_t handle = renderWorld->AddEntityDef( &engineEntity );
	if ( handle < 0 ) {
		delete ent;
		return handle;
	}
	Store( entities, handle, ent );
	SyncBeam( handle, ent );
	SyncPortalSky( handle, ent );
	SyncSpirit( handle, ent );
	return handle;
}

void idRenderWorldPreyLocal::UpdateEntityDef( qhandle_t entityHandle, const renderEntityPrey_t *re ) {
	if ( entityHandle < 0 ) {
		return;
	}
	entityPrey_t *ent = Entity( entityHandle );
	if ( ent == NULL ) {
		ent = new entityPrey_t;
		Store( entities, entityHandle, ent );
	}
	ent->parms = *re;
	renderEntity_t engineEntity;
	ToEngine( ent, engineEntity );
	renderWorld->UpdateEntityDef( entityHandle, &engineEntity );
	SyncBeam( entityHandle, ent );
	SyncPortalSky( entityHandle, ent );
	SyncSpirit( entityHandle, ent );
}

/*
===============
idRenderWorldPreyLocal::GetPortal / GetSoundPortal

An area's ordinary portals, then its game portals (the game's PVS); for sound the game portals first,
their destination in areas[0] (see NumGamePortalsInArea).
===============
*/
exitPortal_t idRenderWorldPreyLocal::GamePortalExit( qhandle_t handle, bool destinationFirst ) const {
	exitPortal_t ret;
	memset( &ret, 0, sizeof( ret ) );
	const idRenderWorldLocal::preyGamePortal_t *portal = World()->PreyGamePortal( handle );
	if ( portal == NULL ) {
		common->Error( "idRenderWorld::GetPortal: bad game portal %i", handle );
	}
	ret.areas[0] = portal->areas[destinationFirst ? 1 : 0];
	ret.areas[1] = portal->areas[destinationFirst ? 0 : 1];
	ret.w = &portal->winding;
	ret.blockingBits = portal->blockingBits;
	ret.portalHandle = handle;
	return ret;
}

exitPortal_t idRenderWorldPreyLocal::GetPortal( int areaNum, int portalNum, bool fromAsync ) {
	const int ordinary = renderWorld->NumPortalsInArea( areaNum );
	if ( portalNum < ordinary ) {
		return renderWorld->GetPortal( areaNum, portalNum );
	}
	return GamePortalExit( World()->PreyGamePortalInArea( areaNum, portalNum - ordinary ), false );
}

exitPortal_t idRenderWorldPreyLocal::GetSoundPortal( int areaNum, int portalNum ) {
	const int games = World()->NumPreyGamePortalsInArea( areaNum );
	if ( portalNum < games ) {
		return GamePortalExit( World()->PreyGamePortalInArea( areaNum, portalNum ), true );
	}
	return renderWorld->GetPortal( areaNum, portalNum - games );
}

/*
===============
idRenderWorldPreyLocal::SyncSpirit

Prey's spirit visibility: an onlyVisibleInSpirit entity (death wraiths, spirit bridges, spirit-only
items) is drawn only in views whose renderView has viewSpiritEntities (the player's, while spirit
walking or deathwalking), an onlyInvisibleInSpirit one only in the others. Doom 3's renderEntity_t
and renderView_t have no room for either, so the engine's entity and view carry them
(idRenderEntityLocal::preySpiritVisibility, viewDef_t::viewSpiritEntities).
===============
*/
void idRenderWorldPreyLocal::SyncSpirit( qhandle_t entityHandle, const entityPrey_t *ent ) {
	idRenderWorldLocal *world = static_cast<idRenderWorldLocal *>( renderWorld );
	if ( entityHandle < 0 || entityHandle >= world->entityDefs.Num() || world->entityDefs[entityHandle] == NULL ) {
		return;
	}
	world->entityDefs[entityHandle]->preySpiritVisibility =
		ent->parms.onlyVisibleInSpirit ? 1 : ent->parms.onlyInvisibleInSpirit ? 2 : 0;
}

/*
===============
idRenderWorldPreyLocal::SyncPortalSky

Prey's sky: a hhSkybox entity (a box of "skyboxPortal" surfaces around the level) carries its
cameraTarget's view as its remote view, and retail's engine drew the sky through it. DUDE's renderer
draws a portal sky from one camera per world (SetPortalSkyCamera, the Prey material's stages made a
portal sky stage at load, P3); the null game set it from the map. A presented skybox sets it here,
so the sky shows instead of the void behind the world. Each skybox's own camera is kept too: three
maps' sky windows look through two cameras, and the renderer picks per view (R_PortalSkyCameraForView).
===============
*/
void idRenderWorldPreyLocal::SyncPortalSky( qhandle_t entityHandle, const entityPrey_t *ent ) {
	const renderEntityPrey_t &parms = ent->parms;
	if ( parms.remoteRenderView == NULL || parms.hModel == NULL ) {
		return;
	}
	bool portalSky = false;
	for ( int i = 0; i < parms.hModel->NumSurfaces() && !portalSky; i++ ) {
		const idMaterial *material = R_RemapShaderBySkin( parms.hModel->Surface( i )->shader, parms.customSkin, parms.customShader );
		portalSky = material != NULL && material->GetSort() == SS_PORTAL_SKY;
	}
	if ( portalSky ) {
		renderWorld->SetPortalSkyCamera( true, parms.remoteRenderView->vieworg );
		// and this skybox's own camera, for the maps whose sky windows look through different ones
		static_cast<idRenderWorldLocal *>( renderWorld )->SetPortalSkyEntity( entityHandle, true, parms.remoteRenderView->vieworg );
	}
}

void idRenderWorldPreyLocal::FreeEntityDef( qhandle_t entityHandle ) {
	renderWorld->FreeEntityDef( entityHandle );
	static_cast<idRenderWorldLocal *>( renderWorld )->SetPortalSkyEntity( entityHandle, false, vec3_origin );
	if ( entityHandle >= 0 && entityHandle < entities.Num() ) {
		delete entities[entityHandle];
		entities[entityHandle] = NULL;
	}
}

const renderEntityPrey_t *idRenderWorldPreyLocal::GetRenderEntity( qhandle_t entityHandle ) const {
	const entityPrey_t *ent = Entity( entityHandle );
	if ( ent == NULL ) {
		common->Printf( "idRenderWorld::GetRenderEntity: invalid handle %i\n", entityHandle );
		return NULL;
	}
	return &ent->parms;
}

/*
===============
lights
===============
*/
qhandle_t idRenderWorldPreyLocal::AddLightDef( const renderLightPrey_t *rlight ) {
	renderLight_t light;
	R_RenderLightPreyToEngine( *rlight, light );
	const qhandle_t handle = renderWorld->AddLightDef( &light );
	if ( handle >= 0 ) {
		Store( lights, handle, new renderLightPrey_t( *rlight ) );
	}
	return handle;
}

void idRenderWorldPreyLocal::UpdateLightDef( qhandle_t lightHandle, const renderLightPrey_t *rlight ) {
	if ( lightHandle < 0 ) {
		return;
	}
	renderLight_t light;
	R_RenderLightPreyToEngine( *rlight, light );
	renderWorld->UpdateLightDef( lightHandle, &light );
	Store( lights, lightHandle, new renderLightPrey_t( *rlight ) );
}

void idRenderWorldPreyLocal::FreeLightDef( qhandle_t lightHandle ) {
	renderWorld->FreeLightDef( lightHandle );
	if ( lightHandle >= 0 && lightHandle < lights.Num() ) {
		delete lights[lightHandle];
		lights[lightHandle] = NULL;
	}
}

const renderLightPrey_t *idRenderWorldPreyLocal::GetRenderLight( qhandle_t lightHandle ) const {
	if ( lightHandle < 0 || lightHandle >= lights.Num() || lights[lightHandle] == NULL ) {
		common->Printf( "idRenderWorld::GetRenderLight: invalid handle %i\n", lightHandle );
		return NULL;
	}
	return lights[lightHandle];
}

/*
===============
traces
===============
*/
guiPointPrey_t idRenderWorldPreyLocal::GuiTrace( qhandle_t entityHandle, const idVec3 start, const idVec3 end, int interactiveMask ) const {
	float frac;
	const guiPoint_t pt = static_cast<const idRenderWorldLocal *>( renderWorld )->GuiTraceMasked( entityHandle, start, end, interactiveMask, frac );
	guiPointPrey_t out;
	out.x = pt.x;
	out.y = pt.y;
	out.frac = frac;
	out.guiId = pt.guiId;
	return out;
}

// the game's own description of the entity the engine's trace hit
const renderEntityPrey_t *idRenderWorldPreyLocal::GameEntityFor( const renderEntity_t *engineEntity ) const {
	if ( engineEntity == NULL ) {
		return NULL;
	}
	const idRenderWorldLocal *world = static_cast<const idRenderWorldLocal *>( renderWorld );
	for ( int i = 0; i < world->entityDefs.Num() && i < entities.Num(); i++ ) {
		if ( world->entityDefs[i] != NULL && &world->entityDefs[i]->parms == engineEntity ) {
			return entities[i] != NULL ? &entities[i]->parms : NULL;
		}
	}
	return NULL;
}

void idRenderWorldPreyLocal::TraceToPrey( const modelTrace_t &src, modelTracePrey_t &dst ) const {
	dst.fraction = src.fraction;
	dst.point = src.point;
	dst.normal = src.normal;
	dst.material = src.material;
	dst.entity = GameEntityFor( src.entity );
	dst.jointNumber = src.jointNumber;
}

bool idRenderWorldPreyLocal::ModelTrace( modelTracePrey_t &trace, qhandle_t entityHandle, const idVec3 &start, const idVec3 &end, const float radius ) const {
	modelTrace_t engineTrace;
	memset( &engineTrace, 0, sizeof( engineTrace ) );
	const bool hit = renderWorld->ModelTrace( engineTrace, entityHandle, start, end, radius );
	TraceToPrey( engineTrace, trace );
	return hit;
}

bool idRenderWorldPreyLocal::Trace( modelTracePrey_t &trace, const idVec3 &start, const idVec3 &end, const float radius, bool skipDynamic, bool skipPlayer ) const {
	modelTrace_t engineTrace;
	memset( &engineTrace, 0, sizeof( engineTrace ) );
	const bool hit = renderWorld->Trace( engineTrace, start, end, radius, skipDynamic, skipPlayer );
	TraceToPrey( engineTrace, trace );
	return hit;
}

bool idRenderWorldPreyLocal::FastWorldTrace( modelTracePrey_t &trace, const idVec3 &start, const idVec3 &end ) const {
	modelTrace_t engineTrace;
	memset( &engineTrace, 0, sizeof( engineTrace ) );
	const bool hit = renderWorld->FastWorldTrace( engineTrace, start, end );
	TraceToPrey( engineTrace, trace );
	return hit;
}

/*
===============================================================================

	the faces, one per engine render world

===============================================================================
*/

static idList<idRenderWorldPreyLocal *>	renderWorldsPrey;

idRenderWorldPrey *RenderWorldPrey( idRenderWorld *renderWorld ) {
	if ( renderWorld == NULL ) {
		return NULL;
	}
	for ( int i = 0; i < renderWorldsPrey.Num(); i++ ) {
		if ( renderWorldsPrey[i]->renderWorld == renderWorld ) {
			return renderWorldsPrey[i];
		}
	}
	idRenderWorldPreyLocal *face = new idRenderWorldPreyLocal( renderWorld );
	renderWorldsPrey.Append( face );
	return face;
}

void FreeRenderWorldsPrey( void ) {
	renderWorldsPrey.DeleteContents( true );
}
