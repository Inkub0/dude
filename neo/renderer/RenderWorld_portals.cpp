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
#include "framework/DemoFile.h"
#include "framework/Session.h"
#include "renderer/RenderWorld_local.h"
#include "renderer/ImmediateMode.h"
#include "renderer/VertexCache.h"

#include "renderer/tr_local.h"
#include "idlib/MapFile.h"
#include "renderer/PreyGamePortals.h"
#include "framework/DeclEntityDef.h"

/*


All that is done in these functions is the creation of viewLights
and viewEntitys for the lightDefs and entityDefs that are visible
in the portal areas that can be seen from the current viewpoint.

*/


// if we hit this many planes, we will just stop cropping the
// view down, which is still correct, just conservative
const int MAX_PORTAL_PLANES	= 20;

typedef struct portalStack_s {
	portal_t	*p;
	const struct portalStack_s *next;

	idScreenRect	rect;

	int			numPortalPlanes;
	idPlane		portalPlanes[MAX_PORTAL_PLANES+1];
	// positive side is outside the visible frustum
} portalStack_t;


//====================================================================


/*
===================
idRenderWorldLocal::ScreenRectForWinding
===================
*/
idScreenRect idRenderWorldLocal::ScreenRectFromWinding( const idWinding *w, viewEntity_t *space ) {
	idScreenRect	r;
	int				i;
	idVec3			v;
	idVec3			ndc;
	float			windowX, windowY;

	r.Clear();
	for ( i = 0 ; i < w->GetNumPoints() ; i++ ) {
		R_LocalPointToGlobal( space->modelMatrix, (*w)[i].ToVec3(), v );
		R_GlobalToNormalizedDeviceCoordinates( v, ndc );

		windowX = 0.5f * ( 1.0f + ndc[0] ) * ( tr.viewDef->viewport.x2 - tr.viewDef->viewport.x1 );
		windowY = 0.5f * ( 1.0f + ndc[1] ) * ( tr.viewDef->viewport.y2 - tr.viewDef->viewport.y1 );

		r.AddPoint( windowX, windowY );
	}

	r.Expand();

	return r;
}

/*
===================
PortalIsFoggedOut
===================
*/
bool idRenderWorldLocal::PortalIsFoggedOut( const portal_t *p ) {
	idRenderLightLocal	*ldef;
	const idWinding	*w;
	int			i;
	idPlane		forward;

	ldef = p->doublePortal->fogLight;
	if ( !ldef ) {
		return false;
	}

	// find the current density of the fog
	const idMaterial	*lightShader = ldef->lightShader;
	int		size = sizeof( float ) *lightShader->GetNumRegisters();
	float	*regs =(float *)_alloca( size );

	lightShader->EvaluateRegisters( regs, ldef->parms.shaderParms, tr.viewDef, ldef->parms.referenceSound, &ldef->parms.origin );

	const shaderStage_t	*stage = lightShader->GetStage(0);

	float alpha = regs[ stage->color.registers[3] ];


	// if they left the default value on, set a fog distance of 500
	float	a;

	if ( alpha <= 1.0f ) {
		a = -0.5f / DEFAULT_FOG_DISTANCE;
	} else {
		// otherwise, distance = alpha color
		a = -0.5f / alpha;
	}

	forward[0] = a * tr.viewDef->worldSpace.modelViewMatrix[2];
	forward[1] = a * tr.viewDef->worldSpace.modelViewMatrix[6];
	forward[2] = a * tr.viewDef->worldSpace.modelViewMatrix[10];
	forward[3] = a * tr.viewDef->worldSpace.modelViewMatrix[14];

	w = p->w;
	for ( i = 0 ; i < w->GetNumPoints() ; i++ ) {
		float	d;

		d = forward.Distance( (*w)[i].ToVec3() );
		if ( d < 0.5f ) {
			return false;		// a point not clipped off
		}
	}

	return true;
}

/*
===================
FloodViewThroughArea_r
===================
*/
void idRenderWorldLocal::FloodViewThroughArea_r( const idVec3 origin, int areaNum,
								 const struct portalStack_s *ps ) {
	portal_t*		p;
	float			d;
	portalArea_t *	area;
	const portalStack_t	*check;
	portalStack_t	newStack;
	int				i, j;
	idVec3			v1, v2;
	int				addPlanes;
	idFixedWinding	w;		// we won't overflow because MAX_PORTAL_PLANES = 20

	area = &portalAreas[ areaNum ];

	// cull models and lights to the current collection of planes
	AddAreaRefs( areaNum, ps );

	if ( areaScreenRect[areaNum].IsEmpty() ) {
		areaScreenRect[areaNum] = ps->rect;
	} else {
		areaScreenRect[areaNum].Union( ps->rect );
	}

	// go through all the portals
	for ( p = area->portals; p; p = p->next ) {
		// an enclosing door may have sealed the portal off
		if ( p->doublePortal->blockingBits & PS_BLOCK_VIEW ) {
			continue;
		}

		// make sure this portal is facing away from the view
		d = p->plane.Distance( origin );
		if ( d < -0.1f ) {
			continue;
		}

		// make sure the portal isn't in our stack trace,
		// which would cause an infinite loop
		for ( check = ps; check; check = check->next ) {
			if ( check->p == p ) {
				break;		// don't recursively enter a stack
			}
		}
		if ( check ) {
			continue;	// already in stack
		}

		// if we are very close to the portal surface, don't bother clipping
		// it, which tends to give epsilon problems that make the area vanish
		if ( d < 1.0f ) {

			// go through this portal
			newStack = *ps;
			newStack.p = p;
			newStack.next = ps;
			FloodViewThroughArea_r( origin, p->intoArea, &newStack );
			continue;
		}

		// clip the portal winding to all of the planes
		w = *p->w;
		for ( j = 0; j < ps->numPortalPlanes; j++ ) {
			if ( !w.ClipInPlace( -ps->portalPlanes[j], 0 ) ) {
				break;
			}
		}
		if ( !w.GetNumPoints() ) {
			continue;	// portal not visible
		}

		// see if it is fogged out
		if ( PortalIsFoggedOut( p ) ) {
			continue;
		}

		// DUDE: Quake 4 portal fade - past fadeNear the portal fades to its fade image; past
		// fadeFar it is opaque, so nothing behind it can show and the flood stops there
		const doublePortal_t *dp = p->doublePortal;
		if ( dp->fadeMaterial != NULL && d > dp->fadeNear ) {
			AddPortalFade( p, d );
			if ( d >= dp->fadeFar ) {
				continue;
			}
		}

		// go through this portal
		newStack.p = p;
		newStack.next = ps;

		// find the screen pixel bounding box of the remaining portal
		// so we can scissor things outside it
		newStack.rect = ScreenRectFromWinding( &w, &tr.identitySpace );

		// slop might have spread it a pixel outside, so trim it back
		newStack.rect.Intersect( ps->rect );

		// generate a set of clipping planes that will further restrict
		// the visible view beyond just the scissor rect

		addPlanes = w.GetNumPoints();
		if ( addPlanes > MAX_PORTAL_PLANES ) {
			addPlanes = MAX_PORTAL_PLANES;
		}

		newStack.numPortalPlanes = 0;
		for ( i = 0; i < addPlanes; i++ ) {
			j = i+1;
			if ( j == w.GetNumPoints() ) {
				j = 0;
			}

			v1 = origin - w[i].ToVec3();
			v2 = origin - w[j].ToVec3();

			newStack.portalPlanes[newStack.numPortalPlanes].Normal().Cross( v2, v1 );

			// if it is degenerate, skip the plane
			if ( newStack.portalPlanes[newStack.numPortalPlanes].Normalize() < 0.01f ) {
				continue;
			}
			newStack.portalPlanes[newStack.numPortalPlanes].FitThroughPoint( origin );

			newStack.numPortalPlanes++;
		}

		// the last stack plane is the portal plane
		newStack.portalPlanes[newStack.numPortalPlanes] = p->plane;
		newStack.numPortalPlanes++;

		FloodViewThroughArea_r( origin, p->intoArea, &newStack );
	}
}

