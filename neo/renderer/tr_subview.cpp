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

#include "renderer/tr_local.h"
#include "renderer/RenderWorld_local.h"
#include "framework/GameTitle.h"
#include "quake4/SettingsQ4.h"

typedef struct {
	idVec3		origin;
	idMat3		axis;
} orientation_t;


/*
=================
R_MirrorPoint
=================
*/
static void R_MirrorPoint( const idVec3 in, orientation_t *surface, orientation_t *camera, idVec3 &out ) {
	int		i;
	idVec3	local;
	idVec3	transformed;
	float	d;

	local = in - surface->origin;

	transformed = vec3_origin;
	for ( i = 0 ; i < 3 ; i++ ) {
		d = local * surface->axis[i];
		transformed += d * camera->axis[i];
	}

	out = transformed + camera->origin;
}

/*
=================
R_MirrorVector
=================
*/
static void R_MirrorVector( const idVec3 in, orientation_t *surface, orientation_t *camera, idVec3 &out ) {
	int		i;
	float	d;

	out = vec3_origin;
	for ( i = 0 ; i < 3 ; i++ ) {
		d = in * surface->axis[i];
		out += d * camera->axis[i];
	}
}

/*
=============
R_PlaneForSurface

Returns the plane for the first triangle in the surface
FIXME: check for degenerate triangle?
=============
*/
static void R_PlaneForSurface( const srfTriangles_t *tri, idPlane &plane ) {
	idDrawVert		*v1, *v2, *v3;

	v1 = tri->verts + tri->indexes[0];
	v2 = tri->verts + tri->indexes[1];
	v3 = tri->verts + tri->indexes[2];
	plane.FromPoints( v1->xyz, v2->xyz, v3->xyz );
}

