/*
===========================================================================
Doom 3 GPL Source Code (see ArbProgram.h for license header)
===========================================================================
*/

// DUDE: Prey's moving entity deforms (docs/prey-port.md 3.8 step 5).
//
// Prey's game puts a deform type in an entity's shader parm 9 (its SHADERPARM_ANY_DEFORM) and two
// parameters in 10 and 11; its renderer moved the entity's vertices. Nothing documents the moves,
// so they come from clips of retail (3.8 step 5): the bushes' ripple (4), the floating pods (16)
// and the organic pod walls' ripple centre (14), each a sine of the time with parm1 the angular
// speed in radians per second. Retail did it on the CPU when the game re-presented the entity, and
// the meshes are tiny, so DUDE does too: R_EntityDefDynamicModel draws such an entity through a
// copy of its static model made every frame it is seen, whose vertices this moves and whose
// indexes, silhouette and edge data are the model's own (shared, like an MD5 surface's deform
// info, so the stencil shadows and light interactions draw the moved mesh too). Ray tracing keeps
// the model's one undeformed BLAS.

#include "sys/platform.h"
#include "renderer/tr_local.h"
#include "renderer/Model_local.h"
#include "framework/GameTitle.h"

enum {
	PREY_DEFORM_RIPPLE			= 4,
	PREY_DEFORM_RIPPLECENTER	= 14,
	PREY_DEFORM_POD				= 16
};

static const float RIPPLE_TIP_PER_PARM2		= 0.19f;		// an xl bush (parm2 1.85): +-0.35 units at the tips
static const float POD_SWELL_PER_PARM2		= 0.5f;			// a pod (parm2 1): +-0.5 units mid-pod
static const float POD_PHASE_OVER_HEIGHT	= 5.2f;			// radians from the pod's bottom to its top, the top leading
static const float POD_BOTTOM_FADE			= 0.15f;		// the lowest part of the height the swell fades in over
static const float RIPPLECENTER_WAVELENGTH	= 64.0f;		// units between rings (a guess: the frontal clips cannot show it)

/*
=================
R_EntityMovingDeform

The entity's moving deform (PREY_DEFORM_*), 0 = none: Prey only, on a static model.
=================
*/
int R_EntityMovingDeform( const renderEntity_t *parms ) {
	if ( GameTitle::Get().title != GAME_TITLE_PREY || parms->hModel == NULL || parms->hModel->IsDynamicModel() != DM_STATIC ) {
		return 0;
	}
	const int type = (int)parms->shaderParms[ 9 ];
	if ( type == PREY_DEFORM_RIPPLE || type == PREY_DEFORM_RIPPLECENTER || type == PREY_DEFORM_POD ) {
		return type;
	}
	return 0;
}

/*
=================
R_EntityMovingDeformReach

How far the deform moves a vertex at most, for the entity's culling box.
=================
*/
float R_EntityMovingDeformReach( const renderEntity_t *parms ) {
	const float parm2 = idMath::Fabs( parms->shaderParms[ 11 ] );
	switch ( R_EntityMovingDeform( parms ) ) {
	case PREY_DEFORM_RIPPLE:		return RIPPLE_TIP_PER_PARM2 * parm2 + 0.5f;
	case PREY_DEFORM_POD:			return POD_SWELL_PER_PARM2 * parm2 + 0.5f;
	case PREY_DEFORM_RIPPLECENTER:	return parm2 + 0.5f;
	}
	return 0.0f;
}

/*
=================
R_RippleVerts

Ripple (4), the bushes' breathing: every vertex along its blade card's facing - the average of its
triangles' normals (the vertex normals may point up, r_preyLitFoliage) - by an amount that grows
from nothing at the root to the full move at the top, with the card's own phase: the yaw of its
facing, so a two-sided card whose normal points the other way moves the same.
=================
*/
static void R_RippleVerts( const srfTriangles_t *src, idDrawVert *verts, const idBounds &modelBounds, float parm1, float parm2, float t ) {
	idVec3 *facing = (idVec3 *)_alloca16( src->numVerts * sizeof( idVec3 ) );
	for ( int i = 0; i < src->numVerts; i++ ) {
		facing[i].Zero();
	}
	for ( int i = 0; i + 2 < src->numIndexes; i += 3 ) {
		const int a = src->indexes[i], b = src->indexes[i + 1], c = src->indexes[i + 2];
		const idVec3 n = ( src->verts[b].xyz - src->verts[a].xyz ).Cross( src->verts[c].xyz - src->verts[a].xyz );
		facing[a] += n;
		facing[b] += n;
		facing[c] += n;
	}
	const float height = Max( modelBounds[1].z - modelBounds[0].z, 1.0f );
	const float tip = RIPPLE_TIP_PER_PARM2 * parm2;
	for ( int i = 0; i < src->numVerts; i++ ) {
		idVec3 f = facing[i];
		if ( f.Normalize() <= 0.0f ) {
			continue;
		}
		const float up = idMath::ClampFloat( 0.0f, 1.0f, ( src->verts[i].xyz.z - modelBounds[0].z ) / height );
		const float phase = idMath::ATan( f.y, f.x );
		verts[i].xyz += f * ( tip * up * idMath::Sin( parm1 * t + phase ) );
	}
}