/*
===================
AddPortalFade

DUDE: Quake 4's portal fade. A portal the .proc gives "( fadeImage distanceNear distanceFar )"
- in the retail data nine glass windows of mcc_1 / mcc_2, "_black" over 150..200 or 256..512
units - is covered by its fade image as the view moves away: transparent up to distanceNear,
opaque from distanceFar, by the view's distance to the portal plane. Drawn as a translucent quad
over the whole portal with the fade image's implicit material ("blend blend", "colored": colour
and alpha from the shader parms; "_black" is an opaque image tinted black, sorted before the
decals so the window's glass pane draws over it - see the .proc loader), once per view however
many flood paths reach the portal. Both windings are emitted, so either side faces the view.
Decals and translucents beyond the portal also sort after it, so they are not dimmed while the
fade is partial; once it is opaque the flood no longer reaches them.
===================
*/
void idRenderWorldLocal::AddPortalFade( const portal_t *p, float distance ) {
	doublePortal_t *dp = p->doublePortal;
	if ( dp->fadeViewCount == tr.viewCount ) {
		return;
	}
	dp->fadeViewCount = tr.viewCount;

	const float range = dp->fadeFar - dp->fadeNear;
	const float alpha = range > 0.0f ? idMath::ClampFloat( 0.0f, 1.0f, ( distance - dp->fadeNear ) / range ) : 1.0f;
	const idWinding *w = p->w;
	if ( alpha <= 0.0f || w == NULL || w->GetNumPoints() < 3 ) {
		return;
	}

	const int numVerts = w->GetNumPoints();
	srfTriangles_t *tri = (srfTriangles_t *)R_ClearedFrameAlloc( sizeof( *tri ) );
	tri->numVerts = numVerts;
	tri->numIndexes = ( numVerts - 2 ) * 6;
	tri->indexes = (glIndex_t *)R_FrameAlloc( tri->numIndexes * sizeof( tri->indexes[0] ) );
	idDrawVert *verts = (idDrawVert *)_alloca16( numVerts * sizeof( idDrawVert ) );
	tri->bounds.Clear();
	for ( int i = 0; i < numVerts; i++ ) {
		verts[i].Clear();
		verts[i].xyz = (*w)[i].ToVec3();
		verts[i].color[0] = verts[i].color[1] = verts[i].color[2] = verts[i].color[3] = 255;
		tri->bounds.AddPoint( verts[i].xyz );
	}
	int n = 0;
	for ( int i = 1; i < numVerts - 1; i++ ) {
		tri->indexes[n++] = 0;
		tri->indexes[n++] = i;
		tri->indexes[n++] = i + 1;
		tri->indexes[n++] = 0;
		tri->indexes[n++] = i + 1;
		tri->indexes[n++] = i;
	}
	tri->ambientCache = vertexCache.AllocFrameTemp( verts, numVerts * sizeof( idDrawVert ) );
	if ( !tri->ambientCache ) {
		return;
	}

	renderEntity_t *parms = (renderEntity_t *)R_ClearedFrameAlloc( sizeof( *parms ) );
	parms->shaderParms[SHADERPARM_RED] = dp->fadeColor.x;
	parms->shaderParms[SHADERPARM_GREEN] = dp->fadeColor.y;
	parms->shaderParms[SHADERPARM_BLUE] = dp->fadeColor.z;
	parms->shaderParms[SHADERPARM_ALPHA] = alpha;

	// the flood runs before R_AddModelSurfaces, which starts the view's surface list afresh:
	// keep the quad until R_AddPortalFadeSurfaces adds it
	portalFade_t *fade = (portalFade_t *)R_FrameAlloc( sizeof( *fade ) );
	fade->tri = tri;
	fade->parms = parms;
	fade->material = dp->fadeMaterial;
	fade->next = tr.viewDef->portalFades;
	tr.viewDef->portalFades = fade;
}

/*
===================
R_AddPortalFadeSurfaces

DUDE: adds the Quake 4 portal fades this view's flood found (AddPortalFade) to its surfaces.
Called right after R_AddModelSurfaces, which starts the list.
===================
*/
void R_AddPortalFadeSurfaces( void ) {
	for ( const portalFade_t *fade = tr.viewDef->portalFades; fade != NULL; fade = fade->next ) {
		R_AddDrawSurf( fade->tri, &tr.viewDef->worldSpace, fade->parms, fade->material, tr.viewDef->scissor );
	}
}