/*
=========================
R_PreciseCullSurface

Check the surface for visibility on a per-triangle basis
for cases when it is going to be VERY expensive to draw (subviews)

If not culled, also returns the bounding box of the surface in
Normalized Device Coordinates, so it can be used to crop the scissor rect.

OPTIMIZE: we could also take exact portal passing into consideration
=========================
*/
bool R_PreciseCullSurface( const drawSurf_t *drawSurf, idBounds &ndcBounds ) {
	const srfTriangles_t *tri;
	idPlane clip, eye;
	int i, j;
	unsigned int pointOr;
	unsigned int pointAnd;
	idVec3 localView;
	idFixedWinding w;

	tri = drawSurf->geo;

	pointOr = 0;
	pointAnd = (unsigned int)~0;

	// get an exact bounds of the triangles for scissor cropping
	ndcBounds.Clear();

	for ( i = 0; i < tri->numVerts; i++ ) {
		int j;
		unsigned int pointFlags;

		R_TransformModelToClip( tri->verts[i].xyz, drawSurf->space->modelViewMatrix,
			tr.viewDef->projectionMatrix, eye, clip );

		pointFlags = 0;
		for ( j = 0; j < 3; j++ ) {
			if ( clip[j] >= clip[3] ) {
				pointFlags |= (1 << (j*2));
			} else if ( clip[j] <= -clip[3] ) {
				pointFlags |= ( 1 << (j*2+1));
			}
		}

		pointAnd &= pointFlags;
		pointOr |= pointFlags;
	}

	// trivially reject
	if ( pointAnd ) {
		return true;
	}

	// backface and frustum cull
	R_GlobalPointToLocal( drawSurf->space->modelMatrix, tr.viewDef->renderView.vieworg, localView );

	// DUDE: a Prey game portal (docs/prey-port.md 3.8 step 7) is not flat like a mirror: the small portal is a
	// recess whose walls slant about 27 degrees off its axis, so from more than about 63 degrees off-axis one wall
	// faces away. Doom 3's rule below drops the whole surface for one such triangle, which blacked the portal out
	// at steep angles (retail most likely too); for a Prey portal only the walls facing away are left out, and it
	// is culled only when none faces the eye (the user's choice, 2026-11-25: a fidelity note, 6.1).
	const bool preyPortal = drawSurf->material != NULL && drawSurf->material->GetPreyDirectPortal() >= 0;

	for ( i = 0; i < tri->numIndexes; i += 3 ) {
		idVec3	dir, normal;
		float	dot;
		idVec3	d1, d2;

		const idVec3 &v1 = tri->verts[tri->indexes[i]].xyz;
		const idVec3 &v2 = tri->verts[tri->indexes[i+1]].xyz;
		const idVec3 &v3 = tri->verts[tri->indexes[i+2]].xyz;

		// this is a hack, because R_GlobalPointToLocal doesn't work with the non-normalized
		// axis that we get from the gui view transform.  It doesn't hurt anything, because
		// we know that all gui generated surfaces are front facing
		if ( tr.guiRecursionLevel == 0 ) {
			// we don't care that it isn't normalized,
			// all we want is the sign
			d1 = v2 - v1;
			d2 = v3 - v1;
			normal = d2.Cross( d1 );

			dir = v1 - localView;

			dot = normal * dir;
			if ( dot >= 0.0f ) {
				if ( preyPortal ) {
					continue;
				}
				return true;
			}
		}

		// now find the exact screen bounds of the clipped triangle
		w.SetNumPoints( 3 );
		R_LocalPointToGlobal( drawSurf->space->modelMatrix, v1, w[0].ToVec3() );
		R_LocalPointToGlobal( drawSurf->space->modelMatrix, v2, w[1].ToVec3() );
		R_LocalPointToGlobal( drawSurf->space->modelMatrix, v3, w[2].ToVec3() );
		w[0].s = w[0].t = w[1].s = w[1].t = w[2].s = w[2].t = 0.0f;

		for ( j = 0; j < 4; j++ ) {
			if ( !w.ClipInPlace( -tr.viewDef->frustum[j], 0.1f ) ) {
				break;
			}
		}
		for ( j = 0; j < w.GetNumPoints(); j++ ) {
			idVec3	screen;

			R_GlobalToNormalizedDeviceCoordinates( w[j].ToVec3(), screen );
			ndcBounds.AddPoint( screen );
		}
	}

	// if we don't enclose any area, return
	if ( ndcBounds.IsCleared() ) {
		return true;
	}

	return false;
}

/*
========================
R_MirrorViewBySurface
========================
*/
static viewDef_t *R_MirrorViewBySurface( drawSurf_t *drawSurf ) {
	viewDef_t		*parms;
	orientation_t	surface, camera;
	idPlane			originalPlane, plane;

	// copy the viewport size from the original
	parms = (viewDef_t *)R_FrameAlloc( sizeof( *parms ) );
	*parms = *tr.viewDef;
	parms->renderView.viewID = 0;	// clear to allow player bodies to show up, and suppress view weapons

	parms->isSubview = true;
	parms->isMirror = true;
	parms->isPortalSkyView = false;	// DUDE: a mirror inside the sky room is not the sky
	parms->drewPortalSky = false;
	parms->preyPortalView = false;	// DUDE: a mirror seen through a Prey portal is not one

	// create plane axis for the portal we are seeing
	R_PlaneForSurface( drawSurf->geo, originalPlane );
	R_LocalPlaneToGlobal( drawSurf->space->modelMatrix, originalPlane, plane );

	surface.origin = plane.Normal() * -plane[3];
	surface.axis[0] = plane.Normal();
	surface.axis[0].NormalVectors( surface.axis[1], surface.axis[2] );
	surface.axis[2] = -surface.axis[2];

	camera.origin = surface.origin;
	camera.axis[0] = -surface.axis[0];
	camera.axis[1] = surface.axis[1];
	camera.axis[2] = surface.axis[2];

	// set the mirrored origin and axis
	R_MirrorPoint( tr.viewDef->renderView.vieworg, &surface, &camera, parms->renderView.vieworg );

	R_MirrorVector( tr.viewDef->renderView.viewaxis[0], &surface, &camera, parms->renderView.viewaxis[0] );
	R_MirrorVector( tr.viewDef->renderView.viewaxis[1], &surface, &camera, parms->renderView.viewaxis[1] );
	R_MirrorVector( tr.viewDef->renderView.viewaxis[2], &surface, &camera, parms->renderView.viewaxis[2] );

	// make the view origin 16 units away from the center of the surface
	idVec3	viewOrigin = ( drawSurf->geo->bounds[0] + drawSurf->geo->bounds[1] ) * 0.5;
	viewOrigin += ( originalPlane.Normal() * 16 );

	R_LocalPointToGlobal( drawSurf->space->modelMatrix, viewOrigin, parms->initialViewAreaOrigin );

	// set the mirror clip plane
	parms->numClipPlanes = 1;
	parms->clipPlanes[0] = -camera.axis[0];

	parms->clipPlanes[0][3] = -( camera.origin * parms->clipPlanes[0].Normal() );

	return parms;
}

