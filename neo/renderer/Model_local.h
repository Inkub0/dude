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

#ifndef __MODEL_LOCAL_H__
#define __MODEL_LOCAL_H__

#include "idlib/geometry/JointTransform.h"
#include "renderer/Model.h"

namespace rhi { class RHI; }	// DUDE: idMD5Mesh::CreateTessGpuBuffers takes the backend

/*
===============================================================================

	Static model

===============================================================================
*/

class idRenderModelStatic : public idRenderModel {
public:
	// the inherited public interface
	static idRenderModel *		Alloc();

								idRenderModelStatic();
	virtual						~idRenderModelStatic();

	virtual void				InitFromFile( const char *fileName );
	virtual void				PartialInitFromFile( const char *fileName );
	virtual void				PurgeModel();
	virtual void				Reset() {};
	virtual void				LoadModel();
	virtual bool				IsLoaded() const;
	virtual void				SetLevelLoadReferenced( bool referenced );
	virtual bool				IsLevelLoadReferenced();
	virtual void				TouchData();
	virtual void				InitEmpty( const char *name );
	virtual void				AddSurface( modelSurface_t surface );
	virtual void				FinishSurfaces();
	virtual void				FreeVertexCache();
	virtual const char *		Name() const;
	virtual void				Print() const;
	virtual void				List() const;
	virtual int					Memory() const;
	virtual ID_TIME_T				Timestamp() const;
	virtual int					NumSurfaces() const;
	virtual int					NumBaseSurfaces() const;
	virtual const modelSurface_t *Surface( int surfaceNum ) const;
	virtual srfTriangles_t *	AllocSurfaceTriangles( int numVerts, int numIndexes ) const;
	virtual void				FreeSurfaceTriangles( srfTriangles_t *tris ) const;
	virtual srfTriangles_t *	ShadowHull() const;
	virtual bool				IsStaticWorldModel() const;
	virtual dynamicModel_t		IsDynamicModel() const;
	virtual bool				IsDefaultModel() const;
	virtual bool				IsReloadable() const;
	virtual idRenderModel *		InstantiateDynamicModel( const struct renderEntity_s *ent, const struct viewDef_s *view, idRenderModel *cachedModel );
	virtual int					NumJoints( void ) const;
	virtual const idMD5Joint *	GetJoints( void ) const;
	virtual jointHandle_t		GetJointHandle( const char *name ) const;
	virtual const char *		GetJointName( jointHandle_t handle ) const;
	virtual const idJointQuat *	GetDefaultPose( void ) const;
	virtual int					NearestJoint( int surfaceNum, int a, int b, int c ) const;
	virtual idBounds			Bounds( const struct renderEntity_s *ent ) const;
	virtual void				ReadFromDemoFile( class idDemoFile *f );
	virtual void				WriteToDemoFile( class idDemoFile *f );
	virtual int					GetSurfaceMask( const char *surface ) const;
	virtual void				IntersectBounds( const idBounds &bounds, float displacement ) {}	// liquids ripple (idRenderModelLiquid)
	virtual float				DepthHack() const;

	void						MakeDefaultModel();

	bool						LoadASE( const char *fileName );
	bool						LoadLWO( const char *fileName );
	bool						LoadFLT( const char *fileName );
	bool						LoadMA( const char *filename );

	// DUDE binary model cache (r_binaryModelCache): the post-FinishSurfaces surfaces serialized to
	// generated/<name>.bmodel in the writable dude folder, keyed on the source file's timestamp
	bool						LoadBinaryModel( ID_TIME_T sourceTimestamp );
	void						WriteBinaryModel( void ) const;
	void						ApplyPreyFoliageNormals( void );	// DUDE r_preyLitFoliage (Model.cpp)

	bool						ConvertASEToModelSurfaces( const struct aseModel_s *ase );
	bool						ConvertLWOToModelSurfaces( const struct st_lwObject *lwo );
	bool						ConvertMAToModelSurfaces (const struct maModel_s *ma );

	struct aseModel_s *			ConvertLWOToASE( const struct st_lwObject *obj, const char *fileName );