/*
=======================
FlowViewThroughPortals

Finds viewLights and viewEntities by flowing from an origin through the visible portals.
origin point can see into.  The planes array defines a volume (positive
sides facing in) that should contain the origin, such as a view frustum or a point light box.
Zero planes assumes an unbounded volume.
=======================
*/
void idRenderWorldLocal::FlowViewThroughPortals( const idVec3 origin, int numPlanes, const idPlane *planes ) {
	portalStack_t	ps;
	int				i;

	ps.next = NULL;
	ps.p = NULL;

	for ( i = 0 ; i < numPlanes ; i++ ) {
		ps.portalPlanes[i] = planes[i];
	}

	ps.numPortalPlanes = numPlanes;
	ps.rect = tr.viewDef->scissor;

	if ( tr.viewDef->areaNum < 0 ){

		for ( i = 0; i < numPortalAreas; i++ ) {
			areaScreenRect[i] = tr.viewDef->scissor;
		}

		// if outside the world, mark everything
		for ( i = 0 ; i < numPortalAreas ; i++ ) {
			AddAreaRefs( i, &ps );
		}
	} else {

		for ( i = 0; i < numPortalAreas; i++ ) {
			areaScreenRect[i].Clear();
		}

		// flood out through portals, setting area viewCount
		FloodViewThroughArea_r( origin, tr.viewDef->areaNum, &ps );
	}
}

//==================================================================================================


/*
===================
FloodLightThroughArea_r
===================
*/
void idRenderWorldLocal::FloodLightThroughArea_r( idRenderLightLocal *light, int areaNum,
								 const struct portalStack_s *ps ) {
	portal_t*		p;
	float			d;
	portalArea_t *	area;
	const portalStack_t	*check, *firstPortalStack = NULL;
	portalStack_t	newStack;
	int				i, j;
	idVec3			v1, v2;
	int				addPlanes;
	idFixedWinding	w;		// we won't overflow because MAX_PORTAL_PLANES = 20

	area = &portalAreas[ areaNum ];

	// add an areaRef
	AddLightRefToArea( light, area );

	// go through all the portals
	for ( p = area->portals; p; p = p->next ) {
		// make sure this portal is facing away from the view
		d = p->plane.Distance( light->globalLightOrigin );
		if ( d < -0.1f ) {
			continue;
		}

		// make sure the portal isn't in our stack trace,
		// which would cause an infinite loop
		for ( check = ps; check; check = check->next ) {
			firstPortalStack = check;
			if ( check->p == p ) {
				break;		// don't recursively enter a stack
			}
		}
		if ( check ) {
			continue;	// already in stack
		}

		// if we are very close to the portal surface, don't bother clipping
		// it, which tends to give epsilon problems that make the area vanish
		if ( d < 1.0f ) {
			// go through this portal
			newStack = *ps;
			newStack.p = p;
			newStack.next = ps;
			FloodLightThroughArea_r( light, p->intoArea, &newStack );
			continue;
		}

		// clip the portal winding to all of the planes
		w = *p->w;
		for ( j = 0; j < ps->numPortalPlanes; j++ ) {
			if ( !w.ClipInPlace( -ps->portalPlanes[j], 0 ) ) {
				break;
			}
		}
		if ( !w.GetNumPoints() ) {
			continue;	// portal not visible
		}
		// also always clip to the original light planes, because they aren't
		// necessarily extending to infinitiy like a view frustum
		for ( j = 0; j < firstPortalStack->numPortalPlanes; j++ ) {
			if ( !w.ClipInPlace( -firstPortalStack->portalPlanes[j], 0 ) ) {
				break;
			}
		}
		if ( !w.GetNumPoints() ) {
			continue;	// portal not visible
		}

		// go through this portal
		newStack.p = p;
		newStack.next = ps;

		// generate a set of clipping planes that will further restrict
		// the visible view beyond just the scissor rect

		addPlanes = w.GetNumPoints();
		if ( addPlanes > MAX_PORTAL_PLANES ) {
			addPlanes = MAX_PORTAL_PLANES;
		}

		newStack.numPortalPlanes = 0;
		for ( i = 0; i < addPlanes; i++ ) {
			j = i+1;
			if ( j == w.GetNumPoints() ) {
				j = 0;
			}

			v1 = light->globalLightOrigin - w[i].ToVec3();
			v2 = light->globalLightOrigin - w[j].ToVec3();

			newStack.portalPlanes[newStack.numPortalPlanes].Normal().Cross( v2, v1 );

			// if it is degenerate, skip the plane
			if ( newStack.portalPlanes[newStack.numPortalPlanes].Normalize() < 0.01f ) {
				continue;
			}
			newStack.portalPlanes[newStack.numPortalPlanes].FitThroughPoint( light->globalLightOrigin );

			newStack.numPortalPlanes++;
		}

		FloodLightThroughArea_r( light, p->intoArea, &newStack );
	}
}


/*
=======================
FlowLightThroughPortals

Adds an arearef in each area that the light center flows into.
This can only be used for shadow casting lights that have a generated
prelight, because shadows are cast from back side which may not be in visible areas.
=======================
*/
void idRenderWorldLocal::FlowLightThroughPortals( idRenderLightLocal *light ) {
	portalStack_t	ps;
	int				i;

	// if the light origin areaNum is not in a valid area,
	// the light won't have any area refs
	if ( light->areaNum == -1 ) {
		return;
	}

	memset( &ps, 0, sizeof( ps ) );

	ps.numPortalPlanes = 6;
	for ( i = 0 ; i < 6 ; i++ ) {
		ps.portalPlanes[i] = light->frustum[i];
	}

	FloodLightThroughArea_r( light, light->areaNum, &ps );
}

//======================================================================================================