/*
========================
R_PreyPortalViewBySurface

DUDE: Prey's game portals (docs/prey-port.md 3.8 step 7). A surface whose material says
"directPortal" shows the view from its entity's remoteRenderView - the portal's camera target,
which the game (the null game for now) hands over - drawn straight into this view over the
surface's scissor, as a mirror's is. Behaviour as openPREY reads it from the retail binary:
- no view once the eye is farther from the portal's origin than the material's distance
  expression says (below 0 never a view, 0 always one), nor with the eye behind the portal:
  the plane through its origin along its axis 0, 16 units back for a top-level view (so walking
  through it does not cut the view early), 4 units forward inside a subview;
- the entity's origin and axis are the surface frame, the remote view turned half way round its
  up axis the camera frame: what lies in front of the entrance maps behind the exit, and the
  view looks out of it. That is a rotation, so the view keeps its parent's handedness (retail
  clears isMirror here, which culls the wrong faces only for a portal seen in a mirror);
- one clip plane through the exit facing the way it looks (what lies behind the exit does not
  draw), and the flood starts at the exit.
========================
*/
/*
========================
R_PreyPortalEyeBehind

DUDE: the facing gate of R_PreyPortalViewBySurface: whether this view's eye is behind a Prey portal
entity (the plane through its origin along its axis 0, 16 units back for a top-level view, 4 units
forward inside a subview).
========================
*/
bool R_PreyPortalEyeBehind( const renderEntity_t &portal ) {
	const idVec3 &eye = tr.viewDef->renderView.vieworg;
	const idVec3 planePoint = tr.viewDef->isSubview ? portal.origin + portal.axis[0] * 4.0f
	                                                : portal.origin - portal.axis[0] * 16.0f;
	return ( eye - planePoint ) * portal.axis[0] <= 0.0f;
}