	bool						DeleteSurfaceWithId( int id );
	void						DeleteSurfacesWithNegativeId( void );
	bool						FindSurfaceWithId( int id, int &surfaceNum );

public:
	idList<modelSurface_t>		surfaces;
	idBounds					bounds;
	int							overlaysAdded;

protected:
	int							lastModifiedFrame;
	int							lastArchivedFrame;

	idStr						name;
	srfTriangles_t *			shadowHull;
	bool						isStaticWorldModel;
	bool						defaulted;
	bool						purged;					// eventually we will have dynamic reloading
	bool						fastLoad;				// don't generate tangents and shadow data
	bool						reloadable;				// if not, reloadModels won't check timestamp
	bool						levelLoadReferenced;	// for determining if it needs to be freed
	ID_TIME_T						timeStamp;

	static idCVar				r_mergeModelSurfaces;	// combine model surfaces with the same material
	static idCVar				r_slopVertex;			// merge xyz coordinates this far apart
	static idCVar				r_slopTexCoord;			// merge texture coordinates this far apart
	static idCVar				r_slopNormal;			// merge normals that dot less than this
};

/*
===============================================================================

	MD5 animated model

===============================================================================
*/

class idMD5Mesh {
	friend class				idRenderModelMD5;

public:
								idMD5Mesh();
								~idMD5Mesh();

	void						ParseMesh( idLexer &parser, int numJoints, const idJointMat *joints );
	void						UpdateSurface( const struct renderEntity_s *ent, const idJointMat *joints, modelSurface_t *surf );
	idBounds					CalcBounds( const idJointMat *joints );
	int							NearestJoint( int a, int b, int c ) const;
	int							NumVerts( void ) const;
	int							NumTris( void ) const;
	int							NumWeights( void ) const;

private:
	// DUDE tessellation (docs/tessellation.md): mark the source verts that sit on a UV
	// seam so the displacement stage can pin them. Writes color[3] only.
	void						StampTessSeamMask( idDrawVert *verts ) const;

	idList<idVec2>				texCoords;			// texture coordinates
	int							numWeights;			// number of weights
	idVec4 *					scaledWeights;		// joint weights
	int *						weightIndex;		// pairs of: joint offset + bool true if next weight is for next vertex
	const idMaterial *			shader;				// material applied to mesh
	int							numTris;			// number of triangles
	struct deformInfo_s *		deformInfo;			// used to create srfTriangles_t from base frames and new vertexes
	int							surfaceNum;			// number of the static surface created for this mesh

	// --- Phase 2 GPU MD5 skinning (docs/gpu-offload-plan.md; Vulkan only, opt-in r_gpuSkinning) ---
	// Bind-pose data the compute kernel needs but the stock CPU path frees. Built once at load
	// (BuildGpuSkinData) when the active backend is Vulkan. The kernel does full linear-blend
	// skinning of position AND the TBN (option B): each output vertex walks an EXPANDED weight
	// stream (source verts [0,numSourceVerts), then mirror-seam duplicates, each carrying its
	// OWN per-weight joint-local N/T0/T1 so mirror handedness is preserved). Retained CPU-side
	// so the wire-in can upload per-mesh static SSBOs. NULL when not built.
	int							numOutputVerts;		// deformInfo->numOutputVerts, cached
	int							skinExpandCount;	// total entries in the expanded weight stream (E)
	unsigned int *				skinWeightStart;	// [numOutputVerts] each vert's first entry in the expanded stream
	idVec4 *					skinExpandWeights;	// [E] scaledWeights, replicated per output vert (mirror-safe)
	int *						skinExpandWDesc;	// [E*2] {joint*12 float base, terminator flag}
	idVec4 *					skinExpandLocalTBN;	// [E*3] joint-local bind N,T0,T1 for the OWNING output vert
	idDrawVert *				skinTemplate;		// [numOutputVerts] static st/color the kernel preserves