/*
===================
idRenderWorldLocal::FloodFrustumAreas_r
===================
*/
areaNumRef_t *idRenderWorldLocal::FloodFrustumAreas_r( const idFrustum &frustum, const int areaNum, const idBounds &bounds, areaNumRef_t *areas ) {
	portal_t *p;
	portalArea_t *portalArea;
	idBounds newBounds;
	areaNumRef_t *a;

	portalArea = &portalAreas[ areaNum ];

	// go through all the portals
	for ( p = portalArea->portals; p; p = p->next ) {

		// check if we already visited the area the portal leads to
		for ( a = areas; a; a = a->next ) {
			if ( a->areaNum == p->intoArea ) {
				break;
			}
		}
		if ( a ) {
			continue;
		}

		// the frustum origin must be at the front of the portal plane
		if ( p->plane.Side( frustum.GetOrigin(), 0.1f ) == SIDE_BACK ) {
			continue;
		}

		// the frustum must cross the portal plane
		if ( frustum.PlaneSide( p->plane, 0.0f ) != PLANESIDE_CROSS ) {
			continue;
		}

		// get the bounds for the portal winding projected in the frustum
		frustum.ProjectionBounds( *p->w, newBounds );

		newBounds.IntersectSelf( bounds );

		if ( newBounds[0][0] > newBounds[1][0] || newBounds[0][1] > newBounds[1][1] || newBounds[0][2] > newBounds[1][2] ) {
			continue;
		}

		newBounds[1][0] = frustum.GetFarDistance();

		a = areaNumRefAllocator.Alloc();
		a->areaNum = p->intoArea;
		a->next = areas;
		areas = a;

		areas = FloodFrustumAreas_r( frustum, p->intoArea, newBounds, areas );
	}

	return areas;
}

/*
===================
idRenderWorldLocal::FloodFrustumAreas

  Retrieves all the portal areas the frustum floods into where the frustum starts in the given areas.
  All portals are assumed to be open.
===================
*/
areaNumRef_t *idRenderWorldLocal::FloodFrustumAreas( const idFrustum &frustum, areaNumRef_t *areas ) {
	idBounds bounds;
	areaNumRef_t *a;

	// bounds that cover the whole frustum
	bounds[0].Set( frustum.GetNearDistance(), -1.0f, -1.0f );
	bounds[1].Set( frustum.GetFarDistance(), 1.0f, 1.0f );

	for ( a = areas; a; a = a->next ) {
		areas = FloodFrustumAreas_r( frustum, a->areaNum, bounds, areas );
	}

	return areas;
}


/*
=======================================================================

R_FindViewLightsAndEntities

=======================================================================
*/

/*
================
CullEntityByPortals

Return true if the entity reference bounds do not intersect the current portal chain.
================
*/
bool idRenderWorldLocal::CullEntityByPortals( const idRenderEntityLocal *entity, const portalStack_t *ps ) {

	if ( !r_useEntityCulling.GetBool() ) {
		return false;
	}

	// try to cull the entire thing using the reference bounds.
	// we do not yet do callbacks or dynamic model creation,
	// because we want to do all touching of the model after
	// we have determined all the lights that may effect it,
	// which optimizes cache usage
	if ( R_CullLocalBox( entity->referenceBounds, entity->modelMatrix,
							ps->numPortalPlanes, ps->portalPlanes ) ) {
		return true;
	}

	return false;
}

/*
===================
AddAreaEntityRefs

Any models that are visible through the current portalStack will
have their scissor
===================
*/
void idRenderWorldLocal::AddAreaEntityRefs( int areaNum, const portalStack_t *ps ) {
	areaReference_t		*ref;
	idRenderEntityLocal	*entity;
	portalArea_t		*area;
	viewEntity_t		*vEnt;
	idBounds			b;

	area = &portalAreas[ areaNum ];

	for ( ref = area->entityRefs.areaNext ; ref != &area->entityRefs ; ref = ref->areaNext ) {
		entity = ref->entity;

		// debug tool to allow viewing of only one entity at a time
		if ( r_singleEntity.GetInteger() >= 0 && r_singleEntity.GetInteger() != entity->index ) {
			continue;
		}

		// remove decals that are completely faded away
		R_FreeEntityDefFadedDecals( entity, tr.viewDef->renderView.time );

		// check for completely suppressing the model
		if ( !r_skipSuppress.GetBool() ) {
			if ( entity->parms.suppressSurfaceInViewID
					&& entity->parms.suppressSurfaceInViewID == tr.viewDef->renderView.viewID ) {
				continue;
			}
			if ( entity->parms.allowSurfaceInViewID
					&& entity->parms.allowSurfaceInViewID != tr.viewDef->renderView.viewID ) {
				continue;
			}
			// DUDE: Prey's spirit visibility
			if ( entity->preySpiritVisibility != 0
					&& ( entity->preySpiritVisibility == 1 ) != tr.viewDef->viewSpiritEntities ) {
				continue;
			}
		}

		// cull reference bounds
		if ( CullEntityByPortals( entity, ps ) ) {
			// we are culled out through this portal chain, but it might
			// still be visible through others
			continue;
		}

		vEnt = R_SetEntityDefViewEntity( entity );

		// possibly expand the scissor rect
		vEnt->scissorRect.Union( ps->rect );
	}
}

/*
================
CullLightByPortals

Return true if the light frustum does not intersect the current portal chain.
The last stack plane is not used because lights are not near clipped.
================
*/
bool idRenderWorldLocal::CullLightByPortals( const idRenderLightLocal *light, const portalStack_t *ps ) {
	int				i, j;
	const srfTriangles_t	*tri;
	float			d;
	idFixedWinding	w;		// we won't overflow because MAX_PORTAL_PLANES = 20

	if ( r_useLightCulling.GetInteger() == 0 ) {
		return false;
	}

	if ( r_useLightCulling.GetInteger() >= 2 ) {
		// exact clip of light faces against all planes
		for ( i = 0; i < 6; i++ ) {
			// the light frustum planes face out from the light,
			// so the planes that have the view origin on the negative
			// side will be the "back" faces of the light, which must have
			// some fragment inside the portalStack to be visible
			if ( light->frustum[i].Distance( tr.viewDef->renderView.vieworg ) >= 0 ) {
				continue;
			}

			// get the exact winding for this side
			const idWinding *ow = light->frustumWindings[i];

			// projected lights may have one of the frustums degenerated
			if ( !ow ) {
				continue;
			}

			w = *ow;

			// now check the winding against each of the portalStack planes
			for ( j = 0; j < ps->numPortalPlanes - 1; j++ ) {
				if ( !w.ClipInPlace( -ps->portalPlanes[j] ) ) {
					break;
				}
			}

			if ( w.GetNumPoints() ) {
				// part of the winding is visible through the portalStack,
				// so the light is not culled
				return false;
			}
		}
		// none of the light surfaces were visible
		return true;

	} else {

		// simple point check against each plane
		tri = light->frustumTris;

		// check against frustum planes
		for ( i = 0; i < ps->numPortalPlanes - 1; i++ ) {
			for ( j = 0; j < tri->numVerts; j++ ) {
				d = ps->portalPlanes[i].Distance( tri->verts[j].xyz );
				if ( d < 0.0f ) {
					break;	// point is inside this plane
				}
			}
			if ( j == tri->numVerts ) {
				// all points were outside one of the planes
				tr.pc.c_box_cull_out++;
				return true;
			}
		}
	}

	return false;
}