static viewDef_t *R_PreyPortalViewBySurface( drawSurf_t *drawSurf ) {
	const idRenderEntityLocal *def = drawSurf->space->entityDef;
	if ( def == NULL || def->parms.remoteRenderView == NULL || drawSurf->shaderRegisters == NULL ) {
		return NULL;
	}
	const renderEntity_t &portal = def->parms;
	const renderView_t &remote = *portal.remoteRenderView;
	const idVec3 &eye = tr.viewDef->renderView.vieworg;

	const int maxDistance = (int)drawSurf->shaderRegisters[ drawSurf->material->GetPreyDirectPortal() ];
	if ( maxDistance < 0 || ( maxDistance > 0 && ( eye - portal.origin ).LengthSqr() > Square( (float)maxDistance ) ) ) {
		return NULL;
	}
	if ( R_PreyPortalEyeBehind( portal ) ) {
		return NULL;
	}

	viewDef_t *parms = (viewDef_t *)R_FrameAlloc( sizeof( *parms ) );
	*parms = *tr.viewDef;
	parms->renderView.viewID = 0;	// as for mirrors: no view weapons, player bodies show
	parms->isSubview = true;
	parms->isMirror = false;		// R_GenerateSurfaceSubview xors in the parent's
	parms->isPortalSkyView = false;
	parms->drewPortalSky = false;
	parms->preyPortalView = true;

	orientation_t surface, camera;
	surface.origin = portal.origin;
	surface.axis = portal.axis;
	camera.origin = remote.vieworg;
	camera.axis[0] = -remote.viewaxis[0];
	camera.axis[1] = -remote.viewaxis[1];
	camera.axis[2] = remote.viewaxis[2];

	R_MirrorPoint( eye, &surface, &camera, parms->renderView.vieworg );
	R_MirrorVector( tr.viewDef->renderView.viewaxis[0], &surface, &camera, parms->renderView.viewaxis[0] );
	R_MirrorVector( tr.viewDef->renderView.viewaxis[1], &surface, &camera, parms->renderView.viewaxis[1] );
	R_MirrorVector( tr.viewDef->renderView.viewaxis[2], &surface, &camera, parms->renderView.viewaxis[2] );

	parms->initialViewAreaOrigin = remote.vieworg;

	parms->numClipPlanes = 1;
	parms->clipPlanes[0].SetNormal( remote.viewaxis[0] );
	parms->clipPlanes[0].FitThroughPoint( remote.vieworg );

	return parms;
}

/*
========================
R_XrayViewBySurface
========================
*/
static viewDef_t *R_XrayViewBySurface( drawSurf_t *drawSurf ) {
	viewDef_t		*parms;
	idPlane			originalPlane, plane;

	// copy the viewport size from the original
	parms = (viewDef_t *)R_FrameAlloc( sizeof( *parms ) );
	*parms = *tr.viewDef;
	parms->renderView.viewID = 0;	// clear to allow player bodies to show up, and suppress view weapons

	parms->isSubview = true;
	parms->isXraySubview = true;
	parms->isPortalSkyView = false;
	parms->drewPortalSky = false;
	parms->preyPortalView = false;	// DUDE: only a Prey portal's own view clips obliquely

	return parms;
}

/*
===============
R_RemoteRender
===============
*/
static void R_RemoteRender( drawSurf_t *surf, textureStage_t *stage ) {
	viewDef_t		*parms;

	// remote views can be reused in a single frame
	if ( stage->dynamicFrameCount == tr.frameCount ) {
		return;
	}

	// if the entity doesn't have a remoteRenderView, do nothing
	if ( !surf->space->entityDef->parms.remoteRenderView ) {
		return;
	}

	// copy the viewport size from the original
	parms = (viewDef_t *)R_FrameAlloc( sizeof( *parms ) );
	*parms = *tr.viewDef;

	parms->isSubview = true;
	parms->isMirror = false;
	parms->isPortalSkyView = false;
	parms->drewPortalSky = false;
	parms->preyPortalView = false;	// DUDE: only a Prey portal's own view clips obliquely

	parms->renderView = *surf->space->entityDef->parms.remoteRenderView;
	parms->renderView.viewID = 0;	// clear to allow player bodies to show up, and suppress view weapons
	parms->viewSpiritEntities = false;	// DUDE: Prey - the camera's own view, not the player's
	parms->initialViewAreaOrigin = parms->renderView.vieworg;

	tr.CropRenderSize( stage->width, stage->height, true );

	parms->renderView.x = 0;
	parms->renderView.y = 0;
	parms->renderView.width = SCREEN_WIDTH;
	parms->renderView.height = SCREEN_HEIGHT;

	tr.RenderViewToViewport( &parms->renderView, &parms->viewport );

	parms->scissor.x1 = 0;
	parms->scissor.y1 = 0;
	parms->scissor.x2 = parms->viewport.x2 - parms->viewport.x1;
	parms->scissor.y2 = parms->viewport.y2 - parms->viewport.y1;

	parms->superView = tr.viewDef;
	parms->subviewSurface = surf;

	// generate render commands for it
	R_RenderView(parms);

	// copy this rendering to the image
	stage->dynamicFrameCount = tr.frameCount;
	if (!stage->image) {
		stage->image = globalImages->scratchImage;
	}

	tr.CaptureRenderToImage( stage->image->imgName );
	tr.UnCrop();
}