	// GPU tangent re-derive pass (r_gpuSkinDerive): instead of LBS-rotating the baked bind TBN,
	// re-derive each vertex's N/T from its dominant triangle on the POSED positions (the exact CPU
	// R_DeriveUnsmoothedTangents), then WELD the normal across its coincident group so the pose-exact
	// normals stay bit-identical at UV/mirror seams (what the LBS bind-weld gave for free; a bare
	// derive would reopen them under PN tessellation). dominantTris is sized numOutputVerts and
	// indexes 1:1 with the skin output. NULL for a mesh carrying no dominantTris (smoothed-tangent
	// material) -> that mesh keeps the LBS bind TBN.
	unsigned int *				skinDomIdx;			// [numOutputVerts*2] {v2, v3} dominant-tri neighbours
	float *						skinDomScale;		// [numOutputVerts*4] {ns0, ns1, ns2, pad} normalizationScale
	unsigned int *				skinWeldInfo;		// [numOutputVerts*2] {memberStart, memberCount} into skinWeldMembers
	unsigned int *				skinWeldMembers;	// [numOutputVerts] coincident-group member lists (each vert in exactly one group)

	// per-mesh static SSBOs (rhi::BufferHandle; 0 = not uploaded), shared by all entities using
	// this model, uploaded once on the first GPU skin. The per-entity output + joints buffers
	// live elsewhere (the srfTriangles_t / the per-frame skin job).
	unsigned int				skinGpuWeights;
	unsigned int				skinGpuWDesc;
	unsigned int				skinGpuWStart;
	unsigned int				skinGpuLocalTBN;
	unsigned int				skinGpuDomIdx;		// derive pass (0 = not uploaded / no dominantTris)
	unsigned int				skinGpuDomScale;
	unsigned int				skinGpuWeldInfo;
	unsigned int				skinGpuWeldMembers;
	unsigned int				skinGpuGen;			// backend generation these handles were uploaded at (0 = none); a full teardown bumps it, invalidating them without a double-free

	void						BuildGpuSkinData( const idJointMat *bindJoints );
	void						FreeGpuSkinData( void );
	bool						EnsureSkinBuffersUploaded( void );

	// --- Roadmap B: compute "deform once, draw everywhere" tessellation (docs/tessellation.md,
	// docs/gpu-offload-plan.md; Vulkan only, opt-in r_tessDeform). Instead of re-running PN +
	// displacement in every depth-EQUAL pass via fixed-function .tesc/.tese, bake a STATIC uniform
	// subdivision topology once at load, then a compute kernel evaluates PN + displacement into one
	// expanded buffer that every pass draws. The bake is uniform level L == equal_spacing (bit-exact
	// to the shipping fractional_odd only for odd L; default r_tessLevel 5 is odd). Per source
	// triangle it emits either the full (L+1)(L+2)/2-vertex / L*L-triangle grid or, when every
	// bind-pose edge is below r_tessMinEdge, a single undivided triangle (crack-free needs
	// all-three-below, not any-below). NULL when not built. B-1 is validate-only (no draw). ---
	int							numTessOutVerts;	// generated vertices across all source triangles
	int							numTessOutTris;		// generated triangles (expanded index count = *3)
	int							tessBakeLevel;		// L this bake used (rebuild on r_tessLevel change)
	float						tessBakeMinEdge;	// r_tessMinEdge this bake used (rebuild on change)
	bool						tessBakePending;	// DUDE: arrays allocated, fill queued for R_MD5_FlushTessBakes - no deform yet
	int							tessJobFrame;		// DUDE: tr.frameCount a deform job last read this mesh's tessGpu* buffers
	bool						tessGpuBake;		// DUDE: the per-vertex data (bary/seam, corners, relief) is baked on the GPU
													// (md5tessbake.comp) straight into the tessGpu* buffers: no CPU arrays,
													// no CPU height decode. false = the CPU bake (the fallback)
	idVec4 *					tessBarySeam;		// [numTessOutVerts] (bary u,v,w in xyz; seam mask in w)
	int *						tessSrcTri;			// [numTessOutVerts*3] the 3 source-corner output-vert indices
	float *						tessHeight;			// [numTessOutVerts] CPU-sampled displacement relief scalar (pre-strength)
	glIndex_t *					tessExpandIndexes;	// [numTessOutTris*3] expanded 32-bit index list (B-2 draw)

	// per-mesh static SSBOs (rhi::BufferHandle; 0 = not uploaded), shared by all entities using this
	// model; the per-frame source-vert + output buffers live per-surface.
	unsigned int				tessGpuBarySeam;
	unsigned int				tessGpuSrcTri;
	unsigned int				tessGpuHeight;
	unsigned int				tessGpuGen;			// backend generation these handles were uploaded at (see skinGpuGen)