/*
===================
AddAreaLightRefs

This is the only point where lights get added to the viewLights list
===================
*/
void idRenderWorldLocal::AddAreaLightRefs( int areaNum, const portalStack_t *ps ) {
	areaReference_t		*lref;
	portalArea_t		*area;
	idRenderLightLocal			*light;
	viewLight_t			*vLight;

	area = &portalAreas[ areaNum ];

	for ( lref = area->lightRefs.areaNext ; lref != &area->lightRefs ; lref = lref->areaNext ) {
		light = lref->light;

		// debug tool to allow viewing of only one light at a time
		if ( r_singleLight.GetInteger() >= 0 && r_singleLight.GetInteger() != light->index ) {
			continue;
		}

		// check for being closed off behind a door
		// a light that doesn't cast shadows will still light even if it is behind a door
		if ( r_useLightCulling.GetInteger() >= 3 &&
				!light->parms.noShadows && light->lightShader->LightCastsShadows()
					&& light->areaNum != -1 && !tr.viewDef->connectedAreas[ light->areaNum ] ) {
			continue;
		}

		// cull frustum
		if ( CullLightByPortals( light, ps ) ) {
			// we are culled out through this portal chain, but it might
			// still be visible through others
			continue;
		}

		vLight = R_SetLightDefViewLight( light );

		// expand the scissor rect
		vLight->scissorRect.Union( ps->rect );
	}
}

/*
===================
AddAreaRefs

This may be entered multiple times with different planes
if more than one portal sees into the area
===================
*/
void idRenderWorldLocal::AddAreaRefs( int areaNum, const portalStack_t *ps ) {
	// mark the viewCount, so r_showPortals can display the
	// considered portals
	portalAreas[ areaNum ].viewCount = tr.viewCount;

	// DUDE: R_PortalSkyRender's test. Kept on the view: the area marks above do not survive the
	// view - entity and light reference updates later in the view bump tr.viewCount and re-mark
	// the areas they touch (PushVolumeIntoTree_r)
	if ( areaNum < areaSkies.Num() && areaSkies[areaNum] != 0 ) {
		tr.viewDef->seesSkyArea = true;
	}

	// add the models and lights, using more precise culling to the planes
	AddAreaEntityRefs( areaNum, ps );
	AddAreaLightRefs( areaNum, ps );
}

/*
===================
BuildConnectedAreas_r
===================
*/
void idRenderWorldLocal::BuildConnectedAreas_r( int areaNum ) {
	portalArea_t	*area;
	portal_t		*portal;

	if ( tr.viewDef->connectedAreas[areaNum] ) {
		return;
	}

	tr.viewDef->connectedAreas[areaNum] = true;

	// flood through all non-blocked portals
	area = &portalAreas[ areaNum ];
	for ( portal = area->portals ; portal ; portal = portal->next ) {
		if ( !(portal->doublePortal->blockingBits & PS_BLOCK_VIEW) ) {
			BuildConnectedAreas_r( portal->intoArea );
		}
	}
}

/*
===================
BuildConnectedAreas

This is only valid for a given view, not all views in a frame
===================
*/
void idRenderWorldLocal::BuildConnectedAreas( void ) {
	int		i;

	tr.viewDef->connectedAreas = (bool *)R_FrameAlloc( numPortalAreas
		* sizeof( tr.viewDef->connectedAreas[0] ) );

	// if we are outside the world, we can see all areas
	if ( tr.viewDef->areaNum == -1 ) {
		for ( i = 0 ; i < numPortalAreas ; i++ ) {
			tr.viewDef->connectedAreas[i] = true;
		}
		return;
	}

	// start with none visible, and flood fill from the current area
	memset( tr.viewDef->connectedAreas, 0, numPortalAreas * sizeof( tr.viewDef->connectedAreas[0] ) );
	BuildConnectedAreas_r( tr.viewDef->areaNum );
}

/*
=============
FindViewLightsAndEntites

All the modelrefs and lightrefs that are in visible areas
will have viewEntitys and viewLights created for them.

The scissorRects on the viewEntitys and viewLights may be empty if
they were considered, but not actually visible.
=============
*/
void idRenderWorldLocal::FindViewLightsAndEntities( void ) {
	// clear the visible lightDef and entityDef lists
	tr.viewDef->viewLights = NULL;
	tr.viewDef->viewEntitys = NULL;

	// find the area to start the portal flooding in
	if ( !r_usePortals.GetBool() ) {
		// debug tool to force no portal culling
		tr.viewDef->areaNum = -1;
	} else {
		tr.viewDef->areaNum = PointInArea( tr.viewDef->initialViewAreaOrigin );
	}

	// determine all possible connected areas for
	// light-behind-door culling
	BuildConnectedAreas();

	// bump the view count, invalidating all
	// visible areas
	tr.viewCount++;
	tr.viewDef->seesSkyArea = false;		// DUDE: set by AddAreaRefs during the flood below
	tr.viewDef->portalFades = NULL;			// DUDE: AddPortalFade, during the flood below (a subview's copy starts empty)

	// flow through all the portals and add models / lights
	if ( r_singleArea.GetBool() ) {
		// if debugging, only mark this area
		// if we are outside the world, don't draw anything
		if ( tr.viewDef->areaNum >= 0 ) {
			portalStack_t	ps;
			int				i;
			static int lastPrintedAreaNum;

			if ( tr.viewDef->areaNum != lastPrintedAreaNum ) {
				lastPrintedAreaNum = tr.viewDef->areaNum;
				common->Printf( "entering portal area %i\n", tr.viewDef->areaNum );
			}

			for ( i = 0 ; i < 5 ; i++ ) {
				ps.portalPlanes[i] = tr.viewDef->frustum[i];
			}
			ps.numPortalPlanes = 5;
			ps.rect = tr.viewDef->scissor;

			AddAreaRefs( tr.viewDef->areaNum, &ps );
		}
	} else {
		// note that the center of projection for flowing through portals may
		// be a different point than initialViewAreaOrigin for subviews that
		// may have the viewOrigin in a solid/invalid area
		FlowViewThroughPortals( tr.viewDef->renderView.vieworg, 5, tr.viewDef->frustum );
	}
}