/*
=================
R_MirrorRender
=================
*/
void R_MirrorRender( drawSurf_t *surf, textureStage_t *stage, idScreenRect scissor ) {
	viewDef_t		*parms;

	// remote views can be reused in a single frame
	if ( stage->dynamicFrameCount == tr.frameCount ) {
		return;
	}

	// issue a new view command
	parms = R_MirrorViewBySurface( surf );
	if ( !parms ) {
		return;
	}

	tr.CropRenderSize( stage->width, stage->height, true );

	parms->renderView.x = 0;
	parms->renderView.y = 0;
	parms->renderView.width = SCREEN_WIDTH;
	parms->renderView.height = SCREEN_HEIGHT;

	tr.RenderViewToViewport( &parms->renderView, &parms->viewport );

	parms->scissor.x1 = 0;
	parms->scissor.y1 = 0;
	parms->scissor.x2 = parms->viewport.x2 - parms->viewport.x1;
	parms->scissor.y2 = parms->viewport.y2 - parms->viewport.y1;

	parms->superView = tr.viewDef;
	parms->subviewSurface = surf;

	// triangle culling order changes with mirroring
	parms->isMirror = ( ( (int)parms->isMirror ^ (int)tr.viewDef->isMirror ) != 0 );

	// generate render commands for it
	R_RenderView( parms );

	// copy this rendering to the image
	stage->dynamicFrameCount = tr.frameCount;
	stage->image = globalImages->scratchImage;

	tr.CaptureRenderToImage( stage->image->imgName );
	tr.UnCrop();
}

/*
=================
R_XrayRender
=================
*/
void R_XrayRender( drawSurf_t *surf, textureStage_t *stage, idScreenRect scissor ) {
	viewDef_t		*parms;

	// remote views can be reused in a single frame
	if ( stage->dynamicFrameCount == tr.frameCount ) {
		return;
	}

	// issue a new view command
	parms = R_XrayViewBySurface( surf );
	if ( !parms ) {
		return;
	}

	tr.CropRenderSize( stage->width, stage->height, true );

	parms->renderView.x = 0;
	parms->renderView.y = 0;
	parms->renderView.width = SCREEN_WIDTH;
	parms->renderView.height = SCREEN_HEIGHT;

	tr.RenderViewToViewport( &parms->renderView, &parms->viewport );

	parms->scissor.x1 = 0;
	parms->scissor.y1 = 0;
	parms->scissor.x2 = parms->viewport.x2 - parms->viewport.x1;
	parms->scissor.y2 = parms->viewport.y2 - parms->viewport.y1;

	parms->superView = tr.viewDef;
	parms->subviewSurface = surf;

	// triangle culling order changes with mirroring
	parms->isMirror = ( ( (int)parms->isMirror ^ (int)tr.viewDef->isMirror ) != 0 );

	// generate render commands for it
	R_RenderView( parms );

	// copy this rendering to the image
	stage->dynamicFrameCount = tr.frameCount;
	stage->image = globalImages->scratchImage2;

	tr.CaptureRenderToImage( stage->image->imgName );
	tr.UnCrop();
}