	void						BuildTessTopology( const idJointMat *bindJoints );
	void						FreeTessData( void );
	const idImage *				TessHeightImage( void ) const;	// DUDE: the material's tess height map, NULL = none
	bool						BakeTessOnGpu( void );			// DUDE: tessGpuBake: create + GPU-fill the tessGpu* buffers
	bool						CreateTessGpuBuffers( rhi::RHI *r, bool deviceOnly );	// DUDE: the three tessGpu* buffers, together
	void						StageTessBindVerts( idDrawVert *verts, const idJointMat *bindJoints );	// DUDE: bind-pose output verts for the bakes
public:
	// DUDE: BuildTessTopology's fill, worker-safe (see R_MD5_FlushTessBakes); false on a count mismatch
	bool						FillTessTopology( const idDrawVert *bindVerts, const byte *bumpPic, int bumpW, int bumpH );
	void						DisableTessDeform( void ) { FreeTessData(); }
	void						SetTessBakePending( bool pending ) { tessBakePending = pending; }
private:
	bool						EnsureTessBuffersUploaded( void );

	void						TransformVerts( idDrawVert *verts, const idJointMat *joints );
	void						TransformScaledVerts( idDrawVert *verts, const idJointMat *joints, float scale );
	// DUDE: idMD5Mesh::UpdateSurface's stages (Model_md5.cpp)
	void						SkinSurfaceCpu( const struct renderEntity_s *ent, const idJointMat *joints, srfTriangles_t *tri );
	void						MatchDecalNormals( const idJointMat *joints, srfTriangles_t *tri ) const;
	void						ReconstructLbsNormals( const idJointMat *joints, srfTriangles_t *tri ) const;
	void						QueueGpuSkin( const struct renderEntity_s *ent, const idJointMat *joints, srfTriangles_t *tri );
	void						QueueTessDeform( srfTriangles_t *tri, bool tessDeformActive, bool shownLastFrame );
};

class idRenderModelMD5 : public idRenderModelStatic {
public:
	virtual void				InitFromFile( const char *fileName );
	virtual dynamicModel_t		IsDynamicModel() const;
	virtual idBounds			Bounds( const struct renderEntity_s *ent ) const;
	virtual void				Print() const;
	virtual void				List() const;
	virtual void				TouchData();
	virtual void				PurgeModel();
	virtual void				LoadModel();
	virtual int					Memory() const;
	virtual idRenderModel *		InstantiateDynamicModel( const struct renderEntity_s *ent, const struct viewDef_s *view, idRenderModel *cachedModel );
	virtual int					NumJoints( void ) const;
	virtual const idMD5Joint *	GetJoints( void ) const;
	virtual jointHandle_t		GetJointHandle( const char *name ) const;
	virtual const char *		GetJointName( jointHandle_t handle ) const;
	virtual const idJointQuat *	GetDefaultPose( void ) const;
	virtual int					NearestJoint( int surfaceNum, int a, int b, int c ) const;
	virtual int					GetSurfaceMask( const char *surface ) const;

private:
	idList<idMD5Joint>			joints;
	idList<idJointQuat>			defaultPose;
	idList<idMD5Mesh>			meshes;

	void						CalculateBounds( const idJointMat *joints );
	void						GetFrameBounds( const renderEntity_t *ent, idBounds &bounds ) const;
	void						DrawJoints( const renderEntity_t *ent, const struct viewDef_s *view ) const;
	void						ParseJoint( idLexer &parser, idMD5Joint *joint, idJointQuat *defaultPose );
};

/*
===============================================================================

	MD3 animated model

===============================================================================
*/

struct md3Header_s;
struct md3Surface_s;

struct silInfo_t {
	int numIndexes;
	int numSilEdges;
	glIndex_t* indexes;
	glIndex_t* silIndexes;
	silEdge_t* silEdges;
};

class idRenderModelMD3 : public idRenderModelStatic {
public:
	idRenderModelMD3();
	~idRenderModelMD3();