/*
=================
R_PodVerts

Pod (16), the floating pods' pulse: every vertex straight out from the model's vertical axis, a
swell that runs down the pod (the top leads by POD_PHASE_OVER_HEIGHT), the very bottom still.
=================
*/
static void R_PodVerts( const srfTriangles_t *src, idDrawVert *verts, const idBounds &modelBounds, float parm1, float parm2, float t ) {
	const idVec3 centre = modelBounds.GetCenter();
	const float height = Max( modelBounds[1].z - modelBounds[0].z, 1.0f );
	const float k = POD_PHASE_OVER_HEIGHT / height;
	const float swell = POD_SWELL_PER_PARM2 * parm2;
	for ( int i = 0; i < src->numVerts; i++ ) {
		const idVec3 &p = src->verts[i].xyz;
		idVec3 out( p.x - centre.x, p.y - centre.y, 0.0f );
		if ( out.Normalize() <= 0.001f ) {
			continue;
		}
		const float z = p.z - modelBounds[0].z;
		const float fade = idMath::ClampFloat( 0.0f, 1.0f, z / ( POD_BOTTOM_FADE * height ) );
		verts[i].xyz += out * ( swell * fade * idMath::Sin( parm1 * t + k * z ) );
	}
}

/*
=================
R_RippleCenterVerts

Ripple centre (14), the pod walls' idle movement: rings running out from the model origin, every
vertex moved along its normal; the normal and tangents tilt with the ring's slope, as the frontal
clips show it (mostly as light and shade).
=================
*/
static void R_RippleCenterVerts( const srfTriangles_t *src, idDrawVert *verts, float parm1, float parm2, float t ) {
	const float k = idMath::TWO_PI / RIPPLECENTER_WAVELENGTH;
	for ( int i = 0; i < src->numVerts; i++ ) {
		const idDrawVert &s = src->verts[i];
		const float r = s.xyz.Length();
		const float wave = parm1 * t - k * r;
		const idVec3 &n = s.normal;
		verts[i].xyz = s.xyz + n * ( parm2 * idMath::Sin( wave ) );

		// the ring's slope along the surface, outward from the centre
		idVec3 radial = s.xyz - n * ( s.xyz * n );
		if ( radial.Normalize() <= 0.001f ) {
			continue;
		}
		const float slope = -parm2 * k * idMath::Cos( wave );		// d(height) / d(r)
		idVec3 normal = n - radial * slope;
		normal.Normalize();
		verts[i].normal = normal;
		for ( int j = 0; j < 2; j++ ) {
			idVec3 tangent = s.tangents[j] - normal * ( s.tangents[j] * normal );
			if ( tangent.Normalize() > 0.0f ) {
				verts[i].tangents[j] = tangent;
			}
		}
	}
}

/*
=================
R_PreyDeformedModel

The entity's static model moved for the time (ms), a new model the caller owns.
=================
*/
idRenderModel *R_PreyDeformedModel( const idRenderModel *source, const idRenderEntityLocal *def, int timeMs ) {
	const int type = def->preyDeform;
	const float parm1 = def->parms.shaderParms[ 10 ];
	const float parm2 = def->parms.shaderParms[ 11 ];
	const float t = timeMs * 0.001f;
	const idBounds modelBounds = source->Bounds();

	idRenderModelStatic *model = new idRenderModelStatic;
	model->InitEmpty( "_preyDeform" );
	model->bounds.Clear();
	for ( int i = 0; i < source->NumSurfaces(); i++ ) {
		modelSurface_t surf = *source->Surface( i );
		const srfTriangles_t *src = surf.geometry;
		if ( src == NULL || src->numVerts <= 0 || src->verts == NULL ) {
			continue;
		}
		srfTriangles_t *tri = R_AllocStaticTriSurf();
		tri->deformedSurface = true;			// the arrays below stay the model's
		tri->tangentsCalculated = src->tangentsCalculated;
		tri->numIndexes = src->numIndexes;
		tri->indexes = src->indexes;
		tri->silIndexes = src->silIndexes;
		tri->numMirroredVerts = src->numMirroredVerts;
		tri->mirroredVerts = src->mirroredVerts;
		tri->numDupVerts = src->numDupVerts;
		tri->dupVerts = src->dupVerts;
		tri->numSilEdges = src->numSilEdges;
		tri->silEdges = src->silEdges;
		tri->dominantTris = src->dominantTris;
		tri->numVerts = src->numVerts;
		R_AllocStaticTriSurfVerts( tri, tri->numVerts );
		memcpy( tri->verts, src->verts, tri->numVerts * sizeof( tri->verts[0] ) );

		switch ( type ) {
		case PREY_DEFORM_RIPPLE:
			R_RippleVerts( src, tri->verts, modelBounds, parm1, parm2, t );
			break;
		case PREY_DEFORM_POD:
			R_PodVerts( src, tri->verts, modelBounds, parm1, parm2, t );
			break;
		case PREY_DEFORM_RIPPLECENTER:
			R_RippleCenterVerts( src, tri->verts, parm1, parm2, t );
			break;
		}
		R_BoundTriSurf( tri );

		surf.geometry = tri;
		model->AddSurface( surf );
		model->bounds.AddBounds( tri->bounds );
	}
	return model;
}