/*
==================
R_GenerateSurfaceSubview
==================
*/
bool	R_GenerateSurfaceSubview( drawSurf_t *drawSurf ) {
	idBounds		ndcBounds;
	viewDef_t		*parms;
	const idMaterial		*shader;

	// for testing the performance hit
	if ( r_skipSubviews.GetBool() ) {
		return false;
	}

	if ( R_PreciseCullSurface( drawSurf, ndcBounds ) ) {
		return false;
	}

	shader = drawSurf->material;

	// never recurse through a subview surface that we are
	// already seeing through
	for ( parms = tr.viewDef ; parms ; parms = parms->superView ) {
		if ( parms->subviewSurface
			&& parms->subviewSurface->geo == drawSurf->geo
			&& parms->subviewSurface->space->entityDef == drawSurf->space->entityDef ) {
			break;
		}
	}
	if ( parms ) {
		return false;
	}

	// crop the scissor bounds based on the precise cull
	idScreenRect	scissor;

	idScreenRect	*v = &tr.viewDef->viewport;
	scissor.x1 = v->x1 + (int)( (v->x2 - v->x1 + 1 ) * 0.5f * ( ndcBounds[0][0] + 1.0f ));
	scissor.y1 = v->y1 + (int)( (v->y2 - v->y1 + 1 ) * 0.5f * ( ndcBounds[0][1] + 1.0f ));
	scissor.x2 = v->x1 + (int)( (v->x2 - v->x1 + 1 ) * 0.5f * ( ndcBounds[1][0] + 1.0f ));
	scissor.y2 = v->y1 + (int)( (v->y2 - v->y1 + 1 ) * 0.5f * ( ndcBounds[1][1] + 1.0f ));

	// nudge a bit for safety
	scissor.Expand();

	scissor.Intersect( tr.viewDef->scissor );

	if ( scissor.IsEmpty() ) {
		// cropped out
		return false;
	}

	// DG: r_lockSurfaces needs special treatment
	if ( r_lockSurfaces.GetBool() && tr.viewDef == tr.primaryView ) {
		// we need the scissor for the "real" viewDef (actual camera position etc)
		// so mirrors don't "float around" when looking around with r_lockSurfaces enabled
		// So do the same calculation as before, but with real viewDef (but don't replace
		// calculation above, so the whole mirror or whatever is skipped if not visible in
		// locked view!)
		viewDef_t* origViewDef = tr.viewDef;
		tr.viewDef = &tr.lockSurfacesRealViewDef;
		R_PreciseCullSurface( drawSurf, ndcBounds );

		idScreenRect origScissor = scissor;

		idScreenRect	*v2 = &tr.viewDef->viewport;
		scissor.x1 = v2->x1 + (int)( (v2->x2 - v2->x1 + 1 ) * 0.5f * ( ndcBounds[0][0] + 1.0f ));
		scissor.y1 = v2->y1 + (int)( (v2->y2 - v2->y1 + 1 ) * 0.5f * ( ndcBounds[0][1] + 1.0f ));
		scissor.x2 = v2->x1 + (int)( (v2->x2 - v2->x1 + 1 ) * 0.5f * ( ndcBounds[1][0] + 1.0f ));
		scissor.y2 = v2->y1 + (int)( (v2->y2 - v2->y1 + 1 ) * 0.5f * ( ndcBounds[1][1] + 1.0f ));

		// nudge a bit for safety
		scissor.Expand();

		scissor.Intersect( tr.viewDef->scissor );

		// TBH I'm not 100% happy with how this is handled - you won't get reliable information
		// on what's rendered in a mirror this way. Intersecting with the orig. scissor looks "best".
		// For handling this "properly" we'd need the whole "locked viewDef vs real viewDef" thing
		// for every subview (instead of just once for the primaryView) which would be a lot of
		// work for a corner case...
		scissor.Intersect( origScissor );
		tr.viewDef = origViewDef;
	} // DG end

	// see what kind of subview we are making
	if ( shader->GetSort() != SS_SUBVIEW ) {
		for ( int i = 0 ; i < shader->GetNumStages() ; i++ ) {
			const shaderStage_t	*stage = shader->GetStage( i );
			switch ( stage->texture.dynamic ) {
			case DI_REMOTE_RENDER:
				R_RemoteRender( drawSurf, const_cast<textureStage_t *>(&stage->texture) );
				break;
			case DI_MIRROR_RENDER:
				R_MirrorRender( drawSurf, const_cast<textureStage_t *>(&stage->texture), scissor );
				break;
			case DI_XRAY_RENDER:
				R_XrayRender( drawSurf, const_cast<textureStage_t *>(&stage->texture), scissor );
				break;
			}
		}
		return true;
	}

	// issue a new view command: Prey's game portal (DUDE) or a mirror
	if ( shader->GetPreyDirectPortal() >= 0 ) {
		parms = R_PreyPortalViewBySurface( drawSurf );
	} else {
		parms = R_MirrorViewBySurface( drawSurf );
	}
	if ( !parms ) {
		return false;
	}

	parms->scissor = scissor;
	parms->superView = tr.viewDef;
	parms->subviewSurface = drawSurf;

	// triangle culling order changes with mirroring
	parms->isMirror = ( ( (int)parms->isMirror ^ (int)tr.viewDef->isMirror ) != 0 );

	// generate render commands for it
	R_RenderView( parms );

	return true;
}