	virtual void				InitFromFile( const char *fileName );
	virtual dynamicModel_t		IsDynamicModel() const;
	virtual idRenderModel *		InstantiateDynamicModel( const struct renderEntity_s *ent, const struct viewDef_s *view, idRenderModel *cachedModel );
	virtual idBounds			Bounds( const struct renderEntity_s *ent ) const;

private:
	int							index;			// model = tr.models[model->index]
	int							dataSize;		// just for listing purposes
	struct md3Header_s *		md3;			// only if type == MOD_MESH
	int							numLods;
	idList<const idMaterial*>	shaders;		// DG: md3Shader_t::shaderIndex indexes into this array

	// DG: added the following so we can generate/store sil edges for shadows
	idList<silInfo_t>			silInfos;		// used to create srfTriangles_t from base frames and new vertexes (md3->numSurfaces entries)

	struct silInfo_t			BuildSilInfo(struct md3Surface_s* surf);

	void						LerpMeshVertexes( srfTriangles_t *tri, const struct md3Surface_s *surf, const float backlerp, const int frame, const int oldframe ) const;
};

/*
===============================================================================

	Liquid model

===============================================================================
*/

class idRenderModelLiquid : public idRenderModelStatic {
public:
								idRenderModelLiquid();

	virtual void				InitFromFile( const char *fileName );
	virtual dynamicModel_t		IsDynamicModel() const;
	virtual idRenderModel *		InstantiateDynamicModel( const struct renderEntity_s *ent, const struct viewDef_s *view, idRenderModel *cachedModel );
	virtual idBounds			Bounds( const struct renderEntity_s *ent ) const;

	virtual void				Reset();
	void						IntersectBounds( const idBounds &bounds, float displacement );

private:
	modelSurface_t				GenerateSurface( float lerp );
	void						WaterDrop( int x, int y, float *page );
	void						Update( void );

	int							verts_x;
	int							verts_y;
	float						scale_x;
	float						scale_y;
	int							time;
	int							liquid_type;
	int							update_tics;
	int							seed;

	idRandom					random;

	const idMaterial *			shader;
	struct deformInfo_s	*		deformInfo;		// used to create srfTriangles_t from base frames
											// and new vertexes

	float						density;
	float						drop_height;
	int							drop_radius;
	float						drop_delay;

	idList<float>				pages;
	float *						page1;
	float *						page2;

	idList<idDrawVert>			verts;

	int							nextDropTime;

};

/*
===============================================================================

	PRT model

===============================================================================
*/

/*
===============================================================================

	DUDE (2026-10-27): a static snapshot rebuilt every frame (Doom 3's particles, Model_prt.cpp; Quake 4's lit
	effect segments, bse/BseRender.cpp) whose surfaces' vertices go into the frame's temp vertex space instead
	of a static vertex-cache block per surface per frame (on Vulkan a persistent RHI buffer created and destroyed
	each time). A temp block's header is recycled when the frame ends, so the snapshot remembers which surfaces
	it gave one and clears exactly those pointers before it rebuilds (DropFrameTempCaches) and before it is
	deleted - they are never Free()d. When the temp space is full a surface keeps the static path.

===============================================================================
*/
class idRenderModelFrameSnapshot : public idRenderModelStatic {
public:
	virtual						~idRenderModelFrameSnapshot() { DropFrameTempCaches(); }

	// clears last frame's temp pointers; call before the surfaces are rebuilt or freed
	void						DropFrameTempCaches();
	// puts tri's vertices (tangents already derived where lighting needs them) into this frame's temp space;
	// false when it is full (tri keeps no cache: R_CreateAmbientCache uploads it the static way)
	bool						SetFrameTempCache( srfTriangles_t *tri );

private:
	idList<srfTriangles_t *>	frameTempTris;		// surfaces whose ambientCache is this frame's temp block
};

class idRenderModelPrt : public idRenderModelStatic {
public:
								idRenderModelPrt();

	virtual void				InitFromFile( const char *fileName );
	virtual void				TouchData();
	virtual dynamicModel_t		IsDynamicModel() const;
	virtual idRenderModel *		InstantiateDynamicModel( const struct renderEntity_s *ent, const struct viewDef_s *view, idRenderModel *cachedModel );
	virtual idBounds			Bounds( const struct renderEntity_s *ent ) const;
	virtual float				DepthHack() const;
	virtual int					Memory() const;