/*
==============
NumPortals
==============
*/
int idRenderWorldLocal::NumPortals( void ) const {
	return numInterAreaPortals;
}

/*
==============
FindPortal

Game code uses this to identify which portals are inside doors.
Returns 0 if no portal contacts the bounds
==============
*/
qhandle_t idRenderWorldLocal::FindPortal( const idBounds &b ) const {
	int				i, j;
	idBounds		wb;
	doublePortal_t	*portal;
	idWinding		*w;

	for ( i = 0 ; i < numInterAreaPortals ; i++ ) {
		portal = &doublePortals[i];
		w = portal->portals[0]->w;

		wb.Clear();
		for ( j = 0 ; j < w->GetNumPoints() ; j++ ) {
			wb.AddPoint( (*w)[j].ToVec3() );
		}
		if ( wb.IntersectsBounds( b ) ) {
			return i + 1;
		}
	}

	return 0;
}

/*
=============
FloodConnectedAreas
=============
*/
void	idRenderWorldLocal::FloodConnectedAreas( portalArea_t *area, int portalAttributeIndex ) {
	if ( area->connectedAreaNum[portalAttributeIndex] == connectedAreaNum ) {
		return;
	}
	area->connectedAreaNum[portalAttributeIndex] = connectedAreaNum;

	for ( portal_t *p = area->portals ; p ; p = p->next ) {
		if ( !(p->doublePortal->blockingBits & (1<<portalAttributeIndex) ) ) {
			FloodConnectedAreas( &portalAreas[p->intoArea], portalAttributeIndex );
		}
	}
}

/*
==============
AreasAreConnected

==============
*/
bool	idRenderWorldLocal::AreasAreConnected( int areaNum1, int areaNum2, portalConnection_t connection ) {
	if ( areaNum1 == -1 || areaNum2 == -1 ) {
		return false;
	}
	if ( areaNum1 > numPortalAreas || areaNum2 > numPortalAreas || areaNum1 < 0 || areaNum2 < 0 ) {
		common->Error( "idRenderWorldLocal::AreAreasConnected: bad parms: %i, %i", areaNum1, areaNum2 );
	}

	int	attribute = 0;

	int	intConnection = (int)connection;

	while ( intConnection > 1 ) {
		attribute++;
		intConnection >>= 1;
	}
	if ( attribute >= NUM_PORTAL_ATTRIBUTES_LOCAL || ( 1 << attribute ) != (int)connection ) {
		common->Error( "idRenderWorldLocal::AreasAreConnected: bad connection number: %i\n", (int)connection );
	}

	return portalAreas[areaNum1].connectedAreaNum[attribute] == portalAreas[areaNum2].connectedAreaNum[attribute];
}


/*
==============
SetPortalState

doors explicitly close off portals when shut
==============
*/
void		idRenderWorldLocal::SetPortalState( qhandle_t portal, int blockTypes ) {
	if ( portal == 0 ) {
		return;
	}

	// DUDE: a Prey game portal gates only the game's PVS (RegisterPreyGamePortals)
	if ( preyGamePortal_t *gamePortal = PreyGamePortal( portal ) ) {
		gamePortal->blockingBits = blockTypes;
		return;
	}

	if ( portal < 1 || portal > numInterAreaPortals ) {
		common->Error( "SetPortalState: bad portal number %i", portal );
	}
	int	old = doublePortals[portal-1].blockingBits;
	if ( old == blockTypes ) {
		return;
	}
	doublePortals[portal-1].blockingBits = blockTypes;

	// leave the connectedAreaGroup the same on one side,
	// then flood fill from the other side with a new number for each changed attribute
	for ( int i = 0 ; i < NUM_PORTAL_ATTRIBUTES_LOCAL ; i++ ) {
		if ( ( old ^ blockTypes ) & ( 1 << i ) ) {
			connectedAreaNum++;
			FloodConnectedAreas( &portalAreas[doublePortals[portal-1].portals[1]->intoArea], i );
		}
	}

	if ( session->writeDemo ) {
		session->writeDemo->WriteInt( DS_RENDER );
		session->writeDemo->WriteInt( DC_SET_PORTAL_STATE );
		session->writeDemo->WriteInt( portal );
		session->writeDemo->WriteInt( blockTypes );
	}
}

/*
==============
GetPortalState
==============
*/
int		idRenderWorldLocal::GetPortalState( qhandle_t portal ) {
	if ( portal == 0 ) {
		return 0;
	}

	const preyGamePortal_t *gp = PreyGamePortal( portal );	// DUDE: Prey's game portals
	if ( gp != NULL ) {
		return gp->blockingBits;
	}

	if ( portal < 1 || portal > numInterAreaPortals ) {
		common->Error( "GetPortalState: bad portal number %i", portal );
	}

	return doublePortals[portal-1].blockingBits;
}

