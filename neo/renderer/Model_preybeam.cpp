/*
===========================================================================
Doom 3 GPL Source Code (see ArbProgram.h for license header)
===========================================================================
*/

// DUDE: Prey's beam render model (docs/prey-port.md 3.8 step 8).
//
// A Prey beam (hhBeamSystem in its game) is an entity whose model names a beam decl,
// "beams/<name>.beam" (framework/DeclBeam.h): up to 8 beams of numNodes nodes each, every beam
// drawn as a ribbon of its decl's material, with an optional glow quad at either end. The game
// works the nodes out every tic from the decl's commands (splines toward the target, sine wobble,
// electric jitter) and hands them over in the entity's space, X toward the target; Prey's
// renderEntity carried them in beamNodes, DUDE's through idRenderWorld::SetPreyBeamNodes. This
// model only lays the ribbons out; the beam materials' "deform beam" (tr_deform.cpp) turns them
// to the viewer.
//
// The layout is retail's as openPREY reads it from PREY.exe; the code is DUDE's own:
// - a ribbon is three rows of numNodes vertices, the middle row on the nodes and the outer two
//   half the thickness to either side on local Y (and half the thickness down on local Z unless
//   the beam is "flat": a shallow V), joined by two strips of quads; t is 0, 0.5 and 1 across
//   the rows, s runs once along the beam at a thousandth per unit of its length;
// - "taperEnds" pulls the outer rows onto the first and last node;
// - an end quad of quadSize faces the viewer (the view's right and up axes in the entity's space),
//   s and t 0..1 across it.

#include "sys/platform.h"
#include "renderer/tr_local.h"
#include "renderer/Model_local.h"
#include "framework/DeclBeam.h"
#include "framework/GameTitle.h"

/*
====================
idRenderModelPreyBeam::InitFromFile

The decl is the model name less its ".beam" (the decl files name "beams/<name>").
====================
*/
void idRenderModelPreyBeam::InitFromFile( const char *fileName ) {
	name = fileName;
	purged = false;
	idStr declName = fileName;
	declName.StripFileExtension();
	decl = static_cast<const idDeclBeam *>( declManager->FindType( DECL_BEAM, declName.c_str() ) );
}

/*
====================
idRenderModelPreyBeam::TouchData
====================
*/
void idRenderModelPreyBeam::TouchData( void ) {
	idStr declName = name;
	declName.StripFileExtension();
	decl = static_cast<const idDeclBeam *>( declManager->FindType( DECL_BEAM, declName.c_str() ) );
}

/*
====================
idRenderModelPreyBeam::IsDynamicModel
====================
*/
dynamicModel_t idRenderModelPreyBeam::IsDynamicModel( void ) const {
	return DM_CONTINUOUS;
}

/*
====================
idRenderModelPreyBeam::InstantiateDynamicModel

The nodes live on the entity def, which this call does not see: R_EntityDefDynamicModel calls
Instantiate instead (R_InstantiatePreyBeam). Anything else (a trace) sees an empty model.
====================
*/
idRenderModel *idRenderModelPreyBeam::InstantiateDynamicModel( const struct renderEntity_s *ent, const struct viewDef_s *view, idRenderModel *cachedModel ) {
	delete cachedModel;
	return NULL;
}

/*
====================
idRenderModelPreyBeam::Bounds

The game gives the entity its bounds from the nodes it computes, as Prey's did.
====================
*/
idBounds idRenderModelPreyBeam::Bounds( const struct renderEntity_s *ent ) const {
	return idBounds( vec3_origin ).Expand( 16.0f );
}

static void R_PreyBeamVert( idDrawVert &v, const idVec3 &xyz, float s, float t ) {
	v.Clear();
	v.xyz = xyz;
	v.st.Set( s, t );
	// a flat, screen-facing billboard vertex: the world identity tangent frame and opaque white
	v.tangents[0] = mat3_identity[0];
	v.tangents[1] = mat3_identity[1];
	v.normal      = mat3_identity[2];
	v.SetColor( 0xffffffff );
}