/*
================
R_PortalSkyCameraForView

DUDE: the sky camera for this view. Prey's skyboxes are sky windows, each looking through its own
camera (portalSkyEntities); of the ones this view draws, the camera of the nearest. The renderer
draws one sky per view, so where two windows with different cameras are on screen together the
farther one shows the nearer one's sky. Otherwise (one camera, other titles) the world's camera.
================
*/
static idVec3 R_PortalSkyCameraForView( const viewDef_t *view, const idRenderWorldLocal *world ) {
	idVec3 origin = world->portalSkyCameraOrigin;
	if ( world->portalSkyEntities.Num() < 2 ) {
		return origin;
	}
	float bestDistance = idMath::INFINITY;
	for ( int i = 0; i < view->numDrawSurfs; i++ ) {
		const drawSurf_t *surf = view->drawSurfs[i];
		if ( surf->material == NULL || surf->material->GetSort() != SS_PORTAL_SKY || surf->space == NULL || surf->space->entityDef == NULL ) {
			continue;
		}
		const idRenderEntityLocal *def = surf->space->entityDef;
		for ( int e = 0; e < world->portalSkyEntities.Num(); e++ ) {
			if ( world->portalSkyEntities[e].entityIndex != def->index ) {
				continue;
			}
			idBounds bounds;
			bounds.FromTransformedBounds( def->referenceBounds, def->parms.origin, def->parms.axis );
			const float distance = bounds.ShortestDistance( view->renderView.vieworg );
			if ( distance < bestDistance ) {
				bestDistance = distance;
				origin = world->portalSkyEntities[e].cameraOrigin;
			}
			break;
		}
	}
	return origin;
}