/*
=====================
idRenderWorldLocal::ShowPortals

Debugging tool, won't work correctly with SMP or when mirrors are present
=====================
*/
void idRenderWorldLocal::ShowPortals() {
	int			i, j;
	portalArea_t	*area;
	portal_t	*p;
	idWinding	*w;
	idImmediateMode	im;

	// flood out through portals, setting area viewCount
	for ( i = 0 ; i < numPortalAreas ; i++ ) {
		area = &portalAreas[i];
		if ( area->viewCount != tr.viewCount ) {
			continue;
		}
		for ( p = area->portals ; p ; p = p->next ) {
			w = p->w;
			if ( !w ) {
				continue;
			}

			if ( portalAreas[ p->intoArea ].viewCount != tr.viewCount ) {
				// red = can't see
				im.Color3f( 1, 0, 0 );
			} else {
				// green = see through
				im.Color3f( 0, 1, 0 );
			}

			im.Begin( GL_LINE_LOOP );
			for ( j = 0 ; j < w->GetNumPoints() ; j++ ) {
				im.Vertex3fv( (*w)[j].ToFloatPtr() );
			}
			im.End();
		}
	}
}

/*
==============================================================================

DUDE: Prey's game portals

Retail's engine kept, next to the .proc's portals, a link per map entity that
shows or leads to another place, and the game's PVS (Pvs.cpp, GAMEPORTAL_PVS)
flooded through them: whatever stands where a portal, a sky window or a portal
flow marker leads is in the player's PVS, so it thinks and draws (feedingtowerb's
sky camera area holds a hunter). The rules follow openPREY's reading of the
retail binary (src/renderer/RenderWorld_portals.cpp, retail sub_4d2650 /
sub_4d4a90), written again here; docs/prey-port.md 6.1 lists what rests on it.

==============================================================================
*/

/*
==============
R_PreyGamePortalSpawnDict

The spawn-time key/values of a map entity: its entityDef's keys with the map
entity's own epairs laid on top, the way the game would spawn it.
==============
*/
static void R_PreyGamePortalSpawnDict( const idMapEntity *ent, idDict &out ) {
	out.Clear();
	const char *className = ent->epairs.GetString( "classname" );
	const idDecl *def = className[0] ? declManager->FindType( DECL_ENTITYDEF, className, false ) : NULL;
	if ( def != NULL && def->GetState() != DS_DEFAULTED ) {
		out = static_cast<const idDeclEntityDef *>( def )->dict;
	}
	out.Copy( ent->epairs );
}

/*
==============
R_PreyGamePortalOrientation

A spawn dict's orientation: an explicit "rotation" matrix when it carries one,
otherwise assembled from its pitch/angle/roll.
==============
*/
static idMat3 R_PreyGamePortalOrientation( const idDict &dict ) {
	idMat3 rotation;
	if ( dict.GetMatrix( "rotation", NULL, rotation ) ) {
		return rotation;
	}
	idAngles facing;
	facing.pitch = dict.GetFloat( "pitch" );
	facing.yaw = dict.GetFloat( "angle" );
	facing.roll = dict.GetFloat( "roll" );
	return facing.ToMat3();
}

/*
==============
R_PreyGamePortalLinkName

The entity this one links its area to, or NULL. Only a spawned entity (one with
a spawnclass) that has not set "noportal" takes part; its link target is, in
rising priority, "cameraTarget" (portals, sky windows, consoles), a portal
monster's "portal_buddy" when it is itself a "portal", then an info_portalflow's
"portalTarget". The chosen name must belong to an entity present in the map.
==============
*/
static const char *R_PreyGamePortalLinkName( const idDict &dict, const idMapFile *mapFile ) {
	if ( dict.GetString( "spawnclass" )[0] == '\0' || dict.GetInt( "noportal" ) != 0 ) {
		return NULL;
	}
	const char *key = "cameraTarget";
	if ( dict.GetInt( "portal" ) != 0 && dict.FindKey( "portal_buddy" ) != NULL ) {
		key = "portal_buddy";
	}
	if ( dict.FindKey( "portalTarget" ) != NULL ) {
		key = "portalTarget";
	}
	const char *target = dict.GetString( key );
	if ( target[0] == '\0' ) {
		return NULL;
	}
	return const_cast<idMapFile *>( mapFile )->FindEntity( target ) != NULL ? target : NULL;
}

/*
==============
R_PreyGamePortalSquare

The 64-unit square at a link endpoint, wound counter-clockwise as seen from its
area (as the .proc's own portals are), spanning the endpoint axis' side (1) and
up (2) vectors. The game reads the plane's reverse as pointing out of the area,
so here into the portal, against axis 0 (its front).
==============
*/
static void R_PreyGamePortalSquare( const idVec3 &at, const idMat3 &axis, idWinding &w ) {
	static const float side[4] = { +1.0f, +1.0f, -1.0f, -1.0f };
	static const float rise[4] = { +1.0f, -1.0f, -1.0f, +1.0f };
	w.SetNumPoints( 4 );
	for ( int c = 0; c < 4; c++ ) {
		const idVec3 corner = at + axis[1] * ( side[c] * 32.0f ) + axis[2] * ( rise[c] * 32.0f );
		w[c] = idVec5( corner, idVec2( 0.0f, 0.0f ) );
	}
}