/*
====================
idRenderModelPreyBeam::Instantiate
====================
*/
idRenderModel *idRenderModelPreyBeam::Instantiate( const idList<idVec3> &nodes, const struct renderEntity_s *ent, const struct viewDef_s *view, idRenderModel *cachedModel ) {
	delete cachedModel;
	if ( decl == NULL || view == NULL || ent == NULL ) {
		return NULL;
	}
	const int numNodes = decl->numNodes;
	const int numBeams = decl->numBeams;
	if ( numNodes < 2 || numBeams < 1 || nodes.Num() < numNodes * numBeams ) {
		return NULL;		// the game has not given this entity its nodes
	}

	idRenderModelStatic *model = new idRenderModelStatic;
	model->InitEmpty( "_preyBeam" );
	model->bounds.Clear();
	int surfaceId = 0;

	for ( int b = 0; b < numBeams; b++ ) {
		const beamDef_t &beam = decl->beams[b];
		const idVec3 *node = &nodes[b * numNodes];

		if ( beam.material != NULL ) {
			srfTriangles_t *tri = R_AllocStaticTriSurf();
			R_AllocStaticTriSurfVerts( tri, 3 * numNodes );
			R_AllocStaticTriSurfIndexes( tri, 12 * ( numNodes - 1 ) );
			tri->numVerts = 3 * numNodes;
			tri->numIndexes = 12 * ( numNodes - 1 );

			const float half = beam.thickness * 0.5f;
			const idVec3 side0( 0.0f, half, beam.flat ? 0.0f : -half );
			const idVec3 side2( 0.0f, -half, beam.flat ? 0.0f : -half );
			const float sStep = ( node[numNodes - 1] - node[0] ).Length() * 0.001f / (float)( numNodes - 1 );
			for ( int n = 0; n < numNodes; n++ ) {
				const bool end = beam.taperEnds && ( n == 0 || n == numNodes - 1 );
				const float s = n * sStep;
				R_PreyBeamVert( tri->verts[n], end ? node[n] : node[n] + side0, s, 0.0f );
				R_PreyBeamVert( tri->verts[numNodes + n], node[n], s, 0.5f );
				R_PreyBeamVert( tri->verts[2 * numNodes + n], end ? node[n] : node[n] + side2, s, 1.0f );
			}
			for ( int seg = 0; seg < numNodes - 1; seg++ ) {
				glIndex_t *idx = &tri->indexes[12 * seg];
				for ( int strip = 0; strip < 2; strip++ ) {
					const glIndex_t inner = strip * numNodes + seg;
					const glIndex_t outer = inner + numNodes;
					idx[6 * strip + 0] = inner;
					idx[6 * strip + 1] = inner + 1;
					idx[6 * strip + 2] = outer;
					idx[6 * strip + 3] = outer;
					idx[6 * strip + 4] = inner + 1;
					idx[6 * strip + 5] = outer + 1;
				}
			}
			R_BoundTriSurf( tri );

			modelSurface_t surf;
			surf.id = surfaceId++;
			surf.shader = beam.material;
			surf.geometry = tri;
			model->AddSurface( surf );
			model->bounds.AddBounds( tri->bounds );
		}

		// the glow quads at the origin and at the target, facing the viewer
		for ( int e = 0; e < 2; e++ ) {
			if ( beam.quadMaterial[e] == NULL ) {
				continue;
			}
			idVec3 up, right;
			ent->axis.ProjectVector( view->renderView.viewaxis[2], up );
			ent->axis.ProjectVector( view->renderView.viewaxis[1], right );
			up *= beam.quadSize[e] * 0.5f;
			right *= beam.quadSize[e] * 0.5f;
			const idVec3 &centre = ( e == 0 ) ? node[0] : node[numNodes - 1];

			srfTriangles_t *tri = R_AllocStaticTriSurf();
			R_AllocStaticTriSurfVerts( tri, 4 );
			R_AllocStaticTriSurfIndexes( tri, 6 );
			tri->numVerts = 4;
			tri->numIndexes = 6;
			R_PreyBeamVert( tri->verts[0], centre - right - up, 0.0f, 0.0f );
			R_PreyBeamVert( tri->verts[1], centre - right + up, 0.0f, 1.0f );
			R_PreyBeamVert( tri->verts[2], centre + right - up, 1.0f, 0.0f );
			R_PreyBeamVert( tri->verts[3], centre + right + up, 1.0f, 1.0f );
			static const glIndex_t quadIndexes[6] = { 0, 2, 1, 2, 3, 1 };
			for ( int i = 0; i < 6; i++ ) {
				tri->indexes[i] = quadIndexes[i];
			}
			R_BoundTriSurf( tri );

			modelSurface_t surf;
			surf.id = surfaceId++;
			surf.shader = beam.quadMaterial[e];
			surf.geometry = tri;
			model->AddSurface( surf );
			model->bounds.AddBounds( tri->bounds );
		}
	}
	if ( model->NumSurfaces() == 0 ) {
		delete model;
		return NULL;
	}
	return model;
}

/*
====================
R_IsPreyBeamModel
====================
*/
bool R_IsPreyBeamModel( const idRenderModel *model ) {
	return model != NULL && GameTitle::Get().title == GAME_TITLE_PREY && dynamic_cast<const idRenderModelPreyBeam *>( model ) != NULL;
}

/*
====================
R_InstantiatePreyBeam
====================
*/
idRenderModel *R_InstantiatePreyBeam( idRenderModel *model, const idRenderEntityLocal *def, const viewDef_t *view, idRenderModel *cachedModel ) {
	return static_cast<idRenderModelPreyBeam *>( model )->Instantiate( def->preyBeamNodes, &def->parms, view, cachedModel );
}