/*
================
R_PortalSkyRender

DUDE: the portal sky as a subview of the primary view. A game that sets a sky camera
(idRenderWorld::SetPortalSkyCamera; the null game does, for Quake 4 and RoE maps) gets the
sky rendered from there with the primary view's direction and field of view, as Quake 4's
idPlayerView::SingleView renders it - but nested in this view rather than as a second
top-level view, so the temporal and RT passes (FSR2, NRD, ReSTIR, the once-per-frame RT
staging) only ever see the player's view. The backend captures the sky into _portalSky (and
_currentRender, for RoE's portalSky surfaces), clears the colour again, and this view puts it
behind its world (RB_RHI_PortalSkyComposite).

Rendered only when an area this view reached shows sky (Quake 4's idGameLocal test through
HasSkybox; a map without the .proc data always qualifies). Called after the view's RT
staging, so the sky never takes the frame's once-per-frame slots.
================
*/
bool R_PortalSkyRender( void ) {
	viewDef_t *parent = tr.viewDef;
	// the player's view, a glass probe face (bakeGlassProbe: six tile-sized top-level views that
	// are not window views) - else the probe's sky directions show whatever _currentRender last
	// held through RoE's portal_sky surfaces, a stale picture of the player's view - and the
	// player's view as the game renders it into a crop: Quake 4's, RoE's and Lost Mission's double
	// vision and berserk vision (the original games rendered their sky there too; without it the
	// sky stayed black)
	if ( parent == NULL || parent->isSubview || ( !parent->isWindowView && !parent->isCropView && !tr.takingEnvProbe )
	     || parent->viewEntitys == NULL ) {
		return false;
	}
	idRenderWorldLocal *world = static_cast<idRenderWorldLocal *>( parent->renderWorld );
	// DUDE: Quake 4's "Enable detailed sky: No" (r_skipSky, quake4/SettingsQ4.h)
	if ( world == NULL || !world->portalSkyCameraSet || R_Q4SkipSky() ) {
		return false;
	}
	if ( world->areaSkies.Num() > 0 && !parent->seesSkyArea ) {
		return false;		// recorded during the view's portal flood (AddAreaRefs)
	}

	const idVec3 skyOrigin = R_PortalSkyCameraForView( parent, world );

	viewDef_t *parms = (viewDef_t *)R_FrameAlloc( sizeof( *parms ) );
	*parms = *parent;
	parms->renderView.viewID = 0;		// like every subview: no view weapons, no per-player emissive sets
	parms->renderView.vieworg = skyOrigin;
	parms->initialViewAreaOrigin = skyOrigin;
	parms->isSubview = true;
	parms->isXraySubview = false;
	parms->isPortalSkyView = true;
	parms->drewPortalSky = false;
	parms->numClipPlanes = 0;
	parms->superView = parent;
	parms->subviewSurface = NULL;

	R_RenderView( parms );

	parent->drewPortalSky = true;
	return true;
}

/*
================
R_GenerateSubViews

If we need to render another view to complete the current view,
generate it first.

It is important to do this after all drawSurfs for the current
view have been generated, because it may create a subview which
would change tr.viewCount.
================
*/
bool R_GenerateSubViews( void ) {
	drawSurf_t		*drawSurf;
	int				i;
	bool			subviews;
	const idMaterial		*shader;

	// for testing the performance hit
	if ( r_skipSubviews.GetBool() ) {
		return false;
	}

	subviews = false;

	// DUDE: Prey makes the render-map subviews (remote screens, mirror and xray render maps)
	// before the direct ones (game portals, mirrors), its retail order (openPREY's reading,
	// docs/prey-port.md 3.8 step 7): a render map is drawn in the window's bottom-left corner
	// before it is captured, over whatever a direct view drew there. Doom 3 and Quake 4 keep one
	// walk in sort order (where SS_SUBVIEW comes first).
	const bool preyOrder = GameTitle::Get().title == GAME_TITLE_PREY;
	for ( int pass = 0 ; pass < ( preyOrder ? 2 : 1 ) ; pass++ ) {
		// scan the surfaces until we either find a subview, or determine
		// there are no more subview surfaces.
		for ( i = 0 ; i < tr.viewDef->numDrawSurfs ; i++ ) {
			drawSurf = tr.viewDef->drawSurfs[i];
			shader = drawSurf->material;

			if ( !shader || !shader->HasSubview() ) {
				continue;
			}
			if ( preyOrder && ( shader->GetSort() == SS_SUBVIEW ) != ( pass == 1 ) ) {
				continue;
			}

			if ( R_GenerateSurfaceSubview( drawSurf ) ) {
				subviews = true;
			}
		}
	}

	return subviews;
}