	float						SofteningRadius( const int stage ) const;	// #3878 soft particles

private:
	void						SetSofteningRadii(); // #3878 soft particles

	const idDeclParticle *		particleSystem;
	idList<float>				softeningRadii; // #3878 soft particles
};

/*
===============================================================================

	Beam model

===============================================================================
*/

// DUDE: Prey's beam model (Model_preybeam.cpp, docs/prey-port.md 3.8 step 8): one per beam decl
// ("beams/<name>.beam"), drawn from each entity's nodes (idRenderWorld::SetPreyBeamNodes)
class idDeclBeam;

class idRenderModelPreyBeam : public idRenderModelStatic {
public:
	virtual void				InitFromFile( const char *fileName );
	virtual void				TouchData();
	virtual dynamicModel_t		IsDynamicModel() const;
	virtual idRenderModel *		InstantiateDynamicModel( const struct renderEntity_s *ent, const struct viewDef_s *view, idRenderModel *cachedModel );
	virtual idBounds			Bounds( const struct renderEntity_s *ent ) const;

								// the ribbons and end quads for one entity's nodes (R_EntityDefDynamicModel)
	idRenderModel *				Instantiate( const idList<idVec3> &nodes, const struct renderEntity_s *ent, const struct viewDef_s *view, idRenderModel *cachedModel );

private:
	const idDeclBeam *			decl;
};

class idRenderModelBeam : public idRenderModelStatic {
public:
	virtual dynamicModel_t		IsDynamicModel() const;
	virtual bool				IsLoaded() const;
	virtual idRenderModel *		InstantiateDynamicModel( const struct renderEntity_s *ent, const struct viewDef_s *view, idRenderModel *cachedModel );
	virtual idBounds			Bounds( const struct renderEntity_s *ent ) const;
};

/*
===============================================================================

	Beam model

===============================================================================
*/
#define MAX_TRAIL_PTS	20

struct Trail_t {
	int							lastUpdateTime;
	int							duration;

	idVec3						pts[MAX_TRAIL_PTS];
	int							numPoints;
};

class idRenderModelTrail : public idRenderModelStatic {
	idList<Trail_t>				trails;
	int							numActive;
	idBounds					trailBounds;

public:
								idRenderModelTrail();

	virtual dynamicModel_t		IsDynamicModel() const;
	virtual bool				IsLoaded() const;
	virtual idRenderModel *		InstantiateDynamicModel( const struct renderEntity_s *ent, const struct viewDef_s *view, idRenderModel *cachedModel );
	virtual idBounds			Bounds( const struct renderEntity_s *ent ) const;

	int							NewTrail( idVec3 pt, int duration );
	void						UpdateTrail( int index, idVec3 pt );
	void						DrawTrail( int index, const struct renderEntity_s *ent, srfTriangles_t *tri, float globalAlpha );
};

/*
===============================================================================

	Lightning model

===============================================================================
*/

class idRenderModelLightning : public idRenderModelStatic {
public:
	virtual dynamicModel_t		IsDynamicModel() const;
	virtual bool				IsLoaded() const;
	virtual idRenderModel *		InstantiateDynamicModel( const struct renderEntity_s *ent, const struct viewDef_s *view, idRenderModel *cachedModel );
	virtual idBounds			Bounds( const struct renderEntity_s *ent ) const;
};

/*
================================================================================

	idRenderModelSprite

================================================================================
*/
class idRenderModelSprite : public idRenderModelStatic {
public:
	virtual	dynamicModel_t	IsDynamicModel() const;
	virtual	bool			IsLoaded() const;
	virtual	idRenderModel *	InstantiateDynamicModel( const struct renderEntity_s *ent, const struct viewDef_s *view, idRenderModel *cachedModel );
	virtual	idBounds		Bounds( const struct renderEntity_s *ent ) const;
};

// DUDE: deform-once bakes (r_tessDeform) queued during a level load and filled at its end, in parallel
void R_MD5_BeginTessBakes( void );		// idRenderModelManagerLocal::BeginLevelLoad
void R_MD5_FlushTessBakes( void );		// idRenderModelManagerLocal::EndLevelLoad, after every model is in

#endif /* !__MODEL_LOCAL_H__ */