/*
==============
idRenderWorldLocal::RegisterPreyGamePortals

The game hands the loaded world's map file here (through RegisterGamePortals)
before it builds the PVS. Each qualifying entity opens a link from its area to
its target's; a portal monster's pair (its target is its own "portal_buddy")
links both ways - unless "portal_noTeleport" - and starts closed, its own end
lifted by "offset_portal". A link whose endpoint lands in no area is skipped,
matching retail.
==============
*/
void idRenderWorldLocal::RegisterPreyGamePortals( const idMapFile *mapFile ) {
	FreePreyGamePortals();
	if ( mapFile == NULL || numPortalAreas <= 0 ) {
		return;
	}

	idMapFile *map = const_cast<idMapFile *>( mapFile );
	idDict here, there;
	int dropped = 0;
	for ( int e = 0; e < map->GetNumEntities(); e++ ) {
		R_PreyGamePortalSpawnDict( map->GetEntity( e ), here );
		const char *linkName = R_PreyGamePortalLinkName( here, mapFile );
		if ( linkName == NULL ) {
			continue;
		}
		const idStr target = linkName;
		R_PreyGamePortalSpawnDict( map->FindEntity( target ), there );

		// index 0 is this entity's end, index 1 its target's
		idVec3 end[2] = { here.GetVector( "origin" ), there.GetVector( "origin" ) };
		const idMat3 axis[2] = { R_PreyGamePortalOrientation( here ), R_PreyGamePortalOrientation( there ) };
		const char *tag[2] = { here.GetString( "name" ), there.GetString( "name" ) };

		const bool pair = target.Icmp( here.GetString( "portal_buddy" ) ) == 0;
		if ( pair ) {
			end[0] += axis[0][2] * here.GetFloat( "offset_portal" );
		}

		const int area[2] = { PointInArea( end[0] ), PointInArea( end[1] ) };
		if ( area[0] < 0 || area[1] < 0 ) {
			common->DPrintf( "game portal '%s' -> '%s': %s outside every area, no link\n",
				here.GetString( "name" ), target.c_str(), area[0] < 0 ? "source" : "target" );
			dropped++;
			continue;
		}

		const bool bothWays = pair && here.GetInt( "portal_noTeleport" ) == 0;
		for ( int from = 0; from <= ( bothWays ? 1 : 0 ); from++ ) {
			const int to = from ^ 1;
			preyGamePortal_t *portal = new preyGamePortal_t;
			portal->src = end[from];
			portal->dst = end[to];
			portal->areas[0] = area[from];
			portal->areas[1] = area[to];
			portal->blockingBits = pair ? PS_BLOCK_ALL : PS_BLOCK_NONE;
			portal->name = tag[from];
			R_PreyGamePortalSquare( portal->src, axis[from], portal->winding );
			preyGamePortals.Append( portal );
		}
	}
	common->Printf( "%i game portals (%i dropped: an end outside every area)\n", preyGamePortals.Num(), dropped );
}

void idRenderWorldLocal::FreePreyGamePortals( void ) {
	preyGamePortals.DeleteContents( true );
}

qhandle_t idRenderWorldLocal::FindPreyGamePortal( const char *name ) const {
	for ( int i = 0; name != NULL && i < preyGamePortals.Num(); i++ ) {
		if ( !preyGamePortals[i]->name.Icmp( name ) ) {
			return numInterAreaPortals + 1 + i;
		}
	}
	return 0;
}

idRenderWorldLocal::preyGamePortal_t *idRenderWorldLocal::PreyGamePortal( qhandle_t handle ) const {
	const int index = handle - numInterAreaPortals - 1;
	return ( index >= 0 && index < preyGamePortals.Num() ) ? preyGamePortals[index] : NULL;
}

int idRenderWorldLocal::NumPreyGamePortalsInArea( int areaNum ) const {
	int count = 0;
	for ( int i = 0; i < preyGamePortals.Num(); i++ ) {
		if ( preyGamePortals[i]->areas[0] == areaNum ) {
			count++;
		}
	}
	return count;
}

qhandle_t idRenderWorldLocal::PreyGamePortalInArea( int areaNum, int index ) const {
	for ( int i = 0; i < preyGamePortals.Num(); i++ ) {
		if ( preyGamePortals[i]->areas[0] == areaNum && index-- == 0 ) {
			return numInterAreaPortals + 1 + i;
		}
	}
	return 0;
}

/*
==============
idRenderWorldLocal::DrawPreyGamePortals

g_showGamePortals: each link's source square, an arrow to its target while open
(green; closed red), and its areas; every link, whatever the mode.
==============
*/
void idRenderWorldLocal::DrawPreyGamePortals( int mode, const idMat3 &viewAxis ) {
	for ( int i = 0; i < preyGamePortals.Num(); i++ ) {
		const preyGamePortal_t *portal = preyGamePortals[i];
		const bool open = ( portal->blockingBits & PS_BLOCK_VIEW ) == 0;
		const idVec4 &color = open ? colorGreen : colorRed;
		DebugWinding( color, portal->winding, vec3_origin, mat3_identity );
		if ( open ) {
			DebugArrow( color, portal->src, portal->dst, 16 );
		}
		DrawText( va( "%i -> %i %s", portal->areas[0], portal->areas[1], portal->name.c_str() ), portal->src + viewAxis[2] * 40.0f, 0.25f, color, viewAxis );
	}
}

/*
==============
R_PreyGamePortalsFromArea

DUDE: see PreyGamePortals.h; the sound world's ResolveOrigin.
==============
*/
int R_PreyGamePortalsFromArea( const idRenderWorld *world, int areaNum, preyGamePortalFlow_t *out, int max ) {
	const idRenderWorldLocal *local = static_cast<const idRenderWorldLocal *>( world );
	int count = 0;
	for ( int i = 0; local != NULL && i < local->preyGamePortals.Num() && count < max; i++ ) {
		const idRenderWorldLocal::preyGamePortal_t *portal = local->preyGamePortals[i];
		if ( portal->areas[0] != areaNum ) {
			continue;
		}
		out[count].toArea = portal->areas[1];
		out[count].blockingBits = portal->blockingBits;
		out[count].src = portal->src;
		out[count].dst = portal->dst;
		count++;
	}
	return count;
}

/*
==============
R_PreyGamePortalMayCarry

DUDE: see PreyGamePortals.h; idSoundEmitterLocal::Spatialize.
==============
*/
bool R_PreyGamePortalMayCarry( const idRenderWorld *world, const idVec3 &from, const idVec3 &to, float maxDistance ) {
	const idRenderWorldLocal *local = static_cast<const idRenderWorldLocal *>( world );
	for ( int i = 0; local != NULL && i < local->preyGamePortals.Num(); i++ ) {
		const idRenderWorldLocal::preyGamePortal_t *portal = local->preyGamePortals[i];
		if ( portal->blockingBits & 8 ) {		// Prey's PS_BLOCK_SOUND
			continue;
		}
		if ( ( portal->src - from ).LengthFast() + ( to - portal->dst ).LengthFast() < maxDistance ) {
			return true;
		}
	}
	return false;
}

/*
==============
R_PreyAppendedMapName

DUDE: see PreyGamePortals.h.
==============
*/
const char *R_PreyAppendedMapName( const idRenderWorld *world ) {
	const idRenderWorldLocal *local = static_cast<const idRenderWorldLocal *>( world );
	return local != NULL ? local->appendedMapName.c_str() : "";
}
