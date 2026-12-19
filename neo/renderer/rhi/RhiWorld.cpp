/*
===========================================================================
Doom 3 GPL Source Code (see ArbProgram.cpp for license header)
===========================================================================
*/

// DUDE RHI 3D world rendering — Phase 3 Chunk E.
//
// Depth prepass, stencil shadow volumes and per-light interactions,
// mirroring RB_STD_FillDepthBuffer / RB_StencilShadowPass / RB_T_Shadow /
// RB_ARB2_DrawInteractions pass for pass and state bit for state bit.
// The interaction decomposition (RB_CreateSingleDrawInteractions and
// RB_DetermineLightScale) is REUSED from tr_render.cpp — it is pure
// idTech4 semantics; only its draw callback is ours.
//
// Stencil state is driven with direct qgl calls like the legacy path
// (TODO(RHI): becomes pipeline state in the Vulkan backend). Shadow
// volumes always use glStencilOpSeparate — core since GL 2.0.

#include "sys/platform.h"
#include <algorithm>		// std::nth_element: the per-view emitter-row pick over thousands of fixtures (E2 v3)
#include "renderer/tr_local.h"
#include "renderer/FrameTrace.h"		// r_frameTrace
#include "renderer/RenderWorld_local.h"			// RR16: iterate the render world's lightDefs (off-screen lights for reflections)
#include "renderer/VertexCache.h"
#include "renderer/Model.h"
#include "renderer/rhi/RHI.h"
#include "renderer/rhi/GL3Local.h"
#include "renderer/rhi/RenderParams.h"
#include "renderer/rhi/RhiTess.h"
#include "framework/FileSystem.h"
#include "idlib/containers/HashTable.h"		// idHashTable (the sidecar depth list, R_PbrSidecarHeightDepth)
#include "framework/Licensee.h"				// BASE_GAMEDIR (this game's per-texture edit list, pbr/edits/<game>.cfg)
#include "framework/DeclSkin.h"					// idDeclSkin (entity skin -> AO name for lazy bake)
#include "tools/compilers/aobake/aobake.h"		// AO_BakeModelToCache (lazy occlusion-map baking)
#include "framework/DeclManager.h"					// DECL_MATERIAL enumeration (decal image precache)
#include "sys/sys_imgui.h"							// GitHub #4 VRAM watch: skip frames with a DUDE Settings window open

extern idCVar r_useCarmacksReverse;		// defined in RenderSystem_init.cpp, no tr_local decl

/*
===================
interaction draw context

RB_CreateSingleDrawInteractions takes a plain function pointer, so the
per-surface stream handles and per-light state travel through this.
===================
*/
// DUDE (structural pass): a fullscreen pass over the view's rectangle - viewport and scissor at the view's
// window origin, w x h, and the backend's scissor record set to the view's (eleven passes wrote the triple)
static void RB_RHI_SetViewViewportScissor( rhi::RHI *r, const viewDef_t *viewDef, int w, int h ) {
	r->SetViewport( tr.viewportOffset[0] + viewDef->viewport.x1, tr.viewportOffset[1] + viewDef->viewport.y1, w, h );
	r->SetScissor( tr.viewportOffset[0] + viewDef->viewport.x1, tr.viewportOffset[1] + viewDef->viewport.y1, w, h );
	backEnd.currentScissor = viewDef->scissor;
}

// DUDE (structural pass): a GPU-only storage buffer with its device address, or 0 - the buffer
// destroyed again - when either step fails, so a caller never holds a buffer it cannot address.
static rhi::BufferHandle RB_RHI_CreateDeviceBuffer( rhi::RHI *r, int bytes, unsigned long long &addr ) {
	rhi::BufferHandle b = r->CreateBuffer( rhi::BU_STORAGE_DEVICE, bytes, NULL );
	addr = ( b != 0 ) ? r->GetBufferDeviceAddress( b ) : 0;
	if ( b != 0 && addr == 0 ) {
		r->DestroyBuffer( b );
		b = 0;
	}
	return b;
}

static struct {
	rhi::RHI *			r;
	const viewDef_t *	viewDef;
	float				mvp[16];
	rhi::BufferHandle	vb, ib;
	int					vertOfs, idxOfs;
	rhi::ShaderHandle	interactionProg;
	rhi::ShaderHandle	interactionRtProg;	// ray-query variant (R3 RT sun shadows); 0 on non-RT hardware
	rhi::ShaderHandle	ambientProg;
	int					depthFuncBits;		// GLS_DEPTHFUNC_EQUAL, LESS for translucents
	int					stencilState;		// rhi::StencilState for interaction pipelines
										// (Vulkan; GL keeps driving qglStencil* directly)

	// shadow mapping (DUDE Phase 3.5). The current light either uses a shadow map
	// (lightShadowMapped) or the stencil path. For a projected/spot light the lookup
	// reuses the light-projection texgen (S/T/Q + falloff) and a 2D depth map on unit
	// 7 (shadowImage). For a point light (lightShadowCube) it uses a cube depth map on
	// unit 8 (shadowCubeImage) indexed by the world-space light->frag direction, with
	// lightRange normalizing the stored radial distance.
	bool				lightShadowMapped;
	rhi::ImageHandle	shadowImage;
	// DUDE sun shadow maps (r_shadowMapSun): the 2D map on unit 7 was rendered through a
	// per-view fitted VIRTUAL projection (rhiSunPlanes), not the light's own texgen — the
	// receiver must sample with those planes and take its compare depth from the virtual
	// falloff plane (shader mode 3). Only meaningful while lightShadowMapped is set.
	bool				lightSunShadow;
	// RT sun shadows (R3): this light took the sun route WITHOUT a rendered map - the
	// virtual-map fit declined (light inside the fitted view sphere) but the ray path
	// serves it anyway. rhiSunPlanes/shadowImage are stale for this light; only shader
	// mode 4 is valid, and the receiver fill downgrades to unshadowed if the TLAS died.
	bool				lightRtOnly;
	// r_rtAllLights: any shadow-casting light, of any species, routed to the inline ray - or
	// r_rtMovingLights: this point light's pose changed recently, so it renders no cube
	// at all — the interaction shader traces one ray toward the light (mode 4) instead.
	bool				lightRtPoint;
	// r_rtShadowBlur (docs/rtx-shadow-blur.md): this ray-served light (either route above) had
	// its hard ray traced per screen pixel and blurred right before its interactions draw -
	// they look the result up (shader mode 5, shadowMaskImage on unit 13) instead of tracing
	// inline. Surfaces the screen-space mask can't describe keep the inline mode-4 ray.
	bool				lightRtBlur;
	rhi::ImageHandle	shadowMaskImage;
	// r_rtShadowBlurStagger: the mask was made on an EARLIER frame - interactions look it up
	// reprojected (shader mode 6) through that frame's world-to-clip matrix
	bool				shadowMaskStale;
	float				shadowMaskViewProj[16];
	bool				lightShadowCube;
	rhi::ImageHandle	shadowCubeImage;
	// static/dynamic split (r_shadowMapCacheSplit): when a cached static point light also
	// has movers, they render into a second cube on unit 12 (shadowCubeDynImage). The
	// interaction shader samples min(u_shadowCube, u_shadowCubeDyn) when this is set.
	bool				lightHasDynamicLayer;
	rhi::ImageHandle	shadowCubeDynImage;
	float				shadowCubeDynScale;	// static/dynamic face-res ratio (r_shadowMapSplitDynDrop)
	float				lightRange;
	// The player flashlight (light shader "lights/flashlight5", a narrow projected
	// spot that hugs surfaces and sweeps every frame) self-shadows badly at the
	// world/model depth bias — it needs a much smaller compare bias to avoid
	// peter-panning and swimming shadow edges. Detected per-light by shader name.
	bool				lightIsFlashlight;
	// ReSTIR DI Stage D (r_rtReStirDIApply): this light is in the scene-light buffer DI shades from, so its OPAQUE
	// world interactions are skipped (DI lights them, RB_RHI_ReStirDIApply) - RB_RHI_DrawInteraction keeps only the
	// depth-hacked view weapon / models, translucents and blood films on the forward path for it.
	bool				lightDiCovered;
} ictx;

// Persistent shadow-map render target, kept across frames and recreated only
// when the resolution cvar changes or the context is lost (vid_restart returns
// a fresh backend, so a stale handle just fails GetRenderTargetImage and we
// remake it). One target reused serially by every shadow-mapped light in a frame.
static rhi::RenderTargetHandle rhiShadowMap = 0;
static int rhiShadowMapSize = 0;

// DUDE sun shadow maps (r_shadowMapSun): the current sun light's fitted virtual
// projection — world-space S, T, Q, depth planes. Written by RB_RHI_ShadowMapPassSun,
// read by the receiver parms fill (mode 3) while ictx.lightSunShadow is set.
// rhiSunTexelWorld = one sun-map texel's world size at the fit center, for the
// normal-offset bias (r_shadowMapNormalOffset).
static idPlane rhiSunPlanes[4];
static float rhiSunTexelWorld = 0.0f;

// The cube depth target currently selected for this light's render/sample. It comes
// from either the static cube cache (rhiCubeCache, keyed per light — see
// RB_RHI_AcquireCubeTarget) or the per-tier scratch pool (RB_RHI_ShadowPoolTarget), not
// a single persistent allocation. rhiShadowCubeSize is its face resolution.
static rhi::RenderTargetHandle rhiShadowCube = 0;
static int rhiShadowCubeSize = 0;
// Static/dynamic split (r_shadowMapCacheSplit, lever B): when a moving/animated caster
// shares a static point light, the world casters render into the cached cube above and
// the movers into this scratch cube (regenerated every frame). 0 = no dynamic layer this
// light (the common case). The interaction pass samples min(rhiShadowCube, rhiShadowCubeDyn).
static rhi::RenderTargetHandle rhiShadowCubeDyn = 0;
// r_shadowMapSplitDynDrop: static-to-dynamic face-resolution ratio (1.0 = same size).
// Rides u_pbrParms2.z into the shader, which widens the dynamic cube's PCF disc and
// depth bias to its coarser texels.
static float rhiShadowCubeDynScale = 1.0f;

// r_shadowMapDebug: perforated (grate/fence) caster surfaces drawn into the map
// this view — confirms the alpha-tested casters are actually reaching the pass.
static int rhiShadowPerfCasters = 0;
// r_shadowMapDebug: point lights that got a cube shadow map this view.
static int rhiShadowCubeLights = 0;
// r_shadowMapDebug: caster draws submitted into cube faces this view (after per-face
// culling) — 0 means nothing reached the cube (culled / empty), so no shadow.
static int rhiShadowCubeCasters = 0;
// r_shadowMapDebug: cube faces rasterized vs skipped by the view-frustum face cull.
static int rhiShadowCubeFaces = 0;
static int rhiShadowCubeFacesCulled = 0;

// Adaptive shadow resolution (r_shadowMapSizeScale). A light's radius decides a
// resolution "tier": each tier doubles/halves the base cvar size so a texel maps to
// roughly the same world distance regardless of how far the shadow reaches — big
// lights get more resolution (fewer jaggies), small ones get less (cheaper). Tiers
// are power-of-two shifts around the base; the range below keeps VRAM bounded.
static const int SHADOW_TIER_MIN = -1;		// one step below base
static const int SHADOW_TIER_MAX =  2;		// up to 4x base
static const int SHADOW_NTIERS   = SHADOW_TIER_MAX - SHADOW_TIER_MIN + 1;

static void RB_RHI_ForgetTexBinds();		// defined below; used by the pool allocator

// One render target per tier, allocated lazily and kept across frames. Serial reuse
// within a frame is unchanged; the pool only prevents destroy/recreate thrash when
// consecutive lights land in different tiers. A lost context (GetRenderTargetImage
// == 0 after vid_restart) invalidates the slot and it rebuilds on next use.
struct shadowRtSlot_t {
	rhi::RenderTargetHandle	rt;
	int						size;
};
static shadowRtSlot_t rhiShadowMapPool[SHADOW_NTIERS];	// 2D (projected/spot)
static shadowRtSlot_t rhiShadowCubePool[SHADOW_NTIERS];	// cube (point/omni)

// Map a light radius to a tier index in [0, SHADOW_NTIERS). Tier for the reference
// radius (r_shadowMapSizeScaleRadius) is the base size; each doubling of radius adds
// a tier. With scaling off, everything lands on the base tier.
static int RB_RHI_ShadowTier( float radius ) {
	if ( !r_shadowMapSizeScale.GetBool() ) {
		return -SHADOW_TIER_MIN;			// index of shift 0 (the base)
	}
	float ref = r_shadowMapSizeScaleRadius.GetFloat();
	if ( ref < 1.0f ) {
		ref = 1.0f;
	}
	float f = radius / ref;
	if ( f < 1e-4f ) {
		f = 1e-4f;
	}
	const float log2f_ = idMath::Log( f ) / idMath::Log( 2.0f );			// log base 2
	int shift = idMath::Ftoi( floorf( log2f_ + 0.5f ) );				// round(log2(f))
	shift = idMath::ClampInt( SHADOW_TIER_MIN, SHADOW_TIER_MAX, shift );
	return shift - SHADOW_TIER_MIN;			// -> [0, SHADOW_NTIERS)
}

// Base size scaled by a tier's power-of-two shift, clamped to [lo, hi].
static int RB_RHI_TierSize( int base, int tierIdx, int lo, int hi ) {
	const int shift = tierIdx + SHADOW_TIER_MIN;
	int size = ( shift >= 0 ) ? ( base << shift ) : ( base >> ( -shift ) );
	return idMath::ClampInt( lo, hi, size );
}

// Fetch (or lazily create) the pooled render target for a tier at the given size.
// Dedupes clamp collisions: if another live slot already holds this size, reuse it
// so the [lo,hi] clamp never allocates two identical targets. isCube picks the pool
// and the create call. Returns 0 only if creation failed.
static rhi::RenderTargetHandle RB_RHI_ShadowPoolTarget( rhi::RHI *r, bool isCube, int tierIdx, int size ) {
	shadowRtSlot_t *pool = isCube ? rhiShadowCubePool : rhiShadowMapPool;
	shadowRtSlot_t &slot = pool[tierIdx];

	// live and correct already?
	if ( slot.rt && slot.size == size && r->GetRenderTargetImage( slot.rt ) != 0 ) {
		return slot.rt;
	}
	// reuse an identical-size live slot (clamp collision) instead of allocating twice
	for ( int i = 0; i < SHADOW_NTIERS; i++ ) {
		if ( i != tierIdx && pool[i].rt && pool[i].size == size
		     && r->GetRenderTargetImage( pool[i].rt ) != 0 ) {
			slot = pool[i];
			return slot.rt;
		}
	}
	// (re)create this slot; drop a stale/wrong-size handle first, but not if another
	// slot is sharing it (clamp collision) — only destroy handles this slot owns
	if ( slot.rt ) {
		bool shared = false;
		for ( int i = 0; i < SHADOW_NTIERS; i++ ) {
			if ( i != tierIdx && pool[i].rt == slot.rt ) {
				shared = true;
				break;
			}
		}
		if ( !shared ) {
			r->DestroyRenderTarget( slot.rt );
		}
		slot.rt = 0;
	}
	slot.rt = isCube ? r->CreateRenderTargetCube( rhi::IF_DEPTH24, size )
	                 : r->CreateRenderTarget( rhi::IF_DEPTH24, size, size );
	slot.size = size;
	RB_RHI_ForgetTexBinds();				// create() disturbed unit 0's cached bind
	return slot.rt;
}

// r_shadowMapDebug >= 2: count a nextOnLight drawSurf chain (occluders / receivers).
static int RB_RHI_CountLightChain( const drawSurf_t *surf ) {
	int n = 0;
	for ( ; surf; surf = surf->nextOnLight ) {
		n++;
	}
	return n;
}

// Creating a render target binds a texture on unit 0 directly (bypassing the
// RB_RHI_BindUnit cache in backEnd.glState.tmu), then unbinds it. Afterwards that
// cache disagrees with GL, so the next interaction can skip a needed rebind and later
// lights sample an absent unit-0 texture — the "changing a shadow setting breaks all
// lights" symptom on a live resolution change. Forget the cached binds so they re-issue.
// Vulkan (Phase 4 M3): RB_RHI_BindUnit records image handles here instead of
// touching GL; RB_RHI_VkTextures copies them into a draw's DrawArgs. Handles
// persist across draws exactly like GL binds do.
static rhi::ImageHandle rhiVkUnits[16];	// units 0-7 + shadow cube 8 + SSAO 9 + occlusion 10 + parallax 11 + dynamic shadow cube 12
										// + 13/14 set straight on DrawArgs + tess height 15 (DUDE)

static void RB_RHI_VkTextures( rhi::DrawArgs &da ) {
	if ( rhi::GetActiveBackendType() != rhi::BT_VULKAN ) {
		return;
	}
	for ( int i = 0; i < 8; i++ ) {
		da.textures[i] = rhiVkUnits[i];
	}
	da.shadowCube = rhiVkUnits[8];
	da.ssao = rhiVkUnits[9];
	da.occlusion = rhiVkUnits[10];
	da.parallax = rhiVkUnits[11];
	da.shadowCubeDyn = rhiVkUnits[12];
	da.tessHeight = rhiVkUnits[15];		// DUDE signed tess displacement height
}

static void RB_RHI_ForgetTexBinds() {
	for ( int i = 0; i < MAX_MULTITEXTURE_UNITS; i++ ) {
		backEnd.glState.tmu[i].current2DMap = -1;
		backEnd.glState.tmu[i].current3DMap = -1;
		backEnd.glState.tmu[i].currentCubeMap = -1;
	}
	memset( rhiVkUnits, 0, sizeof( rhiVkUnits ) );
}

/*
===================
RB_RHI_BindUnit
===================
*/
static void RB_RHI_BindUnit( int unit, idImage *image ) {
	// Vulkan: demand-load and record the handle for RB_RHI_VkTextures; no GL
	if ( rhi::GetActiveBackendType() == rhi::BT_VULKAN ) {
		if ( unit >= 0 && unit < 16 && image != NULL ) {
			image->Bind();		// upload trigger only under Vulkan
			if ( image->rhiHandle == 0 ) {
				// a white fallback silently breaks shading (e.g. a white
				// normalization cube map inverts the whole diffuse term), so
				// say which image failed to bridge — once per image
				static int warned = 0;
				if ( warned < 16 ) {
					warned++;
					common->Warning( "VK: no RHI image for '%s' (unit %d) - using white",
					                 image->imgName.c_str(), unit );
				}
			}
			rhiVkUnits[unit] = image->rhiHandle ? image->rhiHandle
			                                    : globalImages->whiteImage->rhiHandle;
		}
		return;
	}

	// Skip the active-unit switch and rebind when this image is already bound
	// on this unit. Under one light the normalization cube, light falloff /
	// projection and specular-table maps are identical across every surface —
	// only bump/diffuse/specular change — so most of the 7 per-draw binds in
	// the interaction pass are redundant. idImage::Bind already caches the
	// glBindTexture, but the glActiveTexture around it was issued regardless.
	const tmu_t *tmu = &backEnd.glState.tmu[unit];
	if ( image->texnum != idImage::TEXTURE_NOT_LOADED ) {
		if ( ( image->type == TT_2D   && tmu->current2DMap   == image->texnum ) ||
		     ( image->type == TT_CUBIC && tmu->currentCubeMap == image->texnum ) ||
		     ( image->type == TT_3D   && tmu->current3DMap   == image->texnum ) ) {
			return;
		}
	}
	rhi::gl3ActiveTexture( GL_TEXTURE0 + unit );
	backEnd.glState.currenttmu = unit;
	image->Bind();
}

// bind an already-resolved RHI image handle on a multitexture unit for the
// post/SSAO/SSR passes. GL3: raw glActiveTexture+bind (these targets aren't
// idImages). Vulkan: record into rhiVkUnits so RB_RHI_VkTextures carries it into
// the next draw's DrawArgs (units 1-7 -> textures[], 9 -> ssao, 10 -> occ). Used
// directly for an MRT second attachment (GetRenderTargetImage2), which has no
// RenderTargetHandle of its own.
static void RB_RHI_BindRTImage( rhi::RHI *r, int unit, rhi::ImageHandle img ) {
	if ( rhi::GetActiveBackendType() == rhi::BT_VULKAN ) {
		if ( unit >= 0 && unit < 12 ) {
			rhiVkUnits[unit] = img;
		}
		return;
	}
	rhi::gl3ActiveTexture( GL_TEXTURE0 + unit );
	qglBindTexture( GL_TEXTURE_2D, (GLuint)img );
	rhi::gl3ActiveTexture( GL_TEXTURE0 );
	backEnd.glState.currenttmu = 0;
	if ( unit >= 0 && unit < MAX_MULTITEXTURE_UNITS ) {
		backEnd.glState.tmu[unit].current2DMap = -1;	// the direct bind bypassed the tmu cache: the next idImage bind on this unit re-issues
	}
}

// bind a render-target texture (GetRenderTargetImage handle) on a multitexture unit.
static void RB_RHI_BindRTUnit( rhi::RHI *r, int unit, rhi::RenderTargetHandle rt ) {
	RB_RHI_BindRTImage( r, unit, r->GetRenderTargetImage( rt ) );
}

// GTAO render targets (docs/ssao-gtao.md). Two RGBA8 screen-space buffers: the raw
// horizon-search output and the bilaterally-blurred result the ambient pass / debug
// overlay consume. R = ambient visibility, GBA = view-space bent normal. Rebuilt on
// resolution change and invalidated on a lost context (vid_restart). Declared up here
// because the ambient pass (RB_RHI_DrawInteraction, below) samples the result.
static rhi::RenderTargetHandle rhiSsaoRT     = 0;	// raw AO, then the separable-blur ping-pong
static rhi::RenderTargetHandle rhiSsaoBlurRT = 0;	// the other ping-pong buffer
static rhi::RenderTargetHandle rhiSsaoResultRT = 0;	// whichever holds the finished AO this frame
static int  rhiSsaoW = 0, rhiSsaoH = 0;				// AO buffer size (may be < view for half-res)
static int  rhiSsaoViewW = 0, rhiSsaoViewH = 0;		// full view size the AO covers
static bool rhiSsaoAppliedThisView = false;			// AO was produced for the view being drawn

// r_decalMetalMask: this view's screen-space metal retention under decals (RB_RHI_DecalMaskPass);
// 0 = none, interactions keep full metalness. Up here because RB_RHI_DrawInteraction binds it.
static rhi::ImageHandle rhiDecalMaskImage = 0;

// DUDE wet blood film (r_decalWetBlood, docs/readme-changes.md 1.7). This view's blood decals,
// collected by RB_RHI_DecalMaskPass and lit once per light by RB_RHI_DrawFilmInteractions as
// surfaces of their own. rhiFilmDraw is set while one of them is being submitted, so
// RB_RHI_DrawInteraction knows the draw is a film and not the material it nominally belongs to.
struct rhiFilmSurf_t {
	const drawSurf_t *		surf;
	const shaderStage_t *	cover;			// the unlit blend stage that draws the blood
	const shaderStage_t *	reliefStage;	// the material's own bump stage (for its matrix), or NULL
	idImage *				relief;			// normal map of the blood's own height
	float					mode;			// 1 darken (zero, 1-src_color), 2 filter: interaction.frag's film mode
	idBounds				bounds;			// local space, for the per-light cull
};
static idList<rhiFilmSurf_t>	rhiFilmSurfs;
static const rhiFilmSurf_t *	rhiFilmDraw = NULL;

// the frontend lights this surface itself (a map-placed decal whose material authors bump +
// specular, as the texture packs do): the film replaces that highlight rather than doubling it.
// din->surf is a per-light copy, so match on what it shares with the ambient surface.
static bool RB_RHI_SurfHasFilm( const drawSurf_t *surf ) {
	for ( int i = 0; i < rhiFilmSurfs.Num(); i++ ) {
		if ( rhiFilmSurfs[i].surf->material == surf->material && rhiFilmSurfs[i].surf->space == surf->space ) {
			return true;
		}
	}
	return false;
}

// SSAO Phase 1 prefiltered depth mip chain (docs/ssao-perf-optimization.md, r_ssaoDepthMip).
// A single AO-resolution RGBA16F target holding LINEAR view-space eye depth in R with a
// render-generated mip chain: level 0 is written by ssao_depthmip.frag, coarser levels by
// ssao_depthdown.frag (a max/farthest downsample, avoiding the fg/bg averaging halo).
// ssao.frag's horizon march reads a coarser mip for farther steps, so far taps touch a
// small cache-local footprint. Rebuilt on resize / lost context; freed when toggled off.
static rhi::RenderTargetHandle rhiSsaoDepthMipRT = 0;
static int  rhiSsaoDepthMipW = 0, rhiSsaoDepthMipH = 0;	// == AO buffer size
static int  rhiSsaoDepthMipLevels = 0;					// mip count (0 = not built)

// GTAO temporal accumulation (docs/ssao-gtao.md, r_ssaoTemporal). Two ping-ponged history
// buffers hold the accumulated AO+bent so we can read last frame's result while writing
// this one; the resolve reprojects it by camera motion (the shared rhiTemporalCam state
// below) and clamps to the local current-frame range. History is invalidated on resize /
// lost context / temporal toggle so a re-enable never blends stale data.
static rhi::RenderTargetHandle rhiSsaoHistRT[2] = { 0, 0 };
static int  rhiSsaoHistIdx  = 0;					// which history slot receives this frame's resolve
static int  rhiSsaoHistW = 0, rhiSsaoHistH = 0;		// history buffer size (matches the AO buffer)
static bool rhiSsaoHistValid = false;				// the read slot holds a usable previous frame
static float rhiSsaoJitterPhase = 0.0f;				// per-frame noise rotation (golden-ratio walk in [0,1))

// H4 RTAO (docs/rtx-rtao.md): the ray pass's noisy normalized-hit-distance target (R16F,
// view res). H4a produces it (one cosine hemisphere ray/pixel against the TLAS); H4c
// denoises it via NRD ReBLUR; H4d composites into the standard AO buffer. VK + RT only.
// r_rtShadowBlur (docs/rtx-shadow-blur.md): ONE set of view-sized targets shared by every
// blurred light of a view - each light's mask is built inside the light loop right before its
// interactions draw (the shadow maps share their target the same way), and nothing survives the
// frame. Ray = RGBA16F visibility / half-widths / view distance; Ping = the horizontal pass;
// Mask = the vertical pass = the finished visibility, single-channel R16F because every lit
// fragment of the light samples it (a quarter of the bytes of the RGBA16F working targets);
// Tile = the 8x8 edge classification (raw, then reach).
static rhi::RenderTargetHandle rhiRtBlurRayRT = 0, rhiRtBlurPingRT = 0, rhiRtBlurMaskRT = 0, rhiRtBlurTileRT[2] = { 0, 0 };
static int   rhiRtBlurW = 0, rhiRtBlurH = 0;
static bool  rhiRtBlurThisView = false;
static struct {
	float				invView[16];
	float				viewProj[16];		// this view's world-to-clip (jitter included): stored with a staggered mask
	rhi::ShaderHandle	rayProg, tileProg, blurProg;
} rhiRtBlur;
// r_rtShadowBlurStagger: lights far from the viewer refresh their mask every 2nd / 3rd frame. That
// needs what the shared targets deliberately don't have - a mask that outlives the frame - so each
// staggered light owns a view-sized RGBA8 mask (visibility + the view distance it was traced for)
// plus the camera it was made with. Slots are keyed by the light's persistent index and dropped
// after a few seconds unused.
#define RT_BLUR_MAX_SLOTS 64
#define RT_BLUR_SLOT_IDLE_FRAMES 300
struct rtBlurSlot_t {
	int						lightIndex;
	rhi::RenderTargetHandle	maskRT;
	int						lastUpdateFrame;	// rhiRtBlurFrame when the mask was last rendered
	int						lastUsedFrame;		// 0 = free slot
	unsigned long long		poseTok;			// light pose + size the mask was made for
	float					viewProj[16];
};
static rtBlurSlot_t rhiRtBlurSlots[RT_BLUR_MAX_SLOTS];
static int  rhiRtBlurFrame = 0;				// main views that ran the blur
static bool rhiRtBlurLastStale = false;		// out-params of the last RB_RHI_RtShadowBlurLight
static float rhiRtBlurLastViewProj[16];
static rhi::RenderTargetHandle rhiRtaoRayRT = 0;
static int   rhiRtaoW = 0, rhiRtaoH = 0;			// the RESOLUTION the ray pass + NRD run at (scaled by r_rtaoResScale)
static rhi::RenderTargetHandle rhiRtaoVelRT = 0;	// r_rtaoResScale < 1: full-res velocity downsampled to the ray/NRD resolution for NRD's IN_MV
static int   rhiRtaoVelW = 0, rhiRtaoVelH = 0;
static bool  rhiRtaoRanThisView = false;			// ray output produced this view (overlay gate)
// ReSTIR DI (docs/rtx-restir-di.md): the gather radiance target (RGBA16F, full view res). RTGI
// architecture - a single FRESH 1-spp gather each frame (no persistent reservoir, no hand-rolled temporal);
// NRD does the temporal accumulation downstream (+ the DI confidence pass for moving-light antilag).
static rhi::RenderTargetHandle rhiReStirDIRT = 0;	// the fresh 1-spp gather: CreateRenderTargetRtgiMrt (NRD guide MRT), or the 4-att SH variant
// DUDE (2026-10-27): two gather MRTs used in turn - each gather writes the one it did NOT write last, so the other
// still holds last frame's side data (att1 viewZ + lum / att2 normal / att3 SH1 + row) for the gradient and the boost:
// no copies (the three full-screen "restir.di.sidecopy" passes, ~0.3 ms). rhiReStirDIRT = this gather's target.
static rhi::RenderTargetHandle rhiReStirDIPairRT[2] = { 0, 0 };
static int rhiReStirDILastWritten = -1;				// which of the pair the last gather wrote (-1 = none since (re)create)
static bool rhiReStirDIShThisView = false;			// the gather ran in SH mode this view (the apply resolves SH1)
static int   rhiReStirDIW = 0, rhiReStirDIH = 0;
static bool  rhiReStirDIRanThisView = false;		// DI gather produced this view (debug-overlay gate)
static bool  rhiReStirDIDenoisedThisView = false;	// the shared REBLUR_DIFFUSE denoise ran for DI this view -> GetRtgiOutputImage is the denoised DI
static int  rhiReStirDIHistFrames = 0;					// R0: the ReBLUR history length handed to NRD this view (debug view 4's ramp)
// r_rtReStirDIGiSeparate (docs/rtx-restir-di.md "Separate GI denoise"): the gather stored its bounce apart this view (side record),
// restir_di_gicopy.frag laid it out in rhiReStirDIGiRT (the RTGI MRT layout: SH0 att0, SH1 att2) and channel 1 denoised it
static rhi::RenderTargetHandle rhiReStirDIGiRT = 0;
static int   rhiReStirDIGiW = 0, rhiReStirDIGiH = 0;
static bool  rhiReStirDIGiSepThisView = false;			// the bounce is NOT in the DI buffer this view: the apply must add rhiReStirDIGiRT / its denoise
static bool  rhiReStirDIGiDenoisedThisView = false;		// GetRtgiBounceImage / Sh1Image hold this view's denoised bounce
static bool  rhiReStirDIGiPrevValid = false;			// the bounce denoised last frame (else its history restarts)
// r_rtFlashBounce (docs/rtx-restir-di.md "Weapon-light bounce"): the weapon lights' bounce from virtual point lights, rebuilt every
// frame. The VPL record buffer is allocated once at its largest size (2 lights x 32 x 32 x 12 floats) and the VPL pass draws a fixed
// 32 x 64 dummy target, so r_rtFlashBounceGrid never re-creates a buffer or a target mid-frame.
static rhi::BufferHandle		rhiFlashVplBuf = 0;
static unsigned long long		rhiFlashVplAddr = 0;
static const int				FLASH_VPL_BYTES = 4 * 1024 * 12 * 4;		// flash_gather.glsl layout: 2 slots each of surface VPLs and haze VPLs, FLASH_VPL_SLOT x FLASH_VPL_FLOATS
static rhi::RenderTargetHandle	rhiFlashVplRT = 0;
static int						rhiFlashVplW = 0, rhiFlashVplH = 0;
static rhi::RenderTargetHandle	rhiFlashBounceRT = 0;						// the gathered bounce (the RTGI MRT layout: SH0 att0, SH1 att2)
static int						rhiFlashBounceW = 0, rhiFlashBounceH = 0;
static rhi::RenderTargetHandle	rhiFlashLowRT = 0;							// r_rtFlashBounceRes F > 1: the gather at 1/F (flash_upsample.frag rebuilds rhiFlashBounceRT)
static int						rhiFlashLowW = 0, rhiFlashLowH = 0;
static int						rhiFlashBounceF = 1;						// this frame's F (RB_RHI_FlashBounceEnsure)
static bool						rhiFlashBounceThisView = false;				// the apply adds rhiFlashBounceRT this view
static bool						rhiRtgiFlashThisView = false;				// RT tier: rtgi_apply adds rhiFlashBounceRT this view
// r_rtReStirDIFlashDirect (docs/rtx-restir-di.md "Weapon-light direct term"): the weapon lights' direct light, shaded per pixel
// by restir_di_flashdirect.frag. Ready = its uniforms (the gather's, re-targeted to the full view) are packed this view; Lit =
// the DI apply draws it and the forward loop skips these lights' opaque world draws (RB_RHI_LightDeferred). Debug views draw
// it as irradiance (ready, not lit).
static bool						rhiFlashDirectReadyThisView = false;
static bool						rhiFlashDirectLitThisView = false;
static rhi::RenderParams		rhiFlashDirectParms;
static void RB_RHI_RtgiFogCoefs( const viewDef_t *viewDef, float &strength, float &coef );	// defined with RB_RHI_RtgiApply below
// ReSTIR DI world-only G-buffer: when DI lights the scene, the normal + depth prepasses run in two phases - the
// WORLD first, the DI chain on that (depth / normals / albedo / velocity without the weapon), then the view weapon
// is drawn into the same targets for every other consumer. The world behind the weapon then keeps continuous
// denoiser history and nothing is ever "uncovered" by its silhouette (the fried halo around a moving weapon).
static bool  rhiPrepassWeaponDeferred = false;	// this view's phase-0 prepass skipped the weapon; phase 1 pending
static bool  rhiWorldDepthThisView = false;		// globalImages->worldDepthImage holds this view's world-only depth
static bool  rhiReStirDIApplyThisView = false;		// Stage D (r_rtReStirDIApply): DI LIGHTS this view - the apply runs and the forward loop skips the covered lights' opaque draws
static bool  rhiReStirDIAppliedThisView = false;	// the additive apply already ran this view (idempotent across the split / fallback call sites)
static bool  rhiDlssRRNoisyThisView = false;		// DLSS RR (RR2): the DI pass kept this view's signal raw for Ray Reconstruction
static rhi::RenderTargetHandle rhiReStirDIGuideRT = 0;	// checkerboard full-res NRD guides (viewZ/normal), reusing rtgi_guides.frag
static int   rhiReStirDIGuideW = 0, rhiReStirDIGuideH = 0;
static rhi::RenderTargetHandle rhiReStirDIVelRT = 0;	// velocity downsampled to the gather res for NRD IN_MV (resScale < 1)
static int   rhiReStirDIVelW = 0, rhiReStirDIVelH = 0;
// previous-frame camera for the DI NRD reprojection (un-jittered, as the GI path keeps rhiRtgiPrev*)
static float rhiReStirDIPrevProj[16];
static float rhiReStirDIPrevView[16];
static float rhiReStirDIPrevJitter[2] = { 0.0f, 0.0f };
static bool  rhiReStirDIPrevValid = false;
// R1 gradient confidence (docs/rtx-restir-di.md Plan R1): the gradient at the 3x3-stratum res (ping-pong for the A-trous
// filter), the confidence at the gather res (ping-pong for its rise-only temporal smoothing), and what next frame's
// gradient pass needs to know about THIS frame's gather (valid side data, its checkerboard parity).
static rhi::RenderTargetHandle rhiReStirDIGradRT[2] = { 0, 0 };	// RG16F ( |dL|, max L ) at gw x gh
static int   rhiReStirDIGradW = 0, rhiReStirDIGradH = 0;
static rhi::RenderTargetHandle rhiReStirDIDisoccMixRT = 0;			// R16F IN_DISOCCLUSION_THRESHOLD_MIX at rw x rh (r_rtReStirDIGradientReset)
static rhi::ImageHandle rhiReStirDIDisoccMixThisView = 0;
static rhi::RenderTargetHandle rhiReStirDIGradConfRT[2] = { 0, 0 };	// RG16F confidence at rw x rh (.x = NRD's, .y = the hold's un-squared state)
static int   rhiReStirDIGradConfW = 0, rhiReStirDIGradConfH = 0;
static int   rhiReStirDIGradConfIdx = 0;
static rhi::RenderTargetHandle rhiReStirDIYoungRT[2] = { 0, 0 };	// R3a: per-pixel young ( reason / 4, age / 64 ), gather layout, ping-pong (the age is last frame's + 1)
static int   rhiReStirDIYoungW = 0, rhiReStirDIYoungH = 0, rhiReStirDIYoungIdx = 0;
static bool  rhiReStirDIYoungValid = false;				// rhiReStirDIYoungRT[idx ^ 1] holds last frame's young
static bool  rhiReStirDIGradConfValid = false;		// rhiReStirDIGradConfRT[idx ^ 1] holds last frame's confidence
static rhi::ImageHandle rhiReStirDIGradConfThisView = 0;	// the confidence fed to NRD this view (debug view 5)
static rhi::ImageHandle rhiReStirDIGradThisView = 0;		// the filtered gradient this view (debug view 6)
static bool  rhiReStirDIGatherPrevValid = false;	// the gather MRT holds last frame's side data at the current rw x rh
static rhi::RenderTargetHandle rhiReStirDIPrevRT = 0;	// R1 rev.2: the gather MRT holding last frame's side data (the other of the pair)
static float rhiReStirDIPrevCb = 0.0f;				// last frame's checkerboard parity (0 off / 1 / 2): where a pixel's data sits
#define DI_LIGHTMAP_MAX		4096					// lightDef -> row table capacity (uints per ring slot)
static rhi::BufferHandle	s_diLightMapBuf = 0;
// The plain gather's GI term per pixel for the R3a boost (restir_di.frag DiGiSide): 6 floats (24 B) per gather texel, laid
// out like rhiReStirDIRT. GPU-only; sized rw x rh (re-made on a resize).
static rhi::BufferHandle	rhiReStirDIGiBuf = 0;
static unsigned long long	rhiReStirDIGiAddr = 0;
static int					rhiReStirDIGiCells = 0;
static unsigned long long	s_diLightMapAddr = 0;
// H4b guide inputs + H4c denoise state: NRD's IN_VIEWZ (signed linear Z, R16F) and
// IN_NORMAL_ROUGHNESS (world-space encoding-2 pack, RGBA16F) targets, plus the previous
// frame's camera for the denoiser's reprojection (its own staging — the shared temporal
// cam state advances on a different schedule).
static rhi::RenderTargetHandle rhiRtaoResolveRT = 0;	// H4d: the composited standard-AO buffer
static int   rhiRtaoResolveW = 0, rhiRtaoResolveH = 0;	// resolve target is full-res, tracked separately from the scaled ray/NRD size
static bool  rhiRtaoDenoisedThisView = false;		// NRD ran: GetRtaoOutputImage is current
static float rhiRtaoPrevProj[16];
static float rhiRtaoPrevView[16];
static float rhiRtaoPrevJitter[2] = { 0.0f, 0.0f };
static bool  rhiRtaoPrevValid = false;

// H6 RT GI (docs/rtx-rtgi.md): the radiance-gather ray target (attachment 0 RGBA16F radiance, 1/2 the
// same NRD guides RTAO writes). Full-res in H6a (no NRD / resScale yet); rhiRtgiRanThisView gates the
// r_rtgiDebug overlay. With r_rtgi 0 (default) none of this allocates.
static rhi::RenderTargetHandle rhiRtgiRayRT = 0;
static int  rhiRtgiW = 0, rhiRtgiH = 0;
static bool rhiRtgiRanThisView = false;
// H6c: the fullscreen GI apply is called once per view but from two sites (before FSR2's opaque snapshot
// so the additive bounce is IN the snapshot and FSR2's auto-reactive mask doesn't flag it as flash/particle
// content — the "square" artifact; and a fallback after post when SSR is off and no snapshot fires). This
// makes RB_RHI_RtgiApply idempotent per view so whichever site fires first wins and it never double-adds.
static bool rhiRtgiAppliedThisView = false;
// H6b (docs/rtx-rtgi.md): NRD REBLUR_DIFFUSE denoise state — a reduced-res velocity for IN_MV and the
// previous-frame camera for the reprojection, mirroring the rhiRtao* denoise statics.
static rhi::RenderTargetHandle rhiRtgiVelRT = 0;
static int  rhiRtgiVelW = 0, rhiRtgiVelH = 0;
// H6f: per-pixel history-confidence for NRD (IN_DIFF_CONFIDENCE), computed from this frame's raw bounce vs
// last frame's reprojected denoised GI — kills edge ghosting without the flat-area dimming of a global antilag.
static rhi::RenderTargetHandle rhiRtgiConfRT = 0;
static int  rhiRtgiConfW = 0, rhiRtgiConfH = 0;
// H6g: full-res NRD guides (viewZ + normal) for checkerboard mode, where the radiance is half-packed and can
// no longer carry the guides at its own resolution. Reuses the gather MRT layout (att1 viewZ, att2 normal).
static rhi::RenderTargetHandle rhiRtgiGuideRT = 0;
static int  rhiRtgiGuideW = 0, rhiRtgiGuideH = 0;
static bool rhiRtgiDenoisedThisView = false;		// the GI NRD denoise ran; GetRtgiOutputImage is current
static float rhiRtgiPrevProj[16];
static float rhiRtgiPrevView[16];
static float rhiRtgiPrevJitter[2] = { 0.0f, 0.0f };
static bool  rhiRtgiPrevValid = false;

// ---- RT irradiance cache (docs/rtx-irradiance-cache.md): the hashed world-space cache of indirect light the GI bounce
// learns at every traced pixel and reads back at its bounce hit (multi-bounce). Two GPU-only buffers of 2^log2 x 16 B
// (rtgi_cache.glsl: cells, and their per-frame fixed-point accumulation), addressed by the gathers through the
// RenderParams UBO and resolved by one compute dispatch per frame (rtgi_cache_resolve.comp). Allocated on first use,
// re-allocated on a slot-count change, zeroed by a clear dispatch on first use / level change / re-enable.
struct rtgiCacheParms_t {
	unsigned long long	slotAddr, accumAddr;	// device addresses
	unsigned int		slotMask;				// slots - 1
	unsigned int		frame;					// this frame's stamp
	unsigned int		evictAge;				// C3: frames since the last update after which a foreign cell may be evicted (0 = never)
	unsigned int		flags;					// 1 = update at the primary point, 2 = lookup at the hit, 4 = gradient reset (C2 / C3)
	float				tanAlphaHalf;			// r_rtgiCacheCellAngle
	float				scale;					// r_rtgiCacheScale
	float				resetThresh;			// C3: relative luminance change of the DI gradient that resets a cell
	float				sampleClamp;			// per-sample peak clamp before accumulation
	float				albedoClamp;			// ceiling on the hit albedo multiplying the cached term
	float				resetBias;				// C3: darkness bias in the reset test's denominator (a near-black direct term never resets)
};
struct rtgiCacheState_t {
	rhi::BufferHandle	slotBuf = 0, accumBuf = 0;
	unsigned long long	slotAddr = 0, accumAddr = 0;
	int					slotsLog2 = 0;			// what the buffers were sized for
	bool				clearPending = false;	// zero both buffers before anything reads them (first use / level / resize / re-enable)
	bool				wasEnabled = false;		// r_rtgiCache was on last time Begin ran (a re-enable clears)
	bool				tailMode = false;		// C6: cells hold L_out (tail) vs E_ind (indirect-only) last time Begin ran; a flip clears (the cells mean something else)
	idStr				mapName;				// the level the cells belong to
	bool				readyThisView = false;	// Begin succeeded this view: the parms are valid, the resolve + overlay may run
	bool				resolvedThisView = false;
	rhi::ShaderHandle	resolveProg = 0;		// rtgi_cache_resolve.comp
	int					nMaxFrames = 32;		// the history cap in FRAMES this view (r_rtgiCacheHistoryMs through the frame rate, else r_rtgiCacheHistory)
	int					coolFrames = 7;			// the reset cooldown in frames this view (RTGI_CACHE_COOL_MS through the frame rate)
	rtgiCacheParms_t	parms;
};
static rtgiCacheState_t rhiRtgiCache;
// The reset cooldown is a DURATION: it separates a one-shot change to follow (a switch) from a periodic one to average
// (a flicker / strobe table, a swinging cookie), and that boundary is a frequency. Above ~5 Hz reads as flicker, below
// ~2-3 Hz as separate events; 250 ms sits between, and holds at 60 and 144 Hz alike (7 frames did not).
#define RTGI_CACHE_COOL_MS		250.0f
static bool RB_RHI_RtgiCacheBegin( rhi::RHI *r, const viewDef_t *viewDef, bool tail );							// defined with the GI apply / overlays below (tail = C6: diApply && r_rtgiCacheTail; the standalone RTGI pass passes false)
static void RB_RHI_RtgiCachePack( rhi::RenderParams &parms, const rtgiCacheParms_t &cp, bool slotInParticleRadius );
static void RB_RHI_RtgiCacheResolve( rhi::RHI *r );

// ---- RT world-space light grid (docs/rtx-light-grid.md): a ReGIR candidate grid that replaces the DI/bounce exhaustive
// per-pixel RIS over every light. Filled once per frame by light_grid_fill.comp; consumed by the DI gather (L2) and the
// bounce (L3). A perf feature: default off = the exhaustive/uniform RIS, bit-identical.
struct rtLightGridParms_t {
	unsigned long long	gridAddr;			// device address
	float				camPos[3];			// cascade snapping centre
	float				cellBase;			// cascade-0 cell size (r_rtLightGridCellBase)
	int					res;				// cells per cascade axis (r_rtLightGridRes)
	int					cascades;			// camera-centred cascades (r_rtLightGridCascades)
	int					slots;				// candidates per cell (r_rtLightGridSlots)
};
struct rtLightGridState_t {
	rhi::BufferHandle	gridBuf = 0;
	unsigned long long	gridAddr = 0;
	int					sizeKey = 0;		// slots/res/cascades the buffer was sized for (a change re-allocates)
	bool				wasEnabled = false;
	bool				readyThisView = false;
	bool				filledThisFrame = false;	// the fill ran this frame (once, even if several passes consume it)
	rhi::ShaderHandle	fillProg = 0;		// light_grid_fill.comp
	rtLightGridParms_t	parms;
};
static rtLightGridState_t rhiRtLightGrid;
static bool RB_RHI_LightGridBegin( rhi::RHI *r, const viewDef_t *viewDef );									// alloc + parms; false = off / unsupported
static void RB_RHI_LightGridFill( rhi::RHI *r, unsigned long long lightAddr, int numLights );				// the once-per-frame fill dispatch
static void RB_RHI_LightGridPack( rhi::RenderParams &parms, const rtLightGridParms_t &gp );					// consume uniforms (L2/L3) + the debug overlay

// ---- shared camera temporal state (docs/fsr-temporal-pipeline.md, increment A1) ----
// The SSAO and SSR temporal resolves both reproject last frame's history by pure camera
// motion, so both need the previous rendered frame's world->clip. They kept two private
// copies before; this is the single source they now share (and that motion-vector
// generation + FSR2 will consume). Only the main fullscreen view reaches either resolve
// (both early-out on !viewEntitys / isSubview / !fullscreen), so exactly one view updates
// this per rendered frame.
//
// prevViewProj holds the PREVIOUS frame's world->clip; it is advanced from a staged copy
// exactly once per rendered frame (frame-count guarded) so the second consumer in a frame
// still reprojects against the previous frame, not this frame's freshly-staged value. The
// UN-jittered projection is staged so temporal jitter (increment B) never smears the
// history. historyReset flags a camera cut / teleport (origin jump > r_temporalResetDist)
// so the consumers drop stale history instead of leaning on the neighbourhood clamp.
struct rhiTemporalCam_t {
	float	prevViewProj[16];		// previous rendered frame's world->clip (un-jittered proj*view)
	float	stagedViewProj[16];		// this frame's world->clip, promoted to prev next frame
	idVec3	prevOrigin;				// previous frame's view origin (discontinuity detector)
	idVec3	stagedOrigin;
	int		stagedFrame;			// tr.frameCount of the last stage (once-per-frame advance guard)
	bool	havePrevVP;				// prevViewProj holds a usable previous frame
	bool	haveStaged;
	bool	historyReset;			// this frame is a discontinuity (cut / teleport)
};
static rhiTemporalCam_t rhiTemporalCam;		// zero-initialised: haveStaged / havePrevVP start false

// defined with the other matrix helpers further down; forward-declared for the temporal
// helpers here (myGlMultMatrix already comes from a header)
static bool R_InvertGLMatrix( const float in[16], float out[16] );

// Advance prev<-staged once per rendered frame, classify a discontinuity, and build this
// frame's reprojection (current view space -> previous frame's clip). Returns whether the
// current view matrix inverted (reproj is valid); *prevUsable is true when a usable
// previous frame exists AND this frame is not a cut.
// The once-per-frame prev<-staged advance + discontinuity classify, idempotent (frame-count guarded). Factored out
// of RB_RHI_TemporalReproj (R0) so a consumer that only needs the CUT verdict - the NRD denoises, which run before
// the SSR / FSR2 temporal consumers that used to be the first callers - classifies THIS frame instead of reading
// last frame's verdict a frame late.
static void RB_RHI_TemporalClassify( const viewDef_t *viewDef ) {
	rhiTemporalCam_t &tc = rhiTemporalCam;
	if ( tc.stagedFrame != tr.frameCount ) {			// first temporal consumer of a new frame
		if ( tc.haveStaged ) {
			memcpy( tc.prevViewProj, tc.stagedViewProj, sizeof( tc.prevViewProj ) );
			tc.prevOrigin = tc.stagedOrigin;
			tc.havePrevVP = true;
		}
		const float resetDist = r_temporalResetDist.GetFloat();
		tc.historyReset = tc.havePrevVP && resetDist > 0.0f
			&& ( viewDef->renderView.vieworg - tc.prevOrigin ).LengthSqr() > resetDist * resetDist;
		tc.haveStaged  = false;
		tc.stagedFrame = tr.frameCount;
	}
}

// R0 (docs/rtx-restir-di.md Plan R0 / rtx-nrd.md N0): should the NRD denoises drop their history THIS frame? A camera
// cut / teleport (origin jump > r_temporalResetDist) reprojects the whole history onto the wrong surfaces; NRD's
// disocclusion test catches most of it but the survivors ghost the previous shot into the new one. Shared by RTAO,
// RTGI and DI (none reset on a cut before R0). Cinematic shot cuts that keep the origin (rotation-only) are NOT
// detected here - RB_RHI_CinematicView() is "a cinematic camera is the main view", not a cut - see the doc's follow-up.
static bool RB_RHI_NrdHistoryReset( const viewDef_t *viewDef ) {
	RB_RHI_TemporalClassify( viewDef );
	return rhiTemporalCam.historyReset;
}

// R0: the NRD history window for one consumer, in frames. frames = the consumer's *History cvar; ms = its *HistoryMs
// companion (0 = frames as before, >0 = seconds-based: NRD's "Always accumulate in seconds not in frames" recipe,
// GetMaxAccumulatedFrameNum over a 0.2 s low-passed frame rate, so the window is the same TIME at 60 or 144 Hz).
// fastFrames = the fast history base (NRD default 6, or the consumer's cvar); in ms mode it scales with the main
// window so the 5-7x ratio NRD recommends is preserved. Both outputs clamped to ReBLUR's 63.
// The 0.2 s low-passed frame time every seconds-based window converts through (NRD's "accumulate in seconds, not frames"
// recipe). Advanced once per rendered frame however many consumers ask; shared by the NRD history windows and the RT
// irradiance cache's history + reset cooldown (docs/rtx-irradiance-cache.md). Never below 1 ms.
static float RB_RHI_SmoothedFrameMs( void ) {
	static int   lastTick  = -1;
	static int   lastFrame = -1;
	static float smoothedFrameMs = 16.7f;				// "must be initialized to a positive value" (NRD)
	if ( tr.frameCount != lastFrame ) {					// once per rendered frame, however many consumers ask
		const int now = Sys_Milliseconds();
		if ( lastTick >= 0 ) {
			const float dt = idMath::ClampFloat( 1.0f, 500.0f, (float)( now - lastTick ) );
			const float n  = ( 1000.0f / smoothedFrameMs ) * 0.2f;			// NRD's 0.2 s time constant
			smoothedFrameMs += ( dt - smoothedFrameMs ) / ( 1.0f + n );
		}
		lastTick  = now;
		lastFrame = tr.frameCount;
	}
	return Max( smoothedFrameMs, 1.0f );
}

static void RB_RHI_NrdHistoryFrames( int frames, float ms, int fastFrames, int &outMain, int &outFast ) {
	const float frameMs = RB_RHI_SmoothedFrameMs();		// advanced every frame, whether or not this consumer is in ms mode
	outMain = frames;
	outFast = fastFrames;
	if ( ms > 0.0f ) {
		const float fps = 1000.0f / frameMs;
		outMain = (int)( ms * 0.001f * fps + 0.5f );		// == nrd::GetMaxAccumulatedFrameNum( seconds, smoothedFPS ) (no NRD include here)
		if ( outMain < 2 ) { outMain = 2; }
		if ( frames > 0 && fastFrames > 0 ) {
			outFast = (int)( (float)fastFrames * ( (float)outMain / (float)frames ) + 0.5f );	// keep the main:fast ratio
			if ( outFast < 1 ) { outFast = 1; }
		}
	}
	if ( outMain > 63 ) { outMain = 63; }
	if ( outFast > 63 ) { outFast = 63; }
	if ( outMain > 0 && outFast >= outMain ) { outFast = Max( 1, outMain - 1 ); }
}

static bool RB_RHI_TemporalReproj( const viewDef_t *viewDef, float reproj[16], bool *prevUsable ) {
	rhiTemporalCam_t &tc = rhiTemporalCam;
	RB_RHI_TemporalClassify( viewDef );

	float invViewCur[16];
	const bool haveInv = R_InvertGLMatrix( viewDef->worldSpace.modelViewMatrix, invViewCur );
	if ( haveInv ) {
		myGlMultMatrix( invViewCur, tc.prevViewProj, reproj );
	}
	*prevUsable = tc.havePrevVP && !tc.historyReset;
	return haveInv;
}

// Record this frame's world->clip (un-jittered) as next frame's "previous"; called by a
// temporal resolve once it commits, so prev advances exactly once per rendered frame.
static void RB_RHI_TemporalStageCur( const viewDef_t *viewDef ) {
	rhiTemporalCam_t &tc = rhiTemporalCam;
	myGlMultMatrix( viewDef->worldSpace.modelViewMatrix, viewDef->unjitteredProjectionMatrix, tc.stagedViewProj );
	tc.stagedOrigin = viewDef->renderView.vieworg;
	tc.haveStaged   = true;
}

// Drop the shared camera history (lost context / target realloc).
static void RB_RHI_TemporalResetCam( void ) {
	rhiTemporalCam.havePrevVP   = false;
	rhiTemporalCam.haveStaged   = false;
	rhiTemporalCam.historyReset = false;
	rhiTemporalCam.stagedFrame  = -1;
}

// R1/C2: the FSR2 dispatch (RhiBackend) consumes the shared discontinuity signal. Runs the
// idempotent per-frame classify, then stages this frame unconditionally so prev keeps
// advancing (and cuts keep being detected) even when no temporal SSAO/SSR consumer is
// active. True = drop FSR2's history: first frame, lost history, or a cut/teleport.
bool RB_RHI_TemporalFsrReset( const viewDef_s *viewDef ) {
	float reproj[16];
	bool prevUsable = false;
	RB_RHI_TemporalReproj( viewDef, reproj, &prevUsable );
	RB_RHI_TemporalStageCur( viewDef );
	return !prevUsable;
}

// ---- per-object motion-vector cache (docs/fsr-temporal-pipeline.md, increment A2) ----
// viewEntity_t is frame-temporary, so to build per-object motion vectors we copy each drawn
// space's model->clip out of the normal prepass and read last frame's value back next frame.
// Keyed by entityDef->index (dense, bounded by peak live entities). The world/BSP shares
// viewDef->worldSpace (entityDef == NULL) under a reserved key, so camera motion falls out of
// the exact same path — worldSpace.modelViewMatrix is the pure view matrix, so its stored MVP
// is the world->clip A1's camera reprojection also tracks. Rigid transform only: GPU-skinned /
// tessellation-deformed vertices reuse the rigid prev matrix (documented v1 limitation).
//
// The normal prepass runs once per rendered frame, primary fullscreen view only (it early-outs
// on isSubview / non-fullscreen), so each entity appears at most once here and the index key is
// unambiguous — mirrors/subviews never reach this cache. A per-entry frameCount stamp evicts
// despawned / not-seen-last-frame entities: their next appearance starts at zero velocity
// (prevMvp := curMvp) instead of a bogus jump from a stale matrix.
struct rhiPrevModel_t {
	float		mvp[16];	// previous frame's model->clip (the RB_RHI_SpaceMvp value)
	const void	*entityDef;	// identity guard: the idRenderEntityLocal* this slot held last frame.
							// entityDef->index is a world slot handle FindNull reuses the instant an
							// entity is freed, so without this a despawn+respawn into the same slot on
							// consecutive frames would feed the new entity its predecessor's matrix
							// (a one-frame bogus velocity — e.g. a rocket that spawns debris on impact).
	int			frame;		// tr.frameCount when last written
	bool		valid;		// mvp holds a real matrix (distinguishes a never-written slot)
	float		prevThisFrame[16];	// the previous MVP handed out at this frame's first visit (repeat visits reuse it)
};
static idList<rhiPrevModel_t>	rhiPrevModels;		// [0] = worldSpace; [entityDef->index + 1] = entities
// previous rendered frame's applied projection jitter (pixels, +Y-up), for the R1/B velocity
// jitter-cancellation. Advanced once per frame in the normal prepass (primary fullscreen view).
static float rhiPrevJitter[2] = { 0.0f, 0.0f };

// Read this space's previous-frame MVP into prevMvp and stage curMvp for next frame. When no
// usable previous frame exists (first sighting / despawn gap) prevMvp is set to curMvp so the
// shader writes zero velocity. Called each time the prepass's surface loop ENTERS a space - and
// the draw surfaces are sorted by material, not by space, so one space can come up in several
// runs per frame. A repeat visit in the same frame returns the previous MVP its first visit
// resolved: it used to find its own fresh stamp and hand out ZERO velocity for every later run -
// the mars_city1 restroom's mirror, sinks and dispensers (inlined into _area23, after its walls)
// read as glued to the screen under mouse-look, and NRD/FSR2 smeared their history onto the wall
// (issue #2's veil, 2026-10-28).
static void RB_RHI_MotionPrevMvp( const viewEntity_t *space, const float curMvp[16], float prevMvp[16] ) {
	const int key = space->entityDef ? space->entityDef->index + 1 : 0;
	if ( key < 0 ) {						// paranoia: a negative index would corrupt the list
		memcpy( prevMvp, curMvp, sizeof( float ) * 16 );
		return;
	}
	if ( key >= rhiPrevModels.Num() ) {
		rhiPrevModel_t empty;
		memset( &empty, 0, sizeof( empty ) );
		while ( rhiPrevModels.Num() <= key ) {
			rhiPrevModels.Append( empty );
		}
	}
	rhiPrevModel_t &e = rhiPrevModels[key];
	if ( e.valid && e.frame == tr.frameCount && e.entityDef == (const void *)space->entityDef ) {
		memcpy( prevMvp, e.prevThisFrame, sizeof( float ) * 16 );	// a later run of this space this frame
		return;
	}
	// usable = written on the immediately preceding rendered frame BY THE SAME ENTITY. The pointer
	// guard rejects a reused slot (a fresh idRenderEntityLocal is a different pointer), so a
	// despawn+respawn into the same index starts at zero velocity instead of inheriting the
	// previous occupant's matrix. Any older stamp is a despawn gap / first sighting / a duplicate
	// view this frame -> also zero velocity. (worldSpace is entityDef==NULL both sides -> matches.)
	if ( e.valid && e.frame == tr.frameCount - 1 && e.entityDef == (const void *)space->entityDef ) {
		memcpy( prevMvp, e.mvp, sizeof( float ) * 16 );
	} else {
		memcpy( prevMvp, curMvp, sizeof( float ) * 16 );
	}
	memcpy( e.prevThisFrame, prevMvp, sizeof( float ) * 16 );
	memcpy( e.mvp, curMvp, sizeof( float ) * 16 );
	e.entityDef = (const void *)space->entityDef;
	e.frame = tr.frameCount;
	e.valid = true;
}

// Drop all cached matrices (lost context / target realloc). The frame stamp already evicts
// despawns, but a vid_restart can reuse indices, so wipe on the same hook as the camera state.
static void RB_RHI_MotionResetCache( void ) {
	rhiPrevModels.SetNum( 0 );
	rhiPrevJitter[0] = rhiPrevJitter[1] = 0.0f;
}

// SSR render targets (docs/ssr.md, Phase C.2.1). RGBA16F so reflected HDR energy
// survives the intermediate; the march renders at r_ssrResScale of the view and the
// composite upsamples with full-res Fresnel/gloss weighting. Temporal accumulation
// mirrors the SSAO history machinery above (own matrices — different pass timing).
static rhi::RenderTargetHandle rhiSsrRT = 0;		// marched reflection color (a = hit mask)
static int  rhiSsrW = 0, rhiSsrH = 0;				// march buffer size
static rhi::RenderTargetHandle rhiSsrHistRT[2] = { 0, 0 };	// temporal history ping-pong
static int  rhiSsrHistIdx = 0;						// which slot receives this frame's resolve
static int  rhiSsrHistW = 0, rhiSsrHistH = 0;
static bool rhiSsrHistValid = false;				// the read slot holds a usable previous frame
static float rhiSsrJitterPhase = 0.0f;				// per-frame march jitter rotation

// RR6 RT reflections (docs/rtx-reflections.md): the RT reflection (ssr_rt) used to composite one
// sharp ray straight onto the scene, so where SSR persistently misses (grout lines) it aliased into a
// firefly grid. Give it the SAME temporal treatment SSR gets: render the RT contribution into its own
// target (a = hit mask), accumulate it across frames through ssr_temporal against a reprojected history
// ping-pong, then additively composite the smoothed result. Sized to the SSR march resolution so the
// two layers share a grain (and scale together with r_ssrResScale). A per-frame ray jitter (ssr_rt,
// r_rtReflJitter) gives the accumulation something to average, so the grid resolves rather than smears.
static rhi::RenderTargetHandle rhiVolRT = 0;			// volumetric lighting march result (rgb in-scatter, a transmittance)
static int   rhiVolW = 0, rhiVolH = 0;
static rhi::RenderTargetHandle rhiVolBlurRT = 0;			// low-res depth-aware blur of the march (resolves the per-pixel dither)
static rhi::RenderTargetHandle rhiVolUpRT = 0;			// depth-aware upsample of the march (full res) = the temporal pass's "current" (OLD resolve path only)
static rhi::RenderTargetHandle rhiVolHistRT[2] = { 0, 0 };	// temporal history ping-pong (full res OLD path, LOW res fast path)
static int   rhiVolHistIdx = 0;
static int   rhiVolFullW = 0, rhiVolFullH = 0;			// allocated size of the history group (full OLD, low fast)
static bool  rhiVolHistValid = false;
static bool  rhiVolFastPrev = false;					// r_volFastResolve the history group was last sized for (toggling recreates)
static float rhiVolJitterPhase = 0.0f;

// Volumetric lighting lifts light everywhere inside lit volumes, which flattens contact shading, so while it
// is active the AO producers (GTAO / RTAO) use r_volAoIntensity when that is higher than their own
// intensity cvar. Nothing is written back: volumetrics off -> each producer's own value again. Same
// activity test as RB_RHI_VolumetricLighting (cvar + VK + ray query + HDR frame).
static float RB_RHI_AoIntensityWithVolumetrics( rhi::RHI *r, float ownIntensity ) {
	if ( r_volumetrics.GetBool() && r_volAoIntensity.GetFloat() > ownIntensity
			&& rhi::GetActiveBackendType() == rhi::BT_VULKAN && r->SupportsRayQuery() && RB_RHI_HdrCaptureActive() ) {
		return r_volAoIntensity.GetFloat();
	}
	return ownIntensity;
}					// per-frame golden-ratio rotation of the march sample offsets
static rhi::RenderTargetHandle rhiRtReflRT = 0;		// this frame's RT reflection contribution (a = hit mask)
// RR16 (docs/rtx-reflections.md): the view's lights gathered into a device buffer the fullscreen RT
// reflection pass loops (buffer_reference), so an off-screen-reflected hit is lit by the REAL scene
// lights, not a fixed key light. Ring across a few frame slots because UpdateBuffer is a bare coherent
// memcpy (no fence): writing a fresh slot each frame can't race the prior frame's in-flight GPU read.
#define RT_REFL_MAX_LIGHTS   256
#define RT_REFL_LIGHT_SLOTS  3
// R1 (docs/rtx-restir-di.md Plan R1): per ring slot, the light-buffer address, the lightDef -> row table address and the
// frame that filled it, so the DI pass can name LAST frame's light buffer + THIS frame's table for the gradient pass
static unsigned long long	s_sceneLightSlotAddr[ RT_REFL_LIGHT_SLOTS ];
static unsigned long long	s_diLightMapSlotAddr[ RT_REFL_LIGHT_SLOTS ];
static int					s_sceneLightSlotFrame[ RT_REFL_LIGHT_SLOTS ] = { -1, -1, -1 };
static int					s_sceneLightSlotCount[ RT_REFL_LIGHT_SLOTS ] = { 0, 0, 0 };	// light rows in each slot (bounds for the gradient's stored rows)
static rhi::BufferHandle    s_rtReflLightBuf  = 0;
static unsigned long long   s_rtReflLightAddr = 0;
static int                  s_sceneFogCount   = 0;	// stock fog-light volumes appended AFTER the lights in the current slot (volumetrics only)
static int                  s_sceneEmitterCount = 0;	// emitter rows after the fog rows, STRONGEST AT THE EYE FIRST (the haze reads the first few)
#define SCENE_FOG_MAX        8
// E2 v3 (docs/rtx-experimental-lighting.md "E2 v3"): the scene-light buffer carries the placed lights (<= RT_REFL_MAX_LIGHTS
// incl. the fog rows), then the EMITTER rows (DUDE_LIGHT_EMISSIVE, one per emissive FIXTURE: RT_EMIT_MAX_ROWS). The DI
// gather's side channel stores row + 1 + 0.25 x boost reason in an RGBA32F attachment (fp32: exact far beyond this).
#define RT_EMIT_MAX_ROWS     4096
#define RT_SCENE_MAX_ROWS    ( RT_REFL_MAX_LIGHTS + RT_EMIT_MAX_ROWS )	// placed lights + fog (<= 256) + emitter rows
static int                  s_sceneRowCount   = 0;	// EVERY row of the current slot: lights + fog + emitters + ambient rows (what DI, the grid and the bounce iterate)
// r_rtgiAmbient fold (2/3): Doom 3's AMBIENT lights as bounce sources - rows behind the emitter rows, BOUNCEONLY without
// EMISSIVE (rt_light_eval.glsl dudeLightIsAmbientRow). DI skips them (BOUNCEONLY), the grid fill leaves them out, the
// bounce walks this range on its own (rtgi_bounce.glsl). Reflections / volumetrics never reach past the placed lights.
#define RT_AMB_MAX_ROWS      64
static int                  s_sceneAmbStart   = 0;	// first ambient row of the current slot
static int                  s_sceneAmbCount   = 0;	// ambient rows (0 = the fold is off / none in reach)
static int  rhiRtReflW = 0, rhiRtReflH = 0;
static rhi::RenderTargetHandle rhiRtReflHistRT[2] = { 0, 0 };	// temporal history ping-pong
static int  rhiRtReflHistIdx = 0;					// slot that receives this frame's resolve
static int  rhiRtReflHistW = 0, rhiRtReflHistH = 0;
static bool rhiRtReflHistValid = false;				// the read slot holds a usable previous frame

// SSR Hi-Z (docs/ssao-perf-optimization.md, r_ssrHiZ): a min-Z (nearest-surface) linear-
// depth mip chain at the SSR march resolution, so the march leaps provably-empty span.
// Same machinery as the SSAO depth mip, with a MIN downsample instead of MAX.
static rhi::RenderTargetHandle rhiSsrDepthMinRT = 0;
static int  rhiSsrDepthMinW = 0, rhiSsrDepthMinH = 0;	// == SSR march buffer size
static int  rhiSsrDepthMinLevels = 0;					// mip count (0 = not built)

// SSR glossy reflections (docs/ssr.md, r_ssrGlossy): a colour mip pyramid of the
// (temporally-accumulated) reflection buffer at the SSR march resolution. The composite
// samples it at a roughness-proportional LOD so rough surfaces blur. Same mipped-target
// machinery as the SSR Hi-Z above, but RGBA16F and an average (box) downsample.
static rhi::RenderTargetHandle rhiSsrColorMipRT = 0;
// DUDE smoke blur pyramid (RB_RHI_SmokeScenePyramid): the pre-smoke capture at half size and below
static rhi::RenderTargetHandle rhiSmokePyrRT = 0;
static int rhiSmokePyrW = 0, rhiSmokePyrH = 0, rhiSmokePyrLevels = 0;
static int  rhiSsrColorMipW = 0, rhiSsrColorMipH = 0;	// == SSR march buffer size
static int  rhiSsrColorMipLevels = 0;					// mip count (0 = not built)

// DUDE berserk vision feedback trail (docs / memory berserk-vision-rhi, RB_RHI_BerserkAccum).
// A ping-pong RGBA8 pair reproducing the stock ARB material's recursive _scratch feedback the
// RHI path can't accumulate: each frame folds the freshly captured scene with the previous
// frame magnified ~3-5% about the centre, gated by the berserk2 radial mask (see
// berserk_accum.frag), so older frames fan out as streaks. Sized to the view. Invalidated on
// resize / lost context; a large time gap re-seeds so a re-entry starts a clean trail.
static rhi::RenderTargetHandle rhiBerserkTrailRT[2] = { 0, 0 };
static int  rhiBerserkIdx = 0;						// slot that received the last sample is 1 - this
static int  rhiBerserkW = 0, rhiBerserkH = 0;		// trail buffer size
static bool rhiBerserkValid = false;				// a usable previous trail exists (history read ok)
static int  rhiBerserkLastTick = -100000;			// Sys_Milliseconds of the last accumulation sample

// DUDE hell-time / Artifact vision (D3XP FullscreenFX_Helltime, RB_RHI_HelltimeAccum). Its own
// ping-pong pair, separate from berserk's, reproducing the stock recursive _accum zoom-feedback
// (textures/smf/bloodorb{1,2,3}) the RHI can't accumulate — the same class of failure as _scratch.
// Per-level tint/scale/rotation + the inverted bloodorb3 radial mask (see helltime_accum.frag).
static rhi::RenderTargetHandle rhiHelltimeTrailRT[2] = { 0, 0 };
static int  rhiHelltimeIdx = 0;
static int  rhiHelltimeW = 0, rhiHelltimeH = 0;
static bool rhiHelltimeValid = false;
static int  rhiHelltimeLastTick = -100000;

// Normal G-buffer (Option B): bump-mapped view-space normals written by an extra opaque
// geometry pass, so SSAO uses real per-pixel normals instead of reconstructing from depth.
static rhi::RenderTargetHandle rhiNormalRT = 0;		// RGBA8 view-normal + depth (color+depth target)
// the normal buffer SSAO/SSR/debug actually sample this view: rhiNormalRT (standalone pass)
// or the merged handle from BeginNormalPrepass (r_ssaoMergeNormal). Both expose the normal
// (GetRenderTargetImage) + the SSR rough/metal MRT (GetRenderTargetImage2) when rhiNormalMrt.
static rhi::RenderTargetHandle rhiNormalResultRT = 0;
static int  rhiNormalW = 0, rhiNormalH = 0;			// full view resolution
static bool rhiNormalReadyThisView = false;			// the normal buffer was produced for this view
// CACHE KEYS of the persistent standalone target (what rhiNormalRT was CREATED with).
// Written only by EnsureNormalTarget + the full context reset - NEVER per view: resetting
// them each view forced a key mismatch and a full-res target destroy/recreate EVERY FRAME
// whenever the velocity path ran (found via the gbuffer DIAG spam; silent since R1/A2).
static bool rhiNormalMrt = false;					// target has the SSR rough/metal attachment (docs/ssr.md)
static bool rhiNormalVel = false;					// target has the RG16F velocity attachment (R1/A2)
static bool rhiNormalAlbedo = false;				// target has the RGBA8 RTGI receiver-albedo attachment (docs/rtx-rtgi.md H6c)
// what this view's ACTIVE normal result (standalone target OR merged handle) carries -
// per-view state, reset each world draw, consumed by SSAO/SSR/FSR2
static bool rhiNormalMrtThisView = false;
static bool rhiNormalVelThisView = false;
static bool rhiNormalAlbedoThisView = false;		// RTGI H6c: this view's normal target carries the albedo attachment (GetRenderTargetImage4)

// ---- per-surface occlusion-map auto-load cache (docs/occlusion-maps.md) ----
// Keyed by (render model, surface index) -- stable per model surface and shared across every
// instance, so it is immune to skins and to materials shared across different models (the
// whack-a-mole the material-name scheme hit). NOTE: the draw-time surf->geo is a per-light
// culled copy (lightTris), NOT the model surface geometry, so we identify the surface by
// matching the (skin-remapped) draw material back to a model surface instead. Each entry
// caches the resolved AO idImage (NULL = "checked, none"); idImage objects persist across
// vid_restart, so caching the pointer is safe. bakeAO* clears this via R_ResetOcclusionMapCache.
struct rhiAoCacheEntry_t { const void *model; int surfIndex; idImage *img; };
static idList<rhiAoCacheEntry_t> rhiAoCache;
static idHashIndex               rhiAoCacheHash;
static idStrList                 rhiAoBakedModels;	// model|skin the lazy path already attempted

void R_ResetOcclusionMapCache( void ) {
	rhiAoCache.Clear();
	rhiAoCacheHash.Free();
	rhiAoBakedModels.Clear();
}

extern idCVar r_occlusionMapPrecache;
static bool RB_RHI_AoFileExists( const char *path ) {
	ID_TIME_T ts;
	return fileSystem->ReadFile( path, NULL, &ts ) >= 0;
}

// Load a resolved (extensionless) AO image name, treating the default checkerboard as "none".
// TD_MONO: the shaders only read .r, so the map is stored as R8 (lossless, 1/4 the memory).
static idImage *RB_RHI_LoadAo( const char *name ) {
	idImage *img = globalImages->ImageFromFile( name, TF_DEFAULT, true, TR_CLAMP, TD_MONO );
	return ( img == globalImages->defaultImage ) ? NULL : img;
}

// An image name as a plain file path, or false for an image program. Quake 4's
// "downsize ( <image> , <levels> )" counts as its <image>: it only marks that the image may
// load smaller at lower texture quality, the pixels are the image's own (Image_program.cpp).
// Raven wraps about one diffuse map in eight in it (character bodies, gibs, decals).
static bool RB_RHI_PlainImageName( const char *name, idStr &out ) {
	out = name ? name : "";
	for ( int guard = 0; guard < 4; guard++ ) {
		out.StripLeading( ' ' );	// image program names are space-separated tokens
		out.StripTrailingWhitespace();
		if ( out.Length() == 0 ) {
			return false;
		}
		if ( out.Find( '(' ) < 0 ) {
			return true;
		}
		if ( idStr::Icmpn( out.c_str(), "downsize", 8 ) != 0 ) {
			return false;	// addnormals() / heightmap() programs have no sibling files
		}
		// downsize ( <inner> , <levels> ): <inner> runs to the last top-level comma
		const int open = out.Find( '(' );
		const int close = out.Last( ')' );
		const int comma = out.Last( ',' );
		if ( open < 0 || close < 0 || comma < open || comma > close ) {
			return false;
		}
		out = out.Mid( open + 1, comma - open - 1 );
	}
	return false;
}

// Mod-friendly "_ao" naming convention (docs/occlusion-maps.md): if the surface's diffuse map
// is textures/x/foo (or foo_d), and a sibling textures/x/foo_ao (.tga/.dds) exists, use it.
// Lets a modpack drop in AO textures without editing materials. Returns NULL if none found.
static idImage *RB_RHI_ModAoConvention( const idMaterial *mat ) {
	const char *diffuse = NULL;
	for ( int i = 0; i < mat->GetNumStages(); i++ ) {
		const shaderStage_t *st = mat->GetStage( i );
		if ( st->lighting == SL_DIFFUSE && st->texture.image ) {
			diffuse = st->texture.image->imgName.c_str();
			break;
		}
	}
	idStr base;
	if ( !RB_RHI_PlainImageName( diffuse, base ) ) {
		return NULL;		// no plain diffuse (image programs like addnormals() are skipped)
	}
	base.StripFileExtension();
	idStr candidates[2];
	int n = 0;
	candidates[n++] = base + "_ao";			// foo -> foo_ao
	if ( base.Length() > 2 && idStr::Icmp( base.Right( 2 ).c_str(), "_d" ) == 0 ) {
		candidates[n++] = base.Left( base.Length() - 2 ) + "_ao";	// foo_d -> foo_ao
	}
	for ( int c = 0; c < n; c++ ) {
		if ( RB_RHI_AoFileExists( ( candidates[c] + ".tga" ).c_str() )
		  || RB_RHI_AoFileExists( ( candidates[c] + ".dds" ).c_str() ) ) {
			return RB_RHI_LoadAo( candidates[c].c_str() );
		}
	}
	return NULL;
}

// ---- Phase D per-texel PBR maps (docs/pbr-materials.md sec. 7) ----
// A packed sidecar texture next to the material's diffuse map overrides the table's metalness /
// roughness per texel, and its AO channel stands in for the material's occlusion map:
//   <diffuse>_orm   glTF / Unreal order:            R = AO,        G = roughness, B = metalness
//   <diffuse>_rmao  RBDOOM-3-BFG / Substance order: R = roughness, G = metalness, B = AO
// (`foo_d` diffuse names also try foo_orm / foo_rmao, as the _ao convention does.) Lets a modpack
// author real PBR materials without touching a .mtr. Inert on stock assets: none ship such files.
// Cached per material (NULL = "checked, none"); idImage objects persist across vid_restart.
struct rhiPbrMapEntry_t { const idMaterial *mat; idImage *img; int layout; };
static idList<rhiPbrMapEntry_t> rhiPbrMapCache;
static idHashIndex               rhiPbrMapHash;

// DUDE sidecar height (docs/pbr-texture-maps.md, "Height in the alpha"): the baked depth of each sidecar's alpha
// height field, from every pbr/height/*.cfg (tools/bake_pbr_sidecars.sh ships one per pack, so the base / RoE / LM
// packs merge; where two list a stem, the higher-priority pack's line wins, as its image does). One
// "<sidecar image name> <depth>" per line: the field's full 0..255 range as a distance in the
// sidecar's own texture coordinates (texels of relief / texture width). Loaded on first use, dropped with the
// sidecar cache below (reloadPbrTable).
// NOT an idDict: idDict keys / values live in shared global string pools that idLib::ShutDown clears (idDict::Shutdown),
// so a static idDict still holding entries asserts in its destructor at exit (idStrPool::FreeString, numUsers >= 1).
// idHashTable owns plain C-heap idStr keys. Keys are lowercased (the table compares case-sensitively).
static idHashTable<float> rhiPbrHeightDepth( 4096 );
static bool   rhiPbrHeightDepthLoaded = false;

void R_ResetPbrTextureMapCache( void ) {
	rhiPbrMapCache.Clear();
	rhiPbrMapHash.Free();
	rhiPbrHeightDepth.Clear();
	rhiPbrHeightDepthLoaded = false;
}

// an image already loaded (GL texture or Vulkan handle): its load-time stats (alphaStats) are known
static bool RB_RHI_ImageLoaded( const idImage *img ) {
	return img->texnum != idImage::TEXTURE_NOT_LOADED || img->rhiHandle != 0;
}

// the baked depth of this sidecar's alpha height field, or 0 when no pbr/height/*.cfg lists it (a hand-made one)
static float R_PbrSidecarHeightDepth( const idImage *img ) {
	if ( !rhiPbrHeightDepthLoaded ) {
		rhiPbrHeightDepthLoaded = true;
		// unsorted = search-path order, highest priority first: a stem two packs list (RoE and LM both visible under
		// LM) takes the depth of the pack whose sidecar image wins, so the first entry stays
		idFileList *files = fileSystem->ListFiles( "pbr/height", ".cfg", false );
		for ( int f = 0; f < files->GetNumFiles(); f++ ) {
			const idStr path = idStr( "pbr/height/" ) + files->GetFile( f );
			char *buf = NULL;
			if ( fileSystem->ReadFile( path.c_str(), (void **)&buf ) < 0 || buf == NULL ) {
				continue;
			}
			idStrList lines;
			idStr text( buf );
			fileSystem->FreeFile( buf );
			text.Replace( "\r", "" );
			int start = 0;
			while ( start < text.Length() ) {
				int end = text.Find( '\n', start );
				if ( end < 0 ) {
					end = text.Length();
				}
				idStr line = text.Mid( start, end - start );
				start = end + 1;
				line.StripLeading( ' ' );
				line.StripTrailingWhitespace();
				const int sep = line.Last( ' ' );
				if ( line.Length() == 0 || line[0] == '#' || line[0] == '/' || sep <= 0 ) {
					continue;
				}
				idStr name = line.Left( sep );
				name.StripTrailingWhitespace();
				const float depth = atof( line.c_str() + sep + 1 );
				name.ToLower();
				float d = depth;
				if ( depth > 0.0f && !rhiPbrHeightDepth.Get( name.c_str() ) ) {
					rhiPbrHeightDepth.Set( name.c_str(), d );
				}
			}
		}
		fileSystem->FreeFileList( files );
	}
	if ( img == NULL ) {
		return 0.0f;
	}
	idStr key = img->imgName;
	key.ToLower();
	float *depth = NULL;
	return rhiPbrHeightDepth.Get( key.c_str(), &depth ) ? *depth : 0.0f;
}

// ---- in-game PBR editor: live channel edit of one sidecar, and writing it into the texture ----
pbrSidecarAdjust_t rPbrSidecarAdjust = { NULL, { 0, 0, 0 }, { 1, 1, 1 }, { 1, 1, 1 } };
idImage *rPbrHighlightImg = NULL;
bool rPbrMatchActive = false;
float rPbrMatchBcg[3][3];

void R_PbrSidecarAdjustReset( void ) {
	rPbrSidecarAdjust.img = NULL;
	for ( int c = 0; c < 3; c++ ) {
		rPbrSidecarAdjust.brightness[c] = 0.0f;
		rPbrSidecarAdjust.contrast[c] = 1.0f;
		rPbrSidecarAdjust.gamma[c] = 1.0f;
	}
}

bool R_PbrSidecarAdjustIsIdentity( void ) {
	for ( int c = 0; c < 3; c++ ) {
		if ( rPbrSidecarAdjust.brightness[c] != 0.0f || rPbrSidecarAdjust.contrast[c] != 1.0f || rPbrSidecarAdjust.gamma[c] != 1.0f ) {
			return false;
		}
	}
	return true;
}

// the shader's dudeOrmAdjust (renderparms.glsl), so the saved texture matches the preview
float R_PbrSidecarAdjustValue( float v, int c ) {
	const float x = idMath::ClampFloat( 0.0f, 1.0f, ( v - 0.5f ) * rPbrSidecarAdjust.contrast[c] + 0.5f + rPbrSidecarAdjust.brightness[c] );
	return idMath::Pow( x, 1.0f / Max( rPbrSidecarAdjust.gamma[c], 0.05f ) );
}

// The global adjust: the sliders (cvars r_pbrSidecarAO / Rough / Metal, "brightness contrast gamma") against what the
// sidecars were baked with (pbr/pbr_sidecar_baked.cfg, written into the pack by tools/pbr_extract_maps.py). The cvars
// start from the saved next-bake settings (pbr/pbr_sidecar_adjust.cfg, which the baker reads as its defaults), else
// from the bake, so a re-bake never sends the sliders back to neutral.
static float rbPbrGlobal[3][3] = { { 0, 1, 1 }, { 0, 1, 1 }, { 0, 1, 1 } };
static float rbPbrBaked[3][3]  = { { 0, 1, 1 }, { 0, 1, 1 }, { 0, 1, 1 } };
static bool  rbPbrGlobalLoaded = false;
static const char *rbPbrChanKeys[3] = { "ao", "rough", "metal" };

// "ao b c g" / "rough ..." / "metal ..." lines; false when the file is missing
static bool RB_RHI_ReadPbrAdjustFile( const char *path, float out[3][3] ) {
	char *buf = NULL;
	if ( fileSystem->ReadFile( path, (void **)&buf, NULL ) < 0 || buf == NULL ) {
		return false;
	}
	idStr text( buf );
	fileSystem->FreeFile( buf );
	idStrList lines;
	for ( int start = 0, i = 0; i <= text.Length(); i++ ) {
		if ( i == text.Length() || text[i] == '\n' ) {
			idStr line = text.Mid( start, i - start );
			start = i + 1;
			char key[16];
			float b, k, g;
			if ( sscanf( line.c_str(), "%15s %f %f %f", key, &b, &k, &g ) == 4 ) {
				for ( int c = 0; c < 3; c++ ) {
					if ( idStr::Icmp( key, rbPbrChanKeys[c] ) == 0 ) {
						out[c][0] = idMath::ClampFloat( -1.0f, 1.0f, b );
						out[c][1] = idMath::ClampFloat( 0.0f, 8.0f, k );
						out[c][2] = idMath::ClampFloat( 0.05f, 10.0f, g );
					}
				}
			}
		}
	}
	return true;
}

// (re)read both files and start the sliders from the next-bake settings, else from the bake
void R_PbrSidecarGlobalLoad( void ) {
	static const float ident[3][3] = { { 0, 1, 1 }, { 0, 1, 1 }, { 0, 1, 1 } };
	memcpy( rbPbrBaked, ident, sizeof( rbPbrBaked ) );
	RB_RHI_ReadPbrAdjustFile( "pbr/pbr_sidecar_baked.cfg", rbPbrBaked );
	float start[3][3];
	memcpy( start, rbPbrBaked, sizeof( start ) );
	RB_RHI_ReadPbrAdjustFile( "pbr/pbr_sidecar_adjust.cfg", start );
	idCVar *cvars[3] = { &r_pbrSidecarAO, &r_pbrSidecarRough, &r_pbrSidecarMetal };
	for ( int c = 0; c < 3; c++ ) {
		cvars[c]->SetString( va( "%.3f %.3f %.3f", start[c][0], start[c][1], start[c][2] ) );
	}
	rbPbrGlobalLoaded = true;
}

static void RB_RHI_ParsePbrGlobal() {
	if ( !rbPbrGlobalLoaded ) {
		R_PbrSidecarGlobalLoad();
	}
	idCVar *cvars[3] = { &r_pbrSidecarAO, &r_pbrSidecarRough, &r_pbrSidecarMetal };
	for ( int c = 0; c < 3; c++ ) {
		if ( !cvars[c]->IsModified() ) {
			continue;
		}
		cvars[c]->ClearModified();
		float b = 0.0f, k = 1.0f, g = 1.0f;
		if ( sscanf( cvars[c]->GetString(), "%f %f %f", &b, &k, &g ) != 3 ) {
			b = 0.0f; k = 1.0f; g = 1.0f;
		}
		rbPbrGlobal[c][0] = idMath::ClampFloat( -1.0f, 1.0f, b );
		rbPbrGlobal[c][1] = idMath::ClampFloat( 0.0f, 8.0f, k );
		rbPbrGlobal[c][2] = idMath::ClampFloat( 0.05f, 10.0f, g );
	}
}

void R_PbrSidecarGlobal( int c, float &b, float &k, float &g ) {
	RB_RHI_ParsePbrGlobal();
	b = rbPbrGlobal[c][0];
	k = rbPbrGlobal[c][1];
	g = rbPbrGlobal[c][2];
}

void R_PbrSidecarBaked( int c, float &b, float &k, float &g ) {
	RB_RHI_ParsePbrGlobal();
	b = rbPbrBaked[c][0];
	k = rbPbrBaked[c][1];
	g = rbPbrBaked[c][2];
}

static bool RB_RHI_PbrNear( float a, float b ) {
	return idMath::Fabs( a - b ) < 0.0005f;
}

// true = the sliders equal what the textures were baked with: the preview shows the textures as they are
bool R_PbrSidecarGlobalIsIdentity( void ) {
	RB_RHI_ParsePbrGlobal();
	for ( int c = 0; c < 3; c++ ) {
		for ( int i = 0; i < 3; i++ ) {
			if ( !RB_RHI_PbrNear( rbPbrGlobal[c][i], rbPbrBaked[c][i] ) ) {
				return false;
			}
		}
	}
	return true;
}

// the sliders as the next bake's settings: pbr/pbr_sidecar_adjust.cfg in fs_savepath, which
// tools/pbr_extract_maps.py reads as the defaults of --ao-adjust / --rough-adjust / --metal-adjust
bool R_PbrSidecarSaveBakeSettings( idStr &written ) {
	RB_RHI_ParsePbrGlobal();
	idStr text = "// DUDE PBR sidecar channel adjust for the next bake (tools/pbr_extract_maps.py defaults), written by\n"
	             "// the PBR editor's All sidecars tab: <channel> <brightness> <contrast> <gamma>\n";
	for ( int c = 0; c < 3; c++ ) {
		text += va( "%s %.3f %.3f %.3f\n", rbPbrChanKeys[c], rbPbrGlobal[c][0], rbPbrGlobal[c][1], rbPbrGlobal[c][2] );
	}
	written = "pbr/pbr_sidecar_adjust.cfg";
	return fileSystem->WriteFile( written.c_str(), text.c_str(), text.Length() ) >= 0;
}

// ---- per-texture channel edits for the next bake (docs/pbr-texture-maps.md "One texture, for the next bake") ----
// "Save to texture" rewrites one sidecar's pixels as a loose file: a local override the bake never sees, and only
// offered while the All sidecars sliders equal the bake. A pack author needs the opposite: a recorded edit the baker
// applies. So the editor's channel edit can also be saved as a STEP - one "<sidecar image> <ao|rough|metal>
// <brightness> <contrast> <gamma>" line in pbr/edits/<game>.cfg. tools/pbr_extract_maps.py applies every step of every
// pbr/edits/*.cfg, in order, after its global and per-class adjust, and lists the steps a pack's textures contain in
// pbr/edits_baked/<pack>.cfg. The engine previews what the installed textures still LACK: per image and channel, the
// steps of pbr/edits/ beyond those pbr/edits_baked/ also lists (matched from the front), applied where the editor's
// live edit is - after the global adjust, as the baker does. So a saved step shows at once, keeps showing until a pack
// baked with it is installed, and is not applied twice afterwards. The editor keeps ONE pending step per image and
// channel (saving again replaces it); if hand-edited files leave several, the last one previews and a line says so.
struct pbrEditStep_t {
	idStr	image;			// sidecar image name: lower case, no extension
	int		ch;				// 0 AO, 1 roughness, 2 metalness
	float	bcg[3];
	bool	local;			// from this game's own file, the one the editor rewrites
	bool	baked;			// the installed textures already contain it
};
struct pbrEditPending_t {
	idStr	image;
	float	bcg[3][3];		// [channel][brightness, contrast, gamma]; ( 0, 1, 1 ) = none
};
struct pbrEditImg_t { const idImage *img; int pending; };
static idList<pbrEditStep_t>	rbPbrEditSteps;		// every step of every pbr/edits/*.cfg, in order
static idList<pbrEditPending_t>	rbPbrEditPending;	// per image: what its installed texture still lacks
static idList<pbrEditImg_t>		rbPbrEditImgs;		// image -> rbPbrEditPending index ( -1 none ), resolved on first draw
static idHashIndex				rbPbrEditImgHash;
static bool						rbPbrEditsLoaded = false;

// this game's own edit list, the file the editor writes: pbr/edits/<fs_game, else the base folder>.cfg. One file per
// game folder and every one is read, so a mod's list adds to the base game's instead of hiding it
static idStr RB_RHI_PbrEditLocalFile() {
	const char *game = cvarSystem->GetCVarString( "fs_game" );
	if ( game == NULL || game[0] == '\0' ) {
		game = BASE_GAMEDIR;
	}
	return idStr( "pbr/edits/" ) + game + ".cfg";
}

static void RB_RHI_ReadPbrEditDir( const char *dir, const char *localFile, idList<pbrEditStep_t> &out ) {
	idFileList *files = fileSystem->ListFiles( dir, ".cfg", true );		// sorted: the baker reads them in name order too
	for ( int f = 0; f < files->GetNumFiles(); f++ ) {
		const idStr path = idStr( dir ) + "/" + files->GetFile( f );
		char *buf = NULL;
		if ( fileSystem->ReadFile( path.c_str(), (void **)&buf ) < 0 || buf == NULL ) {
			continue;
		}
		idStr text( buf );
		fileSystem->FreeFile( buf );
		text.Replace( "\r", "" );
		const bool local = localFile != NULL && idStr::Icmp( path.c_str(), localFile ) == 0;
		int start = 0;
		while ( start < text.Length() ) {
			int end = text.Find( '\n', start );
			if ( end < 0 ) {
				end = text.Length();
			}
			const idStr line = text.Mid( start, end - start );
			start = end + 1;
			char image[256], chan[16];
			float b, k, g;
			if ( sscanf( line.c_str(), " %255s %15s %f %f %f", image, chan, &b, &k, &g ) != 5 || image[0] == '/' || image[0] == '#' ) {
				continue;
			}
			pbrEditStep_t st;
			st.ch = -1;
			for ( int c = 0; c < 3; c++ ) {
				if ( idStr::Icmp( chan, rbPbrChanKeys[c] ) == 0 ) {
					st.ch = c;
				}
			}
			if ( st.ch < 0 ) {
				continue;
			}
			st.image = image;
			st.image.ToLower();
			st.image.BackSlashesToSlashes();
			st.bcg[0] = idMath::ClampFloat( -1.0f, 1.0f, b );
			st.bcg[1] = idMath::ClampFloat( 0.0f, 8.0f, k );
			st.bcg[2] = idMath::ClampFloat( 0.05f, 10.0f, g );
			st.local = local;
			st.baked = false;
			out.Append( st );
		}
	}
	fileSystem->FreeFileList( files );
}

// (re)read pbr/edits/*.cfg and pbr/edits_baked/*.cfg and work out what is pending (reloadPbrTable, and after a save)
void R_PbrSidecarEditsLoad( void ) {
	rbPbrEditSteps.Clear();
	rbPbrEditPending.Clear();
	rbPbrEditImgs.Clear();
	rbPbrEditImgHash.Free();
	rbPbrEditsLoaded = true;

	const idStr local = RB_RHI_PbrEditLocalFile();
	idList<pbrEditStep_t> baked;
	RB_RHI_ReadPbrEditDir( "pbr/edits", local.c_str(), rbPbrEditSteps );
	RB_RHI_ReadPbrEditDir( "pbr/edits_baked", NULL, baked );
	idList<bool> bakedUsed;
	bakedUsed.SetNum( baked.Num() );
	for ( int i = 0; i < baked.Num(); i++ ) {
		bakedUsed[i] = false;
	}
	int several = 0;
	for ( int i = 0; i < rbPbrEditSteps.Num(); i++ ) {
		pbrEditStep_t &st = rbPbrEditSteps[i];
		// baked steps are matched from the front: once an earlier step of this image and channel is pending, so is this
		bool earlierPending = false;
		for ( int j = 0; j < i && !earlierPending; j++ ) {
			const pbrEditStep_t &e = rbPbrEditSteps[j];
			earlierPending = !e.baked && e.ch == st.ch && e.image == st.image;
		}
		if ( !earlierPending ) {
			for ( int j = 0; j < baked.Num(); j++ ) {
				if ( bakedUsed[j] || baked[j].ch != st.ch || baked[j].image != st.image ) {
					continue;
				}
				// the first baked step of this image and channel not yet matched: it has to be this very step
				if ( RB_RHI_PbrNear( baked[j].bcg[0], st.bcg[0] ) && RB_RHI_PbrNear( baked[j].bcg[1], st.bcg[1] )
				     && RB_RHI_PbrNear( baked[j].bcg[2], st.bcg[2] ) ) {
					bakedUsed[j] = true;
					st.baked = true;
				}
				break;
			}
		}
		if ( st.baked ) {
			continue;
		}
		if ( earlierPending ) {
			several++;
		}
		int at = -1;
		for ( int j = 0; j < rbPbrEditPending.Num(); j++ ) {
			if ( rbPbrEditPending[j].image == st.image ) {
				at = j;
				break;
			}
		}
		if ( at < 0 ) {
			pbrEditPending_t pe;
			pe.image = st.image;
			for ( int c = 0; c < 3; c++ ) {
				pe.bcg[c][0] = 0.0f;
				pe.bcg[c][1] = 1.0f;
				pe.bcg[c][2] = 1.0f;
			}
			at = rbPbrEditPending.Append( pe );
		}
		for ( int k = 0; k < 3; k++ ) {
			rbPbrEditPending[at].bcg[st.ch][k] = st.bcg[k];
		}
	}
	if ( rbPbrEditSteps.Num() > 0 ) {
		common->Printf( "PBR per-texture edits: %i step(s) listed, %i texture(s) with a step not yet in the installed textures\n",
		                rbPbrEditSteps.Num(), rbPbrEditPending.Num() );
	}
	if ( several > 0 ) {
		common->Printf( "PBR per-texture edits: %i step(s) follow another pending step of the same texture and channel; "
		                "only the last previews (the bake applies all, in order)\n", several );
	}
}

static const pbrEditPending_t *RB_RHI_PbrEditPendingFor( const idImage *img ) {
	if ( !rbPbrEditsLoaded ) {
		R_PbrSidecarEditsLoad();
	}
	if ( rbPbrEditPending.Num() == 0 || img == NULL ) {
		return NULL;		// the common case: no edit list, nothing per draw
	}
	const int key = rbPbrEditImgHash.GenerateKey( (int)( ( (size_t)img >> 4 ) & 0x7fffffff ), 0 );
	for ( int i = rbPbrEditImgHash.First( key ); i != -1; i = rbPbrEditImgHash.Next( i ) ) {
		if ( rbPbrEditImgs[i].img == img ) {
			return rbPbrEditImgs[i].pending < 0 ? NULL : &rbPbrEditPending[rbPbrEditImgs[i].pending];
		}
	}
	idStr name = img->imgName;
	name.ToLower();
	pbrEditImg_t e;
	e.img = img;
	e.pending = -1;
	for ( int j = 0; j < rbPbrEditPending.Num(); j++ ) {
		if ( rbPbrEditPending[j].image == name ) {
			e.pending = j;
			break;
		}
	}
	rbPbrEditImgHash.Add( key, rbPbrEditImgs.Append( e ) );
	return e.pending < 0 ? NULL : &rbPbrEditPending[e.pending];
}

// this sidecar's pending step per channel ( brightness, contrast, gamma ); identity and false when it has none
bool R_PbrSidecarEditGet( const idImage *img, float bcg[3][3] ) {
	for ( int c = 0; c < 3; c++ ) {
		bcg[c][0] = 0.0f;
		bcg[c][1] = 1.0f;
		bcg[c][2] = 1.0f;
	}
	const pbrEditPending_t *pe = RB_RHI_PbrEditPendingFor( img );
	if ( pe == NULL ) {
		return false;
	}
	memcpy( bcg, pe->bcg, sizeof( pe->bcg ) );
	return true;
}

// The editor's current channel edit (rPbrSidecarAdjust) as this sidecar's step for the next bake: this game's edit
// list is written again (fs_savepath) with the sidecar's pending steps replaced by the edit's non-identity channels.
// An all-identity edit just removes them. Steps already baked into the installed textures stay: they are the recipe.
bool R_PbrSidecarEditSave( const idImage *img, idStr &written ) {
	if ( img == NULL ) {
		return false;
	}
	if ( !rbPbrEditsLoaded ) {
		R_PbrSidecarEditsLoad();
	}
	idStr name = img->imgName;
	name.ToLower();
	idStr text = "// DUDE PBR per-texture channel edits (docs/pbr-texture-maps.md), written by the PBR editor's \"Save for next bake\".\n"
	             "// <sidecar image> <ao|rough|metal> <brightness> <contrast> <gamma>: tools/pbr_extract_maps.py applies every\n"
	             "// step, in order, after its global and per-class adjust. Keep the old lines: they are the recipe of the packs.\n";
	for ( int i = 0; i < rbPbrEditSteps.Num(); i++ ) {
		const pbrEditStep_t &st = rbPbrEditSteps[i];
		if ( !st.local || ( !st.baked && st.image == name ) ) {
			continue;
		}
		text += va( "%s %s %.3f %.3f %.3f\n", st.image.c_str(), rbPbrChanKeys[st.ch], st.bcg[0], st.bcg[1], st.bcg[2] );
	}
	for ( int c = 0; c < 3; c++ ) {
		const float b = rPbrSidecarAdjust.brightness[c], k = rPbrSidecarAdjust.contrast[c], g = rPbrSidecarAdjust.gamma[c];
		if ( RB_RHI_PbrNear( b, 0.0f ) && RB_RHI_PbrNear( k, 1.0f ) && RB_RHI_PbrNear( g, 1.0f ) ) {
			continue;
		}
		text += va( "%s %s %.3f %.3f %.3f\n", name.c_str(), rbPbrChanKeys[c], b, k, g );
	}
	written = RB_RHI_PbrEditLocalFile();
	if ( fileSystem->WriteFile( written.c_str(), text.c_str(), text.Length() ) < 0 ) {
		return false;
	}
	R_PbrSidecarEditsLoad();
	return true;
}

// every sidecar draw: the global adjust (identity when off); plus the editor's live edit when it is the sidecar under
// edit, else that sidecar's pending step for the next bake
static void RB_RHI_FillOrmAdjust( rhi::RenderParams &parms, const idImage *pbrMap ) {
	if ( pbrMap == NULL ) {
		return;
	}
	RB_RHI_ParsePbrGlobal();
	for ( int c = 0; c < 3; c++ ) {
		for ( int i = 0; i < 3; i++ ) {
			parms.ormGlobal[i][c] = rbPbrGlobal[c][i];
			parms.ormBaked[i][c] = rbPbrBaked[c][i];
		}
	}
	if ( pbrMap != rPbrSidecarAdjust.img ) {
		const pbrEditPending_t *pe = RB_RHI_PbrEditPendingFor( pbrMap );
		if ( pe != NULL ) {
			parms.ormParms[2] = 1.0f;
			for ( int c = 0; c < 3; c++ ) {
				for ( int i = 0; i < 3; i++ ) {
					parms.ormAdjust[i][c] = pe->bcg[c][i];
				}
			}
		}
		return;
	}
	parms.ormParms[2] = 1.0f;
	for ( int c = 0; c < 3; c++ ) {
		parms.ormAdjust[0][c] = rPbrSidecarAdjust.brightness[c];
		parms.ormAdjust[1][c] = rPbrSidecarAdjust.contrast[c];
		parms.ormAdjust[2][c] = rPbrSidecarAdjust.gamma[c];
	}
}

// the material's plain diffuse image name (extension stripped), or false for none / an image program
static bool RB_RHI_DiffuseBaseName( const idMaterial *mat, idStr &base, textureRepeat_t &repeat ) {
	for ( int i = 0; i < mat->GetNumStages(); i++ ) {
		const shaderStage_t *st = mat->GetStage( i );
		if ( st->lighting == SL_DIFFUSE && st->texture.image ) {
			if ( !RB_RHI_PlainImageName( st->texture.image->imgName.c_str(), base ) ) {
				return false;	// addnormals() / heightmap() programs have no sibling files
			}
			base.StripFileExtension();
			repeat = st->texture.image->repeat;
			return true;
		}
	}
	return false;
}

// Probe the sidecar files for a material (file existence only, nothing loaded). On a hit: the extensionless
// image name to load, the file found, its layout, and the diffuse's wrap mode. False = none.
static bool RB_RHI_FindPbrSidecar( const idMaterial *mat, idStr &stem, idStr &file, int &layout,
                                   textureRepeat_t &repeat ) {
	idStr base;
	repeat = TR_REPEAT;
	if ( !mat || !RB_RHI_DiffuseBaseName( mat, base, repeat ) ) {
		return false;
	}
	idStr stems[2];
	int nStems = 0;
	stems[nStems++] = base;
	if ( base.Length() > 2 && idStr::Icmp( base.Right( 2 ).c_str(), "_d" ) == 0 ) {
		stems[nStems++] = base.Left( base.Length() - 2 );	// foo_d -> foo_orm
	}
	static const struct { const char *suffix; int layout; } kinds[] = {
		{ "_orm", PBR_MAP_ORM }, { "_rmao", PBR_MAP_RMAO }
	};
	static const char *exts[] = { ".tga", ".jpg", ".dds" };	// what R_LoadImage falls through for a .tga request
	for ( int s = 0; s < nStems; s++ ) {
		for ( int k = 0; k < 2; k++ ) {
			for ( int x = 0; x < 3; x++ ) {
				const idStr candidate = stems[s] + kinds[k].suffix + exts[x];
				if ( RB_RHI_AoFileExists( candidate.c_str() ) ) {
					stem = stems[s] + kinds[k].suffix;
					file = candidate;
					layout = kinds[k].layout;
					return true;
				}
			}
		}
	}
	return false;
}

bool R_PbrTextureMapInfo( const idMaterial *mat, idStr &file, int &layout ) {
	idStr stem;
	textureRepeat_t repeat;
	layout = PBR_MAP_NONE;
	file.Clear();
	return RB_RHI_FindPbrSidecar( mat, stem, file, layout, repeat );
}

idImage *R_PbrTextureMap( const idMaterial *mat, int &layout ) {
	layout = PBR_MAP_NONE;
	if ( !mat ) {
		return NULL;
	}
	const int key = rhiPbrMapHash.GenerateKey( (int)( ( (size_t)mat >> 4 ) & 0x7fffffff ), 0 );
	for ( int i = rhiPbrMapHash.First( key ); i != -1; i = rhiPbrMapHash.Next( i ) ) {
		if ( rhiPbrMapCache[i].mat == mat ) {
			layout = rhiPbrMapCache[i].layout;
			return rhiPbrMapCache[i].img;
		}
	}

	rhiPbrMapEntry_t e;
	e.mat = mat;
	e.img = NULL;
	e.layout = PBR_MAP_NONE;
	idStr stem, file;
	int found = PBR_MAP_NONE;
	textureRepeat_t repeat;
	if ( RB_RHI_FindPbrSidecar( mat, stem, file, found, repeat ) ) {
		// TD_HIGH_QUALITY: packed data channels, never block-compressed (DXT would bleed one channel's
		// edges into the others); the diffuse stage's wrap mode, since the sidecar tiles with it
		idImage *img = globalImages->ImageFromFile( stem.c_str(), TF_DEFAULT, true, repeat, TD_HIGH_QUALITY );
		if ( img && img != globalImages->defaultImage ) {
			e.img = img;
			e.layout = found;
		}
	}
	const int idx = rhiPbrMapCache.Append( e );
	rhiPbrMapHash.Add( key, idx );
	layout = e.layout;
	return e.img;
}

int R_PbrTextureMapHeightInfo( const idMaterial *mat, float &bakedDepth, float &plane ) {
	bakedDepth = 0.0f;
	plane = 0.5f;
	int layout;
	idImage *img = R_PbrTextureMap( mat, layout );
	if ( img == NULL || !RB_RHI_ImageLoaded( img ) ) {
		return -1;
	}
	if ( !img->alphaStats.varies ) {
		return 0;
	}
	bakedDepth = R_PbrSidecarHeightDepth( img );
	plane = img->alphaStats.plane / 255.0f;
	return 1;
}

// In-game PBR editor "Save to texture": read the sidecar's pixels, apply the live channel edit in its own channel
// order, write <stem>.tga to fs_savepath (a loose file there overrides the pk4 copy, and tools/bake_pbr_sidecars.sh
// leaves loose sidecars alone), reload the image and clear the edit (it now lives in the texture).
bool R_PbrSaveSidecarEdit( const idMaterial *mat, idStr &written, idStr &error ) {
	idStr stem, file;
	int layout = PBR_MAP_NONE;
	textureRepeat_t repeat;
	written.Clear();
	error.Clear();
	if ( !mat || !RB_RHI_FindPbrSidecar( mat, stem, file, layout, repeat ) ) {
		error = "this material has no sidecar texture";
		return false;
	}
	idStr ext;
	file.ExtractFileExtension( ext );
	if ( ext.Icmp( "dds" ) == 0 ) {
		error = "the sidecar is a .dds (block-compressed); repack it as .tga to edit it here";
		return false;
	}
	byte *pic = NULL;
	int w = 0, h = 0;
	R_LoadImage( file.c_str(), &pic, &w, &h, NULL, false );
	if ( pic == NULL || w <= 0 || h <= 0 ) {
		error = va( "could not read %s", file.c_str() );
		return false;
	}
	// channel byte offsets for AO, roughness, metalness
	const int ofs[3] = { layout == PBR_MAP_RMAO ? 2 : 0, layout == PBR_MAP_RMAO ? 0 : 1, layout == PBR_MAP_RMAO ? 1 : 2 };
	byte lut[3][256];
	for ( int c = 0; c < 3; c++ ) {
		for ( int v = 0; v < 256; v++ ) {
			lut[c][v] = (byte)idMath::ClampInt( 0, 255, idMath::Ftoi( R_PbrSidecarAdjustValue( v / 255.0f, c ) * 255.0f + 0.5f ) );
		}
	}
	// the alpha is left as read: a sidecar's alpha may carry its parallax height field (docs/pbr-texture-maps.md),
	// and one without reads 255 here and stays 255
	for ( int i = 0; i < w * h; i++ ) {
		byte *px = pic + i * 4;
		for ( int c = 0; c < 3; c++ ) {
			px[ofs[c]] = lut[c][px[ofs[c]]];
		}
	}
	written = stem + ".tga";
	R_WriteTGA( written.c_str(), pic, w, h, false );
	R_StaticFree( pic );

	idImage *img = R_PbrTextureMap( mat, layout );
	if ( img ) {
		img->Reload( false, true );
	}
	R_PbrSidecarAdjustReset();
	common->Printf( "PBR editor: wrote %s (from %s)\n", written.c_str(), file.c_str() );
	return true;
}

// Resolve (and cache) this surface's occlusion map. Order: a mod-supplied <diffuse>_ao texture,
// else our generated per-model-surface bake (generated/aomaps/<model>_sN), optionally lazily
// baked when r_occlusionMapsAutoBake is on. An explicit occlusionmap material stage is handled
// by the caller and takes priority. Returns NULL when none.
//
// `mat` is the draw material (already skin/customShader remapped). We find which model surface
// it came from by remapping each surface's material the same way and matching -- reliable at
// draw time, where surf->geo is a per-light culled copy that never matches model geometry.
//
// `model` is the base model (stable, names the generated path); `snapshot` is the entity's
// instantiated dynamic model when `model` is dynamic (an MD5 character), else NULL. The base
// MD5 model exposes no surfaces, so for it we walk the snapshot and key by each surface's
// persistent id (== mesh index) -- exactly what AO_BakeModelToCache wrote for the bind pose.
// Static models are walked directly and keyed by surface position, as before.
static idImage *RB_RHI_SurfaceOcclusion( const idRenderModel *model, const idRenderModel *snapshot,
                                         const idMaterial *mat,
                                         const idDeclSkin *skin, const idMaterial *customShader ) {
	if ( !model || !mat ) {
		return NULL;
	}
	const idRenderModel *enumModel = model;
	bool keyById = false;
	if ( model->IsDynamicModel() != DM_STATIC && snapshot ) {
		enumModel = snapshot;		// base MD5 model has no surfaces; the snapshot carries them
		keyById = true;
	}
	int surfIndex = -1;
	for ( int s = 0; s < enumModel->NumSurfaces(); s++ ) {
		const modelSurface_t *ms = enumModel->Surface( s );
		const idMaterial *sm = ms->shader;
		if ( !sm ) {
			continue;
		}
		sm = R_RemapShaderBySkin( sm, skin, customShader );
		if ( sm && idStr::Icmp( sm->GetName(), mat->GetName() ) == 0 ) {
			surfIndex = keyById ? ms->id : s;
			break;
		}
	}
	if ( surfIndex < 0 ) {
		return NULL;
	}

	const int key = rhiAoCacheHash.GenerateKey( (int)( ( (size_t)model >> 4 ) & 0x7fffffff ), surfIndex );
	for ( int i = rhiAoCacheHash.First( key ); i != -1; i = rhiAoCacheHash.Next( i ) ) {
		if ( rhiAoCache[i].model == model && rhiAoCache[i].surfIndex == surfIndex ) {
			return rhiAoCache[i].img;
		}
	}

	idImage *img = RB_RHI_ModAoConvention( mat );	// (2) modpack _ao override

	if ( !img ) {									// (3) our generated per-model-surface bake
		idStr path;
		AO_GeneratedPathForSurface( model->Name(), surfIndex, path );
		bool exists = RB_RHI_AoFileExists( path.c_str() );

		// lazy bake (dev, r_occlusionMapsAutoBake): bake the whole model once per model+skin
		// (through the entity's skin, for the cavity bump), then re-probe. CPU + filesystem
		// only, so it's safe here; the one-time hitch is the documented cost of the toggle.
		idStr bakedKey = idStr( model->Name() ) + "|" + ( skin ? skin->GetName() : "" );
		if ( !exists && r_occlusionMapsAutoBake.GetBool()
		     && rhiAoBakedModels.FindIndex( bakedKey ) < 0 ) {
			rhiAoBakedModels.Append( bakedKey );
			AO_BakeModelToCache( model, skin );
			exists = RB_RHI_AoFileExists( path.c_str() );
		}
		if ( exists ) {
			img = RB_RHI_LoadAo( path.c_str() );
		}
	}

	rhiAoCacheEntry_t e;
	e.model = model;
	e.surfIndex = surfIndex;
	e.img = img;
	const int idx = rhiAoCache.Append( e );
	rhiAoCacheHash.Add( key, idx );
	return img;
}

/*
===================
RB_RHI_PrecacheOcclusionMapsForModel

DUDE benchmark/hitch fix (docs/benchmark.md): the baked occlusion maps (generated/aomaps/<model>_sN)
were loaded on the render thread the first time a light's interaction pass bound each one, so a demo
or a walk into a new area hitched ~7-27 ms per never-before-lit model. Called from the model
manager's EndLevelLoad (image manager still insideLevelLoad), this touches every existing AO file
for a loaded model so globalImages->EndLevelLoad then loads them on the parallel loader, resident
before play. Load only (never bakes: the r_occlusionMapsAutoBake dev path stays lazy). Same
ImageFromFile params as the draw-time RB_RHI_LoadAo so the exact same idImage is reused, not
duplicated. Respects the live cvars: off when occlusion maps or precaching are disabled, so the
in-game quality toggles keep working (a mid-game enable just falls back to the old lazy load).
===================
*/
void RB_RHI_PrecacheOcclusionMapsForModel( const idRenderModel *model ) {
	if ( !glConfig.rhiBackend || !model ) {
		return;
	}
	if ( !r_occlusionMaps.GetBool() || !r_occlusionMapPrecache.GetBool() ) {
		return;
	}
	// probe surfaces from 0 up; AO bakes are contiguous (static: surface index; MD5: mesh id),
	// so stop after a few consecutive misses. Cap keeps a pathological model bounded.
	const int MAX_SURF = 64;
	const int MISS_STOP = 4;
	int misses = 0;
	for ( int s = 0; s < MAX_SURF && misses < MISS_STOP; s++ ) {
		idStr path;
		AO_GeneratedPathForSurface( model->Name(), s, path );
		if ( !RB_RHI_AoFileExists( path.c_str() ) ) {
			misses++;
			continue;
		}
		misses = 0;
		// identical params to RB_RHI_LoadAo -> the resolve path finds this same image, already resident
		globalImages->ImageFromFile( path.c_str(), TF_DEFAULT, true, TR_CLAMP, TD_MONO );
	}
}

/*
===================
R_PrecacheDecalImages

DUDE (docs/benchmark.md): decal materials (textures/decals, e.g. the blood splats) carry
generated bump images -- smoothnormals(heightmap(...)) -- computed on the CPU the first time the
decal is projected and bound, which stalled the render thread ~8-12 ms per new splat type. Walk the
already-parsed materials this level pulled in and force-load any unloaded decal-texture image up
front, on the main thread at load time (or, for a render demo, before timing starts). Only touches
parsed materials (so nothing unused is pulled in) and honors image_preload (off = keep lazy).
===================
*/
void R_PrecacheDecalImages( void ) {
	if ( !cvarSystem->GetCVarBool( "image_preload" ) ) {
		return;		// user opted into fully lazy image loading
	}
	const int n = declManager->GetNumDecls( DECL_MATERIAL );
	for ( int i = 0; i < n; i++ ) {
		const idDecl *d = declManager->DeclByIndex( DECL_MATERIAL, i, false );
		if ( !d || d->GetState() != DS_PARSED ) {
			continue;		// unreferenced this level -> don't parse/load it
		}
		const idMaterial *mat = static_cast<const idMaterial *>( d );
		for ( int s = 0; s < mat->GetNumStages(); s++ ) {
			const shaderStage_t *st = mat->GetStage( s );
			idImage *img = st->texture.image;
			if ( !img || img->texnum != idImage::TEXTURE_NOT_LOADED ) {
				continue;	// no image or already resident
			}
			// the generated bump program embeds the source path, so match the substring
			if ( strstr( img->imgName.c_str(), "textures/decals/" ) == NULL ) {
				continue;
			}
			// this decal is referenced by the level, so keep it: without the flag the
			// globalImages->EndLevelLoad purge that follows (real-play path) would drop it
			img->levelLoadReferenced = true;
			img->ActuallyLoadImage( true, false );	// main-thread, load-time: no timed-frame stall
		}
	}
}

/*
===================
R_PrecachePbrTextureMaps

DUDE (docs/pbr-texture-maps.md "Loading"): an ORM / RMAO sidecar was requested by the first draw that used its
material (RB_RHI_SurfacePbrMap), outside the level load. Two costs. The file was read, decoded and uploaded on the
render path: a hitch per material never seen before. And the image manager treats an image first referenced outside
a level load as permanent (referencedOutsideLevelLoad): no later level load purged it, so every sidecar a session had
shown stayed resident - up to the whole pack, about 600 MB for Doom 3's and 770 MB for Quake 4's.

Called with the other precaches while the image manager is still inside the level load: every material the level
parsed (a level load unparses all decls first, so parsed = referenced by this level) is asked for its sidecar now.
The image is then only marked referenced, loads on the parallel loader with the level's textures, and is purged by
the first later level that does not use it. The per-material cache is dropped first: a sidecar it remembers from the
last level must be referenced again or EndLevelLoad purges it (and it would come back lazily), and a "none" it
remembers may be stale (a loose file added since). The timeDemo path calls this outside a level load, where it
simply loads them before timing starts.

A material first parsed after the load (a late spawn) still loads its sidecar on first sight, and a sidecar already
made permanent by an earlier lazy load stays so until the game restarts.
===================
*/
void R_PrecachePbrTextureMaps( void ) {
	if ( !glConfig.rhiBackend || !r_pbrTextureMapPrecache.GetBool() || !r_pbrTextureMaps.GetBool()
	     || !R_BackendSupportsEnhancements() || !cvarSystem->GetCVarBool( "image_preload" ) ) {
		return;
	}
	if ( !r_pbr.GetBool() && !r_occlusionMaps.GetBool() && !r_parallax.GetBool() ) {
		return;		// nothing reads a sidecar: roughness / metalness, its AO channel, the height in its alpha
	}
	rhiPbrMapCache.Clear();
	rhiPbrMapHash.Free();
	int found = 0;
	const int n = declManager->GetNumDecls( DECL_MATERIAL );
	for ( int i = 0; i < n; i++ ) {
		const idDecl *d = declManager->DeclByIndex( DECL_MATERIAL, i, false );
		if ( !d || d->GetState() != DS_PARSED ) {
			continue;		// unreferenced this level -> don't parse it, don't load for it
		}
		int layout;
		if ( R_PbrTextureMap( static_cast<const idMaterial *>( d ), layout ) != NULL ) {
			found++;
		}
	}
	common->Printf( "%i PBR sidecar textures referenced for this level\n", found );
}

/*
===================
RB_RHI_ResolvePbrMaterial

Resolve a material's effective PBR response (docs/pbr-materials.md), outputting all
four params: metalness, roughness, wetness (specular-energy multiplier) and env (metal
env-glow multiplier over the global r_pbrEnvScale). A category-tagged material tracks
its category row in the per-category defaults table (the Categories sliders); a pinned
(NONE) material carries its own baked/override values, with the global roughness
fallback. Per-material wetness/env override columns always win. Metalness comes back
sanity-clamped to [0,1]. Shared by the lit interaction fill and the SSR G-buffer pass
so both see the same surface response; returns the category.
===================
*/
static int RB_RHI_ResolvePbrMaterial( const idMaterial *mat, float &metal, float &rough,
                                      float &wet, float &env ) {
	const int pbrCat = mat ? mat->GetPbrCategory() : PBR_CAT_NONE;
	const float tblMetal = mat ? mat->GetPbrMetalness() : -1.0f;
	const float tblRough = mat ? mat->GetPbrRoughness() : -1.0f;
	const float matWet   = mat ? mat->GetPbrWetness() : -1.0f;
	const float matEnv   = mat ? mat->GetPbrEnv() : -1.0f;
	if ( pbrCat > PBR_CAT_NONE && pbrCat < PBR_CAT_COUNT ) {
		// category-tagged: the material tracks its class's row in the defaults table, except a
		// column its own row sets (Prey's specularExp roughness, pbr_classify_prey.py)
		R_PbrCategoryDefaults( pbrCat, metal, rough, wet, env );
		if ( tblMetal >= 0.0f ) metal = tblMetal;
		if ( tblRough >= 0.0f ) rough = tblRough;
	} else {
		// pinned / long-tail: the material's own baked values, global roughness fallback
		metal = tblMetal >= 0.0f ? tblMetal : 0.0f;
		rough = tblRough >= 0.0f ? tblRough : r_pbrRoughness.GetFloat();
		wet   = 1.0f;
		env   = 1.0f;
	}
	// per-material override columns (5th/6th) win over the category defaults
	if ( matWet >= 0.0f ) wet = matWet;
	if ( matEnv >= 0.0f ) env = matEnv;
	metal = idMath::ClampFloat( 0.0f, 1.0f, metal );
	return pbrCat;
}

// two-output shim for callers that only need metalness/roughness (SSR G-buffer)
static int RB_RHI_ResolvePbrMaterial( const idMaterial *mat, float &metal, float &rough ) {
	float wet, env;
	return RB_RHI_ResolvePbrMaterial( mat, metal, rough, wet, env );
}

/*
===================
RB_RHI_TessellateSurf

DUDE tessellation (docs/tessellation.md): should this surface route through the
PN-triangle tessellation pipeline? The tessellation hard list decides ("Hard list"):
the surface's material must be named in a tess list, tess/<name>.cfg (idMaterial::IsTessListed,
set once at parse), or, in the blended pass, the surface must be a decal overlay
projected onto a listed surface (srfTriangles_t::tessFollowsBase, set where the overlay
is attached). Nothing is guessed from model folders or material names any more.

What remains here is what the renderer can do, not what the content is: Vulkan with
r_tessellation on; an animated md5 entity (static props, the world BSP and particles
never); not the first-person view weapon (its depth hack range). The opaque prepass +
interaction / ambient passes call with forBlendPass = false and skip translucent
surfaces (they cannot seal depth for depth-EQUAL); the blended material pass calls with
forBlendPass = true. A listed material gets the same answer in every pass, so the
prepass and every depth-EQUAL pass after it displace to the same depth.

Under Roadmap B deform-once (r_tessDeform), the BODY is drawn from a pre-deformed
buffer (tri->tessDeformVB), NOT this fixed-function path — RB_RHI_TessOrDeform /
RB_RHI_ApplyDeform substitute it and clear the tess flag. The forBlendPass = true
fixed-function path then only runs for surfaces with no deform buffer (blood-overlay
decals, listed translucent cards such as squad badges); a decal follows the base
mesh's (welded) normals, welded on tri->verts in idMD5Mesh::UpdateSurface so it rides
the same PN surface as the deformed body instead of clipping through it.
===================
*/
bool RB_RHI_TessellateSurf( const drawSurf_s *surfIn, bool forBlendPass ) {
	const drawSurf_t *surf = surfIn;
	if ( !r_tessellation.GetBool()
	     || rhi::GetActiveBackendType() != rhi::BT_VULKAN ) {
		return false;
	}
	const idMaterial *mat = surf->material;
	if ( mat == NULL ) {
		return false;
	}
	const bool listed = mat->IsTessListed();
	const bool followsBase = forBlendPass && surf->geo != NULL && surf->geo->tessFollowsBase;
	if ( !listed && !followsBase ) {
		return false;
	}
	const viewEntity_t *space = surf->space;
	if ( space == NULL || space->entityDef == NULL || space->entityDef->index == 0 ) {
		return false;
	}
	if ( space->weaponDepthHack || space->modelDepthHack != 0.0f ) {
		return false;
	}
	if ( !forBlendPass && mat->Coverage() == MC_TRANSLUCENT ) {
		return false;
	}
	const idRenderModel *entModel = space->entityDef->parms.hModel;
	if ( !R_TessModelIsMD5( entModel ) ) {
		return false;
	}

	// r_tessDebug: log each tessellated material once, with the model it belongs to, so a surface
	// that should be flat can be traced to its .md5mesh (then tessListRemove it in game)
	if ( r_tessDebug.GetBool() ) {
		static idList<idStr> tessLogged;
		if ( tessLogged.FindIndex( idStr( mat->GetName() ) ) == -1 ) {
			tessLogged.Append( idStr( mat->GetName() ) );
			common->Printf( "tess: %s  <-  %s (%s, idx=%d)\n", mat->GetName(), entModel->Name(),
			                listed ? "listed" : "decal on a listed surface", space->entityDef->index );
		}
	}
	return true;
}

// fill the tess params (level, LOD distance, displacement, min edge) into a
// RenderParams the tessellation stages read; global cvar values, identical in
// every pass so zfill/interaction/ambient displace to the same depth.
void RB_RHI_SetTessParms( rhi::RenderParams &parms ) {
	parms.tessParms[0] = r_tessLevel.GetFloat();
	parms.tessParms[1] = r_tessMaxDist.GetFloat();
	parms.tessParms[2] = r_tessDisplace.GetFloat();	// Phase 2 displacement strength
	parms.tessParms[3] = r_tessMinEdge.GetFloat();	// min edge length to subdivide (perf/LOD guard;
													// the eye-bulge it was added for is fixed properly now
													// by signed displacement, docs/tessellation.md)
}

// For a tessellated surface, copy the bump stage's texture matrix into parms (so the
// pass builds the SAME bump texcoord the lit passes displace with) and return the bump
// image to bind (unit 1 in zfill, unit 2 in the fog pass). Mirrors R_SetDrawInteraction /
// the SSAO G-buffer so the displacement is bit-identical → depth-EQUAL holds. Shared by
// the zfill prepass and the fog interaction pass.
idImage *RB_RHI_TessBumpForZfill( const drawSurf_t *surf, rhi::RenderParams &parms ) {
	const shaderStage_t *bumpStage = surf->material->GetBumpStage();
	const float *regs = surf->shaderRegisters;
	idImage *bumpImg = globalImages->flatNormalMap;
	parms.bumpMatrixS[0] = 1.0f;
	parms.bumpMatrixT[1] = 1.0f;
	if ( bumpStage && bumpStage->texture.image ) {
		bumpImg = bumpStage->texture.image;
		if ( bumpStage->texture.hasMatrix ) {
			parms.bumpMatrixS[0] = regs[bumpStage->texture.matrix[0][0]];
			parms.bumpMatrixS[1] = regs[bumpStage->texture.matrix[0][1]];
			parms.bumpMatrixS[3] = regs[bumpStage->texture.matrix[0][2]];
			parms.bumpMatrixT[0] = regs[bumpStage->texture.matrix[1][0]];
			parms.bumpMatrixT[1] = regs[bumpStage->texture.matrix[1][1]];
			parms.bumpMatrixT[3] = regs[bumpStage->texture.matrix[1][2]];
			if ( parms.bumpMatrixS[3] < -40.0f || parms.bumpMatrixS[3] > 40.0f ) parms.bumpMatrixS[3] -= (int)parms.bumpMatrixS[3];
			if ( parms.bumpMatrixT[3] < -40.0f || parms.bumpMatrixT[3] > 40.0f ) parms.bumpMatrixT[3] -= (int)parms.bumpMatrixT[3];
		}
	}
	return bumpImg;
}

/*
=================
RB_RHI_BindTessHeight

DUDE (docs/tessellation.md): bind the SIGNED height map the tess-eval stage displaces
with, on unit 15, for EVERY pass that can tessellate.

Must be called at every tess draw site, with `tess` false as well as true. rhiVkUnits[]
persists between draws, so a tessellated draw that skipped this would inherit the
PREVIOUS surface's height map -- and if zfill and the interaction pass ever displaced a
surface with different heights, the lit draw would fail its depth-EQUAL test and the
character's surfaces would vanish. Binding the flat mid-grey image when a surface does
not tessellate (or has no height source) resets that state and means "no displacement".
=================
*/
idImage *RB_RHI_TessHeightImage( const drawSurf_s *surf, bool tess ) {
	idImage *height = NULL;
	if ( tess && surf && surf->material ) {
		const shaderStage_t *bumpStage = surf->material->GetBumpStage();
		if ( bumpStage ) {
			height = surf->material->GetStageExtra( bumpStage ).tessHeightImage;
		}
	}
	return height ? height : R_TessFlatHeightImage();	// mid-grey: (h - 0.5) == 0
}

static void RB_RHI_BindTessHeight( const drawSurf_t *surf, bool tess ) {
	if ( rhi::GetActiveBackendType() != rhi::BT_VULKAN ) {
		return;			// GL3 has no tessellation stages
	}
	RB_RHI_BindUnit( 15, RB_RHI_TessHeightImage( surf, tess ) );
}

// Roadmap B (docs/tessellation.md): classify a surface for the tessellated draw. Returns whether to
// FIXED-FUNCTION tessellate (the shipping .tesc/.tese path); sets outUseDeform = draw the pre-deformed
// expanded buffer instead (classifier-approved AND deform-once dispatched this frame). Mutually
// exclusive; a surface the tessellation list leaves flat (eyes, teeth, headgear, guns...) gets BOTH false and draws its
// base geometry, so deform never inflates what fixed-function tess correctly skips.
static bool RB_RHI_TessOrDeform( const drawSurf_t *surf, const srfTriangles_t *tri, bool &outUseDeform ) {
	const bool cand = RB_RHI_TessellateSurf( surf, false );
	outUseDeform = cand && tri->tessDeformVB && tri->tessDeformIB;
	return cand && !outUseDeform;
}

// Perforated casters in the RT shadow rays (rt_perforated.glsl): hand a ray-tracing draw the geometry
// table (st + coverage texture of a grate candidate) and the grates' shadow strength. They ride
// u_shadowFalloffS, which only the shadow-MAP modes read. All zero = the ray ignores grates.
//
// PER LIGHT: only a light with a grate inside its volume gets them. The grate-aware ray can't force
// everything opaque, and a ray traced without that flag loses the hardware's fastest traversal -
// paid by every pixel the light shades, grate or no grate. Every other light keeps the fixed
// force-opaque ray it always had. Decided once per light per frame (the fill runs per surface).
// PER PIXEL (perf pass 4): the shader also gets the boxes of the grates inside the light's volume
// (up to RT_PERF_MAX_BOXES, the last one swallowing any overflow) and only a pixel whose segment to
// the light passes through one of them traces the grate-aware ray. One small see-through object in
// a light's box (measured: a 28-unit pipe cap 179 units away) no longer taxes every pixel it shades.
// The boxes ride a small per-frame storage buffer (frame slots like the reflection light list); its
// address goes in u_shadowProjectionQ.xy, the count in u_shadowFalloffS.w - both unread by RT modes.
#define RT_PERF_MAX_BOXES	16
#define RT_PERF_MAX_LIGHTS	256
#define RT_PERF_SLOTS		4
static rhi::BufferHandle	s_rtPerfBoxBuf = 0;
static unsigned long long	s_rtPerfBoxAddr = 0;

// r_rtShadowDebug 1: what this setup handed the frame's lights - once per light per frame, printed with the
// once-a-second readout (RB_RHI_RtShadowDbgFrame). [0] every light, [1] parallel (sun-type) lights only.
struct rtPerfDbg_t { int lights, off, noBoxes, withBoxes, boxes, noList, noGeoTable; };
static rtPerfDbg_t rhiRtPerfDbg[2];

static void RB_RHI_FillPerforatedParms( rhi::RHI *r, rhi::RenderParams &parms, const viewLight_t *vLight ) {
	memset( parms.shadowFalloffS, 0, sizeof( parms.shadowFalloffS ) );
	static const viewLight_t *dbgLight = NULL;
	static int dbgFrame = -1;
	const bool dbgFirst = r_rtShadowDebug.GetInteger() > 0 && ( vLight != dbgLight || tr.frameCount != dbgFrame );
	const int dbgPar = ( vLight != NULL && vLight->lightDef != NULL && vLight->lightDef->parms.parallel ) ? 1 : 0;
	if ( dbgFirst ) {
		dbgLight = vLight;
		dbgFrame = tr.frameCount;
		for ( int k = 0; k <= dbgPar; k++ ) { rhiRtPerfDbg[k].lights++; }
	}
	if ( !r_rtPerforatedShadows.GetBool() || !r_shadowMapPerforated.GetBool() ) {
		if ( dbgFirst ) { for ( int k = 0; k <= dbgPar; k++ ) { rhiRtPerfDbg[k].off++; } }
		return;
	}
	static const viewLight_t *cachedLight = NULL;
	static int cachedFrame = -1;
	static int cachedCount = 0;					// boxes uploaded for this light; 0 = no grate in its volume
	static unsigned long long cachedAddr = 0;
	static int frameLights = 0, frameOfLights = -1;
	if ( vLight != cachedLight || tr.frameCount != cachedFrame ) {
		if ( tr.frameCount != frameOfLights ) {
			frameOfLights = tr.frameCount;
			frameLights = 0;
		}
		cachedLight = vLight;
		cachedFrame = tr.frameCount;
		cachedCount = 0;
		cachedAddr = 0;
		idBounds boxes[RT_PERF_MAX_BOXES];
		int total = 0;
		if ( vLight != NULL && vLight->frustumTris != NULL ) {
			total = R_RtGatherPerforatedBoxes( vLight->frustumTris->bounds, boxes, RT_PERF_MAX_BOXES );
		}
		if ( total > 0 ) {
			if ( s_rtPerfBoxBuf == 0 ) {
				s_rtPerfBoxBuf = r->CreateBuffer( rhi::BU_STORAGE,
					RT_PERF_SLOTS * RT_PERF_MAX_LIGHTS * RT_PERF_MAX_BOXES * 8 * (int)sizeof( float ), NULL );
				s_rtPerfBoxAddr = ( s_rtPerfBoxBuf != 0 ) ? r->GetBufferDeviceAddress( s_rtPerfBoxBuf ) : 0;
			}
			const int n = Min( total, RT_PERF_MAX_BOXES );
			if ( s_rtPerfBoxAddr != 0 && frameLights < RT_PERF_MAX_LIGHTS ) {
				float data[RT_PERF_MAX_BOXES * 8];
				for ( int i = 0; i < n; i++ ) {
					// padded: the ray starts a little off the surface, and a flat grate is a zero-thickness box
					data[i * 8 + 0] = boxes[i][0].x - 2.0f; data[i * 8 + 1] = boxes[i][0].y - 2.0f; data[i * 8 + 2] = boxes[i][0].z - 2.0f; data[i * 8 + 3] = 0.0f;
					data[i * 8 + 4] = boxes[i][1].x + 2.0f; data[i * 8 + 5] = boxes[i][1].y + 2.0f; data[i * 8 + 6] = boxes[i][1].z + 2.0f; data[i * 8 + 7] = 0.0f;
				}
				const int slot = (int)( tr.frameCount % RT_PERF_SLOTS );
				const int ofs = ( slot * RT_PERF_MAX_LIGHTS + frameLights ) * RT_PERF_MAX_BOXES * 8 * (int)sizeof( float );
				r->UpdateBuffer( s_rtPerfBoxBuf, ofs, n * 8 * (int)sizeof( float ), data );
				cachedAddr = s_rtPerfBoxAddr + (unsigned long long)ofs;
				cachedCount = n;
				frameLights++;
			} else {
				cachedCount = -1;				// no list to hand over: every pixel of this light takes the grate-aware ray
			}
		}
	}
	if ( dbgFirst ) {
		for ( int k = 0; k <= dbgPar; k++ ) {
			if ( cachedCount == 0 ) { rhiRtPerfDbg[k].noBoxes++; }
			else if ( cachedCount < 0 ) { rhiRtPerfDbg[k].noList++; }
			else { rhiRtPerfDbg[k].withBoxes++; rhiRtPerfDbg[k].boxes += cachedCount; }
		}
	}
	if ( cachedCount == 0 ) {
		return;
	}
	const unsigned long long geoTable = r->GetRtGeoTableAddress();
	if ( geoTable == 0 ) {
		if ( dbgFirst ) { for ( int k = 0; k <= dbgPar; k++ ) { rhiRtPerfDbg[k].noGeoTable++; } }
		return;
	}
	RB_RHI_PackAddr( &parms.shadowFalloffS[0], geoTable );	// bit-cast, NOT a value cast
	parms.shadowFalloffS[2] = idMath::ClampFloat( 0.0f, 1.0f, r_shadowMapPerforatedStrength.GetFloat() );
	parms.shadowFalloffS[3] = (float)cachedCount;					// > 0: test the segment against that many boxes; < 0: no list
	memset( parms.shadowProjectionQ, 0, sizeof( parms.shadowProjectionQ ) );
	RB_RHI_PackAddr( &parms.shadowProjectionQ[0], cachedAddr );	// bit-cast, NOT a value cast
}

static float RB_RHI_RtShadowBlurLightRadius( const renderLight_t &lp, const idVec3 &lorg, const idVec3 &viewOrg );

// r_rtShadowDebug (docs/rtx-shadows-review.md F9): what the RT shadow system did, summed over the primary view's frames
// and printed once a second as per-frame averages. Counted only while the cvar is on - EVERY counter: the mask counts
// once ran unguarded, piled up while it was off, and the first line after switching it on read "masks made 307.6". The question it answers is the
// one that cost a day on 2026-11-19: which shadow mode does a light really use on a character, and did it get a mask.
enum { RTSD_NONE, RTSD_MAP, RTSD_HARD, RTSD_MASK, RTSD_STALE, RTSD_MODES };
struct rtShadowDbg_t {
	int frames;
	int maskMade, maskReused, maskSkipPenumbra, maskSkipNoRect;
	int draws[2][RTSD_MODES];		// [0 world and props / 1 animated character][shadow mode]
	int contactDraws[2];			// lit draws that also trace the RT contact shadow ray
	// sizing for a batched blur (docs/rtx-shadows-review.md F6): each mask's ray / tile / blur passes run over its
	// own screen rect. maskArea = those rects summed, in pixels. maskAreaBatched = the same if four lights at a
	// time, in the order they come, shared one set of passes: the smaller of the four's bounding rect and their sum.
	double maskArea, maskAreaBatched, screenArea;
	int    batchN, batchRect[4];	// the open group of up to four: how many, and their bounding rect
	double batchSum;				// ... and the sum of their rects
	int lastPrintMs;
};
static rtShadowDbg_t rhiRtShadowDbg;

static void RB_RHI_RtShadowDbgCloseBatch() {
	rtShadowDbg_t &d = rhiRtShadowDbg;
	if ( d.batchN > 0 ) {
		const double box = (double)( d.batchRect[2] - d.batchRect[0] + 1 ) * (double)( d.batchRect[3] - d.batchRect[1] + 1 );
		d.maskAreaBatched += Min( box, d.batchSum );
		d.batchN = 0;
		d.batchSum = 0.0;
	}
}

// one mask made: its ray rect (inclusive pixel bounds) on a w x h view
static void RB_RHI_RtShadowDbgMaskRect( int x1, int y1, int x2, int y2, int w, int h ) {
	if ( r_rtShadowDebug.GetInteger() <= 0 || x2 < x1 || y2 < y1 ) {
		return;
	}
	rtShadowDbg_t &d = rhiRtShadowDbg;
	const double area = (double)( x2 - x1 + 1 ) * (double)( y2 - y1 + 1 );
	d.screenArea = (double)w * (double)h;
	d.maskArea += area;
	if ( d.batchN == 0 ) {
		d.batchRect[0] = x1; d.batchRect[1] = y1; d.batchRect[2] = x2; d.batchRect[3] = y2;
	} else {
		d.batchRect[0] = Min( d.batchRect[0], x1 ); d.batchRect[1] = Min( d.batchRect[1], y1 );
		d.batchRect[2] = Max( d.batchRect[2], x2 ); d.batchRect[3] = Max( d.batchRect[3], y2 );
	}
	d.batchSum += area;
	if ( ++d.batchN == 4 ) {
		RB_RHI_RtShadowDbgCloseBatch();
	}
}

// once per primary view, before its lights draw
static void RB_RHI_RtShadowDbgFrame( const viewDef_t *viewDef ) {
	rtShadowDbg_t &d = rhiRtShadowDbg;
	if ( r_rtShadowDebug.GetInteger() <= 0 ) {
		if ( d.frames != 0 ) { memset( &d, 0, sizeof( d ) ); }
		return;
	}
	if ( viewDef == NULL || viewDef->isSubview || !viewDef->isWindowView ) {
		return;
	}
	RB_RHI_RtShadowDbgCloseBatch();		// the last frame's lights are all in: a group never spans two frames
	const int now = Sys_Milliseconds();
	if ( d.frames > 0 && now - d.lastPrintMs >= 1000 ) {
		const float f = 1.0f / (float)d.frames;
		common->Printf( "rtShadow/frame: masks made %.1f reused %.1f | no mask: penumbra under min %.1f, no opaque rect %.1f\n",
		                d.maskMade * f, d.maskReused * f, d.maskSkipPenumbra * f, d.maskSkipNoRect * f );
		if ( d.screenArea > 0.0 ) {
			common->Printf( "  mask rects: %.2f screens light by light, %.2f if four lights at a time shared their passes\n",
			                d.maskArea * f / d.screenArea, d.maskAreaBatched * f / d.screenArea );
		}
		for ( int c = 0; c < 2; c++ ) {
			common->Printf( "  %s draws: hard ray %.1f, mask %.1f, stale mask %.1f, shadow map %.1f, unshadowed %.1f | with contact ray %.1f\n",
			                c ? "character" : "world    ",
			                d.draws[c][RTSD_HARD] * f, d.draws[c][RTSD_MASK] * f, d.draws[c][RTSD_STALE] * f,
			                d.draws[c][RTSD_MAP] * f, d.draws[c][RTSD_NONE] * f,
			                d.contactDraws[c] * f );
		}
		// see-through casters: which lights got the alpha-testing ray (boxes) and which can only trace them solid
		for ( int k = 0; k < 2; k++ ) {
			const rtPerfDbg_t &p = rhiRtPerfDbg[k];
			const float avgBoxes = p.withBoxes > 0 ? (float)p.boxes / (float)p.withBoxes : 0.0f;
			common->Printf( "  perforated, %s: lights %.1f | switches off %.1f, no grate box in volume %.1f, with boxes %.1f (%.1f boxes each), no list %.1f, no geometry table %.1f\n",
			                k ? "parallel" : "all     ", p.lights * f, p.off * f, p.noBoxes * f, p.withBoxes * f, avgBoxes, p.noList * f, p.noGeoTable * f );
		}
		memset( rhiRtPerfDbg, 0, sizeof( rhiRtPerfDbg ) );
		memset( &d, 0, sizeof( d ) );
		d.lastPrintMs = now;
	}
	if ( d.lastPrintMs == 0 ) { d.lastPrintMs = now; }
	d.frames++;
}

// r_rtShadowNearStart as the softening ray pass and the interaction draws both read it: 0 unless the outside-hits rule
// is on - a start 0.05 units off the surface is only safe when a hit on the inside of a mesh does not count.
static int RB_RHI_RtShadowNearStart() {
	return r_rtShadowOutsideHits.GetBool() ? idMath::ClampInt( 0, 2, r_rtShadowNearStart.GetInteger() ) : 0;
}

// The frame phase for shaders that turn a per-quad ray pattern (interaction.frag dudeQuadTurn): 1 + frame index while
// FSR2 resolves this view over time - the same test as the projection jitter (R_RenderView, tr_main.cpp) - so each
// frame takes other directions and the resolve averages the dither into a gradient; 0 otherwise = a pattern that
// stays put (no temporal resolve to hide a per-frame change: it would shimmer). A screenshot's frame is static too.
static float RB_RHI_QuadTurnPhase( void ) {
	const viewDef_t *vd = backEnd.viewDef;
	const bool temporal = R_TemporalUpscaler() != TU_NONE && rhi::GetActiveBackendType() == rhi::BT_VULKAN
		&& vd != NULL && !vd->isSubview && vd->isWindowView && !tr.takingEnvProbe && !tr.takingScreenshot;
	return temporal ? (float)( 1 + ( tr.frameCount & 1023 ) ) : 0.0f;
}

// An animated character surface (md5: monsters, NPCs, heads) for the r_rtShadowDebug readout: not the view weapon or
// another depth-hacked model and not translucent (eyeballs, glows). Wider than the tessellation classifier on
// purpose: a character's untessellated parts (a body mesh, a collar, a skin the tessellation list leaves flat) count too.
static bool RB_RHI_CharacterSurf( const drawSurf_t *surf ) {
	const viewEntity_t *space = surf->space;
	if ( space == NULL || space->entityDef == NULL || space->entityDef->index == 0
	     || space->weaponDepthHack || space->modelDepthHack != 0.0f ) {
		return false;
	}
	if ( surf->material == NULL || surf->material->Coverage() == MC_TRANSLUCENT ) {
		return false;
	}
	const idRenderModel *model = space->entityDef->parms.hModel;
	return model != NULL && model->IsDynamicModel() == DM_CACHED;
}

// r_rtShadowDebug: one lit (non-ambient) interaction draw of the primary view, after its shadow and contact parms are set
static void RB_RHI_RtShadowDbgCountDraw( const rhi::RenderParams &parms, const drawSurf_t *surf ) {
	const viewDef_t *vd = backEnd.viewDef;
	if ( vd == NULL || vd->isSubview || !vd->isWindowView ) {
		return;
	}
	const float m = parms.shadowParms[0];
	const int mode = ( m > 5.5f ) ? RTSD_STALE : ( m > 4.5f ) ? RTSD_MASK
	               : ( m > 3.5f ) ? RTSD_HARD : ( m > 0.5f ) ? RTSD_MAP : RTSD_NONE;
	const int cls = RB_RHI_CharacterSurf( surf ) ? 1 : 0;
	rhiRtShadowDbg.draws[cls][mode]++;
	if ( parms.contactParms[0] < -0.5f ) {
		rhiRtShadowDbg.contactDraws[cls]++;
	}
}

// r_rtShadowBlur: shader parms for an interaction that looks this light's blurred mask up
// (unit 13). A mask made THIS frame is addressed by gl_FragCoord (mode 5). A staggered light's
// mask from an earlier frame (r_rtShadowBlurStagger) is addressed by reprojection through that
// frame's world-to-clip matrix (mode 6) - and because it cannot answer for points that were
// hidden / off screen / outside the light's rect back then, that draw binds the ray-query variant
// with the TLAS, exactly like a mode-4 draw, so the shader can fall back to the hard ray.
static void RB_RHI_FillBlurMaskParms( rhi::RenderParams &parms, bool &rtSun ) {
	parms.shadowParms[0] = 5.0f;
	parms.shadowParms[1] = ( rhiRtBlurW > 0 ) ? 1.0f / rhiRtBlurW : 0.0f;
	parms.shadowParms[2] = ( rhiRtBlurH > 0 ) ? 1.0f / rhiRtBlurH : 0.0f;
	if ( !ictx.shadowMaskStale ) {
		return;
	}
	const unsigned long long tlas = ictx.r->GetTlasAddress();
	if ( tlas == 0 || ictx.interactionRtProg == 0 ) {
		return;		// no fallback available: the unreprojected lookup beats no shadow at all
	}
	parms.shadowParms[0] = 6.0f;
	memcpy( parms.prevMvpMatrix, ictx.shadowMaskViewProj, sizeof( parms.prevMvpMatrix ) );
	RB_RHI_PackAddr( &parms.rtParms[0], tlas );	// bit-cast, NOT a value cast
	parms.rtParms[2] = r_rtSunShadowOffset.GetFloat();
	parms.rtParms[3] = 100000.0f;
	RB_RHI_FillPerforatedParms( ictx.r, parms, backEnd.vLight );
	rtSun = true;
}

/*
===================
RB_RHI_DrawInteraction

Callback for RB_CreateSingleDrawInteractions; the RenderParams mapping is
documented member by member in shaders/renderparms.glsl.
===================
*/
// DUDE PBR (docs/pbr-materials.md): opt-in GGX interaction path + wet-blood film, filled on the
// non-ambient interaction draw (ambient keeps the vanilla path, left zero by the memset). Sets
// pbrOrganicSpecFallback for the later specular-image swap. Extracted verbatim from
// RB_RHI_DrawInteraction to cut its length; reads din + globals + cvars, writes only parms (+ the
// fallback flag). clayWorld forces dielectric for the r_whiteWorld clay render.
static void RB_RHI_FillPbrAndFilm( rhi::RenderParams &parms, const drawInteraction_t *din,
                                   bool clayWorld, bool &pbrOrganicSpecFallback ) {
	if ( r_pbr.GetBool() && !din->ambientLight ) {
		const idMaterial *mat = din->surf->material;
		float metal, rough, wetMul, envMul;
		const int pbrCat = RB_RHI_ResolvePbrMaterial( mat, metal, rough, wetMul, envMul );
		// wetness = a specular-energy multiplier (the water/sweat/slime film) —
		// deliberately not metalness, which would tint and darken like bronze. Comes from
		// the material's per-category defaults row (or a per-material override column),
		// resolved above; neutral 1 leaves the specular unchanged.
		float specScale = r_pbrSpecScale.GetFloat() * wetMul;
		// clay world: force dielectric so metals don't kill the white diffuse / tint the
		// specular — the clay render should read metal and non-metal surfaces the same
		parms.pbrParms[0] = clayWorld ? 0.0f : metal;
		parms.pbrParms[1] = rough;
		// 1 = PBR; 2 = PBR + the decal metal mask is bound on unit 14 (r_decalMetalMask)
		parms.pbrParms[2] = rhiDecalMaskImage ? 2.0f : 1.0f;
		parms.pbrParms[3] = specScale;
		// metal diffuse-kill strength kd: 1 = physical (metals lose all diffuse
		// colour), <1 keeps that share of the asset albedo so metals aren't dark
		// and off-colour where stock D3 has no environment to reflect (sec. 5).
		parms.pbrParms2[0] = 1.0f - r_pbrMetalDiffuse.GetFloat();
		// PBR tuning knobs (Developer tab) ride localParam1.zw — the SSAO block
		// below only writes .xy on this (non-ambient) path, so no clash.
		parms.localParam1[2] = r_pbrToksvigBase.GetFloat();
		parms.localParam1[3] = r_pbrFireflyClamp.GetFloat();
		// Phase C.1 metal environment floor rides the occlusionParms spare slot
		// (the occlusion block below only writes .xyz). The per-category env default
		// (or a per-material override column) scales the global r_pbrEnvScale; resolved
		// above as envMul, neutral 1 keeps the global value.
		parms.occlusionParms[3] = r_pbrEnvScale.GetFloat() * envMul;
		// GitHub #37: raster only. A raster frame (dude_rtx 0, or no ray tracing to run it: GL3, no ray query) takes
		// interaction.frag's raster metal path - the Fresnel's luminance off the kept diffuse, and each light standing
		// in for the surroundings a metal reflects (ormParms.w = r_pbrRasterEnv). Hybrid RT and Path Tracing keep the
		// shading exactly as it was. texGen0S.x = 1 on a raster frame (a slot the interaction draw, memset per draw,
		// never uses otherwise); ormParms.w is otherwise read only by gbuffer.frag, which sets its own.
		static int rasterFrame = -1;
		static bool rasterMetal = true;
		if ( rasterFrame != tr.frameCount ) {
			rasterFrame = tr.frameCount;
			rasterMetal = !( rhi::GetActiveBackendType() == rhi::BT_VULKAN && rhi::GetRHI()->SupportsRayQuery()
			                 && cvarSystem->GetCVarInteger( "dude_rtx" ) >= 1 );
		}
		parms.texGen0S[0] = ( rasterMetal && !clayWorld ) ? 1.0f : 0.0f;
		parms.ormParms[3] = ( rasterMetal && !clayWorld ) ? idMath::ClampFloat( 0.0f, 1.0f, r_pbrRasterEnv.GetFloat() ) : 0.0f;

		// organic materials authored without a specular stage (most blood decals
		// — bloodpool01 — and the gibs) would zero the GGX lobe through the
		// black spec mask, leaving the wetness sliders inert on exactly the
		// surfaces they exist for. Substitute the material's own diffuse as the
		// mask (the gleam then follows the blood shape and density, tinting
		// dark red like real blood) with a neutral white modifier; the actual
		// image swap happens at the bind below.
		if ( ( pbrCat == PBR_CAT_FLESH || pbrCat == PBR_CAT_SKIN || pbrCat == PBR_CAT_EYES )
		     && din->specularImage == globalImages->blackImage ) {
			pbrOrganicSpecFallback = true;
			parms.specularModifier[0] = parms.specularModifier[1] =
			parms.specularModifier[2] = parms.specularModifier[3] = 1.0f;
		}

		// DUDE wet blood film: this draw is a blood decal lit as its own surface, not the material
		// it nominally belongs to - a smooth dielectric film, no category, no dielectric dimming.
		// u_channelMask (free in the interaction shaders) switches interaction.frag to film mode.
		if ( rhiFilmDraw ) {
			pbrOrganicSpecFallback = false;
			parms.pbrParms[0] = 0.0f;
			parms.pbrParms[1] = idMath::ClampFloat( 0.05f, 1.0f, r_decalWetBloodRough.GetFloat() );
			parms.pbrParms[3] = 1.0f;
			parms.occlusionParms[3] = 0.0f;
			parms.channelMask[0] = rhiFilmDraw->mode;
			parms.channelMask[1] = idMath::ClampFloat( 0.0f, 1.0f, r_decalWetBloodRelief.GetFloat() );
			// zw: the coverage window the film feathers in over. The floor keeps the film off the
			// faint mist splat textures trail off into - blood too thin to see should not glint.
			const float filmFloor = idMath::ClampFloat( 0.0f, 0.95f, r_decalWetBloodThreshold.GetFloat() );
			parms.channelMask[2] = filmFloor;
			parms.channelMask[3] = Min( filmFloor + 0.25f, 1.0f );
		}
	}
}

// Skin / flesh subsurface-scattering interaction params (docs/skin-shading.md): a wrapped-diffuse
// terminator warmth on the skin/flesh categories (all tiers, direct-light only). Writes only
// parms.skinParms — a strict no-op (memset zero) everywhere else. Extracted from DrawInteraction.
static void RB_RHI_FillSkinSSS( rhi::RenderParams &parms, const drawInteraction_t *din ) {
	if ( r_skinShading.GetFloat() > 0.0f && !din->ambientLight && !rhiFilmDraw ) {
		const int skinCat = din->surf->material->GetPbrCategory();
		if ( skinCat == PBR_CAT_SKIN || skinCat == PBR_CAT_FLESH ) {
			parms.skinParms[0] = idMath::ClampFloat( 0.0f, 1.0f, r_skinShading.GetFloat() );
			// The RGB wrap-width ratio IS the terminator's warm colour: red light penetrates the
			// dermis deepest, green less, blue least (the classic skin diffusion profile). Hell
			// flesh (gibs, raw meat, imp hide) scatters deeper and redder than face skin.
			const float rad = r_skinScatter.GetFloat();		// red-channel scatter reach
			if ( skinCat == PBR_CAT_FLESH ) {
				parms.skinParms[1] = rad * 1.30f;
				parms.skinParms[2] = rad * 0.30f;
				parms.skinParms[3] = rad * 0.15f;
			} else {
				parms.skinParms[1] = rad * 1.00f;
				parms.skinParms[2] = rad * 0.35f;
				parms.skinParms[3] = rad * 0.20f;
			}
			// u_aoParms.w: penumbra scattering, the per-channel shadow edge (interaction.frag). x3: at full strength
			// red's visibility is the grey one to the power 1 / ( 1 + 3 * its wrap width ) - about a square root
			parms.aoParms[3] = idMath::ClampFloat( 0.0f, 1.0f, r_skinShadowScatter.GetFloat() ) * 3.0f;
		}
	}
}

// Shadow-map / RT-shadow interaction params (DUDE Phase 3.5): the 4-way sun / RT-point /
// 2D-spot / cube ladder plus the r_rtShadowBlur mask path. Writes parms and the two draw-mode
// flags rtSun (bind the ray-query interaction variant) and blurMask (this light's blur mask on
// unit 13). Extracted verbatim from RB_RHI_DrawInteraction.
static void RB_RHI_FillShadowParms( rhi::RenderParams &parms, const drawInteraction_t *din,
                                    bool &rtSun, bool &blurMask ) {
	// shadow mapping (DUDE Phase 3.5): only the regular interaction shader samples
	// the depth map — the ambientLight pass has no shadow term. The 2D lookup uses a
	// SEPARATE, unbaked projection texgen (shadowProjection[], filled below), NOT the
	// cookie texgen (lightProjection[]): the cookie carries the light stage's texture
	// matrix (rotating fan gobos etc.), but the caster renders the depth map with the
	// raw projection, so sampling with the baked cookie UV would slide the shadow
	// across a static depth field (the fan-shadow bug). Left zero (memset) for stencil
	// / unshadowed lights -> u_shadowParms.x == 0 -> visibility 1.
	if ( ( ictx.lightShadowMapped || ictx.lightShadowCube || ictx.lightRtPoint ) && !din->ambientLight ) {
		// Receiver-dependent acne bias: flat world/BSP surfaces tolerate the tight
		// world bias; models (non-static-world entities) have curved, high-slope
		// geometry that self-shadows and needs a larger bias. Perforated world
		// geometry (grates, fences) already falls in the world group via the static
		// world model, so it must NOT be keyed on material coverage -- doing so would
		// also drag in alpha-tested character skins, which are models and want the
		// model bias.
		const idRenderEntityLocal *redef = din->surf->space->entityDef;
		const bool worldReceiver = redef && redef->parms.hModel
		    && redef->parms.hModel->IsStaticWorldModel();
		// The flashlight overrides the receiver-based bias with its own small value:
		// its narrow cone lands nearly parallel to the surfaces it grazes, so the
		// world/model bias (tuned for shadow-casting fans etc.) pushes the shadow off
		// the caster (peter-panning) and makes the edge swim as the light sweeps.
		const float bias = ictx.lightIsFlashlight
		    ? r_shadowMapFlashlightBias.GetFloat()
		    : ( worldReceiver ? r_shadowMapBias.GetFloat() : r_shadowMapModelBias.GetFloat() );

		// Slope-scaled bias strength (interaction.frag): the shader grows the flat
		// bias above by this * tan(surface-to-light angle) to cover the receiver's
		// depth change across a shadow texel at grazing angles (banded acne). Rides
		// the spare pbrParms2.y slot; 0 keeps the old constant bias.
		parms.pbrParms2[1] = r_shadowMapSlopeBias.GetFloat();

		// r_rtShadowBlur: the mask was traced from the OPAQUE depth buffer, so it only describes
		// fragments that ARE that depth - opaque chains (drawn depth-EQUAL) outside the weapon /
		// model depth-range hacks. Translucent interactions (depth-LESS, floating in front of the
		// traced surface) and depth-hacked view weapons keep the inline hard ray (mode 4).
		blurMask = ictx.lightRtBlur && ictx.depthFuncBits == GLS_DEPTHFUNC_EQUAL
			&& !din->surf->space->weaponDepthHack && din->surf->space->modelDepthHack == 0.0f;

		if ( ictx.lightShadowMapped && ictx.lightSunShadow ) {
			// DUDE sun shadow map (mode 3): the map was rendered through the per-view
			// fitted VIRTUAL projection (rhiSunPlanes), so the lookup must use those
			// same planes — the light's own texgen never saw this map. The compare
			// reference is the virtual depth plane (shadowFalloffS -> var_ShadowProjection.z);
			// the sun map's depth unit spans the whole fitted region, so the bias has
			// its own (smaller) cvar. Slope-scaling still applies via pbrParms2.y.
			parms.shadowParms[0] = 3.0f;		// sun: virtual-projection 2D map on unit 7
			parms.shadowParms[1] = ( rhiShadowMapSize > 0 ) ? 1.0f / (float)rhiShadowMapSize : 0.0f;
			parms.shadowParms[2] = r_shadowMapSunBias.GetFloat();
			// normal-offset bias (interaction.vert/.tese): w = one sun texel's world
			// size at the fit center; pbrParms2.w = the offset strength in texels
			parms.shadowParms[3] = rhiSunTexelWorld;
			parms.pbrParms2[3] = r_shadowMapNormalOffset.GetFloat();
			idPlane rawLp;
			R_GlobalPlaneToLocal( din->surf->space->modelMatrix, rhiSunPlanes[0], rawLp );
			memcpy( parms.shadowProjectionS, rawLp.ToFloatPtr(), 16 );
			R_GlobalPlaneToLocal( din->surf->space->modelMatrix, rhiSunPlanes[1], rawLp );
			memcpy( parms.shadowProjectionT, rawLp.ToFloatPtr(), 16 );
			R_GlobalPlaneToLocal( din->surf->space->modelMatrix, rhiSunPlanes[2], rawLp );
			memcpy( parms.shadowProjectionQ, rawLp.ToFloatPtr(), 16 );
			R_GlobalPlaneToLocal( din->surf->space->modelMatrix, rhiSunPlanes[3], rawLp );
			memcpy( parms.shadowFalloffS, rawLp.ToFloatPtr(), 16 );

			// DUDE RT sun shadows (R3, docs/rtx-shadow-roadmap.md): keep every mode-3
			// binding live (the sun map still renders this increment, so nothing stale
			// gets bound), but hand the fragment shader the scene TLAS and flip to mode
			// 4 - interaction_rt.frag traces the sun visibility instead of sampling the
			// map. Needs the RT variant loaded and a live persistent world scene
			// (R_RtWorldUpdate auto-builds it while r_rtSunShadows is on).
			if ( blurMask ) {
				RB_RHI_FillBlurMaskParms( parms, rtSun );
			} else if ( r_rtSunShadows.GetBool() && ictx.interactionRtProg != 0 ) {
				const unsigned long long tlas = ictx.r->GetTlasAddress();
				if ( tlas != 0 ) {
					parms.shadowParms[0] = 4.0f;
					RB_RHI_PackAddr( &parms.rtParms[0], tlas );	// bit-cast, NOT a value cast
					parms.rtParms[2] = r_rtSunShadowOffset.GetFloat();
					parms.rtParms[3] = 100000.0f;
					RB_RHI_FillPerforatedParms( ictx.r, parms, backEnd.vLight );	// after the mode-3 fill above: the ray modes own u_shadowFalloffS
					rtSun = true;
				}
			}
			if ( ictx.lightRtOnly && !rtSun && !blurMask ) {
				// the RT-only route lost its TLAS mid-frame: rhiSunPlanes are stale for
				// this light, so unshadowed beats sampling a map that was never fitted
				parms.shadowParms[0] = 0.0f;
			}
		} else if ( ictx.lightRtPoint ) {
			// RT moving point light (r_rtMovingLights): no cube was rendered at all —
			// mode 4 traces one ray toward u_localLightOrigin, which for a point light
			// IS the light position, so the sun ray code serves it unchanged (the ray
			// stops just short of the origin; distLight bounds it, rtParms.w is inert).
			// TLAS gone mid-frame downgrades to unshadowed, same as the sun RT route.
			const unsigned long long tlas = ictx.r->GetTlasAddress();
			if ( blurMask ) {
				RB_RHI_FillBlurMaskParms( parms, rtSun );
			} else if ( tlas != 0 && ictx.interactionRtProg != 0 ) {
				parms.shadowParms[0] = 4.0f;
				RB_RHI_PackAddr( &parms.rtParms[0], tlas );	// bit-cast, NOT a value cast
				parms.rtParms[2] = r_rtSunShadowOffset.GetFloat();
				parms.rtParms[3] = 100000.0f;
				RB_RHI_FillPerforatedParms( ictx.r, parms, backEnd.vLight );
				rtSun = true;		// bind the ray-query interaction variant for this draw
			} else {
				parms.shadowParms[0] = 0.0f;
			}
		} else if ( ictx.lightShadowMapped ) {
			parms.shadowParms[0] = 1.0f;		// projected/spot: 2D map on unit 7
			parms.shadowParms[1] = ( rhiShadowMapSize > 0 ) ? 1.0f / (float)rhiShadowMapSize : 0.0f;
			parms.shadowParms[2] = bias;

			// UNBAKED projection for the 2D shadow lookup: the RAW light-projection
			// planes transformed into this surface's local space, exactly as the
			// caster does (RB_RHI_ShadowCasterChain), so the sampled UV lands in the
			// same frame the depth was written. Equals lightProjection[] for lights
			// without a projection texture matrix; differs (and fixes the swimming
			// shadow) for rotating/scrolling gobos like the ceiling-fan lights.
			idPlane rawLp;
			R_GlobalPlaneToLocal( din->surf->space->modelMatrix, backEnd.vLight->lightProject[0], rawLp );
			memcpy( parms.shadowProjectionS, rawLp.ToFloatPtr(), 16 );
			R_GlobalPlaneToLocal( din->surf->space->modelMatrix, backEnd.vLight->lightProject[1], rawLp );
			memcpy( parms.shadowProjectionT, rawLp.ToFloatPtr(), 16 );
			R_GlobalPlaneToLocal( din->surf->space->modelMatrix, backEnd.vLight->lightProject[2], rawLp );
			memcpy( parms.shadowProjectionQ, rawLp.ToFloatPtr(), 16 );
		} else {
			parms.shadowParms[0] = 2.0f;		// point/omni: cube map on unit 8
			parms.shadowParms[1] = ( rhiShadowCubeSize > 0 ) ? 1.0f / (float)rhiShadowCubeSize : 0.0f;
			parms.shadowParms[2] = bias;
			parms.shadowParms[3] = ictx.lightRange;	// radial-distance normalizer
			// static/dynamic split: also sample the movers' cube (unit 12) and take the
			// darker of the two. pbrParms2.z is the hasDynamicLayer flag the shader gates on.
			// dynamic-layer gate doubling as the static/dynamic face-res ratio: 0 = no
			// dynamic cube; >= 1 = sample it, widening its PCF disc + depth bias by this
			// factor (r_shadowMapSplitDynDrop renders the movers' cube at a lower tier).
			parms.pbrParms2[2] = ( ictx.lightHasDynamicLayer && ictx.shadowCubeDynImage ) ? ictx.shadowCubeDynScale : 0.0f;
			// normal-offset bias (interaction.vert/.tese): strength in texels; the shader
			// derives the world size per texel from 2*dist/res (exact for a cube face)
			parms.pbrParms2[3] = r_shadowMapNormalOffset.GetFloat();
		}
	}
}

static void RB_RHI_FillSsaoParms( rhi::RenderParams &parms, const drawInteraction_t *din ) {
	// DUDE SSAO (docs/ssao-gtao.md Phase C). Occlude the ambient term always, and the
	// direct-light diffuse by r_ssaoDirectLight -- Doom 3 has ~no ambient, so darkening
	// only the ambient pass is invisible in normal scenes; the direct-light term is what
	// actually makes AO show. r_ssaoDirectLight 0 = ambient-only (most faithful). Both
	// shaders sample the AO buffer bound once on unit 9 (see RB_RHI_DrawWorld); neither
	// path uses localParam0/localParam1 otherwise. localParam0 = (enable, floor, 1/viewW,
	// 1/viewH); localParam1 (direct lights only) = (direct strength, specular-occlusion).
	if ( rhiSsaoAppliedThisView && rhiSsaoResultRT != 0 ) {
		const float directStrength = din->ambientLight
			? 1.0f : idMath::ClampFloat( 0.0f, 1.0f, r_ssaoDirectLight.GetFloat() );
		if ( din->ambientLight || directStrength > 0.0f ) {
			parms.localParam0[0] = 1.0f;
			parms.localParam0[1] = idMath::ClampFloat( 0.0f, 1.0f, r_ssaoFloor.GetFloat() );
			parms.localParam0[2] = ( rhiSsaoViewW > 0 ) ? 1.0f / rhiSsaoViewW : 0.0f;
			parms.localParam0[3] = ( rhiSsaoViewH > 0 ) ? 1.0f / rhiSsaoViewH : 0.0f;
			if ( !din->ambientLight ) {
				parms.localParam1[0] = directStrength;
				parms.localParam1[1] = r_ssaoSpecular.GetBool() ? 1.0f : 0.0f;
			} else {
				// C.2: bias the ambient cube lookup toward the bent normal. The bent
				// normal is view-space in the AO buffer; the shader rotates it to world
				// with the inverse view rotation, so pass the world->eye view matrix.
				parms.localParam1[0] = r_ssaoBentNormal.GetBool()
					? idMath::ClampFloat( 0.0f, 1.0f, r_ssaoBentStrength.GetFloat() ) : 0.0f;
				memcpy( parms.modelViewMatrix, ictx.viewDef->worldSpace.modelViewMatrix,
				        sizeof( parms.modelViewMatrix ) );
			}
		}
	}
}

static bool RB_RHI_FillContactShadowParms( rhi::RenderParams &parms, const drawInteraction_t *din, bool &rtSun ) {
	// no contact term in an xray subview (#45): the classic path has none, and the RT variant traces the full scene,
	// whose hidden bodies enclose the skeletons the x-ray view shows
	if ( ictx.viewDef != NULL && ictx.viewDef->isXraySubview ) {
		return false;
	}
	// r_rtShadowNearStart 2: a draw that reads a mask made THIS frame (mode 5) gets no contact term. That mask's ray
	// started 0.05 units off the surface - where the contact ray starts - and already holds every close occluder a
	// contact ray toward this light would find. No screen-space march either: it would be the same repeat. A stale
	// mask (mode 6) and the per-draw hard ray (mode 4) keep their contact ray: those still start r_rtSunShadowOffset out.
	if ( parms.shadowParms[0] == 5.0f && RB_RHI_RtShadowNearStart() >= 2 ) {
		return false;
	}
	// DUDE RT contact shadows (r_rtContactShadows, docs/contact-shadows.md): the same contact term, but the occluder is
	// found by one short ray query through the scene TLAS (interaction.frag rtContactShadowTerm) instead of the depth
	// march - so it needs the ray-query interaction variant and a live scene, i.e. RTX on. contactParms.x = -1 selects
	// it; .y = ray length, .z = tan of the softness cone, .w = strength. Every shadow mode gets it, the hard ray (mode 4)
	// included: until 2026-11-19 mode 4 was left out on the grounds that its ray sees every occluder the short one could,
	// but that ray starts r_rtSunShadowOffset (1 unit) off the surface and misses exactly the close occluders this term
	// is for (the nose over the lip, a jaw near a neck) - so with Soften RT Shadows off the contact shadows vanished
	// instead of staying. Takes precedence over the screen-space march on these draws.
	if ( r_rtContactShadows.GetBool() && !din->ambientLight && ictx.interactionRtProg != 0
	     && rhi::GetActiveBackendType() == rhi::BT_VULKAN && R_BackendSupportsEnhancements() ) {
		const unsigned long long tlas = ictx.r->GetTlasAddress();
		if ( tlas != 0 ) {
			parms.contactParms[0] = -1.0f;
			parms.contactParms[1] = r_rtContactShadowLength.GetFloat();
			// tan of the cone half-angle the quad's four rays spread over (the soft edge)
			parms.contactParms[2] = idMath::Tan( DEG2RAD( idMath::ClampFloat( 0.0f, 45.0f, r_rtContactShadowSoftness.GetFloat() ) ) );
			parms.contactParms[3] = idMath::ClampFloat( 0.0f, 1.0f, r_rtContactShadowStrength.GetFloat() );
			// rays per pixel over the cone and the frame phase of the quad's turn (rtContactOcclusion). contactParms2.xy
			// are the screen-space march's softness / graze bias, unused on an RT contact draw
			parms.contactParms2[0] = (float)idMath::ClampInt( 1, 8, r_rtContactShadowRays.GetInteger() );
			parms.contactParms2[1] = RB_RHI_QuadTurnPhase();
			// the same distance fade as the screen-space march (issue #25): the quad's four ray directions are
			// screen-locked too, so far terrain crawls under them as the view moves
			parms.contactParms2[2] = idMath::ClampFloat( 0.0f, 8192.0f, r_contactShadowMaxDist.GetFloat() );
			if ( !rtSun ) {
				// a shadow-map / mask / unshadowed draw: hand it the TLAS and the ray-origin normal offset (the
				// RT shadow modes fill the same lanes), and bind the ray-query variant, whose map paths are unchanged
				RB_RHI_PackAddr( &parms.rtParms[0], tlas );	// bit-cast, NOT a value cast
				parms.rtParms[2] = r_rtSunShadowOffset.GetFloat();
				parms.rtParms[3] = 100000.0f;
				rtSun = true;
			}
			return false;		// no captured depth to bind: the screen-space march is off on this draw
		}
	}
	// DUDE screen-space contact shadows (docs/contact-shadows.md). interaction.frag's
	// contactShadowTerm marches the captured scene depth (_currentDepth, unit 16 - already
	// sampleable, SSAO consumed it earlier this frame) from the fragment toward the light and
	// darkens where a nearer occluder is found, grounding small geometry the shadow map misses.
	// Opt-in, non-ambient (direct-light) draws only, raster tiers (Ultra Nightmare uses
	// r_rtAllLights). Fills the view-space march transforms (model->view, view->clip), the depth
	// linearisation pair, the depth-texel scale and the view-Y sign, mirroring the SSR conventions.
	// r_rtAllLights (Ultra Nightmare) traces a real hard ray per light through interaction_rt.frag,
	// which strictly supersedes this screen-space approximation - so skip contact shadows wholesale
	// whenever it is on (a true no-op, not just redundant), regardless of preset.
	bool contactShadows = false;
	if ( r_contactShadows.GetBool() && !r_rtAllLights.GetBool()
	     && !din->ambientLight && R_BackendSupportsEnhancements() ) {
		idImage *cd = globalImages->currentDepthImage;
		const bool vkModeCS = ( rhi::GetActiveBackendType() == rhi::BT_VULKAN );
		const bool depthReady = cd && cd->uploadWidth > 0 && cd->uploadHeight > 0
			&& ( vkModeCS ? ( cd->rhiCaptured && cd->rhiHandle != 0 ) : true );
		if ( depthReady ) {
			contactShadows = true;
			const int steps = idMath::ClampInt( 2, 32, r_contactShadowSteps.GetInteger() );
			parms.contactParms[0] = (float)steps;
			parms.contactParms[1] = r_contactShadowLength.GetFloat();
			parms.contactParms[2] = r_contactShadowThickness.GetFloat();
			parms.contactParms[3] = idMath::ClampFloat( 0.0f, 1.0f, r_contactShadowStrength.GetFloat() );
			parms.contactParms2[0] = idMath::Tan( DEG2RAD( idMath::ClampFloat( 0.0f, 45.0f, r_contactShadowSoftness.GetFloat() ) ) );
			parms.contactParms2[1] = idMath::ClampFloat( 0.0f, 16.0f, r_contactShadowGrazeBias.GetFloat() );	// grazing-angle start push (issue #25)
			parms.contactParms2[2] = idMath::ClampFloat( 0.0f, 8192.0f, r_contactShadowMaxDist.GetFloat() );	// distance fade for far terrain (issue #25)
			// view-space march transforms: this surface's model->view and the view's view->clip
			memcpy( parms.modelViewMatrix, din->surf->space->modelViewMatrix, sizeof( parms.modelViewMatrix ) );
			memcpy( parms.projectionMatrix, ictx.viewDef->projectionMatrix, sizeof( parms.projectionMatrix ) );
			rhi::FillDepthParms( parms, ictx.viewDef->projectionMatrix );	// window depth -> view z (cinematics cram the near plane)
			// map a march point's view-[0,1] uv into the depth texture's texel space: the GL capture
			// is power-of-two padded, the VK capture is native (ratio ~1). fullView / uploadSize.
			const int fullW = ictx.viewDef->viewport.x2 - ictx.viewDef->viewport.x1 + 1;
			const int fullH = ictx.viewDef->viewport.y2 - ictx.viewDef->viewport.y1 + 1;
			parms.depthTexRecip[0] = (float)fullW / (float)cd->uploadWidth;
			parms.depthTexRecip[1] = (float)fullH / (float)cd->uploadHeight;
			parms.windowCoord[2] = vkModeCS ? -1.0f : 1.0f;	// view-Y sign for the top-down VK depth buffer (deviceRow)
		}
	}
	return contactShadows;
}

// The baked occlusion map a draw surface carries, or NULL (docs/occlusion-maps.md). Shared by the forward
// interaction fill below and the ReSTIR DI albedo prepass (which stores it in the material attachment).
static idImage *RB_RHI_SurfaceOcclusionImage( const drawSurf_t *surf ) {
	idImage *occlusionImage = NULL;
	if ( r_occlusionMaps.GetBool() && R_BackendSupportsEnhancements() && surf->material ) {
		const idMaterial *mat = surf->material;
		// Eyewear (glasses / goggles / visors / Swann's frame) is DISREGARDED by the AO system
		// (docs/occlusion-maps.md): the bake neither occludes with it nor bakes a map for it, and
		// here the renderer refuses to apply ANY occlusion map to it. This makes the fix immune to
		// stale baked maps still sitting in z_baked_ao.pk4 / the savepath from an earlier bake -
		// the opaque lens/frame reach the DI G-buffer, so without this an old dark map would keep
		// darkening the glasses under the ReSTIR DI apply even after a corrected re-bake.
		if ( AO_SurfaceIsEyewear( mat ) ) {
			return NULL;
		}
		const shaderStage_t *ocl = mat->GetOcclusionStage();
		if ( ocl && ocl->texture.image ) {
			// explicit occlusionmap stage (modpack-authored) always wins
			const float *regs = surf->shaderRegisters;
			if ( !regs || regs[ocl->conditionRegister] != 0.0f ) {
				occlusionImage = ocl->texture.image;
			}
		} else {
			// no explicit stage: auto-load a baked map from generated/aomaps, but only for
			// model-entity surfaces (props/NPCs) -- never the static world BSP, matching the
			// "give kick to objects, not map geometry" intent (docs/occlusion-maps.md). This
			// also contains the material-name keying's blast radius to non-world surfaces.
			const idRenderEntityLocal *redef = surf->space ? surf->space->entityDef : NULL;
			const bool worldSurf = redef && redef->parms.hModel
			    && redef->parms.hModel->IsStaticWorldModel();
			if ( redef && !worldSurf ) {
				// redef->dynamicModel is this frame's instantiated snapshot for MD5/dynamic
				// entities (NULL for static models); the resolver needs it to enumerate the
				// surfaces the base MD5 model doesn't expose.
				occlusionImage = RB_RHI_SurfaceOcclusion( redef->parms.hModel, redef->dynamicModel,
				                                          mat, redef->parms.customSkin,
				                                          redef->parms.customShader );
			}
		}
	}
	return occlusionImage;
}

// The material's Phase D ORM / RMAO sidecar (R_PbrTextureMap) when r_pbrTextureMaps allows it on this
// backend, else NULL. It rides unit 10 in place of the occlusion map: its AO channel IS the surface's
// occlusion, and u_ormParms.x tells the shaders which channel order to read (renderparms.glsl).
static idImage *RB_RHI_SurfacePbrMap( const idMaterial *mat, int &layout ) {
	layout = PBR_MAP_NONE;
	if ( !mat || !r_pbrTextureMaps.GetBool() || !R_BackendSupportsEnhancements() ) {
		return NULL;
	}
	return R_PbrTextureMap( mat, layout );
}

// Each AO source's strength on the ambient term: the AO channel of a PBR sidecar texture (r_occlusionTextureScale) or
// a model's own baked map / an authored occlusionmap stage (r_occlusionMapScale). r_occlusionMapDirect is common to both.
static float RB_RHI_OcclusionSourceScale( bool textureAo ) {
	return idMath::ClampFloat( 0.0f, 1.0f, textureAo ? r_occlusionTextureScale.GetFloat() : r_occlusionMapScale.GetFloat() );
}

// u_occlusionParms for a draw that has an occlusion source on unit 10 (a plain AO map, textureAo false, or a sidecar's
// AO channel, textureAo true)
static void RB_RHI_SetOcclusionStrength( rhi::RenderParams &parms, bool ambientPass, bool textureAo ) {
	const float scale = RB_RHI_OcclusionSourceScale( textureAo );
	parms.occlusionParms[0] = 1.0f;
	parms.occlusionParms[1] = scale;	// ambient-term strength (ambientlight.frag reads .y)
	// direct-diffuse strength (interaction.frag reads .z); left 0 on the ambient pass
	parms.occlusionParms[2] = ambientPass ? 0.0f
		: scale * idMath::ClampFloat( 0.0f, 1.0f, r_occlusionMapDirect.GetFloat() );
}

// A model's own baked occlusion map, used for AO in place of its PBR sidecar's AO channel; NULL = none (the sidecar's
// AO stands). A sidecar belongs to a TEXTURE: on a model, its AO is the baker's map copied in, AVERAGED over every
// mesh that shares the texture (the Quake 4 marine body is on five), or flat white where the extractor refused the copy
// (a texture laid out differently per model); the engine's own map (generated/aomaps) is exact per mesh. Off the static
// world only: the parallax march never runs there (RB_RHI_ParallaxSource), so unit 11 is free to carry the sidecar
// for its roughness / metalness while the baked map takes unit 10 (u_ormParms.y = 2, renderparms.glsl).
static idImage *RB_RHI_ModelAoOverSidecar( const drawSurf_t *surf ) {
	if ( !r_pbrModelBakedAO.GetBool() ) {
		return NULL;
	}
	const idRenderEntityLocal *redef = surf->space ? surf->space->entityDef : NULL;
	if ( !redef || !redef->parms.hModel || redef->parms.hModel->IsStaticWorldModel() ) {
		return NULL;
	}
	return RB_RHI_SurfaceOcclusionImage( surf );
}

// Is this surface off the static world (a model: md5, LWO / ASE prop, moving entity)?
static bool RB_RHI_SurfIsModel( const drawSurf_t *surf ) {
	const idRenderEntityLocal *redef = surf->space ? surf->space->entityDef : NULL;
	return redef && redef->parms.hModel && !redef->parms.hModel->IsStaticWorldModel();
}

// sidecarOnUnit11: set when the sidecar moves to unit 11 (u_ormParms.y = 2); the caller binds it there.
// aoFromModelMap: the AO comes from a model's own baked map (not a sidecar's AO channel, not the world). Such a map was
// traced against the model's real geometry, so it keeps the plain AO share: AO micro-shadows (r_aoMicroShadows), which
// help the world's tile grooves, would let the light's open cone erase most of it (r_aoMicroShadows doc, ssao-gtao.md 7c).
static idImage *RB_RHI_FillOcclusionParms( rhi::RenderParams &parms, const drawInteraction_t *din,
                                           idImage *&sidecarOnUnit11, bool &aoFromModelMap ) {
	sidecarOnUnit11 = NULL;
	aoFromModelMap = false;
	// DUDE Phase D PBR sidecar (docs/pbr-materials.md sec. 7): a <diffuse>_orm / _rmao texture
	// overrides the table metalness/roughness per texel (interaction.frag, r_pbr path) and its AO
	// channel replaces every other occlusion source for this surface (under r_occlusionMaps) -
	// except a model's own baked map, which is exact per mesh (RB_RHI_ModelAoOverSidecar).
	if ( r_pbr.GetBool() || r_occlusionMaps.GetBool() ) {
		int layout;
		idImage *pbrMap = RB_RHI_SurfacePbrMap( din->surf->material, layout );
		if ( pbrMap ) {
			parms.ormParms[0] = (float)layout;
			parms.ormParms[1] = 1.0f;	// override metalness/roughness (read only on the r_pbr branch)
			RB_RHI_FillOrmAdjust( parms, pbrMap );
			if ( r_occlusionMaps.GetBool() ) {
				idImage *modelAo = RB_RHI_ModelAoOverSidecar( din->surf );
				RB_RHI_SetOcclusionStrength( parms, din->ambientLight, modelAo == NULL );
				if ( modelAo ) {
					parms.ormParms[1] = 2.0f;	// AO = the plain map on unit 10, roughness / metalness = unit 11
					sidecarOnUnit11 = pbrMap;
					aoFromModelMap = true;
					return modelAo;
				}
			}
			return pbrMap;
		}
	}
	// DUDE material AO map (docs/occlusion-maps.md). A per-surface baked occlusion texture
	// (the material's `occlusionmap` stage) darkens the ambient term, and -- scaled by
	// r_occlusionMapDirect -- the direct-light diffuse, reusing the SSAO application path in
	// ambientlight.frag / interaction.frag. Independent of SSAO (works with it off). Bound on
	// unit 10 below; u_occlusionParms = (enable, ambient strength, direct strength, unused).
	// GetOcclusionStage() is NULL on every stock material, so this stays inert on the base game.
	idImage *occlusionImage = RB_RHI_SurfaceOcclusionImage( din->surf );
	if ( occlusionImage ) {
		RB_RHI_SetOcclusionStrength( parms, din->ambientLight, false );
		aoFromModelMap = RB_RHI_SurfIsModel( din->surf );	// an authored occlusionmap on the world stays eligible
	}
	return occlusionImage;
}

// Baked sidecar depth (R_PbrSidecarHeightDepth) -> march depth per unit of r_parallaxScale. The baked depth is the
// normal map's true relief, and shown as is it marched ~8x deeper than the runtime field at the same slider value: far
// too deep for POM, which has no texels for a recess's walls and stretches one across them ("way too warped", user
// A/B at 0.1, ORM on vs off). So the slider means the same for both sources: a sidecar of the MEDIAN world depth
// (0.062 on mars_city1's 259 world textures) marches exactly as deep as the runtime field of a material without a
// heightmap() (parallaxScale 5 * 0.015 per slider unit); the bake keeps the depths RELATIVE between textures.
static const float PARALLAX_SIDECAR_DEPTH_GAIN = ( 5.0f * 0.015f ) / 0.062f;

/*
==================
RB_RHI_ParallaxSource

DUDE parallax occlusion mapping (docs/parallax.md): the height field to march for this surface, shared by the forward
interaction pass and the G-buffer (which the Path Tracing tier lights from) so both shift the surface identically.
Opaque static-world surfaces only: POM assumes a locally flat surface with a uniform tangent basis, which holds for
walls and floors but not props or characters (the tessellation feature's job), and on alpha-tested surfaces the march
swims across the holes.

Two sources, best first:
  - the surface's ORM / RMAO sidecar, when its ALPHA carries a height field (tools/pbr_extract_maps.py bakes one from
    the full-resolution normal map; modders may paint their own). Read in the DIFFUSE stage's texture space, where the
    sidecar lives: parallaxParms2.y = 1 tells the shaders to march there and carry the offset over to the other
    stages. Its depth is the baked one (a .cfg under pbr/height) when listed, else the runtime field's.
  - the material's runtime field (shaderStageExtra_t::parallaxImage, R channel, bump texture space), resolved at
    parse time when r_parallax was on.
The march keeps one height level on the polygon (parallaxParms2.z): for a sidecar the level most of its height sits at
(imageAlphaStats_t::plane, the main face - a wall panel's front stays put and only its vents and bolts move), for the
runtime field mid-height 0.5. Anchoring a sidecar at 0.5 slid a panel whose face sits at 0.85 a third of the depth with
the view, tearing the texture where two walls meet.
Fills parallaxParms and parallaxParms2.yz, returns the image for unit 11 (NULL = off, parallaxParms.x = 0).
==================
*/
static idImage *RB_RHI_ParallaxSource( rhi::RenderParams &parms, const idMaterial *material, const viewEntity_t *space ) {
	parms.parallaxParms[0] = 0.0f;
	parms.parallaxParms2[1] = 0.0f;
	parms.parallaxParms2[2] = 0.5f;
	if ( !r_parallax.GetBool() || !R_BackendSupportsEnhancements() || material == NULL || material->Coverage() != MC_OPAQUE ) {
		return NULL;
	}
	const idRenderEntityLocal *redef = space ? space->entityDef : NULL;
	if ( !redef || !redef->parms.hModel || !redef->parms.hModel->IsStaticWorldModel() ) {
		return NULL;
	}
	const shaderStage_t *px = material->GetParallaxStage();
	const shaderStageExtra_t &pxExtra = material->GetStageExtra( px );
	idImage *height = px ? pxExtra.parallaxImage : NULL;
	// The material's parallaxScale is the heightmap() bake magnitude (~3..10, else 5); convert to a UV displacement
	// depth. Doom 3's height maps are low-contrast (authored only to derive normals), so the per-unit factor is
	// generous to make the relief read; r_parallaxScale is the artist master knob on top.
	float depth = ( height ? pxExtra.parallaxScale : 5.0f ) * r_parallaxScale.GetFloat() * 0.015f;

	int layout;
	idImage *sidecar = RB_RHI_SurfacePbrMap( material, layout );
	if ( sidecar ) {
		if ( !RB_RHI_ImageLoaded( sidecar ) ) {
			// sidecars load on first bind; whether the alpha carries a height is known once loaded. The caller binds
			// unit 11 again with the source returned below.
			RB_RHI_BindUnit( 11, sidecar );
		}
		if ( sidecar->alphaStats.varies ) {
			height = sidecar;
			parms.parallaxParms2[2] = sidecar->alphaStats.plane / 255.0f;
			const float baked = R_PbrSidecarHeightDepth( sidecar );
			if ( baked > 0.0f ) {
				depth = baked * r_parallaxScale.GetFloat() * PARALLAX_SIDECAR_DEPTH_GAIN;
			}
			parms.parallaxParms2[1] = 1.0f;
		}
	}
	if ( height == NULL ) {
		return NULL;
	}
	parms.parallaxParms[0] = 1.0f;
	parms.parallaxParms[1] = idMath::ClampFloat( 0.0f, 0.3f, depth );
	parms.parallaxParms[2] = (float)r_parallaxMinSteps.GetInteger();
	parms.parallaxParms[3] = (float)r_parallaxMaxSteps.GetInteger();
	parms.parallaxParms2[3] = idMath::Sin( DEG2RAD( idMath::ClampFloat( 6.0f, 45.0f, r_parallaxMinAngle.GetFloat() ) ) );
	return height;
}

static idImage *RB_RHI_FillParallaxParms( rhi::RenderParams &parms, const drawInteraction_t *din ) {
	// the interaction and ambient passes: RB_RHI_ParallaxSource, plus (direct lights only) the self-shadow march toward
	// this light. The ambient pass marches the same offset so it reads the relief where the direct lights do
	// (docs/parallax.md "Pass parity"); an ambient draw the RT GI replaces (parms.color[0] = 1: draws nothing) skips it.
	parms.parallaxParms2[0] = 0.0f;
	if ( din->ambientLight && parms.color[0] == 1.0f ) {
		parms.parallaxParms[0] = 0.0f;
		parms.parallaxParms2[1] = 0.0f;
		return NULL;
	}
	idImage *height = RB_RHI_ParallaxSource( parms, din->surf->material, din->surf->space );
	if ( height && !din->ambientLight ) {
		parms.parallaxParms2[0] = idMath::ClampFloat( 0.0f, 1.0f, r_parallaxShadow.GetFloat() );
	}
	return height;
}

/*
===================
RB_RHI_StageParallax

The generic stage pass (RB_RHI_RenderShaderPasses): a material's ambient / emissive stages - a light panel's glow, a
screen's add layer - draw over the lit surface, so they must sample where the lit passes shifted it, or the glow sits
on the flat texture and drifts off the relief as the view moves (docs/parallax.md "Pass parity"). Same source and
parms as the lit passes (RB_RHI_ParallaxSource); generic_parallax carries the offset from the height's texture space
into the stage's own, whatever its texture matrix.
===================
*/
static void RB_RHI_DiffuseStageMatrix( const idMaterial *shader, const float *regs, rhi::RenderParams &parms );

bool RB_RHI_StageParallax( const drawSurf_t *surf, const viewDef_t *viewDef, rhi::RenderParams &parms,
                           rhi::ImageHandle &vkHeight ) {
	vkHeight = 0;
	idImage *height = RB_RHI_ParallaxSource( parms, surf->material, surf->space );
	if ( height == NULL ) {
		return false;
	}
	idVec3 localView;
	R_GlobalPointToLocal( surf->space->modelMatrix, viewDef->renderView.vieworg, localView );
	memcpy( parms.localViewOrigin, localView.ToFloatPtr(), sizeof( float ) * 3 );
	parms.localViewOrigin[3] = 1.0f;
	// the height's texture space into u_bumpMatrix (generic.vert builds var_TexBump from it): a sidecar height lives in
	// the diffuse stage's UV, the runtime field in the bump stage's
	if ( parms.parallaxParms2[1] > 0.5f ) {
		rhi::RenderParams diffuseSpace;
		memset( &diffuseSpace, 0, sizeof( diffuseSpace ) );
		RB_RHI_DiffuseStageMatrix( surf->material, surf->shaderRegisters, diffuseSpace );
		memcpy( parms.bumpMatrixS, diffuseSpace.diffuseMatrixS, sizeof( parms.bumpMatrixS ) );
		memcpy( parms.bumpMatrixT, diffuseSpace.diffuseMatrixT, sizeof( parms.bumpMatrixT ) );
	} else {
		memset( parms.bumpMatrixS, 0, sizeof( parms.bumpMatrixS ) );
		memset( parms.bumpMatrixT, 0, sizeof( parms.bumpMatrixT ) );
		RB_RHI_TessBumpForZfill( surf, parms );		// the bump stage's matrix (identity without one)
	}
	RB_RHI_BindUnit( 11, height );		// GL3: bound here; Vulkan: recorded for DrawArgs::parallax
	if ( rhi::GetActiveBackendType() == rhi::BT_VULKAN ) {
		vkHeight = rhiVkUnits[11];
	}
	return true;
}

/*
===================
RB_RHI_AmbientFloorSource

r_rtgiAmbient 1/3 (the FLOOR): the ray-traced lighting the ambient lights are measured against this view, as an
albedo-free irradiance-like buffer the ambient draw samples at its pixel. At the Path Tracing tier (ReSTIR DI lighting
the scene, the bounce folded into its gather) it is the DI buffer - direct + the one bounce, demodulated, already at scene scale;
otherwise the RTGI gather (the bounce alone), which RB_RHI_RtgiApply scales by r_rtgiIntensity. Both sit in a shader-
read layout for the open HDR scene pass (their applies sample them there too). 0 = none this view. VK only.
===================
*/
static rhi::ImageHandle RB_RHI_AmbientFloorSource( rhi::RHI *r, float &scale, bool &linear ) {
	scale = 1.0f;
	linear = false;
	if ( r == NULL || rhi::GetActiveBackendType() != rhi::BT_VULKAN ) {
		return 0;
	}
	if ( rhiReStirDIApplyThisView && rhiReStirDIRanThisView && rhiReStirDIRT != 0 ) {
		// R2: ReLAX's non-SH output and the raw gather are LINEAR (as RB_RHI_ReStirDIApply decodes it); ReLAX's SH0 is YCoCg
		linear = !rhiReStirDIDenoisedThisView || !rhiReStirDIShThisView;
		return ( rhiReStirDIDenoisedThisView && r->GetRtgiOutputImage() != 0 ) ? r->GetRtgiOutputImage()
			: r->GetRenderTargetImage( rhiReStirDIRT );
	}
	if ( rhiRtgiRanThisView && rhiRtgiRayRT != 0 ) {
		scale = idMath::ClampFloat( 0.0f, 8.0f, r_rtgiIntensity.GetFloat() );
		return rhiRtgiDenoisedThisView ? r->GetRtgiOutputImage() : r->GetRenderTargetImage( rhiRtgiRayRT );
	}
	return 0;
}

// DUDE lit smoke: the DI buffer only - the RTGI-only buffer of the other RT tiers holds the bounce without the direct
// light (that one is drawn forward there), so smoke would read as lit by the bounce alone
rhi::ImageHandle RB_RHI_SmokeLightSource( rhi::RHI *r, float &scale, bool &linear ) {
	scale = 1.0f;
	linear = false;
	if ( !( rhiReStirDIApplyThisView && rhiReStirDIRanThisView && rhiReStirDIRT != 0 ) ) {
		return 0;
	}
	return RB_RHI_AmbientFloorSource( r, scale, linear );
}

static void RB_RHI_DrawInteraction( const drawInteraction_t *din ) {
	// ReSTIR DI Stage D: an opaque WORLD surface under a DI-covered light is lit by the deferred DI apply, not here.
	// Everything the G-buffer cannot describe stays forward: the depth-hacked view weapon / models, translucent
	// interactions (depth-LESS), the blood-film draws and ambient lights (never in the scene-light buffer).
	if ( ictx.lightDiCovered && !din->ambientLight && rhiFilmDraw == NULL && ictx.depthFuncBits == GLS_DEPTHFUNC_EQUAL
	     && !din->surf->space->weaponDepthHack && din->surf->space->modelDepthHack == 0.0f ) {
		return;
	}
	// r_rtShadowDebug 2 / 3 / 4: every direct light draws one isolated term (interaction.frag, u_aoParms.z = 1 shadow,
	// 2 contact, 3 mode colour); ambient lights have no shadow term and would only wash the picture out
	const int rtShadowDbgView = r_rtShadowDebug.GetInteger() - 1;
	if ( rtShadowDbgView > 0 && din->ambientLight ) {
		return;
	}
	rhi::RenderParams parms;
	memset( &parms, 0, sizeof( parms ) );
	memcpy( parms.mvpMatrix, ictx.mvp, sizeof( parms.mvpMatrix ) );
	// GPU-skin weld decouple: this surface's gpuSkinVB normal is seam-welded (crack-free PN), so the lit
	// vertex shader rebuilds the un-welded normal from the tangents for shading (no hard-edge cut). Set per
	// surface regardless of whether THIS draw tessellates -- the normal is welded whenever tessellation is
	// enabled globally, including on surfaces that end up flat.
	parms.tessParms2[0] = ( din->surf->geo && din->surf->geo->gpuSkinWeldApplied ) ? 1.0f : 0.0f;
	bool rtSun = false;			// mode-4 draw -> bind the ray-query interaction variant
	bool blurMask = false;		// mode-5 draw -> this light's blurred ray mask on unit 13

	memcpy( parms.localLightOrigin, din->localLightOrigin.ToFloatPtr(), 16 );
	memcpy( parms.localViewOrigin, din->localViewOrigin.ToFloatPtr(), 16 );
	memcpy( parms.lightProjectionS, din->lightProjection[0].ToFloatPtr(), 16 );
	memcpy( parms.lightProjectionT, din->lightProjection[1].ToFloatPtr(), 16 );
	memcpy( parms.lightProjectionQ, din->lightProjection[2].ToFloatPtr(), 16 );
	memcpy( parms.lightFalloffS, din->lightProjection[3].ToFloatPtr(), 16 );
	memcpy( parms.bumpMatrixS, din->bumpMatrix[0].ToFloatPtr(), 16 );
	memcpy( parms.bumpMatrixT, din->bumpMatrix[1].ToFloatPtr(), 16 );
	memcpy( parms.diffuseMatrixS, din->diffuseMatrix[0].ToFloatPtr(), 16 );
	memcpy( parms.diffuseMatrixT, din->diffuseMatrix[1].ToFloatPtr(), 16 );
	memcpy( parms.specularMatrixS, din->specularMatrix[0].ToFloatPtr(), 16 );
	memcpy( parms.specularMatrixT, din->specularMatrix[1].ToFloatPtr(), 16 );

	switch ( din->vertexColor ) {
	case SVC_IGNORE:
		parms.vertexColorAdd[0] = parms.vertexColorAdd[1] = parms.vertexColorAdd[2] = parms.vertexColorAdd[3] = 1.0f;
		break;
	case SVC_MODULATE:
		parms.vertexColorModulate[0] = parms.vertexColorModulate[1] = parms.vertexColorModulate[2] = parms.vertexColorModulate[3] = 1.0f;
		break;
	case SVC_INVERSE_MODULATE:
		parms.vertexColorModulate[0] = parms.vertexColorModulate[1] = parms.vertexColorModulate[2] = parms.vertexColorModulate[3] = -1.0f;
		parms.vertexColorAdd[0] = parms.vertexColorAdd[1] = parms.vertexColorAdd[2] = parms.vertexColorAdd[3] = 1.0f;
		break;
	}

	// r_whiteWorld 2 (clay): the light+material colour is baked into din->diffuseColor, so
	// force the modifier white to strip both — the surface then reads only occlusion/relief
	// (SSAO + POM self-shadow) in grey, with no coloured-light tint. Metalness is zeroed below.
	const bool clayWorld = r_whiteWorld.GetInteger() >= 2;
	if ( clayWorld ) {
		parms.diffuseModifier[0] = parms.diffuseModifier[1] = parms.diffuseModifier[2] = parms.diffuseModifier[3] = 1.0f;
		parms.specularModifier[0] = parms.specularModifier[1] = parms.specularModifier[2] = parms.specularModifier[3] = 1.0f;
	} else {
		memcpy( parms.diffuseModifier, din->diffuseColor.ToFloatPtr(), 16 );
		memcpy( parms.specularModifier, din->specularColor.ToFloatPtr(), 16 );
	}
	// PBR editor copy / paste mode: the copied texture's surfaces show green under every light (ambient ones too), and
	// every other texture whose saved edit has exactly the copied values orange - what a paste did, at a glance
	if ( rPbrHighlightImg != NULL ) {
		int hlLayout;
		const idImage *hlSidecar = RB_RHI_SurfacePbrMap( din->surf->material, hlLayout );
		const float *hlTint = NULL;
		static const float hlGreen[3] = { 0.25f, 1.6f, 0.25f };
		static const float hlOrange[3] = { 1.7f, 0.75f, 0.12f };
		if ( hlSidecar == rPbrHighlightImg ) {
			hlTint = hlGreen;
		} else if ( hlSidecar != NULL && rPbrMatchActive ) {
			const pbrEditPending_t *pe = RB_RHI_PbrEditPendingFor( hlSidecar );
			bool same = pe != NULL;
			for ( int c = 0; c < 3 && same; c++ ) {
				for ( int k = 0; k < 3 && same; k++ ) {
					same = idMath::Fabs( pe->bcg[c][k] - rPbrMatchBcg[c][k] ) <= 0.001f;	// the file keeps 3 decimals
				}
			}
			if ( same ) {
				hlTint = hlOrange;
			}
		}
		if ( hlTint != NULL ) {
			for ( int c = 0; c < 3; c++ ) {
				parms.diffuseModifier[c] *= hlTint[c];
				parms.specularModifier[c] *= hlTint[c];
			}
		}
	}
	// DUDE: decal sheen control — both the vanilla and the GGX lobe multiply by this modifier
	float decalSheen = rhiFilmDraw ? 1.0f : R_DecalSheenScale( din->surf->material );
	if ( !rhiFilmDraw && rhiFilmSurfs.Num() > 0 && din->surf->material->GetSort() == SS_DECAL
		&& RB_RHI_SurfHasFilm( din->surf ) ) {
		decalSheen = 0.0f;		// wet blood film on: it IS this decal's highlight
	}
	if ( decalSheen != 1.0f ) {
		parms.specularModifier[0] *= decalSheen;
		parms.specularModifier[1] *= decalSheen;
		parms.specularModifier[2] *= decalSheen;
	}

	// DUDE Phase 3.5 specular tuning (interaction.frag). Defaults reproduce
	// vanilla: scale 1, shading model 0 (the N.H lookup table). Only consumed by
	// the regular interaction shader; the ambientLight shader ignores it.
	parms.specularParms[0] = r_specularScale.GetFloat();
	parms.specularParms[1] = r_specularExp.GetFloat();
	parms.specularParms[2] = (float)r_shading.GetInteger();
	// w carries the point-light cube PCF tap count (the interaction shader's cube
	// branch reads it; the free specularParms slot avoids growing u_shadowParms past 4).
	parms.specularParms[3] = (float)r_shadowMapCubePcf.GetInteger();

	// PBR (GGX) interaction path + wet-blood film — extracted to RB_RHI_FillPbrAndFilm.
	bool pbrOrganicSpecFallback = false;
	RB_RHI_FillPbrAndFilm( parms, din, clayWorld, pbrOrganicSpecFallback );

	// skin / flesh subsurface scattering — extracted to RB_RHI_FillSkinSSS.
	RB_RHI_FillSkinSSS( parms, din );

	// shadow-map / RT-shadow params (the 4-way ladder) -> RB_RHI_FillShadowParms.
	RB_RHI_FillShadowParms( parms, din, rtSun, blurMask );

	// ambientlight.vert rebuilds a tangent-to-global rotation from these
	const float *mm = din->surf->space->modelMatrix;
	for ( int row = 0; row < 3; row++ ) {
		float *dst = row == 0 ? parms.modelMatrixRow0 : ( row == 1 ? parms.modelMatrixRow1 : parms.modelMatrixRow2 );
		dst[0] = mm[row];
		dst[1] = mm[row + 4];
		dst[2] = mm[row + 8];
		dst[3] = mm[row + 12];
	}

	RB_RHI_FillSsaoParms( parms, din );

	bool contactShadows = RB_RHI_FillContactShadowParms( parms, din, rtSun );
	if ( r_rtShadowDebug.GetInteger() > 0 && !din->ambientLight ) {
		RB_RHI_RtShadowDbgCountDraw( parms, din->surf );
	}

	idImage *sidecarOnUnit11 = NULL;
	bool aoFromModelMap = false;
	idImage *occlusionImage = RB_RHI_FillOcclusionParms( parms, din, sidecarOnUnit11, aoFromModelMap );

	// RTGI reconcile (docs/rtx-rtgi.md H6c): on an AMBIENT draw with r_rtgi on, the fullscreen GI apply
	// (RB_RHI_RtgiApply) adds real bounce light, and r_rtgiAmbient picks what the ambient light still draws. u_color.x
	// (otherwise unused) tells ambientlight.frag: 0 = GI off, the vanilla ambient; 1 = REPLACE (draw nothing: modes 0
	// and 2, where the fold carries the fill through the bounce instead); 2 = FLOOR (modes 1 and 3): add only what the
	// RT lighting at the pixel falls short of this light - u_color.y = the RT buffer's scale, .z = 1 for a linear
	// buffer (else NRD YCoCg), u_screenCorrection.xy = gl_FragCoord -> view uv; the buffer rides unit 5 (the specular
	// map slot, which the ambient shader never reads). No RT buffer this view (a subview, the gather off): the floor
	// is against zero, i.e. the vanilla ambient.
	rhi::ImageHandle ambientFloorImg = 0;
	if ( din->ambientLight && r_rtgi.GetBool() ) {
		const int ambMode = r_rtgiAmbient.GetInteger();
		parms.color[0] = 1.0f;
		if ( ambMode == 1 || ambMode == 3 ) {
			bool linear = false;
			ambientFloorImg = RB_RHI_AmbientFloorSource( ictx.r, parms.color[1], linear );
			parms.color[0] = 2.0f;
			parms.color[2] = linear ? 1.0f : 0.0f;
			if ( ambientFloorImg == 0 ) {
				parms.color[1] = 0.0f;	// nothing to measure against: the full vanilla ambient
			} else if ( backEnd.viewDef != NULL ) {
				parms.screenCorrection[0] = 1.0f / (float)( backEnd.viewDef->viewport.x2 - backEnd.viewDef->viewport.x1 + 1 );
				parms.screenCorrection[1] = 1.0f / (float)( backEnd.viewDef->viewport.y2 - backEnd.viewDef->viewport.y1 + 1 );
			}
		}
	}

	idImage *parallaxImage = RB_RHI_FillParallaxParms( parms, din );
	if ( sidecarOnUnit11 && parallaxImage == NULL ) {
		parallaxImage = sidecarOnUnit11;	// a model (never marched, parallaxParms.x = 0): unit 11 carries its sidecar
	} else if ( sidecarOnUnit11 ) {
		parms.ormParms[1] = 1.0f;			// unit 11 taken after all: the sidecar's own AO, as before
		occlusionImage = sidecarOnUnit11;
		RB_RHI_SetOcclusionStrength( parms, din->ambientLight, true );
		aoFromModelMap = false;
	}

	// light-aware AO (r_aoLightAware, docs/ssao-gtao.md "Light-aware AO"): the AO share on this light fades where the light
	// reaches the occluded spot. The GTAO bent cone needs the bent normal in model space: the surface's model -> view
	// (the same matrix the contact-shadow march fills).
	if ( !din->ambientLight && R_BackendSupportsEnhancements() ) {
		parms.aoParms[0] = idMath::ClampFloat( 0.0f, 1.0f, r_aoLightAware.GetFloat() );
		// baked / sidecar AO as micro-shadows - not a model's own baked map (RB_RHI_FillOcclusionParms)
		parms.aoParms[1] = ( r_aoMicroShadows.GetBool() && !aoFromModelMap ) ? 1.0f : 0.0f;
		parms.aoParms[2] = ( rtShadowDbgView > 0 ) ? (float)rtShadowDbgView : 0.0f;	// r_rtShadowDebug view
		if ( parms.aoParms[0] > 0.0f && parms.localParam0[0] > 0.5f ) {
			memcpy( parms.modelViewMatrix, din->surf->space->modelViewMatrix, sizeof( parms.modelViewMatrix ) );
		}
	}

	// texture units exactly as RB_ARB2_DrawInteraction / the README table
	RB_RHI_BindUnit( 0, din->ambientLight ? globalImages->ambientNormalMap : globalImages->normalCubeMapImage );
	RB_RHI_BindUnit( 1, din->bumpImage );
	RB_RHI_BindUnit( 2, din->lightFalloffImage );
	RB_RHI_BindUnit( 3, din->lightImage );
	RB_RHI_BindUnit( 4, din->diffuseImage );
	RB_RHI_BindUnit( 5, pbrOrganicSpecFallback ? din->diffuseImage : din->specularImage );
	RB_RHI_BindUnit( 6, globalImages->specularTableImage );
	if ( ambientFloorImg != 0 ) {
		// r_rtgiAmbient floor: the RT lighting buffer on unit 5 in place of the specular map (the ambient shader reads
		// none). Without it the specular map stays bound - a complete descriptor the shader then never samples.
		RB_RHI_BindRTImage( ictx.r, 5, ambientFloorImg );
	}
	// unit 10: per-material baked occlusion map (u_occlusionMap). Only bound when this
	// surface has one and r_occlusionMaps is on; the shader gates on u_occlusionParms.x,
	// so other draws simply don't sample it. (Unit 9 = SSAO is bound once in DrawWorld.)
	if ( occlusionImage ) {
		RB_RHI_BindUnit( 10, occlusionImage );
	}
	// unit 11: per-material parallax height map (u_parallaxMap). Only bound when this surface
	// carries one and r_parallax is on; the shader gates on u_parallaxParms.x (docs/parallax.md).
	if ( parallaxImage ) {
		RB_RHI_BindUnit( 11, parallaxImage );
	}

	// DUDE tessellation: PN-smooth enemy/prop meshes. Both the ambient and the
	// per-light interaction pass must tessellate whenever the depth prepass did,
	// or the depth-EQUAL test drops the surface (docs/tessellation.md). The
	// interaction and ambientlight shaders both carry a tess variant.
	bool tess = RB_RHI_TessellateSurf( din->surf, false );
	// r_rtShadowOutsideHits on the hard per-draw RT ray (interaction.frag, u_contactParms2.w = the inside-hit skip distance,
	// 0 = the fast all-opaque ray): only a tessellated surface needs it - its smoothed, displaced shape differs from
	// the coarse posed mesh in the ray-traced scene, so the ray's start can sit inside that copy and meet its inside
	// faces first (black patches under r_rtAllLights). World and props keep the fastest traversal.
	parms.contactParms2[3] = ( tess && r_rtShadowOutsideHits.GetBool() ) ? Max( r_rtShadowInsideSkip.GetFloat(), 0.0f ) : 0.0f;
	// Roadmap B: if this classifier-approved surface was deform-once dispatched, draw its pre-deformed
	// expanded buffer (rebinds vb/ib/count, clears tess) instead of fixed-function tessellating.
	rhi::BufferHandle dvb = ictx.vb, dib = ictx.ib;
	int dVertOfs = ictx.vertOfs, dIdxOfs = ictx.idxOfs;
	int idxCount = din->surf->geo->numIndexes;
	RB_RHI_ApplyDeform( din->surf->geo, dvb, dVertOfs, dib, dIdxOfs, idxCount, tess );
	if ( tess ) {
		RB_RHI_SetTessParms( parms );
	}

	// issue #27: a ray from the view weapon must not see the first-person body (RT_MASK_VIEW_HIDDEN) -
	// the gun sits inside it. Signalled by the sign of the ray length (rtParms.w, always 100000 on the
	// ray branches above); interaction.frag traces abs() of it and drops the bit when it is negative.
	if ( rtSun && din->surf->space->weaponDepthHack ) {
		parms.rtParms[3] = -fabsf( parms.rtParms[3] );
	}

	rhi::BufferHandle ub;
	int uniOfs = ictx.r->AllocUniforms( &parms, sizeof( parms ), &ub );

	rhi::PipelineDesc pd;
	pd.stateBits = GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE | GLS_DEPTHMASK | ictx.depthFuncBits;
	pd.shader = din->ambientLight ? ictx.ambientProg : ( rtSun ? ictx.interactionRtProg : ictx.interactionProg );
	pd.vertexLayout = rhi::VL_DRAWVERT;
	pd.cullType = RB_RHI_CullFor( ictx.viewDef, CT_FRONT_SIDED );
	pd.stencilState = ictx.stencilState;
	pd.tessellate = tess;
	RB_RHI_BindTessHeight( din->surf, tess );	// DUDE: unit 15 signed height (docs/tessellation.md)
	ictx.r->BindPipeline( pd );

	rhi::DrawArgs da;
	memset( &da, 0, sizeof( da ) );
	da.vertexBuffer = dvb;
	da.vertexOffset = dVertOfs;
	da.indexBuffer = dib;
	da.firstIndex = dIdxOfs / (int)sizeof( glIndex_t );
	da.indexCount = idxCount;
	da.uniformBuffer = ub;
	da.uniformOffset = uniOfs;
	da.uniformSize = sizeof( parms );
	RB_RHI_VkTextures( da );		// VK: units 0-6 recorded by the binds above
	if ( ictx.lightShadowMapped && !din->ambientLight ) {
		da.textures[7] = ictx.shadowImage;	// 2D depth map for u_shadowMap (unit 7)
	} else if ( ictx.lightShadowCube && !din->ambientLight ) {
		da.shadowCube = ictx.shadowCubeImage;	// cube depth map for u_shadowCube (unit 8)
		if ( ictx.lightHasDynamicLayer && ictx.shadowCubeDynImage ) {
			da.shadowCubeDyn = ictx.shadowCubeDynImage;	// movers' cube for u_shadowCubeDyn (unit 12)
		}
	}
	if ( blurMask ) {
		da.shadowMask = ictx.shadowMaskImage;	// blurred RT shadow mask for u_shadowMask (unit 13)
	}
	da.decalMask = rhiDecalMaskImage;			// decal metal retention for u_decalMask (unit 14); VK only, GL3 raw-binds it
	if ( contactShadows && rhi::GetActiveBackendType() == rhi::BT_VULKAN ) {
		da.contactDepth = globalImages->currentDepthImage->rhiHandle;	// captured scene depth for u_contactDepth (unit 16); GL3 raw-binds it loop-global
	}
	ictx.r->Draw( da );

	backEnd.pc.c_drawElements++;
	backEnd.pc.c_drawIndexes += din->surf->geo->numIndexes;
}

/*
===================
RB_RHI_CreateDrawInteractions

Mirrors RB_ARB2_CreateDrawInteractions: state is constant over the chain,
the idTech4 stage decomposition runs unchanged.
===================
*/
static void RB_RHI_CreateDrawInteractions( const drawSurf_t *surf ) {
	for ( ; surf; surf = surf->nextOnLight ) {
		if ( !surf->geo || ( !surf->geo->ambientCache && !surf->geo->gpuSkinVB ) ) {
			continue;
		}
		RB_RHI_SpaceMvp( ictx.viewDef, surf->space, ictx.mvp );
		RB_RHI_StreamAmbient( ictx.r, surf->geo, ictx.vb, ictx.vertOfs, ictx.ib, ictx.idxOfs );

		// stage decomposition + register evaluation + depth-range hacks;
		// calls RB_RHI_DrawInteraction 1..n times
		RB_CreateSingleDrawInteractions( surf, RB_RHI_DrawInteraction );
	}
}

/*
===================
RB_RHI_DrawFilmInteractions

DUDE wet blood film (r_decalWetBlood): lights this view's blood decals as surfaces of their own
under backEnd.vLight. Blood only reads wet when something on it mirrors a light to the eye, and
Doom 3's lights are points - so the glint has to come off the blood's OWN relief (bulging
edges, ripples inside), which a wall underneath cannot supply. The frontend cannot light these:
a projected decal (every splat the game spawns, stock or mod) gets no interactions at all, and
stock blood materials have no lit stages. So the backend synthesizes a specular-only interaction
per decal per overlapping light and runs it through the regular interaction path - shadows, RT
modes and PBR all apply. Called with the translucent-chain state (depth LESS, no stencil); the
decal is coplanar with its wall, so it needs the ambient pass's polygon offset to win that test.
===================
*/
// scales r_decalWetBlood onto the specular colour. Calibrated blind and far too hot: tuned
// in-game, the cvar's default landed at 0.057 - hence its 0..0.5 range. Left alone so tuned
// values keep their look.
static const float RHI_FILM_GAIN = 3.0f;

static void RB_RHI_DrawFilmInteractions( rhi::RHI *r, const viewDef_t *viewDef, const viewLight_t *vLight ) {
	const float strength = r_decalWetBlood.GetFloat();
	if ( rhiFilmSurfs.Num() == 0 || strength <= 0.0f || !vLight->lightDef ) {
		return;
	}
	for ( int i = 0; i < rhiFilmSurfs.Num(); i++ ) {
		const rhiFilmSurf_t &film = rhiFilmSurfs[i];
		const drawSurf_t *surf = film.surf;
		if ( R_CullLocalBox( film.bounds, surf->space->modelMatrix, 6, vLight->lightDef->frustum ) ) {
			continue;
		}
		RB_RHI_SpaceMvp( viewDef, surf->space, ictx.mvp );
		RB_RHI_StreamAmbient( r, surf->geo, ictx.vb, ictx.vertOfs, ictx.ib, ictx.idxOfs );

		const idMaterial *shader = surf->material;
		const bool polyOffset = shader->TestMaterialFlag( MF_POLYGONOFFSET );
		if ( polyOffset ) {
			if ( qglEnable != NULL ) {
				qglEnable( GL_POLYGON_OFFSET_FILL );
				qglPolygonOffset( r_offsetFactor.GetFloat(), r_offsetUnits.GetFloat() * shader->GetPolygonOffset() );
			}
			r->SetPolygonOffset( true, r_offsetFactor.GetFloat(), r_offsetUnits.GetFloat() * shader->GetPolygonOffset() );
		}

		rhiFilmDraw = &film;
		RB_CreateFilmDrawInteractions( surf, film.cover, film.relief, film.reliefStage,
		                               strength * RHI_FILM_GAIN, RB_RHI_DrawInteraction );
		rhiFilmDraw = NULL;

		if ( polyOffset ) {
			if ( qglDisable != NULL ) {
				qglDisable( GL_POLYGON_OFFSET_FILL );
			}
			r->SetPolygonOffset( false, 0.0f, 0.0f );
		}
	}
}

/*
===================
RB_RHI_StencilShadowPass

Mirrors RB_StencilShadowPass/RB_T_Shadow, always through StencilOpSeparate
(core since GL 2.0; the multi-pass fallbacks are for pre-2.0 hardware the
GL3 backend can't run on anyway).
===================
*/
static void RB_RHI_StencilShadowPass( rhi::RHI *r, const viewDef_t *viewDef, const drawSurf_t *drawSurfs, rhi::ShaderHandle shadowProg ) {
	if ( !r_shadows.GetBool() || !drawSurfs ) {
		return;
	}

	if ( r_shadowPolygonFactor.GetFloat() || r_shadowPolygonOffset.GetFloat() ) {
		if ( qglPolygonOffset != NULL ) {
			qglPolygonOffset( r_shadowPolygonFactor.GetFloat(), -r_shadowPolygonOffset.GetFloat() );
			qglEnable( GL_POLYGON_OFFSET_FILL );
		}
		r->SetPolygonOffset( true, r_shadowPolygonFactor.GetFloat(), -r_shadowPolygonOffset.GetFloat() );
	}

	if ( qglStencilFunc != NULL ) {
		qglStencilFunc( GL_ALWAYS, 1, 255 );
	}

	const GLenum firstFace = viewDef->isMirror ? GL_FRONT : GL_BACK;
	const GLenum secondFace = viewDef->isMirror ? GL_BACK : GL_FRONT;
	const bool zFail = r_useCarmacksReverse.GetBool();
	const bool mirror = viewDef->isMirror;

	rhi::PipelineDesc pd;
	pd.stateBits = GLS_DEPTHMASK | GLS_COLORMASK | GLS_ALPHAMASK | GLS_DEPTHFUNC_LESS;
	pd.shader = shadowProg;
	pd.vertexLayout = rhi::VL_SHADOW;
	pd.cullType = CT_TWO_SIDED;

	const viewEntity_t *currentSpace = NULL;
	float mvp[16];
	idVec4 localLight( 0.0f, 0.0f, 0.0f, 0.0f );

	for ( const drawSurf_t *surf = drawSurfs; surf; surf = surf->nextOnLight ) {
		const srfTriangles_t *tri = surf->geo;

		if ( !tri->shadowCache ) {
			continue;
		}

		if ( surf->space != currentSpace ) {
			currentSpace = surf->space;
			RB_RHI_SpaceMvp( viewDef, surf->space, mvp );
			R_GlobalPointToLocal( surf->space->modelMatrix, backEnd.vLight->globalLightOrigin, localLight.ToVec3() );
		}

		// scissor like RB_RenderDrawSurfChainWithFunction
		if ( r_useScissor.GetBool() && !backEnd.currentScissor.Equals( surf->scissorRect ) ) {
			backEnd.currentScissor = surf->scissorRect;
			r->SetScissor( viewDef->viewport.x1 + backEnd.currentScissor.x1,
			               viewDef->viewport.y1 + backEnd.currentScissor.y1,
			               backEnd.currentScissor.x2 + 1 - backEnd.currentScissor.x1,
			               backEnd.currentScissor.y2 + 1 - backEnd.currentScissor.y1 );
		}

		// front/rear cap requirements — identical logic to RB_T_Shadow
		int numIndexes;
		bool external = false;
		if ( !r_useExternalShadows.GetInteger() ) {
			numIndexes = tri->numIndexes;
		} else if ( r_useExternalShadows.GetInteger() == 2 ) {
			numIndexes = tri->numShadowIndexesNoCaps;
		} else if ( !( surf->dsFlags & DSF_VIEW_INSIDE_SHADOW ) ) {
			numIndexes = tri->numShadowIndexesNoCaps;
			external = true;
		} else if ( !backEnd.vLight->viewInsideLight && !( tri->shadowCapPlaneBits & SHADOW_CAP_INFINITE ) ) {
			if ( backEnd.vLight->viewSeesShadowPlaneBits & tri->shadowCapPlaneBits ) {
				numIndexes = tri->numShadowIndexesNoFrontCaps;
			} else {
				numIndexes = tri->numShadowIndexesNoCaps;
			}
			external = true;
		} else {
			numIndexes = tri->numIndexes;
		}

		rhi::RenderParams parms;
		memset( &parms, 0, sizeof( parms ) );
		memcpy( parms.mvpMatrix, mvp, sizeof( parms.mvpMatrix ) );
		memcpy( parms.localLightOrigin, localLight.ToFloatPtr(), 16 );

		rhi::BufferHandle ub;
		int uniOfs = r->AllocUniforms( &parms, sizeof( parms ), &ub );

		rhi::BufferHandle vb, ib;
		int vertOfs, idxOfs;
		RB_RHI_StreamShadow( r, tri, vb, vertOfs, ib, idxOfs );

		rhi::DrawArgs da;
		memset( &da, 0, sizeof( da ) );
		da.vertexBuffer = vb;
		da.vertexOffset = vertOfs;
		da.indexBuffer = ib;
		da.firstIndex = idxOfs / (int)sizeof( glIndex_t );
		da.indexCount = numIndexes;
		da.uniformBuffer = ub;
		da.uniformOffset = uniOfs;
		da.uniformSize = sizeof( parms );

		// each stencil-op change is a pipeline on Vulkan (pd.stencilState) and
		// free-floating qglStencilOpSeparate state on GL — both driven here
		if ( !zFail ) {
			// depth-pass with preload for volumes clipped by near/far planes
			if ( !external ) {
				if ( qglStencilOpSeparate != NULL ) {
					qglStencilOpSeparate( firstFace, GL_KEEP, tr.stencilDecr, tr.stencilDecr );
					qglStencilOpSeparate( secondFace, GL_KEEP, tr.stencilIncr, tr.stencilIncr );
				}
				pd.stencilState = mirror ? rhi::SS_VOLUME_PRELOAD_MIRROR : rhi::SS_VOLUME_PRELOAD;
				r->BindPipeline( pd );
				r->Draw( da );
			}
			if ( qglStencilOpSeparate != NULL ) {
				qglStencilOpSeparate( firstFace, GL_KEEP, GL_KEEP, tr.stencilIncr );
				qglStencilOpSeparate( secondFace, GL_KEEP, GL_KEEP, tr.stencilDecr );
			}
			pd.stencilState = mirror ? rhi::SS_VOLUME_ZPASS_MIRROR : rhi::SS_VOLUME_ZPASS;
			r->BindPipeline( pd );
			r->Draw( da );
		} else {
			// Carmack's Reverse (Z-fail) — patent expired 2019-10-13
			if ( !external ) {
				if ( qglStencilOpSeparate != NULL ) {
					qglStencilOpSeparate( firstFace, GL_KEEP, tr.stencilDecr, GL_KEEP );
					qglStencilOpSeparate( secondFace, GL_KEEP, tr.stencilIncr, GL_KEEP );
				}
				pd.stencilState = mirror ? rhi::SS_VOLUME_ZFAIL_MIRROR : rhi::SS_VOLUME_ZFAIL;
			} else {
				// external volumes render depth-pass even in z-fail mode
				if ( qglStencilOpSeparate != NULL ) {
					qglStencilOpSeparate( firstFace, GL_KEEP, GL_KEEP, tr.stencilIncr );
					qglStencilOpSeparate( secondFace, GL_KEEP, GL_KEEP, tr.stencilDecr );
				}
				pd.stencilState = mirror ? rhi::SS_VOLUME_ZPASS_MIRROR : rhi::SS_VOLUME_ZPASS;
			}
			r->BindPipeline( pd );
			r->Draw( da );
		}

		backEnd.pc.c_shadowElements++;
		backEnd.pc.c_shadowIndexes += numIndexes;
	}

	if ( r_shadowPolygonFactor.GetFloat() || r_shadowPolygonOffset.GetFloat() ) {
		if ( qglDisable != NULL ) {
			qglDisable( GL_POLYGON_OFFSET_FILL );
		}
		r->SetPolygonOffset( false, 0.0f, 0.0f );
	}

	// interactions test against the unshadowed value
	if ( qglStencilFunc != NULL ) {
		qglStencilFunc( GL_GEQUAL, 128, 255 );
		qglStencilOp( GL_KEEP, GL_KEEP, GL_KEEP );
	}
}

/*
===================
RB_RHI_FillDepthBuffer

Mirrors RB_STD_FillDepthBuffer/RB_T_FillDepthBuffer through the zfill
program (opaque solid, perforated alpha-tested, subview down-modulate).
===================
*/
// Capture the sealed scene depth into _currentDepth (currentDepthImage) for the passes
// that sample it (soft particles, SSAO, SSR). Extracted from the depth prepass so the
// r_ssaoMergeNormal path — which seals depth in the gbuffer prepass instead of zfill —
// captures from the identical point. (M5: CopyDepthbuffer routes through the RHI capture on VK.)
static void RB_RHI_CaptureCurrentDepth( const viewDef_t *viewDef ) {
	bool getDepthCapture = r_enableDepthCapture.GetInteger() == 1
		|| ( r_enableDepthCapture.GetInteger() == -1
		     && ( r_useSoftParticles.GetBool()
		          || ( ( r_ssao.GetBool() || r_ssr.GetBool() || r_rtReflections.GetBool()	// RT reflections read _currentDepth (decoupled from r_ssr 2026-09-23)
		                 || ( r_pbr.GetBool() && ( r_decalMetalMask.GetFloat() > 0.0f || r_decalRoughen.GetFloat() > 0.0f
		                                        || r_decalWetBlood.GetFloat() > 0.0f ) ) )
		               && R_BackendSupportsEnhancements() ) ) );
	if ( getDepthCapture && viewDef->renderView.viewID >= 0
	     && ( qglReadBuffer != NULL || rhi::GetActiveBackendType() == rhi::BT_VULKAN ) ) {
		globalImages->currentDepthImage->CopyDepthbuffer( viewDef->viewport.x1,
			viewDef->viewport.y1,
			viewDef->viewport.x2 - viewDef->viewport.x1 + 1,
			viewDef->viewport.y2 - viewDef->viewport.y1 + 1, true );
	}
}

// phase: -1 = everything; 0 = world only, captured into globalImages->worldDepthImage (ReSTIR DI's world-only
// depth); 1 = the deferred view weapon only, then the usual _currentDepth capture of the complete depth.
// The depth prepass's skip test for a surface (RB_RHI_FillDepthBuffer): the DI phase gate, undrawn / translucent /
// sky materials, surfaces with no geometry, materials with every stage conditioned off.
/*
=============
RB_RHI_IsSkyMaterial

True for a material the prepasses must leave out because it is drawn at the far plane: a sky
texgen (portal sky, skybox, wobble sky) on an unlit material. idMaterial::Texgen() returns the
FIRST non-explicit stage texgen, so a mirrorRenderMap / xrayRenderMap stage (TG_SCREEN) on an
otherwise ordinary surface read as sky as well: the whole surface was left out of depth, its
light interactions (depth EQUAL) drew nothing and only the mirror stage showed (GitHub #34, the
D3HDP floors; stock textures/hell/stone2fx has the same shape). ARB2's fill-depth never had this
test, so those surfaces stay in depth here too.
=============
*/
static bool RB_RHI_IsSkyMaterial( const idMaterial *shader ) {
	// DUDE: Prey's skyboxPortal is a window onto the sky camera's view, not a far-plane sky: retail draws
	// that view first and the window keeps its colour while writing its own depth (openPR06 reads the same
	// from PREY.exe: the depth fill multiplies the colour by one and writes depth). Left out of depth, it let
	// a fog volume's far side (the fog pass's back-face caps, depth LESS) paint over it: dmshuttle1's black
	// fog around its sky portal blacked out the Earth window.
	if ( shader->IsPreySkyboxPortal() ) {
		return false;
	}
	const texgen_t tg = shader->Texgen();
	if ( tg != TG_SCREEN && tg != TG_SCREEN2 && tg != TG_SKYBOX_CUBE && tg != TG_WOBBLESKY_CUBE ) {
		return false;
	}
	if ( shader->ReceivesLighting() ) {
		return false;
	}
	for ( int i = 0; i < shader->GetNumStages(); i++ ) {
		const dynamicidImage_t dyn = shader->GetStage( i )->texture.dynamic;
		if ( dyn == DI_MIRROR_RENDER || dyn == DI_XRAY_RENDER || dyn == DI_REMOTE_RENDER ) {
			return false;
		}
	}
	return true;
}

static bool RB_RHI_ZfillSurfSkipped( const drawSurf_t *surf, int phase ) {
	const srfTriangles_t *tri = surf->geo;
	const idMaterial *shader = surf->material;
	// ReSTIR DI world-only G-buffer: phase 0 skips the view weapon, phase 1 draws only it
	if ( phase == 0 && surf->space->weaponDepthHack ) { return true; }
	if ( phase == 1 && !surf->space->weaponDepthHack ) { return true; }

	if ( !shader->IsDrawn() ) {
		return true;
	}
	// translucent surfaces don't put anything in the depth buffer
	if ( shader->Coverage() == MC_TRANSLUCENT ) {
		return true;
	}
	// sky surfaces (portal sky, skybox) render at the far plane and must
	// NOT seal depth here — sealing is what makes forceOpaque portal-sky
	// occlude the geometry in front of it (see the sky shaders' z = w)
	if ( RB_RHI_IsSkyMaterial( shader ) ) {
		return true;
	}
	if ( !tri->numIndexes || ( !tri->ambientCache && !tri->gpuSkinVB ) ) {
		return true;
	}

	const float *regs = surf->shaderRegisters;

	// if all stages of a material have been conditioned off, don't draw
	int stage;
	for ( stage = 0; stage < shader->GetNumStages(); stage++ ) {
		if ( regs[shader->GetStage( stage )->conditionRegister] != 0 ) {
			break;
		}
	}
	if ( stage == shader->GetNumStages() ) {
		return true;
	}
	return false;
}

// The depth prepass's per-surface uniforms (RB_RHI_FillDepthBuffer): the surface's MVP, the fill colour and the subview
// clip plane in model space; the perforated draws add their alpha test and texture matrix on top.
static void RB_RHI_ZfillSurfParms( rhi::RenderParams &parms, const float mvp[16], const float color[4], const float localClipPlane[4] ) {
	memset( &parms, 0, sizeof( parms ) );
	memcpy( parms.mvpMatrix, mvp, sizeof( parms.mvpMatrix ) );
	memcpy( parms.color, color, sizeof( parms.color ) );
	memcpy( parms.clipPlane, localClipPlane, sizeof( parms.clipPlane ) );
}

// One depth-prepass draw (RB_RHI_FillDepthBuffer): the uniforms, unit 0 = the coverage image (white for a solid draw),
// unit 1 = the tessellation bump when the surface tessellates, the pipeline, the draw.
static void RB_RHI_ZfillDraw( rhi::RHI *r, const rhi::PipelineDesc &pd, rhi::DrawArgs &da, rhi::RenderParams &parms,
                              idImage *image, bool tess, idImage *tessBump ) {
	rhi::BufferHandle ub;
	int uniOfs = r->AllocUniforms( &parms, sizeof( parms ), &ub );
	RB_RHI_BindUnit( 0, image );
	if ( tess ) {
		RB_RHI_BindUnit( 1, tessBump );
	}
	RB_RHI_VkTextures( da );
	r->BindPipeline( pd );
	da.uniformBuffer = ub;
	da.uniformOffset = uniOfs;
	da.uniformSize = sizeof( parms );
	r->Draw( da );
	backEnd.pc.c_drawElements++;
}

// Phase 3.2b consume mode 2 (RB_RHI_FillDepthBuffer): draw the deferred solid bucket as one indirect call PER DISTINCT
// SCISSOR - each entity's surfaces (and the BSP's) collapse into one draw rasterized with its exact scissor.
static void RB_RHI_ZfillBatchEmit( rhi::RHI *r, const viewDef_t *viewDef, const idList<rhi::RHI::ZfillBatchItem> &zfillBatchItems,
                                   const idList<idScreenRect> &zfillBatchScissors ) {
	r->SetPolygonOffset( false, 0.0f, 0.0f );
	// reorder items so each scissor's items are contiguous, and record one group (range + scissor)
	// per distinct scissor. One DrawZfillBatch call uploads all items once and draws per group.
	static idList<rhi::RHI::ZfillBatchItem> ordered;
	static idList<rhi::RHI::ZfillBatchGroup> groups;
	static idList<bool> used;
	ordered.SetNum( 0, false );
	groups.SetNum( 0, false );
	const int n = zfillBatchItems.Num();
	used.SetNum( n, false );
	for ( int k = 0; k < n; k++ ) {
		used[k] = false;
	}
	for ( int a = 0; a < n; a++ ) {
		if ( used[a] ) {
			continue;
		}
		const idScreenRect sc = zfillBatchScissors[a];
		rhi::RHI::ZfillBatchGroup grp;
		grp.firstItem = ordered.Num();
		for ( int b = a; b < n; b++ ) {
			if ( !used[b] && zfillBatchScissors[b].Equals( sc ) ) {
				ordered.Append( zfillBatchItems[b] );
				used[b] = true;
			}
		}
		grp.itemCount = ordered.Num() - grp.firstItem;
		// GL-convention scissor rect (as SetScissor takes); full view when scissoring is off
		if ( r_useScissor.GetBool() ) {
			grp.scissorX = viewDef->viewport.x1 + sc.x1;
			grp.scissorY = viewDef->viewport.y1 + sc.y1;
			grp.scissorW = sc.x2 + 1 - sc.x1;
			grp.scissorH = sc.y2 + 1 - sc.y1;
		} else {
			grp.scissorX = viewDef->viewport.x1 + viewDef->scissor.x1;
			grp.scissorY = viewDef->viewport.y1 + viewDef->scissor.y1;
			grp.scissorW = viewDef->scissor.x2 + 1 - viewDef->scissor.x1;
			grp.scissorH = viewDef->scissor.y2 + 1 - viewDef->scissor.y1;
		}
		groups.Append( grp );
	}
	r->DrawZfillBatch( ordered.Ptr(), ordered.Num(), groups.Ptr(), groups.Num() );
}

static void RB_RHI_FillDepthBuffer( rhi::RHI *r, const viewDef_t *viewDef, int phase = -1 ) {
	rhi::ShaderHandle zfill = r->LoadShader( "zfill" );

	// subview clip plane (mirror / camera views / game portals): the legacy path forces
	// the alpha test to fail behind the plane with an alpha-notch texgen trick
	// (RB_T_FillDepthBuffer). Here zfill.frag discards the fragments behind it - per
	// fragment, like the notch, NOT gl_ClipDistance: clipping re-slices the triangles that
	// cross the plane, and the depth-EQUAL lit passes, which draw them uncut, then missed
	// their depth pixel by pixel (black dots on the walls running through a mirror's plane).
	// Only the depth fill needs it: the interaction and opaque material passes are
	// depth-EQUAL, so they inherit the clip. The plane is transformed into each surface's
	// model space, matching R_GlobalPlaneToLocal() there.
	const bool useClipPlane = viewDef->numClipPlanes > 0;

	if ( qglStencilFunc != NULL ) {
		qglStencilFunc( GL_ALWAYS, 1, 255 );
	}

	const viewEntity_t *currentSpace = NULL;
	float mvp[16];
	float localClipPlane[4] = { 0.0f, 0.0f, 0.0f, 0.0f };

	// Phase 3.2b consume (r_vkBdaZfill 2): collect solid-opaque, front-sided, addressable WORLD-BSP
	// surfaces and draw the whole bucket with one indirect call after the loop instead of per-surface.
	// Restricted to worldSpace because all BSP surfaces are one render entity sharing ONE scissor (the
	// portal-chain union the normal path also draws them all with) — so the batch replays that exact
	// scissor. Static-model props (their own per-entity scissors) stay per-surface. Gated off unless the
	// VK backend has BDA + the batch shader; front-sided, non-clip views only. See DrawZfillBatch.
	const bool batchZfill = r->ZfillBatchEnabled()
		&& !useClipPlane		// the batch shader has no clip plane test; a clip-plane subview must clip
		&& ( RB_RHI_CullFor( viewDef, CT_FRONT_SIDED ) == CT_FRONT_SIDED );
	static idList<rhi::RHI::ZfillBatchItem> zfillBatchItems;
	static idList<idScreenRect> zfillBatchScissors;		// parallel to zfillBatchItems; the batch groups by this
	zfillBatchItems.SetNum( 0, false );		// reuse capacity across frames
	zfillBatchScissors.SetNum( 0, false );

	drawSurf_t **drawSurfs = (drawSurf_t **)&viewDef->drawSurfs[0];
	for ( int i = 0; i < viewDef->numDrawSurfs; i++ ) {
		const drawSurf_t *surf = drawSurfs[i];
		const srfTriangles_t *tri = surf->geo;
		const idMaterial *shader = surf->material;
		if ( RB_RHI_ZfillSurfSkipped( surf, phase ) ) {
			continue;
		}
		const float *regs = surf->shaderRegisters;
		int stage;

		if ( surf->space != currentSpace ) {
			currentSpace = surf->space;
			RB_RHI_SpaceMvp( viewDef, surf->space, mvp );
			if ( useClipPlane ) {
				idPlane local;
				R_GlobalPlaneToLocal( surf->space->modelMatrix, viewDef->clipPlanes[0], local );
				localClipPlane[0] = local[0];
				localClipPlane[1] = local[1];
				localClipPlane[2] = local[2];
				localClipPlane[3] = local[3];
			}
		}
		if ( surf->space->weaponDepthHack ) {
			RB_EnterWeaponDepthHack();
		}
		if ( surf->space->modelDepthHack != 0.0f ) {
			RB_EnterModelDepthHack( surf->space->modelDepthHack );
		}

		if ( r_useScissor.GetBool() && !backEnd.currentScissor.Equals( surf->scissorRect ) ) {
			backEnd.currentScissor = surf->scissorRect;
			r->SetScissor( viewDef->viewport.x1 + backEnd.currentScissor.x1,
			               viewDef->viewport.y1 + backEnd.currentScissor.y1,
			               backEnd.currentScissor.x2 + 1 - backEnd.currentScissor.x1,
			               backEnd.currentScissor.y2 + 1 - backEnd.currentScissor.y1 );
		}

		if ( shader->TestMaterialFlag( MF_POLYGONOFFSET ) ) {
			if ( qglEnable != NULL ) {
				qglEnable( GL_POLYGON_OFFSET_FILL );
				qglPolygonOffset( r_offsetFactor.GetFloat(), r_offsetUnits.GetFloat() * shader->GetPolygonOffset() );
			}
			r->SetPolygonOffset( true, r_offsetFactor.GetFloat(),
			                     r_offsetUnits.GetFloat() * shader->GetPolygonOffset() );
		}

		// subviews down-modulate the color buffer, everything else draws black
		int stateBits;
		float color[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
		if ( shader->GetSort() == SS_SUBVIEW ) {
			stateBits = GLS_SRCBLEND_DST_COLOR | GLS_DSTBLEND_ZERO | GLS_DEPTHFUNC_LESS;
			color[0] = color[1] = color[2] = 1.0f / backEnd.overBright;
		} else {
			stateBits = GLS_DEPTHFUNC_LESS;
		}

		rhi::BufferHandle vb, ib;
		int vertOfs, idxOfs;
		RB_RHI_StreamAmbient( r, tri, vb, vertOfs, ib, idxOfs );

		// DUDE tessellation: the prepass must PN-subdivide enemy/prop surfaces
		// with the exact factors the interaction pass uses, so the sealed depth
		// lines up under the depth-EQUAL interactions (docs/tessellation.md).
		bool tess = RB_RHI_TessellateSurf( surf, false );
		// Roadmap B: draw the pre-deformed expanded buffer if this surface was deform-once dispatched
		// (ApplyDeform rebinds vb/ib/count + clears tess, so the tess-setup below is skipped).
		int idxCount = tri->numIndexes;
		RB_RHI_ApplyDeform( tri, vb, vertOfs, ib, idxOfs, idxCount, tess );

		rhi::PipelineDesc pd;
		pd.stateBits = stateBits;
		pd.shader = zfill;
		pd.vertexLayout = rhi::VL_DRAWVERT;
		pd.cullType = RB_RHI_CullFor( viewDef, CT_FRONT_SIDED );
		pd.stencilState = rhi::SS_ALWAYS;	// stencil test on, always pass (GL parity)
		pd.tessellate = tess;
		RB_RHI_BindTessHeight( surf, tess );	// DUDE: unit 15 signed height (docs/tessellation.md)

		rhi::DrawArgs da;
		memset( &da, 0, sizeof( da ) );
		da.vertexBuffer = vb;
		da.vertexOffset = vertOfs;
		da.indexBuffer = ib;
		da.firstIndex = idxOfs / (int)sizeof( glIndex_t );
		da.indexCount = idxCount;

		bool drawSolid = ( shader->Coverage() == MC_OPAQUE );

		// Phase 3.2b consume mode 2: defer solid-opaque, non-hacked, addressable surfaces into the
		// batched indirect draw, tagged with their scissor (grouped at emit). Everything the batch
		// pipeline/shader can't express (perforated, subview, depth-hack, polygon offset, tessellated,
		// or streamed/skinned geometry with no device address) stays on this per-surface path.
		// Bit-identical: the batch replays the same mvp * vec4(pos,1) with invariant depth.
		if ( batchZfill && drawSolid && shader->GetSort() != SS_SUBVIEW
		     && !surf->space->weaponDepthHack && surf->space->modelDepthHack == 0.0f
		     && !shader->TestMaterialFlag( MF_POLYGONOFFSET ) && !tess ) {
			unsigned long long vbAddr = r->GetBufferDeviceAddress( vb );
			unsigned long long ibAddr = r->GetBufferDeviceAddress( ib );
			if ( vbAddr != 0 && ibAddr != 0 ) {
				rhi::RHI::ZfillBatchItem it;
				it.vbAddr = vbAddr + (unsigned long long)vertOfs;
				it.ibAddr = ibAddr + (unsigned long long)idxOfs;
				it.indexCount = idxCount;
				memcpy( it.mvp, mvp, sizeof( it.mvp ) );
				zfillBatchItems.Append( it );
				zfillBatchScissors.Append( surf->scissorRect );		// grouped by scissor at emit
				continue;		// drawn later as part of the batch
			}
		}

		if ( shader->Coverage() == MC_PERFORATED ) {
			// alpha-tested stages; if none were live, fall back to solid. Each stage draws
			// under its OWN privatePolygonOffset (stock RB_PrepareStageTexturing parity):
			// the burning-corpse dissolve seals its skin threshold at depth D and its fire
			// threshold at D+bias, so the lit passes and the fire stage -- both at
			// DEPTHFUNC_EQUAL -- each match only their own band (docs/burn-away-ember.md).
			bool didDraw = false;
			for ( stage = 0; stage < shader->GetNumStages(); stage++ ) {
				const shaderStage_t *pStage = shader->GetStage( stage );
				if ( !pStage->hasAlphaTest ) {
					continue;
				}
				if ( regs[pStage->conditionRegister] == 0 ) {
					continue;
				}
				didDraw = true;

				color[3] = regs[pStage->color.registers[3]];
				if ( color[3] <= 0.0f ) {
					continue;
				}

				rhi::RenderParams parms;
				RB_RHI_ZfillSurfParms( parms, mvp, color, localClipPlane );
				parms.alphaTest[0] = regs[pStage->alphaTestRegister];
				parms.alphaTest[1] = 1.0f;
				if ( pStage->texture.hasMatrix ) {
					parms.diffuseMatrixS[0] = regs[pStage->texture.matrix[0][0]];
					parms.diffuseMatrixS[1] = regs[pStage->texture.matrix[0][1]];
					parms.diffuseMatrixS[3] = regs[pStage->texture.matrix[0][2]];
					parms.diffuseMatrixT[0] = regs[pStage->texture.matrix[1][0]];
					parms.diffuseMatrixT[1] = regs[pStage->texture.matrix[1][1]];
					parms.diffuseMatrixT[3] = regs[pStage->texture.matrix[1][2]];
				} else {
					parms.diffuseMatrixS[0] = 1.0f;
					parms.diffuseMatrixT[1] = 1.0f;
				}
				idImage *tessBump = NULL;
				if ( tess ) {
					RB_RHI_SetTessParms( parms );
					tessBump = RB_RHI_TessBumpForZfill( surf, parms );
				}

				RB_RHI_StagePolyOffsetBegin( r, pStage );
				RB_RHI_ZfillDraw( r, pd, da, parms, pStage->texture.image, tess, tessBump );
				RB_RHI_StagePolyOffsetEnd( r, pStage, shader );
			}
			if ( !didDraw ) {
				drawSolid = true;
			}
		}

		if ( drawSolid ) {
			rhi::RenderParams parms;
			RB_RHI_ZfillSurfParms( parms, mvp, color, localClipPlane );
			parms.diffuseMatrixS[0] = 1.0f;
			parms.diffuseMatrixT[1] = 1.0f;
			idImage *tessBump = NULL;
			if ( tess ) {
				RB_RHI_SetTessParms( parms );
				tessBump = RB_RHI_TessBumpForZfill( surf, parms );
			}
			RB_RHI_ZfillDraw( r, pd, da, parms, globalImages->whiteImage, tess, tessBump );
		}

		if ( shader->TestMaterialFlag( MF_POLYGONOFFSET ) ) {
			if ( qglDisable != NULL ) {
				qglDisable( GL_POLYGON_OFFSET_FILL );
			}
			r->SetPolygonOffset( false, 0.0f, 0.0f );
		}
		if ( surf->space->weaponDepthHack || surf->space->modelDepthHack != 0.0f ) {
			RB_LeaveDepthHack();
		}
	}

	// Phase 3.2b consume mode 2: draw the deferred bucket as one indirect call PER DISTINCT SCISSOR.
	// Surfaces of the same entity share a scissor, so this collapses each entity's surfaces (and the
	// BSP's) into one draw while each group rasterizes with its exact scissor — pixel-identical, and
	// safe for portal-clipped entities (which ignoring the scissor would not be). Clear the polygon
	// bias once up front; the loop may have left a per-surface scissor, but every group sets its own.
	if ( batchZfill && zfillBatchItems.Num() > 0 ) {
		RB_RHI_ZfillBatchEmit( r, viewDef, zfillBatchItems, zfillBatchScissors );
	}

	// make the early depth pass available to shaders (soft particles, SSAO, SSR, etc.)
	if ( phase == 0 ) {
		// world-only depth for the DI chain (always, the chain needs it); _currentDepth follows after phase 1
		if ( viewDef->renderView.viewID >= 0 && rhi::GetActiveBackendType() == rhi::BT_VULKAN ) {
			globalImages->worldDepthImage->CopyDepthbuffer( viewDef->viewport.x1, viewDef->viewport.y1,
				viewDef->viewport.x2 - viewDef->viewport.x1 + 1, viewDef->viewport.y2 - viewDef->viewport.y1 + 1, true );
			rhiWorldDepthThisView = globalImages->worldDepthImage->rhiHandle != 0;
		}
	} else {
		RB_RHI_CaptureCurrentDepth( viewDef );
	}
}

// Static/dynamic split (r_shadowMapCacheSplit): which layer a cube-shadow caster belongs
// to. A dynamic caster is one whose model regenerates geometry every frame (animated md5s,
// ragdolls, particles — IsDynamicModel() != DM_STATIC); it can never cache-hit, so it goes
// into the per-frame dynamic cube. Everything else (world BSP + static-model props) is
// static and goes into the cached cube. This is the SAME per-caster test RB_RHI_CubeToken
// uses to raise its 'dynamic' flag, so the token classification and the render can never
// disagree about which layer a caster lands in.
enum casterFilter_t { CF_ALL, CF_STATIC, CF_DYNAMIC };
static bool RB_RHI_CasterIsDynamic( const drawSurf_t *surf ) {
	const idRenderEntityLocal *edef = surf->space ? surf->space->entityDef : NULL;
	return edef && edef->parms.hModel && edef->parms.hModel->IsDynamicModel() != DM_STATIC;
}

/*
===================
RB_RHI_ShadowCasterAllowed

Shared caster filter for the 2D and cube shadow passes. Mirrors Interaction.cpp's
shadow rules (material casts, entity not noShadow, per-view/per-light suppression)
plus the perforated override that lets noShadows grates/fences cast. The suppression
check is what keeps the player's own first-person weapon out of the map in his view.
===================
*/
static bool RB_RHI_ShadowCasterAllowed( const drawSurf_t *surf ) {
	// grates / fences / foliage are nearly always flagged noShadows in the base
	// assets (textures/base_floor/sflgratetrans*, decals/fgrill3) because a solid
	// stencil volume can't punch holes. A shadow map can, so the perforated override
	// lets them cast, ignoring the noShadows flags that only ever served the stencil path.
	const bool perforatedOverride = r_shadowMapPerforated.GetBool()
	    && surf->material && surf->material->Coverage() == MC_PERFORATED;

	// The first-person view model (weaponDepthHack) is at the player's world position, so
	// anything it casts into a room light's shadow map lands as a gun-shaped blob on the
	// nearby floor/walls (see Interaction.cpp). A shared shadow map can't self-shadow the
	// weapon without also casting it on the world, so keep the whole view model out of the
	// map. r_shadowMapViewWeapon (default 0) gates this: 0 => never cast; 1 => cast even when
	// the material is flagged noShadows. Translucent invis skins never cast either way.
	if ( surf->space->weaponDepthHack ) {
		if ( !r_shadowMapViewWeapon.GetBool()
		     || ( surf->material && surf->material->Coverage() == MC_TRANSLUCENT ) ) {
			return false;
		}
	} else if ( surf->material && !surf->material->SurfaceCastsShadow() && !perforatedOverride ) {
		return false;
	}
	const idRenderEntityLocal *edef = surf->space->entityDef;
	if ( edef ) {
		if ( edef->parms.noShadow && !perforatedOverride ) {
			return false;
		}
		if ( !r_skipSuppress.GetBool() ) {
			if ( edef->parms.suppressShadowInViewID
			     && edef->parms.suppressShadowInViewID == backEnd.viewDef->renderView.viewID ) {
				return false;
			}
			if ( backEnd.vLight->lightDef
			     && edef->parms.suppressShadowInLightID
			     && edef->parms.suppressShadowInLightID == backEnd.vLight->lightDef->parms.lightId ) {
				return false;
			}
		}
	}
	return true;
}

/*
===================
RB_RHI_SetupCasterCoverage

Shared perforated-caster setup for the 2D and cube passes. Routes the first live
alpha-tested stage's coverage texture + threshold + matrix into parms (so the caster
shader punches the shadow out exactly like the visible surface), picks the caster
cull mode, sets *perforated for the debug counter, and returns the coverage image to
bind on unit 0 (whiteImage for opaque casters, whose disabled alpha test never fires).
===================
*/
static idImage *RB_RHI_SetupCasterCoverage( const drawSurf_t *surf, rhi::RenderParams &parms,
                                            int &smCull, bool &perforated ) {
	idImage *coverImage = globalImages->whiteImage;
	perforated = surf->material && surf->material->Coverage() == MC_PERFORATED;
	if ( perforated ) {
		const float *regs = surf->shaderRegisters;
		const shaderStage_t *aStage = NULL;
		for ( int stage = 0; regs && stage < surf->material->GetNumStages(); stage++ ) {
			const shaderStage_t *pStage = surf->material->GetStage( stage );
			if ( pStage->hasAlphaTest && regs[pStage->conditionRegister] != 0 ) {
				aStage = pStage;
				break;
			}
		}
		if ( aStage ) {
			parms.alphaTest[0] = regs[aStage->alphaTestRegister];
			parms.alphaTest[1] = 1.0f;
			// z = perforated shadow strength (r_shadowMapPerforatedStrength): < 1 makes the
			// caster shaders dither-discard map texels so PCF lightens the shadow (grates/
			// fences stop blacking out whole rooms; vanilla faked these with light textures)
			parms.alphaTest[2] = idMath::ClampFloat( 0.0f, 1.0f, r_shadowMapPerforatedStrength.GetFloat() );
			if ( aStage->texture.hasMatrix ) {
				parms.diffuseMatrixS[0] = regs[aStage->texture.matrix[0][0]];
				parms.diffuseMatrixS[1] = regs[aStage->texture.matrix[0][1]];
				parms.diffuseMatrixS[3] = regs[aStage->texture.matrix[0][2]];
				parms.diffuseMatrixT[0] = regs[aStage->texture.matrix[1][0]];
				parms.diffuseMatrixT[1] = regs[aStage->texture.matrix[1][1]];
				parms.diffuseMatrixT[3] = regs[aStage->texture.matrix[1][2]];
			} else {
				parms.diffuseMatrixS[0] = 1.0f;
				parms.diffuseMatrixT[1] = 1.0f;
			}
			if ( aStage->texture.image ) {
				coverImage = aStage->texture.image;
			}
		}
		// perforated casters are typically thin, single-sided planes; second-depth
		// back-face culling would drop them entirely depending on which way they face
		// the light, so always render both sides. Being thin, they have no self-shadow
		// acne for second-depth to fix in the first place.
		smCull = CT_TWO_SIDED;
	} else {
		// caster face selection (r_shadowMapCull): rendering only back faces
		// ("second-depth") keeps directly-lit front faces out of the map, which is the
		// standard cure for grazing-angle self-shadow acne. 0/1/2 = front/back/two-sided.
		smCull = CT_BACK_SIDED;
		if ( r_shadowMapCull.GetInteger() == 0 ) {
			smCull = CT_FRONT_SIDED;
		} else if ( r_shadowMapCull.GetInteger() == 2 ) {
			smCull = CT_TWO_SIDED;
		}
	}
	return coverImage;
}

/*
===================
RB_RHI_ShadowCasterChain

Renders one interaction chain's depth from a projected light's point of view through
the shadow_sm program. The light-projection planes are transformed into each surface's
model space exactly like the interaction pass, so shadow_sm.vert projects to the same
cookie UV and writes the linear falloff as depth.

projPlanes overrides the projection: 4 world-space planes (S, T, Q, falloff/depth) —
the sun pass (RB_RHI_ShadowMapPassSun) renders through a per-view fitted VIRTUAL
projection instead of the light's own texgen. NULL = the light's lightProject[0..3].
===================
*/
static void RB_RHI_ShadowCasterChain( rhi::RHI *r, const drawSurf_t *surf, rhi::ShaderHandle prog,
                                      const idPlane *projPlanes = NULL ) {
	if ( projPlanes == NULL ) {
		projPlanes = backEnd.vLight->lightProject;		// idPlane[4]: S, T, Q, falloff
	}
	for ( ; surf; surf = surf->nextOnLight ) {
		const srfTriangles_t *tri = surf->geo;
		if ( !tri || ( !tri->ambientCache && !tri->gpuSkinVB ) || !tri->numIndexes ) {
			continue;
		}
		if ( !RB_RHI_ShadowCasterAllowed( surf ) ) {
			continue;
		}

		rhi::RenderParams parms;
		memset( &parms, 0, sizeof( parms ) );
		idPlane lp;
		R_GlobalPlaneToLocal( surf->space->modelMatrix, projPlanes[0], lp );
		memcpy( parms.lightProjectionS, lp.ToFloatPtr(), 16 );
		R_GlobalPlaneToLocal( surf->space->modelMatrix, projPlanes[1], lp );
		memcpy( parms.lightProjectionT, lp.ToFloatPtr(), 16 );
		R_GlobalPlaneToLocal( surf->space->modelMatrix, projPlanes[2], lp );
		memcpy( parms.lightProjectionQ, lp.ToFloatPtr(), 16 );
		R_GlobalPlaneToLocal( surf->space->modelMatrix, projPlanes[3], lp );
		memcpy( parms.lightFalloffS, lp.ToFloatPtr(), 16 );

		int smCull;
		bool perforatedCaster;
		idImage *coverImage = RB_RHI_SetupCasterCoverage( surf, parms, smCull, perforatedCaster );

		// DUDE tessellation: a PN-tessellated + displaced character must cast from its
		// DEFORMED surface, or its shadow keeps the low-poly silhouette while the lit
		// body is rounded. shadow_sm.tese runs the same dudeTessPN + dudeTessDisplace as
		// zfill, driven by the same global tess params + bump, so the occluder surface
		// coincides with the receiver's lit surface by construction. GL3 never tessellates.
		idImage *bumpImg = NULL;
		bool useDeform = false;
		const bool tess = RB_RHI_TessOrDeform( surf, tri, useDeform );
		if ( tess ) {
			RB_RHI_SetTessParms( parms );
			bumpImg = RB_RHI_TessBumpForZfill( surf, parms );	// sets bumpMatrix; tese displaces
		}

		rhi::BufferHandle vb, ib;
		int vertOfs, idxOfs;
		RB_RHI_StreamAmbient( r, tri, vb, vertOfs, ib, idxOfs );

		rhi::BufferHandle ub;
		int uniOfs = r->AllocUniforms( &parms, sizeof( parms ), &ub );

		rhi::PipelineDesc pd;
		pd.stateBits = GLS_DEPTHFUNC_LESS;			// depth write on; color discarded (drawbuffer NONE)
		pd.shader = prog;
		pd.vertexLayout = rhi::VL_DRAWVERT;
		pd.cullType = smCull;
		pd.tessellate = tess;
		RB_RHI_BindTessHeight( surf, tess );	// DUDE: unit 15 signed height (docs/tessellation.md)

		RB_RHI_BindUnit( 0, coverImage );
		if ( tess ) {
			RB_RHI_BindUnit( 1, bumpImg );	// shadow_sm.tese displacement source (unit 0 is coverage)
		}
		r->BindPipeline( pd );

		rhi::DrawArgs da;
		memset( &da, 0, sizeof( da ) );
		da.vertexBuffer = useDeform ? tri->tessDeformVB : vb;
		da.vertexOffset = useDeform ? 0 : vertOfs;
		da.indexBuffer = useDeform ? tri->tessDeformIB : ib;
		da.firstIndex = useDeform ? 0 : ( idxOfs / (int)sizeof( glIndex_t ) );
		da.indexCount = useDeform ? tri->tessDeformIndexes : tri->numIndexes;
		da.uniformBuffer = ub;
		da.uniformOffset = uniOfs;
		da.uniformSize = sizeof( parms );
		RB_RHI_VkTextures( da );		// VK: coverage (unit 0) + bump (unit 1 when tessellating) into DrawArgs
		r->Draw( da );

		backEnd.pc.c_shadowElements++;
		if ( perforatedCaster ) {
			rhiShadowPerfCasters++;
		}
	}
}

// Forward decls: the 2D shadow-map cache (RB_RHI_Acquire2DTarget) and the shared token
// hash (RB_RHI_CubeToken) live further down with the point-cube cache, but this 2D pass
// uses them. r_shadowMapDebug counters: 2D cache hits vs maps actually rendered.
static unsigned long long RB_RHI_CubeToken( const viewLight_t *vLight, float range, int size, bool *outDynamic, unsigned long long *outLightTok = NULL, bool staticOnly = false );
static rhi::RenderTargetHandle RB_RHI_Acquire2DTarget( rhi::RHI *r, int lightIndex, int size, unsigned long long token, bool &hit );
static unsigned long long RB_RHI_HashBytes( unsigned long long h, const void *data, size_t n );
static int rhiMapCacheHits = 0;
static int rhiMapCacheRendered = 0;

/*
===================
RB_RHI_ShadowMapPass

Renders the current light's occluder depth into the shared shadow-map target.
Returns false (→ caller uses the stencil path) if the target can't be created.
===================
*/
static bool RB_RHI_ShadowMapPass( rhi::RHI *r, viewLight_t *vLight, rhi::ShaderHandle prog ) {
	// cap at the GL context's 2D texture limit so large requests degrade gracefully
	const int mapHi = idMath::ClampInt( 256, 4096, glConfig.maxTextureSize );
	const int base = idMath::ClampInt( 256, mapHi, r_shadowMapSize.GetInteger() );
	// adaptive per-light resolution from the light radius (RB_RHI_ShadowTier); the
	// pool keeps one target per tier so alternating light sizes don't thrash. The
	// rhiShadowMap/Size globals track the selected slot because DrawInteraction reads
	// rhiShadowMapSize for the texel size and the caller samples GetRenderTargetImage.
	const float radius = vLight->lightDef->parms.lightRadius.Length();
	const int tier = RB_RHI_ShadowTier( radius );
	const int size = RB_RHI_TierSize( base, tier, 256, mapHi );
	// static cache (the 2D analogue of the point-cube cache, section 5): a projected light
	// whose pose and casters are unchanged since last frame samples the stored map and
	// skips the render. Reuses the cube token (range is meaningless for 2D -- pass 0);
	// pose + axis + caster set + size fully key a static projected light's depth map. A
	// light with an animated caster reports dynamic and stays on the scratch pool (never
	// hits). rhiShadowMap/Size track the selected target; the caller samples it right away.
	const int lightIndex = vLight->lightDef->index;
	bool dynamic = false;
	const unsigned long long token = RB_RHI_CubeToken( vLight, 0.0f, size, &dynamic );
	bool hit = false;
	rhiShadowMap = dynamic ? 0 : RB_RHI_Acquire2DTarget( r, lightIndex, size, token, hit );
	if ( rhiShadowMap == 0 ) {
		rhiShadowMap = RB_RHI_ShadowPoolTarget( r, false, tier, size );		// scratch fallback
	}
	rhiShadowMapSize = size;
	if ( rhiShadowMap == 0 ) {
		return false;
	}
	if ( hit ) {
		rhiMapCacheHits++;
		return true;		// unchanged since last frame -- sample the stored map, skip render
	}
	rhiMapCacheRendered++;

	rhi::ClearArgs clear;
	memset( &clear, 0, sizeof( clear ) );
	clear.depth = true;
	r->BeginTargetPass( rhiShadowMap, &clear );

	// no polygon offset: shadow_sm writes gl_FragDepth, which polygon offset does
	// not affect — the depth-compare bias (r_shadowMapBias) does the acne control
	// single complete occluder set (full ambientTris, view-independent) built in
	// idInteraction::AddActiveInteraction — see the shadowMapCasters comment there
	RB_RHI_ShadowCasterChain( r, vLight->shadowMapCasters, prog );

	r->EndPass();		// restores the backbuffer + the main view's viewport
	return true;
}

/*
===================
Sun shadow maps (r_shadowMapSun — docs/shadow-research.md item 1, milestone 1)

Oversize "sun replacement" omni lights and parallel lights can't use the per-light
shadow paths — a cube can't resolve a shadow thrown thousands of units, and there is
no directional projection — so they used to fall back to Carmack stencil volumes
(fill-rate heavy, low-poly silhouettes, the CPU volume build). Instead, render their
occluders through a per-view fitted VIRTUAL projection into the ordinary 2D pass:

 - The covered region is the view frustum's bounding sphere out to r_shadowMapSunRange
   (a sphere, so the fit's SIZE is rotation-invariant — no wobble as the camera turns).
 - An oversize omni gets a perspective frustum from the light origin subtending that
   sphere (a virtual spot light aimed at the view); a parallel light gets an ortho
   projection along its direction (Q plane == constant 1 runs through the same
   shadow_sm math unchanged: ndc = 2*s - q with q == 1).
 - The projection is expressed as the same 4 texgen planes (S, T, Q, depth) the whole
   2D pipeline already speaks; shadow_sm renders the casters, and the receiver samples
   with the same planes in shader mode 3 (compare ref = the virtual depth plane).
 - The fit is quantized (sphere center snapped to a texel-scale grid) so an idle view
   produces bit-identical planes and a stable cache token — the static 2D cache then
   skips the re-render entirely while nothing moves.

The fitted planes are stashed in rhiSunPlanes (declared with the shadow globals up top)
for the receiver fill; a successful pass sets ictx.lightShadowMapped + lightSunShadow,
which suppresses the stencil draw for this light (useStencil sees shadowMapped) — that
is the fps win.
===================
*/
static bool RB_RHI_ShadowMapPassSun( rhi::RHI *r, viewLight_t *vLight, rhi::ShaderHandle prog ) {
	const viewDef_t *viewDef = backEnd.viewDef;
	if ( !vLight->shadowMapCasters || !vLight->lightDef ) {
		return false;
	}

	// ---- fit: bounding sphere of the view frustum out to r_shadowMapSunRange ----
	const float range = r_shadowMapSunRange.GetFloat();
	const idVec3 org = viewDef->renderView.vieworg;
	const idVec3 fwd = viewDef->renderView.viewaxis[0];
	const float tx = idMath::Tan( DEG2RAD( viewDef->renderView.fov_x * 0.5f ) );
	const float ty = idMath::Tan( DEG2RAD( viewDef->renderView.fov_y * 0.5f ) );
	// sphere centered halfway out on the view axis; radius reaches the far corners
	// (and trivially contains the near end). Not minimal, but stable and simple.
	idVec3 C = org + fwd * ( 0.5f * range );
	const float R = idMath::Sqrt( 0.25f + tx * tx + ty * ty ) * range;

	// quantize the center so a stationary view yields identical planes + cache token
	const float grid = R / 32.0f;
	for ( int i = 0; i < 3; i++ ) {
		C[i] = idMath::Rint( C[i] / grid ) * grid;
	}

	// ---- virtual projection planes (world space) ----
	const bool isParallel = vLight->lightDef->parms.parallel;
	idVec3 n;			// projection axis, pointing away from the light
	float zNear, zFar;	// depth-plane span along n (world units)
	if ( isParallel ) {
		// parallel: shadows travel opposite the (normalized) lightCenter direction
		n = vLight->lightDef->parms.lightCenter;
		if ( n.Normalize() == 0.0f ) {
			n.Set( 0.0f, 0.0f, 1.0f );		// same default as R_DeriveLightData
		}
		n = -n;
		// pancake: catch casters far toward the light (ceilings, skylights, terrain)
		zNear = C * n - 8192.0f;
		zFar  = C * n + R;
	} else {
		// oversize omni: perspective from the light origin, subtending the sphere
		const idVec3 O = vLight->globalLightOrigin;
		n = C - O;
		const float dist = n.Normalize();
		if ( dist <= R * 1.05f ) {
			return false;		// light inside/near the covered region: no usable frustum -> stencil
		}
		// depth-plane span in ABSOLUTE n·P terms (n·C == n·O + dist), matching the
		// depth plane below which dots world positions directly
		zNear = C * n - R;
		zFar  = C * n + R;
		// build the S/T planes about the light origin below; fall through with n set
	}

	idVec3 rightV = ( idMath::Fabs( n.z ) < 0.99f ) ? ( n.Cross( idVec3( 0, 0, 1 ) ) ) : ( n.Cross( idVec3( 1, 0, 0 ) ) );
	rightV.Normalize();
	idVec3 upV = rightV.Cross( n );

	// planes in the a*x+b*y+c*z+d form shadow_sm consumes: s=dot(P,S), t=dot(P,T),
	// q=dot(P,Q), depth=dot(P,F); ndc = (2s-q, 2t-q, ., q)
	float fitWidth = 2.0f * R;		// world width the map spans at the fit center (ortho exact)
	if ( isParallel ) {
		// ortho: s = 0.5 + (P-C)·right/(2R); q = 1; depth spans [zNear, zFar] along n
		rhiSunPlanes[0].SetNormal( rightV / ( 2.0f * R ) );
		rhiSunPlanes[0][3] = 0.5f - ( C * rightV ) / ( 2.0f * R );
		rhiSunPlanes[1].SetNormal( upV / ( 2.0f * R ) );
		rhiSunPlanes[1][3] = 0.5f - ( C * upV ) / ( 2.0f * R );
		rhiSunPlanes[2].SetNormal( vec3_origin );
		rhiSunPlanes[2][3] = 1.0f;
	} else {
		// perspective from O: with p = P - O, z = p·n, tanT covering the sphere:
		// s/q = 0.5 + (p·right)/(2 z tanT), q = z  ->  S = 0.5*n + right/(2 tanT)
		const idVec3 O = vLight->globalLightOrigin;
		const float dist = ( C - O ).Length();
		const float tanT = R / idMath::Sqrt( dist * dist - R * R );
		fitWidth = 2.0f * dist * tanT;		// frustum width at the fit center
		idVec3 sN = 0.5f * n + rightV / ( 2.0f * tanT );
		rhiSunPlanes[0].SetNormal( sN );
		rhiSunPlanes[0][3] = -( sN * O );
		idVec3 tN = 0.5f * n + upV / ( 2.0f * tanT );
		rhiSunPlanes[1].SetNormal( tN );
		rhiSunPlanes[1][3] = -( tN * O );
		rhiSunPlanes[2].SetNormal( n );
		rhiSunPlanes[2][3] = -( n * O );
	}
	// depth plane: 0..1 over [zNear, zFar] along n (both species)
	rhiSunPlanes[3].SetNormal( n / ( zFar - zNear ) );
	rhiSunPlanes[3][3] = -zNear / ( zFar - zNear );

	// ---- target + cache ----
	const int mapHi = idMath::ClampInt( 256, 4096, glConfig.maxTextureSize );
	const int size = idMath::ClampInt( 256, mapHi, r_shadowMapSize.GetInteger() );	// base res; no radius tiering (the fit IS the sizing)
	const int lightIndex = vLight->lightDef->index;
	bool dynamic = false;
	unsigned long long token = RB_RHI_CubeToken( vLight, 0.0f, size, &dynamic );
	// fold the quantized fit into the token: a moved view = new planes = re-render;
	// an idle view = identical planes = static-cache hit. R rides along because every
	// plane scales with it and it changes with fov (scripted zooms, g_fov) even while
	// C and range hold still — without it a fov change would sample a stale map
	// through mismatched planes.
	token = RB_RHI_HashBytes( token, C.ToFloatPtr(), 3 * (int)sizeof( float ) );
	token = RB_RHI_HashBytes( token, &range, (int)sizeof( range ) );
	token = RB_RHI_HashBytes( token, &R, (int)sizeof( R ) );
	bool hit = false;
	rhiShadowMap = dynamic ? 0 : RB_RHI_Acquire2DTarget( r, lightIndex, size, token, hit );
	if ( rhiShadowMap == 0 ) {
		rhiShadowMap = RB_RHI_ShadowPoolTarget( r, false, -SHADOW_TIER_MIN, size );	// scratch fallback (base tier)
	}
	rhiShadowMapSize = size;
	rhiSunTexelWorld = fitWidth / (float)size;	// for the normal-offset bias (set on cache hits too)
	if ( rhiShadowMap == 0 ) {
		return false;
	}
	if ( hit ) {
		rhiMapCacheHits++;
		return true;		// planes re-derived above are bit-identical to the cached render
	}
	rhiMapCacheRendered++;

	rhi::ClearArgs clear;
	memset( &clear, 0, sizeof( clear ) );
	clear.depth = true;
	r->BeginTargetPass( rhiShadowMap, &clear );
	RB_RHI_ShadowCasterChain( r, vLight->shadowMapCasters, prog, rhiSunPlanes );
	r->EndPass();
	return true;
}

// RB_RHI_ShadowMapPassSun's decline test without rendering, for an oversize OMNI light: true
// when the sun pass would turn it down (no casters, or the light sits inside / near the fitted
// view sphere) and it falls through to the cube path. Used only by the cube downscale plan
// (r_shadowMapBudgetDownscale) to predict which lights take a cube; keep in step with the fit above.
static bool RB_RHI_SunFitDeclines( const viewDef_t *viewDef, const viewLight_t *vLight ) {
	if ( !vLight->shadowMapCasters || !vLight->lightDef ) {
		return true;
	}
	const float range = r_shadowMapSunRange.GetFloat();
	const idVec3 org = viewDef->renderView.vieworg;
	const idVec3 fwd = viewDef->renderView.viewaxis[0];
	const float tx = idMath::Tan( DEG2RAD( viewDef->renderView.fov_x * 0.5f ) );
	const float ty = idMath::Tan( DEG2RAD( viewDef->renderView.fov_y * 0.5f ) );
	idVec3 C = org + fwd * ( 0.5f * range );
	const float R = idMath::Sqrt( 0.25f + tx * tx + ty * ty ) * range;
	const float grid = R / 32.0f;
	for ( int i = 0; i < 3; i++ ) {
		C[i] = idMath::Rint( C[i] / grid ) * grid;
	}
	idVec3 n = C - vLight->globalLightOrigin;
	const float dist = n.Normalize();
	return dist <= R * 1.05f;
}

/*
===================
Point-light (omni) cube shadow maps
===================
*/

// The six cube faces in the standard GL convention: (forward, up) pairs for a camera
// at the light looking along each axis. Rendering GL face N with this basis makes the
// depth we store line up with the face GL selects when interaction.frag samples with
// the world-space light->frag direction — so no coordinate juggling is needed.
static const idVec3 cubeFaceForward[6] = {
	idVec3(  1,  0,  0 ), idVec3( -1,  0,  0 ),
	idVec3(  0,  1,  0 ), idVec3(  0, -1,  0 ),
	idVec3(  0,  0,  1 ), idVec3(  0,  0, -1 ) };
static const idVec3 cubeFaceUp[6] = {
	idVec3(  0, -1,  0 ), idVec3(  0, -1,  0 ),
	idVec3(  0,  0,  1 ), idVec3(  0,  0, -1 ),
	idVec3(  0, -1,  0 ), idVec3(  0, -1,  0 ) };

// column-major (GL) 4x4 multiply: out = a * b
static void RB_RHI_Mat4Mul( const float a[16], const float b[16], float out[16] ) {
	for ( int c = 0; c < 4; c++ ) {
		for ( int rr = 0; rr < 4; rr++ ) {
			out[c * 4 + rr] = a[0 * 4 + rr] * b[c * 4 + 0] + a[1 * 4 + rr] * b[c * 4 + 1]
			                + a[2 * 4 + rr] * b[c * 4 + 2] + a[3 * 4 + rr] * b[c * 4 + 3];
		}
	}
}

// 90-degree perspective * look-at-from-origin for one cube face. Geometry fed to this
// is already in light-relative, world-oriented space (shadow_sm_cube.vert). gl_FragDepth
// overrides depth, so near/far only bound clipping.
static void RB_RHI_CubeFaceViewProj( int face, float range, float m[16] ) {
	const idVec3 &f = cubeFaceForward[face];
	idVec3 s = f.Cross( cubeFaceUp[face] );
	s.Normalize();
	idVec3 u = s.Cross( f );

	// view (world->view), eye at origin, looking down -z along f
	float V[16];
	V[0] = s.x;  V[4] = s.y;  V[8]  = s.z;  V[12] = 0.0f;
	V[1] = u.x;  V[5] = u.y;  V[9]  = u.z;  V[13] = 0.0f;
	V[2] = -f.x; V[6] = -f.y; V[10] = -f.z; V[14] = 0.0f;
	V[3] = 0.0f; V[7] = 0.0f; V[11] = 0.0f; V[15] = 1.0f;

	const float n = 1.0f;
	const float fr = ( range > n + 1.0f ) ? range : ( n + 1.0f );
	float P[16];
	memset( P, 0, sizeof( P ) );
	P[0]  = 1.0f;						// 1/tan(45) : 90-degree horizontal fov
	P[5]  = 1.0f;						// 90-degree vertical fov (aspect 1)
	P[10] = -( fr + n ) / ( fr - n );
	P[11] = -1.0f;
	P[14] = -( 2.0f * fr * n ) / ( fr - n );

	RB_RHI_Mat4Mul( P, V, m );			// m = P * V
}

// Gribb-Hartmann frustum planes from a light-relative view-projection, translated into
// world space (origin at the light). R_CullLocalBox uses OUTWARD-pointing planes — it
// culls when a box's corners are all on the positive (outside) side, or its sphere
// center is farther than its radius on the positive side — so we negate the standard
// (inward) Gribb-Hartmann planes to match. Normalized so the radius test is correct.
static void RB_RHI_ExtractWorldFrustum( const float m[16], const idVec3 &lightOrigin, idPlane out[6] ) {
	// rows of the column-major matrix
	float row[4][4];
	for ( int i = 0; i < 4; i++ ) {
		row[i][0] = m[0 + i]; row[i][1] = m[4 + i]; row[i][2] = m[8 + i]; row[i][3] = m[12 + i];
	}
	static const int   axis[6] = { 0, 0, 1, 1, 2, 2 };		// left/right, bottom/top, near/far
	static const float sign[6] = { 1.0f, -1.0f, 1.0f, -1.0f, 1.0f, -1.0f };
	for ( int p = 0; p < 6; p++ ) {
		idPlane pl;
		// negated (outward): the interior is the negative half-space, as R_CullLocalBox expects
		for ( int k = 0; k < 4; k++ ) {
			pl[k] = -( row[3][k] + sign[p] * row[axis[p]][k] );
		}
		// normalize all four components (idPlane::Normalize leaves d unscaled, which
		// would break the radius test in R_CullLocalBox)
		float inv = idMath::InvSqrt( pl[0] * pl[0] + pl[1] * pl[1] + pl[2] * pl[2] );
		pl[0] *= inv; pl[1] *= inv; pl[2] *= inv; pl[3] *= inv;
		out[p] = pl.Translate( lightOrigin );	// light-relative -> world
	}
}

// One cube face of a point light's occluder depth. Same caster rules + perforated
// coverage as the 2D pass; adds a per-face frustum cull so a face only pays for the
// geometry actually inside its 90-degree cone.
static void RB_RHI_ShadowCasterChainCube( rhi::RHI *r, const drawSurf_t *surf, rhi::ShaderHandle prog,
                                          const float faceViewProj[16], const idPlane facePlanes[6],
                                          const idVec3 &globalLightOrigin, float range,
                                          casterFilter_t filter ) {
	for ( ; surf; surf = surf->nextOnLight ) {
		const srfTriangles_t *tri = surf->geo;
		if ( !tri || ( !tri->ambientCache && !tri->gpuSkinVB ) || !tri->numIndexes ) {
			continue;
		}
		if ( !RB_RHI_ShadowCasterAllowed( surf ) ) {
			continue;
		}
		// static/dynamic split (r_shadowMapCacheSplit): render only the layer we're
		// filling. CF_ALL (legacy) keeps every allowed caster.
		if ( filter != CF_ALL ) {
			const bool dyn = RB_RHI_CasterIsDynamic( surf );
			if ( ( filter == CF_STATIC && dyn ) || ( filter == CF_DYNAMIC && !dyn ) ) {
				continue;
			}
		}
		// per-face cull: skip casters whose world bounds miss this face's cone
		if ( R_CullLocalBox( tri->bounds, surf->space->modelMatrix, 6, facePlanes ) ) {
			continue;
		}

		rhi::RenderParams parms;
		memset( &parms, 0, sizeof( parms ) );
		memcpy( parms.mvpMatrix, faceViewProj, sizeof( parms.mvpMatrix ) );

		idVec3 localLight;
		R_GlobalPointToLocal( surf->space->modelMatrix, globalLightOrigin, localLight );
		parms.localLightOrigin[0] = localLight.x;
		parms.localLightOrigin[1] = localLight.y;
		parms.localLightOrigin[2] = localLight.z;

		const float *mm = surf->space->modelMatrix;
		for ( int rowi = 0; rowi < 3; rowi++ ) {
			float *dst = rowi == 0 ? parms.modelMatrixRow0 : ( rowi == 1 ? parms.modelMatrixRow1 : parms.modelMatrixRow2 );
			dst[0] = mm[rowi]; dst[1] = mm[rowi + 4]; dst[2] = mm[rowi + 8]; dst[3] = mm[rowi + 12];
		}
		parms.shadowParms[3] = range;		// radial-distance normalizer

		int smCull;
		bool perforatedCaster;
		idImage *coverImage = RB_RHI_SetupCasterCoverage( surf, parms, smCull, perforatedCaster );
		// the cube face view-projections rasterize the opposite winding to the
		// projected 2D pass, so front/back are reversed here: swap them back so
		// r_shadowMapCull's "second-depth" (back) still means faces facing away
		// from the light (verified: cull 1 showed nothing, 0/2 worked).
		if ( smCull == CT_FRONT_SIDED ) {
			smCull = CT_BACK_SIDED;
		} else if ( smCull == CT_BACK_SIDED ) {
			smCull = CT_FRONT_SIDED;
		}

		// DUDE tessellation: cast the point-light shadow from the deformed surface too
		// (same dudeTessPN + dudeTessDisplace as zfill / the lit passes). GL3 never tessellates.
		idImage *bumpImg = NULL;
		bool useDeform = false;
		const bool tess = RB_RHI_TessOrDeform( surf, tri, useDeform );
		if ( tess ) {
			RB_RHI_SetTessParms( parms );
			bumpImg = RB_RHI_TessBumpForZfill( surf, parms );	// sets bumpMatrix; tese displaces
		}

		rhi::BufferHandle vb, ib;
		int vertOfs, idxOfs;
		RB_RHI_StreamAmbient( r, tri, vb, vertOfs, ib, idxOfs );

		rhi::BufferHandle ub;
		int uniOfs = r->AllocUniforms( &parms, sizeof( parms ), &ub );

		rhi::PipelineDesc pd;
		pd.stateBits = GLS_DEPTHFUNC_LESS;
		pd.shader = prog;
		pd.vertexLayout = rhi::VL_DRAWVERT;
		pd.cullType = smCull;
		pd.tessellate = tess;
		RB_RHI_BindTessHeight( surf, tess );	// DUDE: unit 15 signed height (docs/tessellation.md)

		RB_RHI_BindUnit( 0, coverImage );
		if ( tess ) {
			RB_RHI_BindUnit( 1, bumpImg );	// shadow_sm_cube.tese displacement source (unit 0 is coverage)
		}
		r->BindPipeline( pd );

		rhi::DrawArgs da;
		memset( &da, 0, sizeof( da ) );
		da.vertexBuffer = useDeform ? tri->tessDeformVB : vb;
		da.vertexOffset = useDeform ? 0 : vertOfs;
		da.indexBuffer = useDeform ? tri->tessDeformIB : ib;
		da.firstIndex = useDeform ? 0 : ( idxOfs / (int)sizeof( glIndex_t ) );
		da.indexCount = useDeform ? tri->tessDeformIndexes : tri->numIndexes;
		da.uniformBuffer = ub;
		da.uniformOffset = uniOfs;
		da.uniformSize = sizeof( parms );
		RB_RHI_VkTextures( da );		// VK: coverage (unit 0) + bump (unit 1 when tessellating) into DrawArgs
		r->Draw( da );

		backEnd.pc.c_shadowElements++;
		rhiShadowCubeCasters++;
		if ( perforatedCaster ) {
			rhiShadowPerfCasters++;
		}
	}
}

// TEMP live-tuning knob to test the point-light cube shadow dead-zone: scales the
// radial-depth normalizer AND the cube far plane together. If cranking this up makes
// far/floor shadows reappear, `range` was clipping/clamping distant occluders.
idCVar r_shadowMapPointRangeScale( "r_shadowMapPointRangeScale", "1", CVAR_RENDERER | CVAR_FLOAT,
	"scale point-light cube shadow range (far plane + depth normalizer)", 0.1f, 32.0f );

// Skip rasterizing occluders into cube faces whose 90-degree cone can't overlap the
// camera view frustum: such a face is never sampled by a visible receiver, so its
// geometry is pure waste. The face is still cleared (seamless cube sampling can bleed
// one texel across an edge), just not drawn into. Off = render all 6 faces always.
idCVar r_shadowMapFaceCull( "r_shadowMapFaceCull", "1", CVAR_RENDERER | CVAR_ARCHIVE | CVAR_BOOL,
	"cull cube-shadow faces that fall outside the view frustum (big win at high resolution)" );

// True when the whole view frustum (its 8 corners) lies on the outside of one of the
// outward-pointing face-cone planes -> the face and the view are provably disjoint, so
// nothing the player can see samples this face. Conservative: never culls a face the
// view actually overlaps, so no visible shadow is lost.
static bool RB_RHI_ViewOutsideFaceCone( const idPlane facePlanes[6], const idVec3 corners[8] ) {
	for ( int p = 0; p < 6; p++ ) {
		int c = 0;
		for ( ; c < 8; c++ ) {
			if ( facePlanes[p].Distance( corners[c] ) <= 0.0f ) {
				break;			// this corner is inside -> plane doesn't separate
			}
		}
		if ( c == 8 ) {
			return true;		// all 8 corners outside this plane -> disjoint
		}
	}
	return false;
}

// distance used to normalize radial depth: the light's box reach plus any lightCenter
// offset, so every lit caster maps into [0,1].
static float RB_RHI_PointLightRange( const viewLight_t *vLight ) {
	float range = vLight->lightDef->parms.lightRadius.Length()
	            + vLight->lightDef->parms.lightCenter.Length();
	range *= r_shadowMapPointRangeScale.GetFloat();
	return range < 1.0f ? 1.0f : range;
}

/*
===================
Static point-light cube shadow cache (r_shadowMapCache)

Profiling showed cube-map *generation* dominated the frame (re-rendering ~60
static lights every frame). Most point lights and their casters never move, so
their cube never changes. Each cached light keeps its own persistent cube target;
each frame we hash the light + its caster set into a token and, if it matches the
stored one, skip the entire 6-face render and just sample the cube. VRAM is bounded
by r_shadowMapCacheMB (uncached lights fall back to the shared scratch pool and
regenerate every frame, exactly as before).
===================
*/
// Bounded by the point-light budget (r_shadowMapPointLimit maxes at 128) and by the
// backend's render-target table (GL3 MAX_RENDER_TARGETS). VRAM caps live usage lower.
#define MAX_SHADOW_CUBE_CACHE 128

struct shadowCubeCache_t {
	int						lightIndex;		// idRenderLightLocal::index; -1 = free slot
	rhi::RenderTargetHandle	rt;
	int						size;			// face resolution of rt
	unsigned long long		token;			// invalidation hash of light + casters
	unsigned long long		lightTok;		// light-pose-only sub-hash (r_shadowMapCacheDebug: classify a warm miss as light-moved vs caster-moved)
	unsigned long long		faceTok[6];		// per-face token (r_shadowMapCachePerFace): re-render only the cube faces a mover dirtied
	int						lastFrame;		// for LRU eviction
	int						lastUseFrame;	// tr.frameCount of the last use (thrash guard, RB_RHI_CubeSlotEvictable)
	size_t					bytes;			// VRAM cost estimate
};
static shadowCubeCache_t rhiCubeCache[MAX_SHADOW_CUBE_CACHE];
static size_t rhiCubeCacheBytes = 0;		// sum of live entries' bytes
// The 2D (projected/spot) map cache's bytes. Both caches share ONE VRAM budget (RB_RHI_CacheBudgetBytes,
// RB_RHI_MakeShadowRoom): at high preset sizes a 2D map is no longer small (3600^2 = ~52 MB, 32 slots =
// ~1.6 GB), and left outside the budget it grew all session and squeezed the cube cache (GitHub #4, #30).
static size_t rhiMapCacheBytes = 0;
static int rhiMapEvictions = 0;				// budget evictions of 2D maps, cumulative (VRAM watch)
static int rhiCubeEvictionsTotal = 0;		// cube budget + slot evictions, cumulative (VRAM watch)
static int rhiVramWatchGen = 0;				// bumped on world teardown: the VRAM watch restarts its baseline
static size_t RB_RHI_ShadowCacheBytes() {
	return rhiCubeCacheBytes + rhiMapCacheBytes;
}
// forward decl: frees least-recently-used cubes / 2D maps until 'need' more bytes fit the shared budget
static bool RB_RHI_MakeShadowRoom( rhi::RHI *r, size_t need );
static int rhiCubeCacheFrameNo = 0;			// bumped once per view
// r_shadowMapDebug: cache hits (render skipped) vs misses (rendered) this view.
static int rhiCubeCacheHits = 0;
static int rhiCubeCacheMiss = 0;
// r_shadowMapDebug diagnostics: lights whose caster set contains an animated (non
// DM_STATIC) occluder, and lights that fell back to the scratch pool (budget/off/full).
static int rhiCubeCacheDynamic = 0;
static int rhiCubeCacheScratch = 0;
// r_shadowMapMaxUpdates: cube re-renders spent this view (cold misses + serviced stale
// misses), and stale misses deferred to a later frame because the budget was spent.
static int rhiCubeUpdatesSpent = 0;
static int rhiCubeCacheDeferred = 0;
// r_shadowMapCacheDebug: rendered misses split by cause + LRU evictions this view. Cold =
// fresh slot (light new to the cache or evicted and returned); warm-caster = an occluder in
// the light's volume moved; warm-light = the light's own pose changed. These say which
// caching lever matters (per-face / static-dynamic split vs eviction-budget tuning).
static int rhiCubeMissCold = 0;
static int rhiCubeMissWarmCaster = 0;
static int rhiCubeMissWarmLight = 0;
static int rhiCubeEvictions = 0;
static int rhiCubeSlotEvictions = 0;		// slot table full under budget: LRU slot recycled
// r_shadowMapCacheDebug: point lights that used the static/dynamic split this view — a
// moving-caster light kept CACHED for its world layer instead of bypassing the cache.
static int rhiCubeCacheSplit = 0;
static int rhiCubeCacheRtMoving = 0;	// point lights served by a ray instead of any cube (r_rtMovingLights)

// depth24 cube cost: 6 faces, 4 bytes/texel (GL pads DEPTH_COMPONENT24 to 32-bit).
static size_t RB_RHI_CubeBytes( int size ) {
	return (size_t)6 * (size_t)size * (size_t)size * 4;
}

// resolved shadow-cache VRAM budget in bytes.
//   r_shadowMapCacheMB > 0 : that many MB (explicit).
//   r_shadowMapCacheMB == 0 : unlimited.
//   r_shadowMapCacheMB  < 0 : AUTO -- give the cache the VRAM actually free, minus a safety
//                             reserve of 25% of the card's VRAM (at least 768 MB), so static cubes
//                             rarely evict yet VRAM never fills to the brim (eviction + re-render is
//                             the frame-time cost we want to avoid). "Free" is measured live via VMA
//                             (VK_EXT_memory_budget): budget - (usage - ourCacheBytes) is the space
//                             left after everything NON-shadow the app has allocated, and we keep a
//                             reserve on top for transient growth (streaming, RT scene). This scales
//                             to the card (a 24 GB GPU gets a far bigger cache than a 8 GB one) instead
//                             of a blind half-of-VRAM. Falls back to the old half-VRAM on GL3 / no query.
// Note: under r_rtAllLights (with a live TLAS) no shadow maps render, so the cache is force-flushed in
// RB_RHI_ResetShadowTallies and this budget never actually governs anything - it's moot, by design.
static size_t RB_RHI_CacheBudgetBytes() {
	const int mb = r_shadowMapCacheMB.GetInteger();
	if ( mb > 0 ) {
		return (size_t)mb * 1024 * 1024;	// explicit cap
	}
	if ( mb == 0 ) {
		return (size_t)-1;					// unlimited
	}
	// --- AUTO (-1) ---
	// Recompute at most once per view (rhiCubeCacheFrameNo), with hysteresis, so the budget is
	// stable within a view and doesn't flap frame-to-frame (a flapping budget would itself cause
	// the evict/re-cache churn we're trying to kill).
	static size_t autoBudget = 0;
	static int    autoFrame  = -1;
	if ( autoFrame != rhiCubeCacheFrameNo ) {
		autoFrame = rhiCubeCacheFrameNo;
		rhi::RHI *r = rhi::GetRHI();
		uint64_t usage = 0, budget = 0;
		if ( r != NULL && r->GetDeviceLocalMemory( usage, budget ) && budget > 0 ) {
			// what everything NON-shadow currently holds (both shadow caches' own bytes don't count against it)
			const size_t shadowBytes = RB_RHI_ShadowCacheBytes();
			const uint64_t nonShadow = ( usage > shadowBytes ) ? ( usage - shadowBytes ) : 0;
			// safety reserve: 25% of the card's VRAM, at least 768 MB. ~8% let a 3600^2 cube cache
			// (~311 MB a light) fill a 12 GB card to the brim, and 20% still left long sessions near
			// the limit (GitHub #4: on Windows an over-budget app is paged to system RAM - the GPU
			// idles and the frame rate collapses). The reserve leaves the driver, other apps and
			// transient growth (streaming, RT scene) their room.
			const uint64_t totalVram = glConfig.vidMemMB > 0 ? (uint64_t)glConfig.vidMemMB * 1024 * 1024 : budget;
			uint64_t reserve = totalVram / 4;
			const uint64_t minReserve = (uint64_t)768 * 1024 * 1024;
			if ( reserve < minReserve ) { reserve = minReserve; }
			int64_t target = (int64_t)budget - (int64_t)nonShadow - (int64_t)reserve;
			const int64_t floorBytes = (int64_t)256 * 1024 * 1024;	// always allow a little cache
			if ( target < floorBytes ) { target = floorBytes; }
			// hysteresis: only move the committed budget when the target shifts by > ~5% of VRAM,
			// so a transient usage blip doesn't trigger an eviction wave.
			const uint64_t band = budget / 20;
			if ( autoBudget == 0 || (uint64_t)llabs( target - (int64_t)autoBudget ) > band ) {
				autoBudget = (size_t)target;
			}
		} else if ( autoBudget == 0 ) {
			// GL3 / query failed: the old half-of-VRAM heuristic (2 GB fallback).
			const int vram = glConfig.vidMemMB > 0 ? glConfig.vidMemMB : 2048;
			autoBudget = (size_t)( vram / 2 ) * 1024 * 1024;
		}
	}
	return autoBudget;
}

// FNV-1a over a byte range, folded into an accumulator.
static unsigned long long RB_RHI_HashBytes( unsigned long long h, const void *data, size_t n ) {
	const unsigned char *p = (const unsigned char *)data;
	for ( size_t i = 0; i < n; i++ ) {
		h = ( h ^ p[i] ) * 1099511628211ULL;
	}
	return h;
}

// One caster's identity+transform hash: entityDef index, model matrix, and geometry identity
// (pointer + index count + cache handle — a dynamic model gets a fresh ambient cache each frame,
// so this flips and invalidates it). Shared by the whole-light token and the per-face tokens so
// the two can never disagree about what a caster contributes.
static unsigned long long RB_RHI_CasterHash( const drawSurf_t *surf ) {
	unsigned long long c = 1469598103934665603ULL;			// FNV offset basis
	const idRenderEntityLocal *edef = surf->space ? surf->space->entityDef : NULL;
	const int idx = edef ? edef->index : -1;
	c = RB_RHI_HashBytes( c, &idx, sizeof( idx ) );
	c = RB_RHI_HashBytes( c, surf->space->modelMatrix, 16 * sizeof( float ) );
	const void *geo = surf->geo;
	c = RB_RHI_HashBytes( c, &geo, sizeof( geo ) );
	if ( surf->geo ) {
		c = RB_RHI_HashBytes( c, &surf->geo->numIndexes, sizeof( surf->geo->numIndexes ) );
		c = RB_RHI_HashBytes( c, &surf->geo->ambientCache, sizeof( surf->geo->ambientCache ) );
		// a GPU-skinned caster with r_gpuSkinNoUpload has no per-frame ambient-cache handle to flip,
		// so key the invalidation off gpuSkinFrame (bumped each frame it is re-skinned) — otherwise an
		// animating monster would cast a frozen cube shadow.
		if ( surf->geo->gpuSkinVB ) {
			c = RB_RHI_HashBytes( c, &surf->geo->gpuSkinFrame, sizeof( surf->geo->gpuSkinFrame ) );
		}
	}
	return c;
}

// Invalidation token: the light pose/reach plus every caster's identity and
// transform. A moving light, a swinging door (modelMatrix), or an animating monster
// (regenerated geometry / cache handle) all change the token and force a re-render;
// a fully static light hashes identically every frame and stays cached. The caster
// contributions are summed so frame-to-frame reordering of the list doesn't matter.
static unsigned long long RB_RHI_CubeToken( const viewLight_t *vLight, float range, int size,
                                            bool *outDynamic, unsigned long long *outLightTok,
                                            bool staticOnly ) {
	unsigned long long h = 1469598103934665603ULL;			// FNV offset basis
	h = RB_RHI_HashBytes( h, vLight->globalLightOrigin.ToFloatPtr(), 3 * sizeof( float ) );
	h = RB_RHI_HashBytes( h, vLight->lightDef->parms.lightCenter.ToFloatPtr(), 3 * sizeof( float ) );
	h = RB_RHI_HashBytes( h, &vLight->lightDef->parms.axis, sizeof( idMat3 ) );
	h = RB_RHI_HashBytes( h, &range, sizeof( range ) );
	h = RB_RHI_HashBytes( h, &size, sizeof( size ) );
	// perforated shadow strength bakes a dither into the map (shadow_sm*.frag), so
	// tuning the slider must re-render cached maps to show up
	const float perfStrength = r_shadowMapPerforatedStrength.GetFloat();
	h = RB_RHI_HashBytes( h, &perfStrength, sizeof( perfStrength ) );

	bool dynamic = false;
	unsigned long long casters = 0;
	for ( const drawSurf_t *surf = vLight->shadowMapCasters; surf; surf = surf->nextOnLight ) {
		// animated/particle casters (monsters, ragdolls) change every frame, so a light
		// touching one can never cache-hit; flag it so the caller keeps it on the scratch
		// path instead of wasting a persistent slot + VRAM on it.
		const bool dyn = RB_RHI_CasterIsDynamic( surf );
		if ( dyn ) {
			dynamic = true;
		}
		// staticOnly (r_shadowMapCacheSplit): fold only the static casters into the token,
		// so a mover walking past a static light doesn't invalidate its cached (static) cube.
		// The movers get their own scratch cube instead. Must match CF_STATIC in the render.
		if ( staticOnly && dyn ) {
			continue;
		}
		casters += RB_RHI_CasterHash( surf );
	}
	if ( outDynamic ) {
		*outDynamic = dynamic;
	}
	if ( outLightTok ) {
		*outLightTok = h;		// light-pose-only sub-hash (before folding in the caster set)
	}
	return h ^ casters;
}

// Per-face invalidation tokens (r_shadowMapCachePerFace). faceTok[f] = the light-pose hash XOR
// the summed per-caster hashes of the occluders that actually rasterize into face f — using the
// SAME allow + R_CullLocalBox test the render (RB_RHI_ShadowCasterChainCube) uses, so a face's
// token can never miss a caster the render would draw there (which would leave a stale shadow).
// The light pose is in every face's hash, so a moved light flips all six -> the whole cube
// re-renders. Computed only on a warm miss, to find which faces a mover dirtied.
static void RB_RHI_CubeFaceTokens( const viewLight_t *vLight, float range, int size,
                                   unsigned long long faceTok[6], bool staticOnly ) {
	unsigned long long h = 1469598103934665603ULL;
	h = RB_RHI_HashBytes( h, vLight->globalLightOrigin.ToFloatPtr(), 3 * sizeof( float ) );
	h = RB_RHI_HashBytes( h, vLight->lightDef->parms.lightCenter.ToFloatPtr(), 3 * sizeof( float ) );
	h = RB_RHI_HashBytes( h, &vLight->lightDef->parms.axis, sizeof( idMat3 ) );
	h = RB_RHI_HashBytes( h, &range, sizeof( range ) );
	h = RB_RHI_HashBytes( h, &size, sizeof( size ) );
	const float perfStrength = r_shadowMapPerforatedStrength.GetFloat();
	h = RB_RHI_HashBytes( h, &perfStrength, sizeof( perfStrength ) );

	idPlane facePlanes[6][6];
	for ( int f = 0; f < 6; f++ ) {
		float vp[16];
		RB_RHI_CubeFaceViewProj( f, range, vp );
		RB_RHI_ExtractWorldFrustum( vp, vLight->globalLightOrigin, facePlanes[f] );
	}
	unsigned long long faceCasters[6] = { 0, 0, 0, 0, 0, 0 };
	for ( const drawSurf_t *surf = vLight->shadowMapCasters; surf; surf = surf->nextOnLight ) {
		const srfTriangles_t *tri = surf->geo;
		if ( !tri || ( !tri->ambientCache && !tri->gpuSkinVB ) || !tri->numIndexes ) {
			continue;
		}
		if ( !RB_RHI_ShadowCasterAllowed( surf ) ) {
			continue;
		}
		// static/dynamic split: the per-face tokens gate the cached (static) cube, so on a
		// split light they must ignore movers — exactly as the static whole-cube token does.
		if ( staticOnly && RB_RHI_CasterIsDynamic( surf ) ) {
			continue;
		}
		const unsigned long long c = RB_RHI_CasterHash( surf );
		for ( int f = 0; f < 6; f++ ) {
			// !R_CullLocalBox == the box overlaps this face's cone == the render draws it here
			if ( !R_CullLocalBox( tri->bounds, surf->space->modelMatrix, 6, facePlanes[f] ) ) {
				faceCasters[f] += c;
			}
		}
	}
	for ( int f = 0; f < 6; f++ ) {
		faceTok[f] = h ^ faceCasters[f];
	}
}

// Pick the render target for this light's cube. On a cache hit, returns the stored
// target and sets hit=true so the caller skips the render. On a miss it returns a
// persistent target to render into (token stored for next frame), evicting least-
// recently-used entries to stay under budget. Returns 0 when caching is off or the
// light can't fit the budget -> caller uses the shared scratch pool instead.
//
// 'stale' is set true only for a warm miss: an existing slot that already holds this
// light's previous cube (a moving rigid caster changed the token). Such a light can be
// deferred by r_shadowMapMaxUpdates -- its old cube is still sampleable for a frame.
// For that case the new token is NOT committed here; the caller writes it via *pendingSlot
// once it commits to re-rendering, so a deferred light stays a miss and is retried next
// frame. A cold miss (fresh slot, no prior contents) leaves stale=false and must render.
// Thrash guard: a cube used this frame or the frame before belongs to the working set. When the
// point lights in view didn't fit the budget, evicting such a cube only to re-create and re-render
// it a frame later churned whole render targets every frame (a 3600^2 cube is ~311 MB; one comm1
// view evicted and re-created ~70 a frame, at 1 fps). Lights that don't fit take the scratch cube
// instead: rendered each frame, but nothing is freed or allocated.
static bool RB_RHI_CubeSlotEvictable( const shadowCubeCache_t &s ) {
	return s.rt != 0 && s.lastFrame != rhiCubeCacheFrameNo && tr.frameCount - s.lastUseFrame >= 2;
}

static rhi::RenderTargetHandle RB_RHI_AcquireCubeTarget( rhi::RHI *r, int lightIndex, int size,
                                                         unsigned long long token, unsigned long long lightTok,
                                                         bool &hit, bool &stale, shadowCubeCache_t **pendingSlot ) {
	hit = false;
	stale = false;
	*pendingSlot = NULL;
	if ( !r_shadowMapCache.GetBool() ) {
		return 0;
	}

	// existing slot for this light? A slot is free when it holds no target (rt == 0);
	// this is the canonical test because the static array is zero-initialized, so a
	// fresh slot has rt == 0 and lightIndex == 0 (a valid index) — keying "free" off
	// lightIndex would never see the startup slots as available.
	shadowCubeCache_t *e = NULL;
	int firstFree = -1;
	for ( int i = 0; i < MAX_SHADOW_CUBE_CACHE; i++ ) {
		if ( rhiCubeCache[i].rt && rhiCubeCache[i].lightIndex == lightIndex ) {
			e = &rhiCubeCache[i];
			break;
		}
		if ( firstFree < 0 && rhiCubeCache[i].rt == 0 ) {
			firstFree = i;
		}
	}

	if ( e ) {
		// context lost after vid_restart -> stored handle no longer valid
		if ( r->GetRenderTargetImage( e->rt ) == 0 ) {
			rhiCubeCacheBytes -= e->bytes;
			if ( firstFree < 0 ) {
				firstFree = (int)( e - rhiCubeCache );	// this slot is now reusable
			}
			e->lightIndex = -1; e->rt = 0; e->bytes = 0; e->token = 0;
			e = NULL;
		} else if ( e->size == size ) {
			e->lastFrame = rhiCubeCacheFrameNo;	// touched this view -> not LRU-evictable
			e->lastUseFrame = tr.frameCount;
			if ( e->token == token ) {
				hit = true;						// reuse -> skip the whole render
				return e->rt;
			}
			// warm miss: the old cube is still valid to sample, so leave the stored token
			// alone and let the caller decide whether to re-render now or defer a frame
			// (r_shadowMapMaxUpdates). The caller commits the new token via *pendingSlot.
			stale = true;
			*pendingSlot = e;
			return e->rt;
		} else {
			// resolution changed (adaptive tier): drop and reallocate below
			r->DestroyRenderTarget( e->rt );
			rhiCubeCacheBytes -= e->bytes;
			e->lightIndex = -1; e->rt = 0; e->bytes = 0;
			if ( firstFree < 0 ) {
				firstFree = (int)( e - rhiCubeCache );
			}
			e = NULL;
		}
	}

	// need a new target: enforce the shared VRAM budget by evicting the least-recently-used cubes
	// or 2D maps (never one in the working set) until the newcomer fits
	const size_t need = RB_RHI_CubeBytes( size );
	if ( !RB_RHI_MakeShadowRoom( r, need ) ) {
		return 0;				// the lights in view don't fit -> scratch, nothing evicted
	}
	if ( firstFree < 0 ) {		// the room may have come from cube slots
		for ( int i = 0; i < MAX_SHADOW_CUBE_CACHE; i++ ) {
			if ( rhiCubeCache[i].rt == 0 ) {
				firstFree = i;
				break;
			}
		}
	}
	// slot table full while under budget: every point light met since the map loaded
	// still holds its slot, so evict the least-recently-used one not touched this frame
	// (as the 2D cache does). Without this, past 128 lights every new light re-rendered
	// its scratch cube each frame until the next map load.
	if ( firstFree < 0 ) {
		int victim = -1;
		for ( int i = 0; i < MAX_SHADOW_CUBE_CACHE; i++ ) {
			if ( RB_RHI_CubeSlotEvictable( rhiCubeCache[i] )
			     && ( victim < 0 || rhiCubeCache[i].lastFrame < rhiCubeCache[victim].lastFrame ) ) {
				victim = i;
			}
		}
		if ( victim < 0 ) {
			return 0;			// every slot in the working set -> scratch
		}
		r->DestroyRenderTarget( rhiCubeCache[victim].rt );
		rhiCubeCacheBytes -= rhiCubeCache[victim].bytes;
		rhiCubeCache[victim].lightIndex = -1;
		rhiCubeCache[victim].rt = 0;
		rhiCubeCache[victim].bytes = 0;
		rhiCubeSlotEvictions++;		// r_shadowMapCacheDebug: "evict N+M slot"
		rhiCubeEvictionsTotal++;
		firstFree = victim;
	}

	rhi::RenderTargetHandle rt = r->CreateRenderTargetCube( rhi::IF_DEPTH24, size );
	if ( rt == 0 ) {
		return 0;
	}
	RB_RHI_ForgetTexBinds();	// create() disturbed unit 0's cached bind
	shadowCubeCache_t &slot = rhiCubeCache[firstFree];
	slot.lightIndex = lightIndex;
	slot.rt = rt;
	slot.size = size;
	slot.token = token;			// we are about to render this token's geometry
	slot.lightTok = lightTok;	// r_shadowMapCacheDebug classification baseline
	for ( int f = 0; f < 6; f++ ) { slot.faceTok[f] = 0; }	// per-face baseline; caller fills it after the cold render
	slot.lastFrame = rhiCubeCacheFrameNo;
	slot.lastUseFrame = tr.frameCount;
	slot.bytes = need;
	rhiCubeCacheBytes += need;
	*pendingSlot = &slot;		// cold miss: hand the slot back so the caller stores per-face tokens
	return rt;					// hit stays false -> caller renders
}

// Drop every cached cube (context loss / explicit reset). Handles may already be
// dead after vid_restart, so only destroy live ones the backend still knows.
static void RB_RHI_ResetCubeCache( rhi::RHI *r ) {
	for ( int i = 0; i < MAX_SHADOW_CUBE_CACHE; i++ ) {
		if ( rhiCubeCache[i].rt && r && r->GetRenderTargetImage( rhiCubeCache[i].rt ) != 0 ) {
			r->DestroyRenderTarget( rhiCubeCache[i].rt );
		}
		rhiCubeCache[i].lightIndex = -1;
		rhiCubeCache[i].rt = 0;
		rhiCubeCache[i].bytes = 0;
		rhiCubeCache[i].token = 0;
	}
	rhiCubeCacheBytes = 0;
}

// ---- Budget downscale (r_shadowMapBudgetDownscale) -------------------------------
// Opt-in; lowers fidelity. When the point lights in view need more cube VRAM than the cache
// budget, the thrash guard above keeps the working set resident and the overflow lights
// re-render into the scratch cube every frame at full size. With this on, a per-view plan
// (RB_RHI_PlanCubeDownscale, before the light loop) halves the cube resolution of the FARTHEST
// lights first -- each down to a quarter of its tier size, never below 256 -- until the set
// fits, so they stay cached: softer distant shadows instead of a per-frame re-render.
// Every size change reallocates the light's slot and re-renders it (a hitch), so the plan is
// sticky: a downscaled light grows back only when the set still fits with
// CUBE_DOWNSCALE_MARGIN_PCT of the budget to spare and its last change is
// CUBE_DOWNSCALE_HOLD_FRAMES old, one light per view; and the farthest-first order ranks lights
// that are already down a little farther (CUBE_DOWNSCALE_KEY_HYST), so two lights at similar
// distances don't trade sizes as the player moves. Shrinking is never delayed (the set must fit).
// Only the primary view plans; subviews (mirrors, cameras) see a different light set and would
// flip shared lights every frame, so they apply the primary view's plan as it stands. The table
// holds downscaled lights only: no entry = full tier size. Off (the default) it stays empty
// and every lookup returns the tier size, so the cube path is unchanged.
#define MAX_CUBE_DOWNSCALE			256
#define CUBE_DOWNSCALE_MAX_SHIFT	2		// at most a quarter of the tier resolution
#define CUBE_DOWNSCALE_MIN_SIZE		256		// never plan a face below this
#define CUBE_DOWNSCALE_MARGIN_PCT	12		// budget headroom a downscaled light needs to grow back
#define CUBE_DOWNSCALE_HOLD_FRAMES	60		// ...and frames since its last size change
#define CUBE_DOWNSCALE_BUDGET_VIEWS	8		// budget history the plan reads (see RB_RHI_PlanCubeDownscale)
static const float CUBE_DOWNSCALE_KEY_HYST = 0.25f;	// a downscaled light ranks this much farther per step
struct cubeDownscale_t {
	int		lightIndex;			// idRenderLightLocal::index
	int		shift;				// planned halvings of the tier size; 0 = free entry
	int		lastSeenFrame;		// rhiCubeCacheFrameNo of the last plan that included it (LRU)
	int		lastChangeFrame;	// tr.frameCount of its last size change (grow-back hold)
};
static cubeDownscale_t rhiCubeDownscale[MAX_CUBE_DOWNSCALE];
static size_t rhiCubeDownscaleBudget[CUBE_DOWNSCALE_BUDGET_VIEWS];	// the cache budget of the last planned views
static int rhiCubeDownscaleBudgetNum = 0;
static bool rhiCubeDownscaleActive = false;	// the cvar was on: state to drop when it goes off
static int rhiCubeDownscaled = 0;			// r_shadowMapCacheDebug: cube lights at a downscaled size this view

// Scratch / dynamic-layer cubes for downscaled lights. Their face sizes aren't tier sizes, so
// they can't share the per-tier scratch pool (rhiShadowCubePool): alternating sizes there would
// destroy and recreate a tier slot light after light. A small pool keyed by exact face size
// instead, recycled least-recently-used (a slot this view already used only as a last resort).
#define SHADOW_DOWN_POOL 8
struct shadowDownSlot_t {
	rhi::RenderTargetHandle	rt;
	int						size;
	int						lastFrame;		// rhiCubeCacheFrameNo of its last use
};
static shadowDownSlot_t rhiShadowCubeDownPool[SHADOW_DOWN_POOL];

// `size` halved `shift` times, never below the floor (a light near it shrinks fewer steps,
// a small one not at all).
static int RB_RHI_CubeDownscaleSize( int size, int shift ) {
	while ( shift > 0 && ( size >> shift ) < CUBE_DOWNSCALE_MIN_SIZE ) {
		shift--;
	}
	return size >> shift;
}

static cubeDownscale_t *RB_RHI_FindCubeDownscale( int lightIndex ) {
	for ( int i = 0; i < MAX_CUBE_DOWNSCALE; i++ ) {
		if ( rhiCubeDownscale[i].shift > 0 && rhiCubeDownscale[i].lightIndex == lightIndex ) {
			return &rhiCubeDownscale[i];
		}
	}
	return NULL;
}

// The cube face size a light uses this view: its tier size, or the planned downscale of it.
// Identity while r_shadowMapBudgetDownscale is off.
static int RB_RHI_PlannedCubeSize( int lightIndex, int tierSize ) {
	if ( !r_shadowMapBudgetDownscale.GetBool() ) {
		return tierSize;
	}
	const cubeDownscale_t *e = RB_RHI_FindCubeDownscale( lightIndex );
	return e ? RB_RHI_CubeDownscaleSize( tierSize, e->shift ) : tierSize;
}

// Record the plan's shift for a light (0 = full size: frees its entry). A full table recycles
// the entry least recently planned (a light long out of view); if every entry was planned this
// view, returns false and the light stays at full size.
static bool RB_RHI_SetCubeDownscale( int lightIndex, int shift, bool changed ) {
	cubeDownscale_t *e = RB_RHI_FindCubeDownscale( lightIndex );
	if ( shift <= 0 ) {
		if ( e ) {
			memset( e, 0, sizeof( *e ) );
		}
		return true;
	}
	if ( e == NULL ) {
		int victim = -1;
		for ( int i = 0; i < MAX_CUBE_DOWNSCALE; i++ ) {
			const cubeDownscale_t &c = rhiCubeDownscale[i];
			if ( c.shift <= 0 ) {
				victim = i;
				break;
			}
			if ( c.lastSeenFrame != rhiCubeCacheFrameNo
			     && ( victim < 0 || c.lastSeenFrame < rhiCubeDownscale[victim].lastSeenFrame ) ) {
				victim = i;
			}
		}
		if ( victim < 0 ) {
			return false;
		}
		e = &rhiCubeDownscale[victim];
		e->lightIndex = lightIndex;
	}
	e->shift = shift;
	e->lastSeenFrame = rhiCubeCacheFrameNo;
	if ( changed ) {
		e->lastChangeFrame = tr.frameCount;
	}
	return true;
}

// A scratch (or dynamic-layer) cube of exactly `size` for a downscaled light. Returns 0 only if
// creation failed; the caller then falls back to the tier's full-size scratch cube.
static rhi::RenderTargetHandle RB_RHI_DownscaledPoolTarget( rhi::RHI *r, int size ) {
	int freeSlot = -1, oldSlot = -1, usedSlot = -1;
	for ( int i = 0; i < SHADOW_DOWN_POOL; i++ ) {
		shadowDownSlot_t &s = rhiShadowCubeDownPool[i];
		if ( s.rt && r->GetRenderTargetImage( s.rt ) == 0 ) {
			s.rt = 0;		// lost context (vid_restart)
			s.size = 0;
		}
		if ( s.rt && s.size == size ) {
			s.lastFrame = rhiCubeCacheFrameNo;
			return s.rt;
		}
		if ( s.rt == 0 ) {
			if ( freeSlot < 0 ) { freeSlot = i; }
		} else if ( s.lastFrame != rhiCubeCacheFrameNo ) {
			if ( oldSlot < 0 || s.lastFrame < rhiShadowCubeDownPool[oldSlot].lastFrame ) { oldSlot = i; }
		} else if ( usedSlot < 0 ) {
			usedSlot = i;	// in use this view: still safe to replace (destruction is deferred), only churnier
		}
	}
	const int slot = ( freeSlot >= 0 ) ? freeSlot : ( ( oldSlot >= 0 ) ? oldSlot : usedSlot );
	shadowDownSlot_t &s = rhiShadowCubeDownPool[slot];
	if ( s.rt ) {
		r->DestroyRenderTarget( s.rt );
	}
	s.rt = r->CreateRenderTargetCube( rhi::IF_DEPTH24, size );
	s.size = s.rt ? size : 0;
	s.lastFrame = rhiCubeCacheFrameNo;
	RB_RHI_ForgetTexBinds();				// create() disturbed unit 0's cached bind
	return s.rt;
}

// Drop every downscale decision and the exact-size scratch cubes: the cvar went off (lights
// return to full size) or the world is torn down (light indices get reused).
static void RB_RHI_FreeCubeDownscale( rhi::RHI *r ) {
	for ( int i = 0; i < SHADOW_DOWN_POOL; i++ ) {
		shadowDownSlot_t &s = rhiShadowCubeDownPool[i];
		if ( s.rt && r && r->GetRenderTargetImage( s.rt ) != 0 ) {
			r->DestroyRenderTarget( s.rt );
		}
		s.rt = 0;
		s.size = 0;
		s.lastFrame = 0;
	}
	memset( rhiCubeDownscale, 0, sizeof( rhiCubeDownscale ) );
	rhiCubeDownscaleBudgetNum = 0;
	rhiCubeDownscaleActive = false;
}

// The plan changed a light's size: drop its cached cube before the light loop, so the VRAM a
// downscale frees is there for every light this view (the loop allocates first-come; a light
// ahead of this one would otherwise still see the old, bigger cube and spill to scratch for a
// frame). The light then cold-renders at its new size -- what AcquireCubeTarget's
// resolution-changed path would have done when it got there.
static void RB_RHI_DropResizedCube( rhi::RHI *r, int lightIndex, int size ) {
	for ( int i = 0; i < MAX_SHADOW_CUBE_CACHE; i++ ) {
		shadowCubeCache_t &s = rhiCubeCache[i];
		if ( s.rt && s.lightIndex == lightIndex ) {
			if ( s.size != size ) {
				if ( r->GetRenderTargetImage( s.rt ) != 0 ) {
					r->DestroyRenderTarget( s.rt );
				}
				rhiCubeCacheBytes -= s.bytes;
				s.lightIndex = -1;
				s.rt = 0;
				s.bytes = 0;
				s.token = 0;
			}
			return;
		}
	}
}

// ---- Static 2D (projected/spot) shadow-map cache ---------------------------------
// The 2D analogue of the point-cube cache above. Projected depth maps are small (a
// 1024^2 DEPTH24 map is ~4 MB), so this skips the VRAM budget/byte accounting the cube
// cache needs: a small fixed slot table keyed by light index, LRU-evicted only when the
// table is full. Same hit/skip semantics -- a static projected light re-renders its map
// only when it or a caster moves. Gated on r_shadowMapCache (shared with the cube cache).
#define MAX_SHADOW_2D_CACHE 32
struct shadow2DCache_t {
	int						lightIndex;		// idRenderLightLocal::index; -1 = free slot
	rhi::RenderTargetHandle	rt;
	int						size;			// map resolution of rt
	unsigned long long		token;			// invalidation hash of light + casters
	int						lastFrame;		// LRU key; shares rhiCubeCacheFrameNo
	int						lastUseFrame;	// tr.frameCount of the last use: the cube cache's thrash guard
	size_t					bytes;			// VRAM cost estimate (counted in rhiMapCacheBytes)
};
static shadow2DCache_t rhiMapCache[MAX_SHADOW_2D_CACHE];

// depth24 2D map cost: 4 bytes/texel, as RB_RHI_CubeBytes
static size_t RB_RHI_MapBytes( int size ) {
	return (size_t)size * (size_t)size * 4;
}

static bool RB_RHI_MapSlotEvictable( const shadow2DCache_t &s ) {
	return s.rt != 0 && s.lastFrame != rhiCubeCacheFrameNo && tr.frameCount - s.lastUseFrame >= 2;
}

static void RB_RHI_FreeMapSlot( rhi::RHI *r, shadow2DCache_t &s ) {
	if ( s.rt && r->GetRenderTargetImage( s.rt ) != 0 ) {
		r->DestroyRenderTarget( s.rt );
	}
	rhiMapCacheBytes -= Min( rhiMapCacheBytes, s.bytes );
	s.lightIndex = -1;
	s.rt = 0;
	s.bytes = 0;
	s.token = 0;
}

/*
===================
RB_RHI_MakeShadowRoom

Frees cached shadow maps until 'need' more bytes fit RB_RHI_CacheBudgetBytes, the one budget the cube
and 2D caches share. The victim is the least-recently-used evictable entry of either kind (both stamp
rhiCubeCacheFrameNo; the thrash guard keeps the working set - anything used this or last frame). When
even evicting everything evictable would not make room, nothing is freed and it returns false: the
caller renders into scratch, as freeing a few maps and then falling back anyway was pure churn.
===================
*/
static bool RB_RHI_MakeShadowRoom( rhi::RHI *r, size_t need ) {
	const size_t budget = RB_RHI_CacheBudgetBytes();
	if ( RB_RHI_ShadowCacheBytes() + need <= budget ) {
		return true;
	}
	size_t evictable = 0;
	for ( int i = 0; i < MAX_SHADOW_CUBE_CACHE; i++ ) {
		if ( RB_RHI_CubeSlotEvictable( rhiCubeCache[i] ) ) {
			evictable += rhiCubeCache[i].bytes;
		}
	}
	for ( int i = 0; i < MAX_SHADOW_2D_CACHE; i++ ) {
		if ( RB_RHI_MapSlotEvictable( rhiMapCache[i] ) ) {
			evictable += rhiMapCache[i].bytes;
		}
	}
	if ( RB_RHI_ShadowCacheBytes() - Min( RB_RHI_ShadowCacheBytes(), evictable ) + need > budget ) {
		return false;
	}
	while ( RB_RHI_ShadowCacheBytes() + need > budget ) {
		int cube = -1, map = -1;
		for ( int i = 0; i < MAX_SHADOW_CUBE_CACHE; i++ ) {
			if ( RB_RHI_CubeSlotEvictable( rhiCubeCache[i] )
			     && ( cube < 0 || rhiCubeCache[i].lastFrame < rhiCubeCache[cube].lastFrame ) ) {
				cube = i;
			}
		}
		for ( int i = 0; i < MAX_SHADOW_2D_CACHE; i++ ) {
			if ( RB_RHI_MapSlotEvictable( rhiMapCache[i] )
			     && ( map < 0 || rhiMapCache[i].lastFrame < rhiMapCache[map].lastFrame ) ) {
				map = i;
			}
		}
		if ( cube < 0 && map < 0 ) {
			return false;
		}
		if ( map < 0 || ( cube >= 0 && rhiCubeCache[cube].lastFrame <= rhiMapCache[map].lastFrame ) ) {
			shadowCubeCache_t &v = rhiCubeCache[cube];
			r->DestroyRenderTarget( v.rt );
			rhiCubeCacheBytes -= Min( rhiCubeCacheBytes, v.bytes );
			v.lightIndex = -1;
			v.rt = 0;
			v.bytes = 0;
			rhiCubeEvictions++;			// r_shadowMapCacheDebug: VRAM-pressure churn signal
			rhiCubeEvictionsTotal++;
		} else {
			RB_RHI_FreeMapSlot( r, rhiMapCache[map] );
			rhiMapEvictions++;
		}
	}
	return true;
}

// Pick the 2D target for this projected light. On a hit returns the stored map and sets
// hit=true so the caller skips the render; on a miss returns a persistent target to
// render into (token stored for next frame). Returns 0 (caching off, or every slot
// already used this frame) so the caller drops to the shared scratch pool, exactly as
// the pre-cache code always did.
static rhi::RenderTargetHandle RB_RHI_Acquire2DTarget( rhi::RHI *r, int lightIndex, int size,
                                                       unsigned long long token, bool &hit ) {
	hit = false;
	if ( !r_shadowMapCache.GetBool() ) {
		return 0;
	}
	shadow2DCache_t *e = NULL;
	int firstFree = -1;
	for ( int i = 0; i < MAX_SHADOW_2D_CACHE; i++ ) {
		if ( rhiMapCache[i].rt && rhiMapCache[i].lightIndex == lightIndex ) {
			e = &rhiMapCache[i];
			break;
		}
		if ( firstFree < 0 && rhiMapCache[i].rt == 0 ) {
			firstFree = i;
		}
	}
	if ( e ) {
		if ( r->GetRenderTargetImage( e->rt ) == 0 ) {		// context lost (vid_restart)
			if ( firstFree < 0 ) {
				firstFree = (int)( e - rhiMapCache );
			}
			rhiMapCacheBytes -= Min( rhiMapCacheBytes, e->bytes );
			e->lightIndex = -1; e->rt = 0; e->token = 0; e->bytes = 0;
			e = NULL;
		} else if ( e->size == size ) {
			e->lastFrame = rhiCubeCacheFrameNo;
			e->lastUseFrame = tr.frameCount;
			if ( e->token == token ) {
				hit = true;						// unchanged -- skip the render
				return e->rt;
			}
			e->token = token;					// moved: re-render into the same target
			return e->rt;
		} else {
			RB_RHI_FreeMapSlot( r, *e );		// tier/resolution changed: reallocate
			if ( firstFree < 0 ) {
				firstFree = (int)( e - rhiMapCache );
			}
			e = NULL;
		}
	}
	// the shared shadow budget: evict least-recently-used cubes / maps until this map fits
	const size_t need = RB_RHI_MapBytes( size );
	if ( !RB_RHI_MakeShadowRoom( r, need ) ) {
		return 0;							// the maps in view don't fit -> scratch
	}
	if ( firstFree < 0 ) {					// the room may have come from 2D slots
		for ( int i = 0; i < MAX_SHADOW_2D_CACHE; i++ ) {
			if ( rhiMapCache[i].rt == 0 ) {
				firstFree = i;
				break;
			}
		}
	}
	// need a slot: evict the least-recently-used entry not touched this frame
	if ( firstFree < 0 ) {
		int victim = -1;
		for ( int i = 0; i < MAX_SHADOW_2D_CACHE; i++ ) {
			if ( rhiMapCache[i].rt && rhiMapCache[i].lastFrame != rhiCubeCacheFrameNo
			     && tr.frameCount - rhiMapCache[i].lastUseFrame >= 2
			     && ( victim < 0 || rhiMapCache[i].lastFrame < rhiMapCache[victim].lastFrame ) ) {
				victim = i;
			}
		}
		if ( victim < 0 ) {
			return 0;						// every slot used this or last frame -> scratch
		}
		RB_RHI_FreeMapSlot( r, rhiMapCache[victim] );
		rhiMapEvictions++;
		firstFree = victim;
	}
	rhi::RenderTargetHandle rt = r->CreateRenderTarget( rhi::IF_DEPTH24, size, size );
	if ( rt == 0 ) {
		return 0;
	}
	RB_RHI_ForgetTexBinds();				// create() disturbed unit 0's cached bind
	shadow2DCache_t &slot = rhiMapCache[firstFree];
	slot.lightIndex = lightIndex;
	slot.rt = rt;
	slot.size = size;
	slot.token = token;
	slot.lastFrame = rhiCubeCacheFrameNo;
	slot.lastUseFrame = tr.frameCount;
	slot.bytes = need;
	rhiMapCacheBytes += need;
	return rt;							// hit stays false -> caller renders
}

// Drop every cached 2D map (context loss / cache toggled off / world teardown).
static void RB_RHI_Reset2DCache( rhi::RHI *r ) {
	for ( int i = 0; i < MAX_SHADOW_2D_CACHE; i++ ) {
		if ( rhiMapCache[i].rt && r && r->GetRenderTargetImage( rhiMapCache[i].rt ) != 0 ) {
			r->DestroyRenderTarget( rhiMapCache[i].rt );
		}
		rhiMapCache[i].lightIndex = -1;
		rhiMapCache[i].rt = 0;
		rhiMapCache[i].token = 0;
		rhiMapCache[i].bytes = 0;
	}
	rhiMapCacheBytes = 0;
}

/*
===================
RB_RHI_FreeShadowCubeCache

Public reset, called from idRenderWorldLocal::FreeDefs. A map change or world
teardown frees every light def, so any cached cube keyed to those light indices is
stale (and the next map will reuse those indices). Drop the whole cache here so a
new level can't sample a previous level's cube, and reclaim the VRAM immediately
instead of waiting for LRU eviction. No-op when the backend isn't up or the cache
is already empty. The GL resource deletes run on the main thread between frames,
where the context is current — the same place image purges and R_FreeDerivedData
already free GL objects.
===================
*/
static void RB_RHI_ResetLightBudgetHyst();		// defined with the hysteresis helpers below
static void RB_RHI_ResetRtMovingTrack();		// defined with the moving-light tracker below

// Drop every CPU-side render-target handle the world backend caches across frames
// (shadow map/cube + adaptive pools, SSAO + its temporal history, SSR + its history,
// and the normal G-buffer). These handles are indices into the backend's render-target
// table; after a vid_restart that table is torn down and rebuilt from scratch, so a
// surviving handle would alias a freshly-allocated, unrelated target and paint garbage
// (or reuse a dead GL name from the destroyed context). The matching GPU objects are
// freed by GL3Backend::Shutdown in one sweep over the whole table — this only forgets
// the handles + their cached sizes/validity so each buffer is lazily recreated against
// the new context. Driven by RB_RHI_Shutdown (RhiBackend.cpp).
// DUDE sub-native FSR2: the scene-only post passes' own display-size capture of the upscaled composite
// (RB_RHI_CaptureSceneForPost: chromatic aberration, motion blur), so _currentRender stays at the render size all frame
static rhi::ImageHandle	rhiChromaCompositeCap = 0;
static int				rhiChromaCapW = 0, rhiChromaCapH = 0;
// DUDE motion blur (RB_RHI_MotionBlurPrepare / RB_RHI_MotionBlur): the per-pixel blur vectors, the per-row tile
// maxima, the tile maxima and the neighbour maxima (all RGBA16F)
static rhi::RenderTargetHandle rhiMbPrepRT = 0, rhiMbRowRT = 0, rhiMbTileRT = 0, rhiMbNeighbourRT = 0;
static int				rhiMbPrepW = 0, rhiMbPrepH = 0, rhiMbRowW = 0, rhiMbRowH = 0;
static int				rhiMbTileW = 0, rhiMbTileH = 0, rhiMbNbW = 0, rhiMbNbH = 0;
// DUDE: Prey's glow overlay (RB_RHI_PreyGlowBegin/End): the reduced 256x256 glow and the blur's ping-pong
static const int		PREY_GLOW_SIZE = 256;
static rhi::RenderTargetHandle rhiPreyGlowRT[2] = { 0, 0 };

void RB_RHI_ResetWorldTargets( void ) {
	rhiPreyGlowRT[0] = rhiPreyGlowRT[1] = 0;							// Prey's glow overlay targets
	rhiChromaCompositeCap = 0;	rhiChromaCapW = rhiChromaCapH = 0;		// the backend freed the image
	rhiMbPrepRT = rhiMbRowRT = rhiMbTileRT = rhiMbNeighbourRT = 0;		// motion blur targets
	rhiMbPrepW = rhiMbPrepH = rhiMbRowW = rhiMbRowH = rhiMbTileW = rhiMbTileH = rhiMbNbW = rhiMbNbH = 0;
	rhiShadowMap = 0;			rhiShadowMapSize = 0;
	rhiShadowCube = 0;			rhiShadowCubeSize = 0;	rhiShadowCubeDyn = 0;	rhiShadowCubeDynScale = 1.0f;
	for ( int i = 0; i < SHADOW_NTIERS; i++ ) {
		rhiShadowMapPool[i].rt  = 0;	rhiShadowMapPool[i].size  = 0;
		rhiShadowCubePool[i].rt = 0;	rhiShadowCubePool[i].size = 0;
	}
	for ( int i = 0; i < SHADOW_DOWN_POOL; i++ ) {		// r_shadowMapBudgetDownscale's exact-size scratch cubes
		rhiShadowCubeDownPool[i].rt = 0;	rhiShadowCubeDownPool[i].size = 0;
	}

	rhiSsaoRT = rhiSsaoBlurRT = rhiSsaoResultRT = 0;
	rhiSsaoW = rhiSsaoH = rhiSsaoViewW = rhiSsaoViewH = 0;
	rhiSsaoAppliedThisView = false;
	rhiSsaoDepthMipRT = 0;		rhiSsaoDepthMipW = rhiSsaoDepthMipH = rhiSsaoDepthMipLevels = 0;
	rhiSsaoHistRT[0] = rhiSsaoHistRT[1] = 0;
	rhiSsaoHistIdx = 0;			rhiSsaoHistW = rhiSsaoHistH = 0;
	rhiSsaoHistValid = false;	RB_RHI_TemporalResetCam();	RB_RHI_MotionResetCache();
	rhiRtaoRayRT = 0;			rhiRtaoW = rhiRtaoH = 0;
	rhiReStirDIRT = 0;			rhiReStirDIW = rhiReStirDIH = 0;	// ReSTIR DI target stale after a lost context
	rhiReStirDIPairRT[0] = rhiReStirDIPairRT[1] = 0;	rhiReStirDILastWritten = -1;	rhiReStirDIPrevRT = 0;
	rhiReStirDIGuideRT = 0;		rhiReStirDIGuideW = rhiReStirDIGuideH = 0;
	rhiReStirDIVelRT = 0;		rhiReStirDIVelW = rhiReStirDIVelH = 0;
	rhiReStirDIPrevValid = false;								// no valid reprojection history across a lost context
	rhiReStirDIGradRT[0] = rhiReStirDIGradRT[1] = 0;	rhiReStirDIGradW = rhiReStirDIGradH = 0;	// R1
	rhiReStirDIGradConfRT[0] = rhiReStirDIGradConfRT[1] = 0;	rhiReStirDIGradConfW = rhiReStirDIGradConfH = 0;
	rhiReStirDIDisoccMixRT = 0;
	rhiReStirDIGradConfValid = false;	rhiReStirDIGatherPrevValid = false;
	rhiReStirDIYoungRT[0] = rhiReStirDIYoungRT[1] = 0;	rhiReStirDIYoungW = rhiReStirDIYoungH = 0;	rhiReStirDIYoungValid = false;
	s_diLightMapBuf = 0;	s_diLightMapAddr = 0;
	rhiReStirDIGiBuf = 0;	rhiReStirDIGiAddr = 0;	rhiReStirDIGiCells = 0;	// the boost's GI side buffer
	rhiReStirDIGiRT = 0;	rhiReStirDIGiW = rhiReStirDIGiH = 0;	rhiReStirDIGiPrevValid = false;	// the separate bounce's NRD input
	rhiFlashVplBuf = 0;	rhiFlashVplAddr = 0;	rhiFlashVplRT = 0;	rhiFlashVplW = rhiFlashVplH = 0;	// r_rtFlashBounce
	rhiFlashBounceRT = 0;	rhiFlashBounceW = rhiFlashBounceH = 0;	rhiFlashBounceThisView = false;	rhiRtgiFlashThisView = false;
	rhiFlashDirectReadyThisView = false;	rhiFlashDirectLitThisView = false;
	rhiFlashLowRT = 0;	rhiFlashLowW = rhiFlashLowH = 0;
	s_sceneLightSlotFrame[0] = s_sceneLightSlotFrame[1] = s_sceneLightSlotFrame[2] = -1;
	rhiRtaoVelRT = 0;			rhiRtaoVelW = rhiRtaoVelH = 0;
	rhiRtBlurRayRT = rhiRtBlurPingRT = rhiRtBlurMaskRT = rhiRtBlurTileRT[0] = rhiRtBlurTileRT[1] = 0;
	rhiRtBlurW = rhiRtBlurH = 0;	rhiRtBlurThisView = false;
	memset( rhiRtBlurSlots, 0, sizeof( rhiRtBlurSlots ) );		// handles died with the context
	rhiRtaoRanThisView = false;
	rhiRtaoResolveRT = 0;		rhiRtaoResolveW = rhiRtaoResolveH = 0;
	rhiRtaoDenoisedThisView = false;	rhiRtaoPrevValid = false;
	rhiReStirDIApplyThisView = false;	rhiReStirDIAppliedThisView = false;
	RB_RHI_DlssRRResetTargets();		// DLSS RR guide MRT (docs/dlss-ray-reconstruction.md)

	rhiSsrRT = 0;				rhiSsrW = rhiSsrH = 0;
	rhiSsrDepthMinRT = 0;		rhiSsrDepthMinW = rhiSsrDepthMinH = rhiSsrDepthMinLevels = 0;
	rhiSsrColorMipRT = 0;		rhiSsrColorMipW = rhiSsrColorMipH = rhiSsrColorMipLevels = 0;
	rhiSmokePyrRT = 0;			rhiSmokePyrW = rhiSmokePyrH = rhiSmokePyrLevels = 0;
	rhiSsrHistRT[0] = rhiSsrHistRT[1] = 0;
	rhiSsrHistIdx = 0;			rhiSsrHistW = rhiSsrHistH = 0;
	rhiSsrHistValid = false;
	rhiRtReflRT = 0;			rhiRtReflW = rhiRtReflH = 0;
	rhiVolRT = 0;	rhiVolBlurRT = 0;	rhiVolW = rhiVolH = 0;
	rhiVolUpRT = 0;	rhiVolHistRT[0] = rhiVolHistRT[1] = 0;	rhiVolFullW = rhiVolFullH = 0;	rhiVolHistValid = false;
	s_rtPerfBoxBuf = 0;			s_rtPerfBoxAddr = 0;		// perforated-caster boxes: same
	s_rtReflLightBuf = 0;		s_rtReflLightAddr = 0;		// RR16: handle is stale after a lost context; recreated lazily
	// RT irradiance cache (docs/rtx-irradiance-cache.md): its two GPU-only buffers, their device addresses and the resolve
	// program died with the context. Drop them WITHOUT DestroyBuffer (the old handles alias live resources of the new
	// backend) and re-arm the clear; Begin re-allocates and zeroes on the next cache frame. Without this a vid_restart
	// with the cache on made the gather write atomics through the stale device address = GPU page fault = device lost
	// (user, 2026-10-16).
	rhiRtgiCache.slotBuf = rhiRtgiCache.accumBuf = 0;
	rhiRtgiCache.slotAddr = rhiRtgiCache.accumAddr = 0;
	rhiRtgiCache.resolveProg = 0;
	rhiRtgiCache.readyThisView = rhiRtgiCache.resolvedThisView = false;
	rhiRtgiCache.wasEnabled = false;
	rhiRtgiCache.clearPending = true;
	// RT light grid: same lesson - vid_restart frees every buffer and reissues handles; zero the grid handle (not
	// destroy) so the next Begin re-allocates instead of the fill writing through a stale device address (page fault).
	rhiRtLightGrid.gridBuf = 0;		rhiRtLightGrid.gridAddr = 0;	rhiRtLightGrid.fillProg = 0;
	rhiRtLightGrid.sizeKey = 0;		rhiRtLightGrid.wasEnabled = false;
	rhiRtLightGrid.readyThisView = rhiRtLightGrid.filledThisFrame = false;
	rhiRtReflHistRT[0] = rhiRtReflHistRT[1] = 0;
	rhiRtReflHistIdx = 0;		rhiRtReflHistW = rhiRtReflHistH = 0;
	rhiRtReflHistValid = false;

	rhiNormalRT = 0;			rhiNormalW = rhiNormalH = 0;
	rhiNormalReadyThisView = false;	rhiNormalMrt = false;	rhiNormalVel = false;	rhiNormalAlbedo = false;
	rhiNormalMrtThisView = false;	rhiNormalVelThisView = false;	rhiNormalAlbedoThisView = false;

	rhiBerserkTrailRT[0] = rhiBerserkTrailRT[1] = 0;
	rhiBerserkIdx = 0;			rhiBerserkW = rhiBerserkH = 0;
	rhiBerserkValid = false;	rhiBerserkLastTick = -100000;

	// forget the hell-time ping-pong slots too, so a vid_restart can't leave a stale handle
	// aliasing a reclaimed render-target slot (EnsureHelltimeTrail then reallocates cleanly).
	rhiHelltimeTrailRT[0] = rhiHelltimeTrailRT[1] = 0;
	rhiHelltimeIdx = 0;			rhiHelltimeW = rhiHelltimeH = 0;
	rhiHelltimeValid = false;	rhiHelltimeLastTick = -100000;
}

void RB_RHI_FreeShadowCubeCache() {
	if ( !glConfig.isInitialized ) {
		return;
	}
	RB_RHI_ResetCubeCache( rhi::GetRHI() );
	RB_RHI_Reset2DCache( rhi::GetRHI() );
	// light indices are reused by the next map; drop stale incumbency so a new level's
	// lights don't inherit a phantom budget bonus from the old one.
	RB_RHI_ResetLightBudgetHyst();
	RB_RHI_ResetRtMovingTrack();	// same reuse hazard: stale pose baselines would misread as movement
	RB_RHI_FreeCubeDownscale( rhi::GetRHI() );	// same: downscale decisions are keyed by light index
	rhiVramWatchGen++;							// a new map: the VRAM watch measures a fresh frame-time baseline
}

// Render a point light's occluder depth into `cubeTarget`, one 90-degree face at a time.
// renderFace[] gates which faces to (re)draw (per-face invalidation, lever A); faceCull skips
// faces whose cone can't reach the camera — valid only for a throwaway cube regenerated this
// frame, never a cached cube sampled from future angles. filter picks the static/dynamic layer
// (lever B) or CF_ALL for the whole caster set.
static void RB_RHI_RenderCubeFaces( rhi::RHI *r, viewLight_t *vLight, rhi::ShaderHandle prog,
                                    rhi::RenderTargetHandle cubeTarget, float range,
                                    const bool renderFace[6], bool faceCull, casterFilter_t filter ) {
	const idVec3 &L = vLight->globalLightOrigin;

	rhi::ClearArgs clear;
	memset( &clear, 0, sizeof( clear ) );
	clear.depth = true;

	// whole-face view-frustum cull: fetch the camera frustum corners once, then skip
	// the (expensive) occluder rasterization on any face whose cone can't reach the
	// view. The face is still cleared to far depth so seamless cube sampling reads it
	// as "lit" at shared edges — only the geometry, the dominant cost, is skipped.
	idVec3 viewCorners[8];
	const bool doCull = faceCull && r_shadowMapFaceCull.GetBool() && backEnd.viewDef;
	if ( doCull ) {
		backEnd.viewDef->viewFrustum.ToPoints( viewCorners );
	}

	for ( int face = 0; face < 6; face++ ) {
		if ( !renderFace[face] ) {
			continue;			// per-face invalidation: unchanged face keeps its cached depth
		}
		float vp[16];
		RB_RHI_CubeFaceViewProj( face, range, vp );
		idPlane planes[6];
		RB_RHI_ExtractWorldFrustum( vp, L, planes );

		const bool cullFace = doCull && RB_RHI_ViewOutsideFaceCone( planes, viewCorners );

		r->BeginCubeFacePass( cubeTarget, face, &clear );
		if ( !cullFace ) {
			// single complete occluder set (full ambientTris, view-independent); see the
			// shadowMapCasters comment in idInteraction::AddActiveInteraction
			RB_RHI_ShadowCasterChainCube( r, vLight->shadowMapCasters, prog, vp, planes, L, range, filter );
			rhiShadowCubeFaces++;
		} else {
			rhiShadowCubeFacesCulled++;
		}
		r->EndPass();
	}
}

/*
===================
RB_RHI_ShadowMapPassCube

Renders a point light's occluder depth into a cube target, one 90-degree face at a time
with per-face culling. With r_shadowMapCacheSplit a moving-caster light renders its world
occluders into the cached cube and its movers into a per-frame scratch cube (sampled as
min of the two). Returns false (→ stencil fallback) if the cube target can't be created.
===================
*/
static bool RB_RHI_ShadowMapPassCube( rhi::RHI *r, viewLight_t *vLight, rhi::ShaderHandle prog, float range ) {
	// cap the upper bound at what the GL context actually supports for cube maps, so
	// an 8192 request degrades gracefully on cards reporting less (GL 3.3 only
	// guarantees 1024). maxCubeMapSize is queried once at init.
	const int cubeHi = idMath::ClampInt( 128, 4096, glConfig.maxCubeMapSize );
	const int base = idMath::ClampInt( 128, cubeHi, r_shadowMapPointSize.GetInteger() );
	// adaptive per-light resolution from the light radius, pooled per tier (see the
	// 2D pass). rhiShadowCube/Size track the selected slot for the texel size and the
	// caller's GetRenderTargetImage sample.
	const float radius = vLight->lightDef->parms.lightRadius.Length();
	const int tier = RB_RHI_ShadowTier( radius );
	const int tierSize = RB_RHI_TierSize( base, tier, 128, cubeHi );
	const int lightIndex = vLight->lightDef->index;
	// r_shadowMapBudgetDownscale: the per-view plan may have halved this light's cube so the
	// lights in view fit the cache budget (RB_RHI_PlanCubeDownscale). The token folds the size,
	// so a planned change re-renders. size == tierSize whenever the cvar is off.
	int size = RB_RHI_PlannedCubeSize( lightIndex, tierSize );
	const bool downscaled = ( size != tierSize );
	if ( downscaled ) {
		rhiCubeDownscaled++;
	}

	// static cache lookup: on a hit the stored cube is unchanged, so we sample it and
	// skip the whole render. On a miss AcquireCubeTarget hands back a persistent target
	// (token stored); if caching is off or the light won't fit the budget it returns 0
	// and we fall back to the shared scratch pool that regenerates every frame.
	// static/dynamic split (r_shadowMapCacheSplit, lever B): a light with a moving/animated
	// caster normally bypasses the cache and regenerates the whole cube every frame. With the
	// split on we cache the STATIC (world) casters and re-render only the movers into a small
	// per-frame cube, sampling min(static, dynamic) in the interaction pass. The token then
	// folds static casters only, so a monster walking past a static light no longer invalidates
	// its cached cube.
	const bool split = r_shadowMapCacheSplit.GetBool();
	bool dynamic = false;
	unsigned long long lightTok = 0;
	const unsigned long long token = RB_RHI_CubeToken( vLight, range, size, &dynamic, &lightTok, /*staticOnly=*/split );
	bool hit = false;
	bool stale = false;
	shadowCubeCache_t *pendingSlot = NULL;
	rhi::RenderTargetHandle target = 0;
	bool splitActive = false;		// this light rendered a cached static + scratch dynamic pair
	if ( dynamic && split ) {
		// try to cache the static layer (static-only token). Hit / warm-miss / eviction all
		// behave exactly like a static light; only the render below is filtered to CF_STATIC.
		target = RB_RHI_AcquireCubeTarget( r, lightIndex, size, token, lightTok, hit, stale, &pendingSlot );
		splitActive = ( target != 0 );
	}
	if ( splitActive ) {
		rhiCubeCacheSplit++;
	} else if ( dynamic ) {
		// split off, or the static layer didn't fit the budget: legacy whole-cube scratch,
		// which costs no persistent VRAM slot and still gets per-face view-frustum culling.
		rhiCubeCacheDynamic++;
	} else {
		// fully static light: unchanged cached path.
		target = RB_RHI_AcquireCubeTarget( r, lightIndex, size, token, lightTok, hit, stale, &pendingSlot );
	}
	const bool cached = ( target != 0 );
	if ( !cached ) {
		if ( !dynamic ) {
			rhiCubeCacheScratch++;		// static light that didn't fit the VRAM budget
		}
		// a downscaled light re-renders its scratch cube at the reduced size too (cheaper fill);
		// should that fail, the tier's full-size scratch cube as without the downscale
		target = downscaled ? RB_RHI_DownscaledPoolTarget( r, size ) : 0;
		if ( target == 0 ) {
			size = tierSize;
			target = RB_RHI_ShadowPoolTarget( r, true, tier, size );
		}
	}
	rhiShadowCube = target;
	rhiShadowCubeSize = size;
	rhiShadowCubeDyn = 0;			// set below only if this light renders a dynamic layer
	rhiShadowCubeDynScale = 1.0f;
	if ( target == 0 ) {
		return false;
	}

	// Does the primary (static/combined) cube need a (re)render this frame? A hit or a
	// deferred warm miss reuses last frame's cube; a split light still re-renders its
	// dynamic layer below regardless.
	bool renderPrimary = true;
	if ( hit ) {
		rhiCubeCacheHits++;
		renderPrimary = false;			// unchanged since last frame
	} else if ( cached ) {
		// Update budget (r_shadowMapMaxUpdates): a warm miss can be deferred — its old cube
		// is still on the slot, so sample that this view and retry next frame. Cold misses
		// (stale == false) have no prior contents and must render regardless of budget.
		const int maxUpdates = r_shadowMapMaxUpdates.GetInteger();
		if ( stale && maxUpdates > 0 && rhiCubeUpdatesSpent >= maxUpdates ) {
			rhiCubeCacheDeferred++;
			renderPrimary = false;		// reuse last frame's cube; token left stale -> retried next view
		} else {
			rhiCubeCacheMiss++;
			// r_shadowMapCacheDebug: attribute this re-render. Cold = fresh slot (light new to the
			// cache or evicted and returned). Warm-light = the light-pose sub-hash differs from the
			// stored one (the light moved). Warm-caster = pose held, so an occluder in the light's
			// volume moved. Classify BEFORE the commit below overwrites the stored baseline.
			if ( !stale ) {
				rhiCubeMissCold++;
			} else if ( pendingSlot && lightTok != pendingSlot->lightTok ) {
				rhiCubeMissWarmLight++;
			} else {
				rhiCubeMissWarmCaster++;
			}
			rhiCubeUpdatesSpent++;
			if ( pendingSlot ) {
				pendingSlot->token = token;		// committing to the re-render: adopt the new token
				pendingSlot->lightTok = lightTok;
			}
		}
	}

	// Primary layer: the cached static cube on a split light (CF_STATIC), else the whole
	// caster set (CF_ALL). Skipped entirely on a hit / deferred warm miss.
	if ( renderPrimary ) {
		// Per-face invalidation (r_shadowMapCachePerFace, lever A): on a WARM miss re-render only the
		// faces a mover actually dirtied; clean faces keep their cached depth. A cold miss (fresh slot)
		// renders all six and stores the baseline; scratch (uncached) is untouched (renderFace all
		// true). On a split light the per-face tokens fold static casters only, matching the render.
		bool renderFace[6] = { true, true, true, true, true, true };
		if ( cached && pendingSlot ) {
			if ( r_shadowMapCachePerFace.GetBool() ) {
				unsigned long long faceTok[6];
				RB_RHI_CubeFaceTokens( vLight, range, size, faceTok, /*staticOnly=*/split );
				for ( int f = 0; f < 6; f++ ) {
					renderFace[f] = stale ? ( faceTok[f] != pendingSlot->faceTok[f] ) : true;
					pendingSlot->faceTok[f] = faceTok[f];	// adopt the new per-face baseline
				}
			} else {
				// per-face OFF: this miss re-renders all six faces but doesn't recompute the per-face
				// tokens, so the stored baseline goes stale. Zero it so a later r_shadowMapCachePerFace
				// 1 can't trust a frozen baseline and skip a face that has since changed (review D1) —
				// the next per-face-on warm miss then re-renders all six once and re-baselines.
				for ( int f = 0; f < 6; f++ ) {
					pendingSlot->faceTok[f] = 0;
				}
			}
		}
		// a cached cube is sampled from arbitrary future camera angles, so it must hold all six
		// faces (no view-frustum face cull); a scratch cube is regenerated this frame, so faces
		// outside the view are safe to skip.
		RB_RHI_RenderCubeFaces( r, vLight, prog, target, range, renderFace, /*faceCull=*/!cached,
		                        splitActive ? CF_STATIC : CF_ALL );
	}

	// Dynamic layer (split only): the movers, re-rendered every frame into a scratch cube.
	// The interaction pass samples min(static, dynamic), so a mover shadows through the
	// cached world cube without ever invalidating it. All six faces, view-frustum culled
	// (this cube lives one frame). Failing to get a scratch target just drops the dynamic
	// shadow this frame (the static shadow still shows); u_shadowCubeDyn stays unbound.
	if ( splitActive ) {
		// r_shadowMapSplitDynDrop: the dynamic cube re-renders every frame (it can never
		// cache), so its resolution is a pure per-frame fill cost — render it N tiers
		// below the static cube. Tier-canonical sizes keep the pool slots stable (no
		// recreate churn); floors at pool tier 0. The shader widens the dynamic PCF disc
		// and depth bias by the resulting ratio, so the movers' shadow reads as a
		// proportionally softer version of the same filter, not a blockier one.
		int tierDyn = tier;
		int sizeDyn = size;
		const int drop = idMath::ClampInt( 0, 2, r_shadowMapSplitDynDrop.GetInteger() );
		rhi::RenderTargetHandle dynTarget = 0;
		if ( downscaled ) {
			// r_shadowMapBudgetDownscale: the static cube is no tier size, so halve it `drop` times
			// into the exact-size pool. Never larger than the static cube, so the shader's ratio
			// gate (> 0.5) and its PCF/bias widening hold.
			sizeDyn = Max( 128, size >> drop );
			dynTarget = RB_RHI_DownscaledPoolTarget( r, sizeDyn );
		} else {
			if ( drop > 0 && tier > 0 ) {
				tierDyn = ( tier - drop > 0 ) ? ( tier - drop ) : 0;
				sizeDyn = RB_RHI_TierSize( base, tierDyn, 128, cubeHi );
			}
			dynTarget = RB_RHI_ShadowPoolTarget( r, true, tierDyn, sizeDyn );
		}
		if ( dynTarget != 0 && dynTarget != target ) {
			const bool allFaces[6] = { true, true, true, true, true, true };
			RB_RHI_RenderCubeFaces( r, vLight, prog, dynTarget, range, allFaces, /*faceCull=*/true, CF_DYNAMIC );
			rhiShadowCubeDyn = dynTarget;
			rhiShadowCubeDynScale = ( sizeDyn > 0 ) ? ( (float)size / (float)sizeDyn ) : 1.0f;
		}
	}
	return true;
}

// A point light may cube-shadow if it casts shadows at all and has interaction
// geometry — same rule as the projected path, minus the projected-vs-point test.
static bool RB_RHI_PointLightShadowEligible( const viewLight_t *vLight ) {
	if ( !vLight->lightDef || !vLight->lightDef->parms.pointLight || vLight->lightDef->parms.parallel ) {
		return false;
	}
	if ( !( vLight->localInteractions || vLight->globalInteractions ) ) {
		return false;
	}
	if ( vLight->lightDef->parms.noShadows || !vLight->lightShader->LightCastsShadows() ) {
		return false;
	}
	return true;
}

// on-screen importance proxy: the light's scissor-rect area (bigger/closer lights
// score higher). Used to spend the point-light shadow budget on what matters most.
static int RB_RHI_LightScore( const viewLight_t *vLight ) {
	const idScreenRect &s = vLight->scissorRect;
	const int w = s.x2 - s.x1 + 1;
	const int h = s.y2 - s.y1 + 1;
	return ( w > 0 && h > 0 ) ? w * h : 0;
}

// ---- Budget hysteresis (r_shadowMapBudgetHysteresis) -----------------------------
// The raw score above is the instantaneous on-screen size, so two similarly-sized
// lights (or one hovering at the frustum edge) can trade places at the rank-limit
// boundary frame to frame — each swap regenerates a cube and pops a shadow on/off. To
// stabilize the shadowed set we remember which lights recently held a cube and give
// those incumbents a small score bonus, so a marginally bigger newcomer can't displace
// them. Keyed by light index (viewLight_t is rebuilt every frame; the state must
// persist), a tiny linear-probe table sized well above any plausible simultaneous
// point-light count. Reset with the cube cache on world teardown.
#define MAX_LIGHT_BUDGET_HYST 256
// How long (in views) an incumbent keeps its bonus after last being budgeted. Only needs
// to bridge brief drop-outs (an occluder flicks in front for a frame); a light that
// leaves the view entirely stops being evaluated and ages out on its own.
#define SHADOW_BUDGET_HYST_WINDOW 120
struct lightBudgetHyst_t {
	int		lightIndex;		// idRenderLightLocal::index
	int		lastFrame;		// last view this light was granted a cube; 0 = empty slot
	bool	incumbent;		// snapshot (taken at view start) of "recently budgeted"
};
static lightBudgetHyst_t rhiLightBudgetHyst[MAX_LIGHT_BUDGET_HYST];

// True if the light was a recent incumbent as of the start of this view. Reads the
// snapshot bit, not lastFrame, so grants made during this view's light loop can't change
// the answer mid-loop — the in-budget decision stays independent of the order lights are
// evaluated in (grants only affect the NEXT view's snapshot). See RB_RHI_SnapshotLightBudgetHyst.
static bool RB_RHI_LightRecentlyBudgeted( int lightIndex ) {
	for ( int i = 0; i < MAX_LIGHT_BUDGET_HYST; i++ ) {
		if ( rhiLightBudgetHyst[i].lastFrame != 0 && rhiLightBudgetHyst[i].lightIndex == lightIndex ) {
			return rhiLightBudgetHyst[i].incumbent;
		}
	}
	return false;
}

// Fold each entry's grant timestamp into an order-stable incumbency bit for this view.
// Called once, before the light loop, right after rhiCubeCacheFrameNo is bumped: at that
// point lastFrame still reflects grants only through PREVIOUS views (this view hasn't
// marked anything yet), so an entry granted 1..window views ago reads as an incumbent.
static void RB_RHI_SnapshotLightBudgetHyst() {
	for ( int i = 0; i < MAX_LIGHT_BUDGET_HYST; i++ ) {
		const int lf = rhiLightBudgetHyst[i].lastFrame;
		const int age = rhiCubeCacheFrameNo - lf;
		rhiLightBudgetHyst[i].incumbent = ( lf != 0 && age >= 1 && age <= SHADOW_BUDGET_HYST_WINDOW );
	}
}

// Record that this light got a cube this view (refreshes its grant timestamp). Does not
// touch the snapshot bit, so it has no effect until the next view's snapshot.
static void RB_RHI_MarkLightBudgeted( int lightIndex ) {
	int free = -1, oldest = -1;
	for ( int i = 0; i < MAX_LIGHT_BUDGET_HYST; i++ ) {
		if ( rhiLightBudgetHyst[i].lastFrame != 0 && rhiLightBudgetHyst[i].lightIndex == lightIndex ) {
			rhiLightBudgetHyst[i].lastFrame = rhiCubeCacheFrameNo;
			return;
		}
		if ( rhiLightBudgetHyst[i].lastFrame == 0 ) {
			if ( free < 0 ) { free = i; }
		} else if ( oldest < 0 || rhiLightBudgetHyst[i].lastFrame < rhiLightBudgetHyst[oldest].lastFrame ) {
			oldest = i;			// fall back to evicting the stalest incumbent if the table is full
		}
	}
	const int slot = ( free >= 0 ) ? free : oldest;
	if ( slot < 0 ) {
		return;					// table full of same-frame entries (>256 point lights): skip, harmless
	}
	rhiLightBudgetHyst[slot].lightIndex = lightIndex;
	rhiLightBudgetHyst[slot].lastFrame = rhiCubeCacheFrameNo;
	rhiLightBudgetHyst[slot].incumbent = false;		// new grant this view: no bonus until next snapshot
}

static void RB_RHI_ResetLightBudgetHyst() {
	memset( rhiLightBudgetHyst, 0, sizeof( rhiLightBudgetHyst ) );
}

// ---- Moving-light detection (r_rtMovingLights) -----------------------------------
// A point light whose POSE (origin/center/axis — intensity and colour deliberately
// excluded, flicker is not movement) changed recently is "moving": the cube path can
// never cache it (every pose change re-renders all its faces), so it routes to the
// ray-query path instead, where a moving light costs the same as a still one. The
// hysteresis window keeps a briefly-paused light on the ray path so the RT-hard vs
// PCF-soft look doesn't flip-flop frame to frame; a light that genuinely stops
// re-caches as a cube after the window (one cold render, then cache hits).
// Same table idiom as the budget hysteresis above: keyed by persistent lightIndex,
// linear probe, stalest-entry eviction, reset with the cache on world teardown.
#define MAX_RT_MOVING_TRACK 256
#define RT_MOVING_HYST_VIEWS 30
struct rtMovingTrack_t {
	int					lightIndex;
	int					lastSeenFrame;		// 0 = empty slot
	int					lastMoveFrame;		// last view the pose hash changed
	unsigned long long	poseTok;
};
static rtMovingTrack_t rhiRtMovingTrack[MAX_RT_MOVING_TRACK];

static void RB_RHI_ResetRtMovingTrack() {
	memset( rhiRtMovingTrack, 0, sizeof( rhiRtMovingTrack ) );
}

// pose-only hash: the same fields the cube token's light sub-hash folds, minus the
// settings (range/size/dither) that would masquerade as movement when tuned live
static unsigned long long RB_RHI_LightPoseToken( const viewLight_t *vLight ) {
	unsigned long long tok = 1469598103934665603ULL;
	tok = RB_RHI_HashBytes( tok, vLight->globalLightOrigin.ToFloatPtr(), 3 * sizeof( float ) );
	tok = RB_RHI_HashBytes( tok, vLight->lightDef->parms.lightCenter.ToFloatPtr(), 3 * sizeof( float ) );
	tok = RB_RHI_HashBytes( tok, &vLight->lightDef->parms.axis, sizeof( idMat3 ) );
	return tok;
}

// RB_RHI_LightIsMoving's answer for this view without touching the tracker: the cube
// downscale plan (r_shadowMapBudgetDownscale) runs before the light loop and must not
// consume the pose change the loop's own call is about to see.
static bool RB_RHI_LightIsMovingPeek( const viewLight_t *vLight ) {
	const unsigned long long tok = RB_RHI_LightPoseToken( vLight );
	const int lightIndex = vLight->lightDef->index;
	for ( int i = 0; i < MAX_RT_MOVING_TRACK; i++ ) {
		const rtMovingTrack_t &t = rhiRtMovingTrack[i];
		if ( t.lastSeenFrame != 0 && t.lightIndex == lightIndex ) {
			if ( t.poseTok != tok ) {
				return true;		// moves this view
			}
			return ( rhiCubeCacheFrameNo - t.lastMoveFrame ) <= RT_MOVING_HYST_VIEWS;
		}
	}
	return false;					// first sight: gets baselined, not moving
}

static bool RB_RHI_LightIsMoving( const viewLight_t *vLight ) {
	const unsigned long long tok = RB_RHI_LightPoseToken( vLight );

	const int lightIndex = vLight->lightDef->index;
	int free = -1, oldest = -1;
	for ( int i = 0; i < MAX_RT_MOVING_TRACK; i++ ) {
		rtMovingTrack_t &t = rhiRtMovingTrack[i];
		if ( t.lastSeenFrame != 0 && t.lightIndex == lightIndex ) {
			if ( t.poseTok != tok ) {
				t.poseTok = tok;
				t.lastMoveFrame = rhiCubeCacheFrameNo;
			}
			t.lastSeenFrame = rhiCubeCacheFrameNo;
			return ( rhiCubeCacheFrameNo - t.lastMoveFrame ) <= RT_MOVING_HYST_VIEWS;
		}
		if ( t.lastSeenFrame == 0 ) {
			if ( free < 0 ) { free = i; }
		} else if ( oldest < 0 || t.lastSeenFrame < rhiRtMovingTrack[oldest].lastSeenFrame ) {
			oldest = i;
		}
	}
	// first sight: baseline the pose and report "not moving" — a brand-new light gets
	// one cold cube render, and flips to the ray path the first view its pose changes
	const int slot = ( free >= 0 ) ? free : oldest;
	if ( slot >= 0 ) {
		rhiRtMovingTrack[slot].lightIndex = lightIndex;
		rhiRtMovingTrack[slot].lastSeenFrame = rhiCubeCacheFrameNo;
		// impossibly old, NOT 0: frame counters start near 0 after a map load / cache
		// reset, so a 0 baseline would read as "moved recently" for the first window
		rhiRtMovingTrack[slot].lastMoveFrame = -( RT_MOVING_HYST_VIEWS + 1 );
		rhiRtMovingTrack[slot].poseTok = tok;
	}
	return false;
}

// Effective ranking score: raw on-screen size, scaled up for a recent incumbent so it
// resists being bumped out of the r_shadowMapPointLimit set (see hysteresis note above).
static double RB_RHI_LightEffectiveScore( const viewLight_t *vLight ) {
	double s = (double)RB_RHI_LightScore( vLight );
	const int hyst = r_shadowMapBudgetHysteresis.GetInteger();
	if ( hyst > 0 && vLight->lightDef && RB_RHI_LightRecentlyBudgeted( vLight->lightDef->index ) ) {
		s *= 1.0 + (double)hyst / 100.0;
	}
	return s;
}

// Budget: cube-shadow only the r_shadowMapPointLimit highest-scoring point lights this
// view; while r_shadowMapping is on the rest render unshadowed (stencil is off entirely),
// so this bounds the cube-map cost. 0 = all point lights. O(lights^2) but the light count
// per view is small. Ranks by the hysteresis-adjusted score so the set stays stable frame
// to frame; a light granted budget is marked so it earns the incumbency bonus next view.
static bool RB_RHI_PointLightInBudget( const viewDef_t *viewDef, const viewLight_t *self ) {
	const int limit = r_shadowMapPointLimit.GetInteger();
	if ( limit <= 0 ) {
		return true;			// unlimited: score/incumbency irrelevant, nothing to stabilize
	}
	const double myScore = RB_RHI_LightEffectiveScore( self );
	int better = 0;
	for ( viewLight_t *vl = viewDef->viewLights; vl; vl = vl->next ) {
		if ( vl == self || !RB_RHI_PointLightShadowEligible( vl ) ) {
			continue;
		}
		const double sc = RB_RHI_LightEffectiveScore( vl );
		// strict score, ties broken by address so the set is stable and disjoint
		if ( sc > myScore || ( sc == myScore && vl < self ) ) {
			better++;
		}
	}
	const bool inBudget = better < limit;
	if ( inBudget && self->lightDef ) {
		RB_RHI_MarkLightBudgeted( self->lightDef->index );
	}
	return inBudget;
}

// --- Render-target lifecycle helpers ---------------------------------------
// Every pass below (re)allocates its targets by one recipe: a target is rebuilt when it is
// missing, lost (a vid_restart drops the texture but leaves the handle set) or sized to a
// stale resolution, rolling everything back to 0/unsized on a failed create. The recipe
// lives here once, for a single target or for two that live and die together, with the
// create call supplied by the pass (plain, mipped, or one of the MRT layouts).

// The one recipe, with the create call supplied: (re)allocate when the target is missing, lost, sized to a stale
// resolution, or 'stale' says its layout changed; roll back to 0 / unsized on a failed create.
template<class CreateFn>
static bool RB_RHI_EnsureRTWith( rhi::RHI *r, rhi::RenderTargetHandle &rt, int &curW, int &curH, int w, int h, bool stale, CreateFn create ) {
	if ( rt && r->GetRenderTargetImage( rt ) == 0 ) {	// lost context (vid_restart)
		rt = 0;
		curW = curH = 0;
	}
	if ( rt && curW == w && curH == h && !stale ) {
		return true;
	}
	if ( rt ) { r->DestroyRenderTarget( rt ); rt = 0; }
	rt = create();
	if ( !rt ) {
		curW = curH = 0;
		return false;
	}
	curW = w;
	curH = h;
	return true;
}

// Single plain color target tracked by (handle, curW, curH).
static bool RB_RHI_EnsureRT( rhi::RHI *r, rhi::RenderTargetHandle &rt, int &curW, int &curH,
		rhi::ImageFormat fmt, int w, int h ) {
	return RB_RHI_EnsureRTWith( r, rt, curW, curH, w, h, false, [&]() { return r->CreateRenderTarget( fmt, w, h ); } );
}

// Drop a target the pass no longer wants (a lost one is only forgotten).
static void RB_RHI_ReleaseRT( rhi::RHI *r, rhi::RenderTargetHandle &rt, int &curW, int &curH ) {
	if ( rt && r->GetRenderTargetImage( rt ) != 0 ) { r->DestroyRenderTarget( rt ); }
	rt = 0;
	curW = curH = 0;
}

// Two targets that live and die together (a ping-pong, or a pass + its blur), tracked by (a, b, curW, curH). 'valid'
// (optional) is cleared by any (re)allocation: a temporal history then reprojects nothing and passes the current frame
// through; a caller that must clear or seed fresh slots passes a local set to true and tests it after.
template<class CreateFn>
static bool RB_RHI_EnsurePairWith( rhi::RHI *r, rhi::RenderTargetHandle &a, rhi::RenderTargetHandle &b, int &curW, int &curH,
		int w, int h, bool *valid, CreateFn create ) {
	if ( a && r->GetRenderTargetImage( a ) == 0 ) {	// lost context (vid_restart)
		a = b = 0;
		curW = curH = 0;
	}
	if ( a && b && curW == w && curH == h ) {
		return true;
	}
	if ( a ) { r->DestroyRenderTarget( a ); a = 0; }
	if ( b ) { r->DestroyRenderTarget( b ); b = 0; }
	a = create();
	b = create();
	if ( valid ) { *valid = false; }	// freshly (re)allocated: nothing to reproject yet
	if ( !a || !b ) {
		if ( a ) { r->DestroyRenderTarget( a ); a = 0; }
		if ( b ) { r->DestroyRenderTarget( b ); b = 0; }
		curW = curH = 0;
		return false;
	}
	curW = w;
	curH = h;
	return true;
}

static bool RB_RHI_EnsurePair( rhi::RHI *r, rhi::RenderTargetHandle &a, rhi::RenderTargetHandle &b, int &curW, int &curH,
		rhi::ImageFormat fmt, int w, int h, bool *valid = NULL ) {
	return RB_RHI_EnsurePairWith( r, a, b, curW, curH, w, h, valid, [&]() { return r->CreateRenderTarget( fmt, w, h ); } );
}

// Temporal history ping-pong (two slots) tracked by (pair[2], curW, curH, valid). Any
// (re)allocation clears 'valid' so the first resolve reprojects nothing and passes the
// current frame through rather than blending stale or mis-sized data.
static bool RB_RHI_EnsureHistoryPair( rhi::RHI *r, rhi::RenderTargetHandle pair[2],
		int &curW, int &curH, bool &valid, rhi::ImageFormat fmt, int w, int h ) {
	return RB_RHI_EnsurePair( r, pair[0], pair[1], curW, curH, fmt, w, h, &valid );
}

// Mipped target tracked by (handle, curW, curH, curLevels). The level count is derived
// from the larger dimension, capped at maxLevels (<= 6); because it is a pure function of
// (w,h,maxLevels) the level check in the early-out never trips spuriously. Returns false
// when the backend has no mipped-target capability (CreateRenderTargetMipped -> 0) so the
// caller falls back to its full-res path.
static bool RB_RHI_EnsureMippedRT( rhi::RHI *r, rhi::RenderTargetHandle &rt, int &curW, int &curH,
		int &curLevels, rhi::ImageFormat fmt, int w, int h, int maxLevels ) {
	if ( rt && r->GetRenderTargetImage( rt ) == 0 ) {	// lost context (vid_restart)
		rt = 0;
		curW = curH = curLevels = 0;
	}
	int levels = 1;
	for ( int d = ( w > h ? w : h ); d > 1 && levels < maxLevels; d >>= 1 ) { levels++; }
	if ( rt && curW == w && curH == h && curLevels == levels ) {
		return true;
	}
	if ( rt ) { r->DestroyRenderTarget( rt ); rt = 0; }
	rt = r->CreateRenderTargetMipped( fmt, w, h, levels );
	if ( !rt ) {
		curW = curH = curLevels = 0;
		return false;
	}
	curW = w;
	curH = h;
	curLevels = levels;
	return true;
}

static bool RB_RHI_EnsureNormalTarget( rhi::RHI *r, int w, int h, bool wantMrt, bool wantVel, bool wantAlbedo ) {
	// wantMrt adds the SSR roughness/metalness attachment (docs/ssr.md); wantVel adds the RG16F
	// velocity attachment (R1/A2) as a 3rd MRT. colorCount 3 selects A0's mixed-format layout
	// [RGBA8, RGBA8, RG16F]; else the 1/2-attachment RGBA8 layout, byte-identical to before.
	// wantAlbedo (docs/rtx-rtgi.md H6c) forces the fixed 4-attachment layout normal/mat/vel/albedo (RGBA8,
	// RGBA8, RG16F, RGBA8): the caller also forced wantMrt + wantVel, so att1/att2 exist under att3.
	const int colorCount = wantAlbedo ? 4 : ( wantVel ? 3 : ( wantMrt ? 2 : 1 ) );
	const bool layoutChanged = rhiNormalMrt != wantMrt || rhiNormalVel != wantVel || rhiNormalAlbedo != wantAlbedo;
	if ( !RB_RHI_EnsureRTWith( r, rhiNormalRT, rhiNormalW, rhiNormalH, w, h, layoutChanged,
			[&]() { return r->CreateRenderTargetColorDepth( rhi::IF_RGBA8, w, h, colorCount ); } ) ) {
		return false;
	}
	rhiNormalMrt = wantMrt;
	rhiNormalVel = wantVel;
	rhiNormalAlbedo = wantAlbedo;
	return true;
}

/*
===================
RB_RHI_NormalPrepass

Renders opaque geometry into the normal G-buffer, writing bump-mapped view-space normals
for SSAO to sample instead of reconstructing flat normals from depth (docs/ssao-gtao.md,
Option B). With r_ssr the same pass also fills a second attachment with the surface's
resolved PBR roughness/metalness (docs/ssr.md). One extra opaque geometry pass; only runs
when SSAO or SSR wants it, for the fullscreen primary view. Simplified vs the depth
prepass: no subview down-modulate / clip planes (primary-view only). Perforated surfaces
(grates, cables, foliage) punch their diffuse alpha out of the normal buffer, matching
the coverage the depth prepass seals.
===================
*/
// Returns true when it took the r_ssaoMergeNormal path — i.e. the gbuffer pass sealed the
// *scene* depth (FrameDepthImage) as well as writing the normal, so the caller must SKIP the
// standalone zfill depth prepass and capture _currentDepth from this pass instead. Returns
// false for the standalone-normal-target path (or when it does nothing), where zfill still
// seals depth as usual.
// phase: -1 = everything (the normal path); 0 = world only (skip the view weapon; sets rhiPrepassWeaponDeferred);
// 1 = the deferred weapon only, drawn into the existing target without clearing (after the DI chain ran).

// ReSTIR DI/RTGI albedo capture: a stage's vertex-colour mode as the (modulate, add) the shader applies
// (var = rawVertexColour * modulate + add), filling all 4 channels. Mirrors RB_RHI_DrawInteraction's switch.
static void RB_RHI_DiVertexColorMode( float mod[4], float add[4], int svc ) {
	float m = 0.0f, a = 1.0f;		// SVC_IGNORE: var = 1
	if ( svc == SVC_MODULATE )              { m =  1.0f; a = 0.0f; }
	else if ( svc == SVC_INVERSE_MODULATE ) { m = -1.0f; a = 1.0f; }
	for ( int c = 0; c < 4; c++ ) { mod[c] = m; add[c] = a; }
}

// Who wants the normal prepass this view (RB_RHI_NormalPrepass): SSAO's normal buffer, SSR's / RT reflections' rough-metal
// MRT, the motion-vector attachment, the RTGI / ReSTIR DI albedo - and whether this is a view it runs for at all.
static bool RB_RHI_NormalPrepassWants( rhi::RHI *r, const viewDef_t *viewDef, bool &ssaoWants, bool &ssrWants, bool &velWants, bool &wantAlbedo ) {
	// SSAO wants the buffer when it feeds the horizon search, or when it's being inspected
	// (r_ssaoDebug 3) even if SSAO reconstructs normals from depth — so the debug view
	// always has data. SSR needs it unconditionally (normals to reflect about + the
	// rough/metal attachment).
	// M7: SSR now runs on Vulkan too (RB_RHI_ScreenSpaceReflections), so build the
	// MRT rough/metal attachment on both backends when r_ssr wants it
	// RTGI H6c (docs/rtx-rtgi.md): when r_rtgi is on, the fullscreen GI apply needs a per-pixel receiver
	// albedo, produced as a 4th attachment on the normal prepass. It forces the SSR + velocity attachments
	// (so the layout is fixed normal/mat/vel/albedo) and the STANDALONE path (the merged pass keeps its
	// 3-attachment layout untouched). On the RT tier ssr + velocity are already on, so this only adds att3.
	// ReSTIR DI Stage D (docs/rtx-restir-di.md): lighting the scene with DI needs the same albedo attachment (+ the
	// rough/metal/spec material attachment it forces) for the deferred shade, so it widens this gate.
	wantAlbedo = ( r_rtgi.GetBool() || ( r_rtReStirDI.GetBool() && r_rtReStirDIApply.GetBool() ) )
		&& rhi::GetActiveBackendType() == rhi::BT_VULKAN;
	// RT reflections read the normal + rough/metal MRT this pass fills. Since 2026-09-23 they run decoupled from
	// r_ssr (RT owns the reflective pixels), so gate the prepass on them too — else RT-only mode (r_ssr off) has
	// no G-buffer to reflect about.
	const bool rtReflWants = r_rtReflections.GetBool()
		&& rhi::GetActiveBackendType() == rhi::BT_VULKAN && r->SupportsRayQuery();
	// r_pbrDebugView shows the material attachment, so it needs the prepass to write it
	ssrWants = r_ssr.GetBool() || wantAlbedo || rtReflWants || r_pbrDebugView.GetInteger() > 0;
	ssaoWants = r_ssao.GetBool()
		&& ( r_ssaoNormalBuffer.GetBool() || r_ssaoDebug.GetInteger() == 3 );
	// R1/A2: per-object motion vectors are VK-only (GL3 has no float-colour RT). When on they
	// FORCE the normal prepass to run (for the velocity MRT) even if SSAO/SSR want nothing. The
	// depth-merged pass carries the RG16F attachment too (docs/ssao-normal-merge.md, 2026-09-16),
	// so velocity rides the merge by default; the standalone 3-MRT target is only the fallback.
	// r_fsr (C2) implies them: FSR2 is unusable without a velocity buffer, and MV/jitter are
	// internal infrastructure, not user-facing toggles (plan section E). r_motionBlur reads them too.
	velWants = ( ( r_motionVectors.GetBool() || R_TemporalUpscaler() != TU_NONE || r_motionBlur.GetBool() )
		&& rhi::GetActiveBackendType() == rhi::BT_VULKAN ) || wantAlbedo;
	if ( !ssaoWants && !ssrWants && !velWants ) {
		return false;
	}
	const bool fullscreenView = viewDef->isWindowView;	// the primary scene view (set by RenderScene)
	if ( !viewDef->viewEntitys || viewDef->isSubview || !fullscreenView ) {
		return false;
	}
	return true;
}

// Begin the normal prepass's target (RB_RHI_NormalPrepass): the merged scene-depth pass where it applies, the standalone
// MRT target otherwise, or phase 1's re-entry into the standalone target the world phase filled. false = no target.
static bool RB_RHI_NormalPrepassBegin( rhi::RHI *r, const viewDef_t *viewDef, int w, int h, int phase, bool ssrWants, bool velWants,
                                       bool wantAlbedo, rhi::RenderTargetHandle &activeNormalRT, bool &didMerge ) {
	// clear to a flat camera-facing normal (0.5,0.5,1) and the far plane
	rhi::ClearArgs clear;
	memset( &clear, 0, sizeof( clear ) );
	clear.color = true;
	clear.depth = true;
	clear.rgba[0] = 0.5f; clear.rgba[1] = 0.5f; clear.rgba[2] = 1.0f; clear.rgba[3] = 1.0f;

	// r_ssaoMergeNormal (docs/ssao-normal-merge.md): on Vulkan, render the normal into a pass
	// that shares the *scene* depth — one geometry pass producing depth + normal instead of a
	// standalone target. wantMrt (= ssrWants) also carries SSR's rough/metal MRT attachment,
	// and velWants adds the RG16F velocity attachment (R1/A2), so the merge serves SSR, motion
	// vectors and FSR2 too — every tier can fold the standalone pass away. BeginNormalPrepass
	// returns 0 (→ standalone path) on GL3 or if unsupported.
	//
	// NOT when this view looks at a mirror / portal surface (SS_SUBVIEW): the subview was rendered
	// into the scene colour first, over its whole screen RECT, and it is the zfill prepass that
	// cuts it down to the mirror's shape - it draws every other surface BLACK into the colour
	// buffer before the lights add onto it. The merged pass never touches the scene colour, so the
	// reflection stayed on the walls around an obliquely-seen mirror (mars_city1 restroom). Such a
	// view takes the standalone target + zfill, exactly as with r_ssaoMergeNormal 0.
	// Same for a remote-camera monitor (remoteRenderMap) or an xray surface: those are not sorted
	// SS_SUBVIEW, but their subview is likewise rendered into the scene colour first, through a
	// crop in the window's bottom-left corner, and only the zfill's black write removes it - the
	// camera's view stayed there as a lit-over square. HasSubview() covers all of them.
	bool viewHasSubviewSurf = false;
	for ( int i = 0; i < viewDef->numDrawSurfs; i++ ) {
		const idMaterial *surfMaterial = viewDef->drawSurfs[i]->material;
		if ( surfMaterial->GetSort() == SS_SUBVIEW || surfMaterial->HasSubview() ) {
			viewHasSubviewSurf = true;
			break;
		}
	}
	const bool wantMerge = r_ssaoMergeNormal.GetBool() && !viewHasSubviewSurf
		&& rhi::GetActiveBackendType() == rhi::BT_VULKAN && !wantAlbedo	// RTGI albedo needs the standalone 4-attachment target
		&& phase != 1;
	activeNormalRT = 0;
	didMerge = false;
	if ( phase == 1 ) {
		// the deferred weapon: into the standalone target phase 0 filled, no clear, same depth-range handling
		if ( rhiNormalRT == 0 ) {
			return false;
		}
		r->SetNextTargetHonorsDepthRange();
		r->SetNextTargetPassLoad();				// keep phase 0's world content (a NULL clear alone still clears)
		r->BeginTargetPass( rhiNormalRT, NULL );
		activeNormalRT = rhiNormalRT;
	}
	if ( wantMerge ) {
		activeNormalRT = r->BeginNormalPrepass( w, h, &clear, ssrWants, velWants );
		didMerge = ( activeNormalRT != 0 );	// non-zero → the gbuffer pass shares (seals) scene depth
		if ( didMerge ) {
			// PER-VIEW flags the consumers gate on - the standalone target's cache keys
			// (rhiNormalMrt/Vel) describe a different object and must not be touched here
			rhiNormalMrtThisView = ssrWants;
			rhiNormalVelThisView = velWants;
			rhiNormalAlbedoThisView = false;	// merged path never carries the RTGI albedo (wantAlbedo forces standalone)
		}
	}
	if ( activeNormalRT == 0 ) {
		if ( !RB_RHI_EnsureNormalTarget( r, w, h, ssrWants, velWants, wantAlbedo ) ) {
			return false;
		}
		// This standalone prepass SEALS the scene depth (like BeginNormalPrepass / zfill), so it must
		// keep the view weapon's depth-range hack — otherwise the weapon lands at the wrong depth here
		// and close world geometry intersects it, leaking SSAO/RTGI onto the weapon (docs/rtx-rtgi.md).
		r->SetNextTargetHonorsDepthRange();
		r->BeginTargetPass( rhiNormalRT, &clear );
		activeNormalRT = rhiNormalRT;
		rhiNormalMrtThisView = ssrWants;
		rhiNormalVelThisView = velWants;
		rhiNormalAlbedoThisView = wantAlbedo;
	}
	return true;
}

// R1/B: the per-view jitter cancellation of the motion vectors, computed once per frame (RB_RHI_NormalPrepass).
static void RB_RHI_NormalPrepassJitterCorr( const viewDef_t *viewDef, int w, int h, float jitterCorr[2] ) {
	// Computed ONCE per frame. With ReSTIR DI lighting the scene this prepass runs twice per frame (phase 0 world,
	// phase 1 the deferred weapon); the second call used to see prevJitter == jitter and hand the weapon a ZERO
	// correction, so its motion vectors carried a per-frame jitter-sized error and FSR2 rejected / blended its
	// history over the swaying weapon - the "transparent weapon" (clean in screenshots, where DI does not run).
	static float jitterCorrCache[2] = { 0.0f, 0.0f };
	static int   jitterCorrFrame = -1;
	if ( jitterCorrFrame != tr.frameCount ) {
		jitterCorrCache[0] = ( viewDef->jitter[0] - rhiPrevJitter[0] ) / (float)w;
		jitterCorrCache[1] = ( viewDef->jitter[1] - rhiPrevJitter[1] ) / (float)h;
		rhiPrevJitter[0] = viewDef->jitter[0];
		rhiPrevJitter[1] = viewDef->jitter[1];
		jitterCorrFrame = tr.frameCount;
	}
	jitterCorr[0] = jitterCorrCache[0];
	jitterCorr[1] = jitterCorrCache[1];
}

// The surface's bump image + texture matrix for the G-buffer, matching the interaction path (RB_RHI_NormalPrepass).
static void RB_RHI_NormalPrepassBump( const idMaterial *shader, const float *regs, idImage *&bumpImg, float bumpS[4], float bumpT[4] ) {
	const shaderStage_t *bumpStage = shader->GetBumpStage();
	bumpImg = globalImages->flatNormalMap;
	bumpS[0] = 1.0f; bumpS[1] = 0.0f; bumpS[2] = 0.0f; bumpS[3] = 0.0f;
	bumpT[0] = 0.0f; bumpT[1] = 1.0f; bumpT[2] = 0.0f; bumpT[3] = 0.0f;
	if ( bumpStage && bumpStage->texture.image ) {
		bumpImg = bumpStage->texture.image;
		if ( bumpStage->texture.hasMatrix ) {
			bumpS[0] = regs[bumpStage->texture.matrix[0][0]];
			bumpS[1] = regs[bumpStage->texture.matrix[0][1]];
			bumpS[3] = regs[bumpStage->texture.matrix[0][2]];
			bumpT[0] = regs[bumpStage->texture.matrix[1][0]];
			bumpT[1] = regs[bumpStage->texture.matrix[1][1]];
			bumpT[3] = regs[bumpStage->texture.matrix[1][2]];
			// keep scrolls bounded (mirrors R_SetDrawInteraction)
			if ( bumpS[3] < -40.0f || bumpS[3] > 40.0f ) bumpS[3] -= (int)bumpS[3];
			if ( bumpT[3] < -40.0f || bumpT[3] > 40.0f ) bumpT[3] -= (int)bumpT[3];
		}
	}
}

// The first live diffuse stage's texture matrix into u_diffuseMatrixS/T (identity without one), so the G-buffer's
// var_TexCoverage samples a Phase D PBR sidecar with the diffuse UV when the albedo capture didn't already set it.
static void RB_RHI_DiffuseStageMatrix( const idMaterial *shader, const float *regs, rhi::RenderParams &parms ) {
	parms.diffuseMatrixS[0] = 1.0f; parms.diffuseMatrixS[1] = 0.0f; parms.diffuseMatrixS[3] = 0.0f;
	parms.diffuseMatrixT[0] = 0.0f; parms.diffuseMatrixT[1] = 1.0f; parms.diffuseMatrixT[3] = 0.0f;
	for ( int s = 0; s < shader->GetNumStages(); s++ ) {
		const shaderStage_t *dst = shader->GetStage( s );
		if ( dst->lighting != SL_DIFFUSE || dst->texture.image == NULL || regs[dst->conditionRegister] == 0 ) {
			continue;
		}
		if ( dst->texture.hasMatrix ) {
			parms.diffuseMatrixS[0] = regs[dst->texture.matrix[0][0]];
			parms.diffuseMatrixS[1] = regs[dst->texture.matrix[0][1]];
			parms.diffuseMatrixS[3] = regs[dst->texture.matrix[0][2]];
			parms.diffuseMatrixT[0] = regs[dst->texture.matrix[1][0]];
			parms.diffuseMatrixT[1] = regs[dst->texture.matrix[1][1]];
			parms.diffuseMatrixT[3] = regs[dst->texture.matrix[1][2]];
		}
		return;
	}
}

// The RTGI / ReSTIR DI albedo capture of a surface (RB_RHI_NormalPrepass, wantAlbedo): the two brightest live diffuse
// stages with their colours and vertex-colour modes, the specular map, the baked occlusion map and the skin/flesh mark.
static void RB_RHI_NormalPrepassAlbedo( const drawSurf_t *surf, const idMaterial *shader, const float *regs, rhi::RenderParams &parms,
                                        idImage *&rtgiDiffuseImg, idImage *&rtgiDiffuseImg2, idImage *&diSpecImg, idImage *&diOcclImg ) {
	parms.localParam0[1] = 1.0f;
	diOcclImg = RB_RHI_SurfaceOcclusionImage( surf );
	parms.occlusionParms[0] = diOcclImg ? 1.0f : 0.0f;
	// ReSTIR DI skin/flesh SSS (docs/skin-shading.md): mark skin/flesh pixels in the albedo attachment's
	// alpha (gbuffer.frag out_Albedo.a) so the deferred DI apply warms the terminator on them exactly as
	// interaction.frag's skinScatterExcess does on the forward path. 0 = none, 0.5 = face skin, 1 = Hell
	// flesh; the forward path keys SSS off the same PBR categories (RB_RHI_FillSkinSSS).
	parms.localParam0[3] = 0.0f;
	if ( r_skinShading.GetFloat() > 0.0f ) {
		const int skinCat = shader->GetPbrCategory();
		if ( skinCat == PBR_CAT_SKIN )       { parms.localParam0[3] = 0.5f; }
		else if ( skinCat == PBR_CAT_FLESH ) { parms.localParam0[3] = 1.0f; }
	}
	for ( int s = 0; s < shader->GetNumStages(); s++ ) {
		const shaderStage_t *sst = shader->GetStage( s );
		if ( sst->lighting != SL_SPECULAR || sst->texture.image == NULL || regs[sst->conditionRegister] == 0 ) {
			continue;
		}
		diSpecImg = sst->texture.image;
		break;
	}
	// keep the BRIGHTEST live diffuse stage, not the first. A death / transformation CROSSFADE carries two
	// diffuse stages whose colours sum to the visible face (female_npc/poppy: poppy.tga * (1-death_fade) +
	// poppyfx1.tga * death_fade); the forward path draws both additively, but the deferred albedo can carry only
	// ONE, and taking the first captured poppy.tga * (1-death_fade), which fades to BLACK as the second fades in
	// - so the DI apply remodulated her transforming face to nothing (2026-10-14). The brightest live stage is
	// the one actually on screen, so the deferred albedo follows the crossfade.
	// Sum the TWO brightest live diffuse stages - stage A (unit 2 * diffuseModifier) + stage B (unit 4 *
	// specularParms) in gbuffer.frag - the additive diffuse the forward path draws, so a death/transformation
	// CROSSFADE (female_npc/poppy: poppy.tga*(1-death_fade) + poppyfx1.tga*death_fade) blends smoothly instead of
	// one stage fading to black and popping at the midpoint. A single-diffuse surface finds only A (B stays
	// blackImage * 0), so ordinary materials are byte-identical.
	float bestDiffLum = -1.0f, lumB = -1.0f;
	for ( int s = 0; s < shader->GetNumStages(); s++ ) {
		const shaderStage_t *dst = shader->GetStage( s );
		if ( dst->lighting != SL_DIFFUSE || dst->texture.image == NULL || regs[dst->conditionRegister] == 0 ) {
			continue;
		}
		const float diffLum = Max( regs[dst->color.registers[0]], 0.0f ) + Max( regs[dst->color.registers[1]], 0.0f )
		                    + Max( regs[dst->color.registers[2]], 0.0f );
		if ( diffLum <= bestDiffLum ) {
			// a dimmer live diffuse is the 2nd crossfade layer (stage B) when it is the brightest of the rest
			if ( diffLum > lumB ) {
				lumB = diffLum;
				rtgiDiffuseImg2 = dst->texture.image;
				parms.specularParms[0] = Max( regs[dst->color.registers[0]], 0.0f );
				parms.specularParms[1] = Max( regs[dst->color.registers[1]], 0.0f );
				parms.specularParms[2] = Max( regs[dst->color.registers[2]], 0.0f );
				// stage B's OWN vertex-colour mode: a vertex blend (rock*inverseVertexColor) weights its
				// second stage by the opposite term, captured here so gbuffer.frag matches the forward blend.
				RB_RHI_DiVertexColorMode( parms.vertexColorModulate2, parms.vertexColorAdd2, dst->vertexColor );
			}
			continue;
		}
		// a brighter diffuse arrived: demote the previous stage A to stage B (keeps both crossfade layers)
		if ( bestDiffLum >= 0.0f && bestDiffLum > lumB ) {
			lumB = bestDiffLum;
			rtgiDiffuseImg2 = rtgiDiffuseImg;
			parms.specularParms[0] = parms.diffuseModifier[0];
			parms.specularParms[1] = parms.diffuseModifier[1];
			parms.specularParms[2] = parms.diffuseModifier[2];
			// the demoted stage A carries its vertex-colour mode with it to stage B
			for ( int c = 0; c < 4; c++ ) { parms.vertexColorModulate2[c] = parms.vertexColorModulate[c]; parms.vertexColorAdd2[c] = parms.vertexColorAdd[c]; }
		}
		bestDiffLum = diffLum;
		rtgiDiffuseImg = dst->texture.image;
		// the stage colour (R_SetDrawInteraction: the colour registers, floored at 0) and the vertex-colour
		// mode, exactly as RB_RHI_DrawInteraction hands them to the interaction shaders
		for ( int c = 0; c < 4; c++ ) {
			parms.diffuseModifier[c] = Max( regs[dst->color.registers[c]], 0.0f );
		}
		switch ( dst->vertexColor ) {
		case SVC_MODULATE:
			parms.vertexColorModulate[0] = parms.vertexColorModulate[1] = parms.vertexColorModulate[2] = parms.vertexColorModulate[3] = 1.0f;
			parms.vertexColorAdd[0] = parms.vertexColorAdd[1] = parms.vertexColorAdd[2] = parms.vertexColorAdd[3] = 0.0f;
			break;
		case SVC_INVERSE_MODULATE:
			parms.vertexColorModulate[0] = parms.vertexColorModulate[1] = parms.vertexColorModulate[2] = parms.vertexColorModulate[3] = -1.0f;
			parms.vertexColorAdd[0] = parms.vertexColorAdd[1] = parms.vertexColorAdd[2] = parms.vertexColorAdd[3] = 1.0f;
			break;
		default:		// SVC_IGNORE: add = 1 (set above)
			break;
		}
		if ( dst->texture.hasMatrix ) {
			parms.diffuseMatrixS[0] = regs[dst->texture.matrix[0][0]];
			parms.diffuseMatrixS[1] = regs[dst->texture.matrix[0][1]];
			parms.diffuseMatrixS[3] = regs[dst->texture.matrix[0][2]];
			parms.diffuseMatrixT[0] = regs[dst->texture.matrix[1][0]];
			parms.diffuseMatrixT[1] = regs[dst->texture.matrix[1][1]];
			parms.diffuseMatrixT[3] = regs[dst->texture.matrix[1][2]];
		} else {
			parms.diffuseMatrixS[0] = 1.0f; parms.diffuseMatrixS[1] = 0.0f; parms.diffuseMatrixS[3] = 0.0f;
			parms.diffuseMatrixT[0] = 0.0f; parms.diffuseMatrixT[1] = 1.0f; parms.diffuseMatrixT[3] = 0.0f;
		}
	}
	// No SL_DIFFUSE stage at all (e.g. the security guard's 'gog' visor, chrome, blend-add /
	// reflection-only surfaces): the whiteImage default above would make the DI/RTGI apply paint
	// the whole surface solid WHITE, because a perforated / opaque surface IS captured and DI-lit
	// (di * B(albedo)). Such a surface has no diffuse reflectance - its look comes from its forward
	// additive / env-reflection stages, which still draw on top - so black albedo (zero diffuse DI)
	// is correct and matches the non-RT forward result (white-visor fix, 2026-10-15).
	if ( bestDiffLum < 0.0f ) {
		rtgiDiffuseImg = globalImages->blackImage;
	}
}

// The G-buffer draws of a surface (RB_RHI_NormalPrepass): one alpha-tested draw per live coverage stage of a perforated
// material, else one solid draw with the coverage test off. parms / da carry the surface's uniforms and geometry.
static void RB_RHI_NormalPrepassDraw( rhi::RHI *r, const idMaterial *shader, const float *regs, rhi::RenderParams &parms, rhi::DrawArgs &da ) {
	bool drewCoverage = false;
	if ( shader->Coverage() == MC_PERFORATED ) {
		for ( int s = 0; s < shader->GetNumStages(); s++ ) {
			const shaderStage_t *pStage = shader->GetStage( s );
			if ( !pStage->hasAlphaTest || regs[pStage->conditionRegister] == 0 ) {
				continue;
			}
			parms.alphaTest[0] = regs[pStage->alphaTestRegister];
			parms.alphaTest[1] = 1.0f;
			if ( pStage->texture.hasMatrix ) {
				parms.diffuseMatrixS[0] = regs[pStage->texture.matrix[0][0]];
				parms.diffuseMatrixS[1] = regs[pStage->texture.matrix[0][1]];
				parms.diffuseMatrixS[3] = regs[pStage->texture.matrix[0][2]];
				parms.diffuseMatrixT[0] = regs[pStage->texture.matrix[1][0]];
				parms.diffuseMatrixT[1] = regs[pStage->texture.matrix[1][1]];
				parms.diffuseMatrixT[3] = regs[pStage->texture.matrix[1][2]];
			} else {
				parms.diffuseMatrixS[0] = 1.0f; parms.diffuseMatrixS[1] = 0.0f; parms.diffuseMatrixS[3] = 0.0f;
				parms.diffuseMatrixT[0] = 0.0f; parms.diffuseMatrixT[1] = 1.0f; parms.diffuseMatrixT[3] = 0.0f;
			}

			rhi::BufferHandle ub;
			int uniOfs = r->AllocUniforms( &parms, sizeof( parms ), &ub );
			RB_RHI_StagePolyOffsetBegin( r, pStage );
			RB_RHI_BindUnit( 1, pStage->texture.image );
			da.uniformBuffer = ub;
			da.uniformOffset = uniOfs;
			RB_RHI_VkTextures( da );	// VK: units 0 (bump) + 1 (diffuse coverage) from rhiVkUnits
			r->Draw( da );
			backEnd.pc.c_drawElements++;
			RB_RHI_StagePolyOffsetEnd( r, pStage, shader );
			drewCoverage = true;
		}
	}

	// Opaque surfaces (and perforated materials with no live alpha-tested stage): one
	// solid draw with the coverage test disabled. whiteImage keeps unit 1 valid even
	// though the disabled test short-circuits the fetch in the shader.
	if ( !drewCoverage ) {
		parms.alphaTest[0] = 0.0f;
		parms.alphaTest[1] = 0.0f;
		rhi::BufferHandle ub;
		int uniOfs = r->AllocUniforms( &parms, sizeof( parms ), &ub );
		RB_RHI_BindUnit( 1, globalImages->whiteImage );
		da.uniformBuffer = ub;
		da.uniformOffset = uniOfs;
		RB_RHI_VkTextures( da );	// VK: units 0 (bump) + 1 (white) from rhiVkUnits
		r->Draw( da );
		backEnd.pc.c_drawElements++;
	}
}

static bool RB_RHI_NormalPrepass( rhi::RHI *r, const viewDef_t *viewDef, int phase = -1 ) {
	if ( !R_BackendSupportsEnhancements() ) {
		return false;
	}
	bool ssaoWants, ssrWants, velWants, wantAlbedo;
	if ( !RB_RHI_NormalPrepassWants( r, viewDef, ssaoWants, ssrWants, velWants, wantAlbedo ) ) {
		return false;
	}

	rhi::ShaderHandle gbufProg = r->LoadShader( "gbuffer" );
	if ( !gbufProg ) {
		return false;
	}

	const int w = viewDef->viewport.x2 - viewDef->viewport.x1 + 1;
	const int h = viewDef->viewport.y2 - viewDef->viewport.y1 + 1;

	rhi::RenderTargetHandle activeNormalRT = 0;
	bool didMerge = false;
	if ( !RB_RHI_NormalPrepassBegin( r, viewDef, w, h, phase, ssrWants, velWants, wantAlbedo, activeNormalRT, didMerge ) ) {
		return false;
	}

	rhi::PipelineDesc pd;
	pd.stateBits = GLS_DEPTHFUNC_LESS;
	pd.shader = gbufProg;
	pd.vertexLayout = rhi::VL_DRAWVERT;
	pd.cullType = RB_RHI_CullFor( viewDef, CT_FRONT_SIDED );

	const viewEntity_t *currentSpace = NULL;
	float mvp[16];
	float spacePrevMvp[16] = { 0 };		// R1/A2: previous frame's MVP for currentSpace (velWants only)

	// R1/B: cancel the per-frame projection jitter out of the velocity so it stays real motion
	// (FSR2 runs MOTION_VECTORS_JITTER_CANCELLATION unset). The jitter is a depth-independent
	// uniform screen shift, so one per-view correction (jitter_cur - jitter_prev)/viewport in
	// +Y-up UV, added to every velocity, is exact. viewDef->jitter is 0 when no jitter is active
	// (jitter is driven by r_fsr on VK, tr_main.cpp), so this is 0 (a no-op) otherwise.
	// Advanced once per frame (this prepass runs only for the primary fullscreen view).
	float jitterCorr[2] = { 0.0f, 0.0f };
	if ( velWants ) {
		RB_RHI_NormalPrepassJitterCorr( viewDef, w, h, jitterCorr );
	}

	drawSurf_t **drawSurfs = (drawSurf_t **)&viewDef->drawSurfs[0];
	for ( int i = 0; i < viewDef->numDrawSurfs; i++ ) {
		const drawSurf_t *surf = drawSurfs[i];
		// ReSTIR DI world-only G-buffer: phase 0 skips the view weapon, phase 1 draws only it
		if ( phase == 0 && surf->space->weaponDepthHack ) { rhiPrepassWeaponDeferred = true; continue; }
		if ( phase == 1 && !surf->space->weaponDepthHack ) { continue; }
		const srfTriangles_t *tri = surf->geo;
		const idMaterial *shader = surf->material;

		if ( !shader->IsDrawn() || shader->Coverage() == MC_TRANSLUCENT ) {
			continue;
		}
		if ( RB_RHI_IsSkyMaterial( shader ) ) {
			continue;					// sky must not seal the normal/depth buffer
		}
		if ( !tri->numIndexes || ( !tri->ambientCache && !tri->gpuSkinVB ) ) {
			continue;
		}
		// skip materials with every stage conditioned off (mirror the depth prepass)
		const float *regs = surf->shaderRegisters;
		int stage;
		for ( stage = 0; stage < shader->GetNumStages(); stage++ ) {
			if ( regs[shader->GetStage( stage )->conditionRegister] != 0 ) {
				break;
			}
		}
		if ( stage == shader->GetNumStages() ) {
			continue;
		}

		if ( surf->space != currentSpace ) {
			currentSpace = surf->space;
			RB_RHI_SpaceMvp( viewDef, surf->space, mvp );
			// R1/A2: read this space's previous-frame MVP and stage the current one for next
			// frame. Uses the same mvp fed to u_mvpMatrix, so a static space gives prev == cur
			// (exactly zero velocity). While jitter is off this mvp is un-jittered; increment B
			// must keep jitter out of the velocity (FSR2 runs MOTION_VECTORS_JITTER_CANCELLATION
			// unset), by feeding an un-jittered current MVP or subtracting the jitter delta.
			if ( velWants ) {
				RB_RHI_MotionPrevMvp( surf->space, mvp, spacePrevMvp );
			}
		}

		// bump image + texture matrix for this surface, matching the interaction/specular
		// path (din->bumpImage / din->bumpMatrix; see R_SetDrawInteraction) so the G-buffer's
		// bump detail lands at the SAME scale as the lit surface. Using identity here tiled
		// scaled-bump materials wrong (bumps came out double-size). Flat normal if no bump stage.
		idImage *bumpImg;
		float bumpS[4], bumpT[4];
		RB_RHI_NormalPrepassBump( shader, regs, bumpImg, bumpS, bumpT );

		// per-surface uniforms shared by every draw of this surface; the coverage draws
		// below only override alphaTest + diffuseMatrix on top of these.
		rhi::RenderParams parms;
		memset( &parms, 0, sizeof( parms ) );
		memcpy( parms.mvpMatrix, mvp, sizeof( parms.mvpMatrix ) );
		memcpy( parms.modelViewMatrix, surf->space->modelViewMatrix, sizeof( parms.modelViewMatrix ) );
		// GPU-skin weld decouple: rebuild the un-welded SSAO/lighting normal from the tangents when this
		// surface's gpuSkinVB normal was seam-welded for crack-free PN (see RB_RHI_DrawInteraction).
		parms.tessParms2[0] = ( surf->geo && surf->geo->gpuSkinWeldApplied ) ? 1.0f : 0.0f;
		if ( velWants ) {
			memcpy( parms.prevMvpMatrix, spacePrevMvp, sizeof( parms.prevMvpMatrix ) );	// R1/A2 motion vectors
			parms.localParam1[0] = jitterCorr[0];		// R1/B: jitter cancellation (gbuffer.frag adds it)
			parms.localParam1[1] = jitterCorr[1];
		}
		memcpy( parms.bumpMatrixS, bumpS, sizeof( bumpS ) );
		memcpy( parms.bumpMatrixT, bumpT, sizeof( bumpT ) );
		// AO mask (gbuffer.frag alpha): 0 on the view weapon so SSAO skips it — its
		// depth-hacked depth makes the horizon search read far geometry (desk edges etc.)
		// DUDE: and 0 on a Prey game portal, which shows another view (R_PreyPortalViewBySurface): every
		// pass reading the mask (SSAO, SSR, RT reflections, RTGI, RTAO, RT shadows, the ReSTIR DI apply)
		// leaves its pixels alone. Its own geometry, a recess 16 units deep, had them creasing its picture
		// along a triangle edge and blacking it out at grazing angles (the recess read as occluded).
		// It is still drawn here, so what lies behind it does not show through the G-buffer.
		// The same for a Prey skyboxPortal window, which shows the sky camera's view.
		parms.localParam0[0] = ( surf->space->weaponDepthHack || shader->GetPreyDirectPortal() >= 0 || shader->IsPreySkyboxPortal() ) ? 0.0f : 1.0f;
		// R1/A2 velocity force-zero (gbuffer.frag localParam0.z): SEPARATE from the AO mask above.
		// The view weapon gets REAL motion vectors by default so FSR2 / temporal reprojection stop
		// garbling its bob/sway and the GUI displays on it (the depth hack only touches Z, so the
		// xy/w velocity is valid; degenerate near-plane w is still guarded per-pixel). Only force it
		// back to zero (the old behaviour) when r_weaponMotionVectors is off, for an instant A/B.
		parms.localParam0[2] = ( surf->space->weaponDepthHack && !r_weaponMotionVectors.GetBool() ) ? 1.0f : 0.0f;
		// SSR material attachment (docs/ssr.md): the surface's resolved PBR response,
		// same chain as the lit path. gbuffer.frag echoes pbrParms into MRT output 1;
		// without the second attachment GL discards that write, so filling is free.
		if ( ssrWants ) {
			float metal, rough;
			RB_RHI_ResolvePbrMaterial( shader, metal, rough );
			parms.pbrParms[0] = metal;
			parms.pbrParms[1] = rough;
		}

		// RTGI receiver albedo (docs/rtx-rtgi.md H6c): flag gbuffer.frag to write out_Albedo and fill the
		// diffuse stage's texture matrix so var_TexCoverage samples the diffuse for EVERY surface (opaque
		// included; the perforated coverage draws below overwrite the matrix with their own, fine). The
		// diffuse IMAGE binds on unit 2 below (whiteImage when GI is off; sampled only if u_localParam0.y>0.5).
		idImage *rtgiDiffuseImg = globalImages->whiteImage;
		// ReSTIR DI: the SECOND live diffuse stage of a crossfade (its colour in parms.specularParms); summed with the
		// first in gbuffer.frag so a death-fade blends as vanilla. blackImage + specularParms 0 = no second stage.
		idImage *rtgiDiffuseImg2 = globalImages->blackImage;
		// ReSTIR DI Stage D: the surface's SPECULAR map (luminance -> material att1 .b) so the deferred DI shade
		// masks its GGX lobe exactly as the forward draw does (spec * specMap). blackImage = no spec stage = no
		// specular, which is what the forward path draws too (din->specularImage = blackImage).
		idImage *diSpecImg = globalImages->blackImage;
		// ReSTIR DI material parity: the diffuse stage's colour registers + vertex-colour mode (the forward
		// diffuse = map * stage colour * vertex colour) and the baked occlusion map (material att1 .a). Neutral
		// defaults so the non-albedo prepass paths are unaffected (gbuffer.frag only reads them under localParam0.y).
		parms.diffuseModifier[0] = parms.diffuseModifier[1] = parms.diffuseModifier[2] = parms.diffuseModifier[3] = 1.0f;
		parms.vertexColorAdd[0] = parms.vertexColorAdd[1] = parms.vertexColorAdd[2] = parms.vertexColorAdd[3] = 1.0f;	// SVC_IGNORE
		parms.vertexColorAdd2[0] = parms.vertexColorAdd2[1] = parms.vertexColorAdd2[2] = parms.vertexColorAdd2[3] = 1.0f;	// stage B SVC_IGNORE (modulate2 = 0 from memset)
		idImage *diOcclImg = NULL;
		if ( wantAlbedo ) {
			RB_RHI_NormalPrepassAlbedo( surf, shader, regs, parms, rtgiDiffuseImg, rtgiDiffuseImg2, diSpecImg, diOcclImg );
		}
		// Phase D PBR sidecar (docs/pbr-materials.md sec. 7): the material attachment carries the per-texel
		// metalness/roughness the forward pass shades with, so SSR / RT reflections / the ReSTIR DI apply agree
		// with it; the sidecar's AO channel replaces the occlusion map in .a, as it does on the forward path.
		idImage *gbSidecarOnUnit11 = NULL;
		bool gbTextureAo = false;	// diOcclImg is a sidecar's AO channel (r_occlusionTextureScale), else a plain map
		if ( ssrWants ) {
			int ormLayout;
			idImage *pbrMap = RB_RHI_SurfacePbrMap( shader, ormLayout );
			if ( pbrMap ) {
				parms.ormParms[0] = (float)ormLayout;
				parms.ormParms[1] = 1.0f;
				RB_RHI_FillOrmAdjust( parms, pbrMap );
				if ( !wantAlbedo ) {
					RB_RHI_DiffuseStageMatrix( shader, regs, parms );	// var_TexCoverage = the diffuse UV
				}
				parms.occlusionParms[0] = ( wantAlbedo && r_occlusionMaps.GetBool() ) ? 1.0f : 0.0f;
				diOcclImg = pbrMap;
				gbTextureAo = true;
				// a model's own baked AO wins over the sidecar's, as on the forward path (RB_RHI_ModelAoOverSidecar);
				// unit 11 is free here too (no parallax off the static world)
				if ( r_occlusionMaps.GetBool() ) {
					idImage *modelAo = RB_RHI_ModelAoOverSidecar( surf );
					if ( modelAo ) {
						parms.ormParms[1] = 2.0f;
						gbSidecarOnUnit11 = pbrMap;
						diOcclImg = modelAo;
						gbTextureAo = false;
					}
				}
			}
			// r_pbrDebugView: .a always carries this surface's AO (the sidecar's, else the baked occlusion map)
			// so the debug view can show it without the albedo prepass. ormParms.w lets gbuffer.frag write it.
			if ( r_pbrDebugView.GetInteger() > 0 ) {
				if ( !diOcclImg ) {
					diOcclImg = RB_RHI_SurfaceOcclusionImage( surf );	// plain AO map: ormParms.x stays 0 (R)
					if ( diOcclImg && !wantAlbedo ) {
						RB_RHI_DiffuseStageMatrix( shader, regs, parms );
					}
				}
				parms.ormParms[3] = diOcclImg ? 1.0f : 0.0f;
			}
		}

		// DUDE tessellation: subdivide character/monster surfaces here identically to the
		// depth prepass (same PN + displacement) so SSAO's normals follow the rounded
		// silhouette the lit passes draw — otherwise the AO hugs the flat, un-tessellated
		// edges (faceted shadows on a now-rounded model). The bump is already on unit 0
		// with the matching bump matrix (var_TexBump), so gbuffer.tese displaces
		// bit-identically to zfill.tese. pd.tessellate applies to both draws below.
		bool useDeform = false;
		const bool tess = RB_RHI_TessOrDeform( surf, tri, useDeform );
		if ( tess ) {
			RB_RHI_SetTessParms( parms );
		}
		pd.tessellate = tess;
		RB_RHI_BindTessHeight( surf, tess );	// DUDE: unit 15 signed height (docs/tessellation.md)

		rhi::BufferHandle vb, ib;
		int vertOfs, idxOfs;
		RB_RHI_StreamAmbient( r, tri, vb, vertOfs, ib, idxOfs );

		// Skinned motion vectors (r_skinnedMotionVectors): a GPU-skinned surface carries a buffer of its
		// verts' PREVIOUS-frame model-space positions (written by this frame's skin dispatch); hand its
		// device address to gbuffer.vert so the velocity includes the ANIMATION's motion, not only the
		// entity's rigid motion. Only when the draw really uses gpuSkinVB at offset 0 (gl_VertexIndex is
		// the index into that buffer) - not the deform-once expansion - and the pose was skinned this frame.
		if ( velWants && !useDeform && tri->gpuSkinVB && vb == tri->gpuSkinVB && tri->gpuSkinPrevValid
				&& tri->gpuSkinPrevAddr != 0 && tri->gpuSkinFrame == tr.frameCount ) {
			memcpy( &parms.rtParms[0], &tri->gpuSkinPrevAddr, sizeof( tri->gpuSkinPrevAddr ) );
		}
		// The deform-once expansion (r_tessDeform) the same way: its kernel saved last frame's deformed positions,
		// indexed like tessDeformVB, which the draw binds at offset 0. Before 2026-11-10 a deformed character -
		// every tessellated monster and Quake 4 marine at the tiers with r_tessDeform - got its rigid motion only,
		// and the Path Tracing denoisers dragged the lighting of its limbs and face behind them by their history.
		if ( velWants && useDeform && tri->tessDeformPrevAddr != 0 && tri->tessDeformFrame == tr.frameCount ) {
			memcpy( &parms.rtParms[0], &tri->tessDeformPrevAddr, sizeof( tri->tessDeformPrevAddr ) );
		}

		// Layered surfaces (decals, signs, details) sit coplanar on walls and rely on
		// polygon offset to win the depth test — same as the depth prepass. Without it
		// they z-fight in the normal buffer and their normals flicker against the wall's.
		const bool polyOffset = shader->TestMaterialFlag( MF_POLYGONOFFSET );
		if ( polyOffset ) {
			// Vulkan: the qgl pointers are NULL — calling them segfaults, so guard
			// like every other qgl site here. The RHI dynamic depth bias below is
			// what actually offsets the decal in the normal buffer on Vulkan.
			if ( qglEnable != NULL ) {
				qglEnable( GL_POLYGON_OFFSET_FILL );
				qglPolygonOffset( r_offsetFactor.GetFloat(), r_offsetUnits.GetFloat() * shader->GetPolygonOffset() );
			}
			r->SetPolygonOffset( true, r_offsetFactor.GetFloat(),
			                     r_offsetUnits.GetFloat() * shader->GetPolygonOffset() );
		}

		// Depth hacks (view weapon / depth-hacked models) so the geometry rasterizes into
		// the normal buffer exactly as in the main view — same coverage + depth ordering,
		// which keeps the weapon's AO mask reliable even when it overlaps close walls. The
		// projection tweak is already in the MVP (RB_RHI_SpaceMvp); this sets the depth range.
		const bool depthHack = surf->space->weaponDepthHack || surf->space->modelDepthHack != 0.0f;
		if ( surf->space->weaponDepthHack ) {
			RB_EnterWeaponDepthHack();
		}
		if ( surf->space->modelDepthHack != 0.0f ) {
			RB_EnterModelDepthHack( surf->space->modelDepthHack );
		}

		RB_RHI_BindUnit( 0, bumpImg );
		// DUDE parallax in the G-buffer: the eye in this surface's local space (the vertex builds the tangent-space view
		// vector from it) + the height map on unit 11, for opaque static-world surfaces. NULL -> parallaxParms.x 0 -> off.
		{
			idVec3 localView;
			R_GlobalPointToLocal( surf->space->modelMatrix, viewDef->renderView.vieworg, localView );
			memcpy( parms.localViewOrigin, localView.ToFloatPtr(), sizeof( float ) * 3 );	parms.localViewOrigin[3] = 1.0f;
		}
		idImage *gbParallax = RB_RHI_ParallaxSource( parms, shader, surf->space );	// no self-shadow term here: a forward-lighting effect
		if ( gbParallax && parms.parallaxParms2[1] > 0.5f && !wantAlbedo ) {
			RB_RHI_DiffuseStageMatrix( shader, regs, parms );	// a sidecar height marches in the diffuse UV: var_TexCoverage
		}
		if ( gbSidecarOnUnit11 && gbParallax ) {	// unit 11 taken after all: the sidecar's own AO, as before
			parms.ormParms[1] = 1.0f;
			diOcclImg = gbSidecarOnUnit11;
			gbSidecarOnUnit11 = NULL;
			gbTextureAo = true;
		}
		// the stored AO (material att1 .a) carries its source's strength relative to the stronger of the two, and the
		// DI apply scales by that stronger one * r_occlusionMapDirect: mix( 1, ao, s * direct ) per source, as forward.
		// gbuffer.frag reads ( 1 - w ) as the ratio, so a draw that never set it keeps the AO whole.
		{
			const float sMax = Max( RB_RHI_OcclusionSourceScale( true ), RB_RHI_OcclusionSourceScale( false ) );
			parms.occlusionParms[3] = ( sMax > 0.0f ) ? 1.0f - RB_RHI_OcclusionSourceScale( gbTextureAo ) / sMax : 0.0f;
			// .z: may the DI apply read this AO as micro-shadows? Not a model's own baked map (as the forward path,
			// RB_RHI_FillOcclusionParms); gbuffer.frag flags it in the stored value's top bit (dudeEncodeMatAo)
			parms.occlusionParms[2] = ( gbTextureAo || !RB_RHI_SurfIsModel( surf ) ) ? 1.0f : 0.0f;
		}
		// always bound (VK descriptor); the shader gates the march on parallaxParms.x and reads a model's sidecar here
		// when u_ormParms.y = 2
		RB_RHI_BindUnit( 11, gbParallax ? gbParallax : gbSidecarOnUnit11 ? gbSidecarOnUnit11 : globalImages->blackImage );
		RB_RHI_BindUnit( 2, rtgiDiffuseImg );	// RTGI H6c: receiver-albedo source (gbuffer.frag samples it only when u_localParam0.y>0.5)
		RB_RHI_BindUnit( 4, rtgiDiffuseImg2 );	// ReSTIR DI: 2nd diffuse stage of a crossfade (summed via u_specularParms.rgb; black * 0 otherwise)
		RB_RHI_BindUnit( 3, diSpecImg );		// ReSTIR DI Stage D: specular map (gbuffer.frag samples it only when u_localParam0.y>0.5)
		if ( diOcclImg ) {
			RB_RHI_BindUnit( 10, diOcclImg );	// ReSTIR DI material parity: baked occlusion map -> material att1 .a (gated by u_occlusionParms.x)
		}
		r->BindPipeline( pd );

		rhi::DrawArgs da;
		memset( &da, 0, sizeof( da ) );
		da.vertexBuffer = useDeform ? tri->tessDeformVB : vb;
		da.vertexOffset = useDeform ? 0 : vertOfs;
		da.indexBuffer = useDeform ? tri->tessDeformIB : ib;
		da.firstIndex = useDeform ? 0 : ( idxOfs / (int)sizeof( glIndex_t ) );
		da.indexCount = useDeform ? tri->tessDeformIndexes : tri->numIndexes;
		da.uniformSize = sizeof( parms );

		// Perforated (alpha-tested) surfaces: draw one live alpha-tested stage per coverage
		// mask, binding its diffuse map on unit 1 so gbuffer.frag discards the transparent
		// texels. Mirrors the depth prepass (RB_RHI_FillDepthBuffer) so the normal buffer's
		// coverage matches the sealed depth. Without it the whole card writes a flat normal.
		// Also mirrors its per-stage privatePolygonOffset: when this pass IS the sealed scene
		// depth, the burning-corpse fire threshold must land at D+bias here too, or the
		// EQUAL-drawn ember floods the whole body (docs/burn-away-ember.md).
		RB_RHI_NormalPrepassDraw( r, shader, regs, parms, da );

		if ( depthHack ) {
			RB_LeaveDepthHack();
		}
		if ( polyOffset ) {
			if ( qglDisable != NULL ) {
				qglDisable( GL_POLYGON_OFFSET_FILL );
			}
			r->SetPolygonOffset( false, 0.0f, 0.0f );
		}
	}

	r->EndPass();
	RB_RHI_ForgetTexBinds();
	rhiNormalResultRT = activeNormalRT;		// standalone rhiNormalRT or the merged handle
	rhiNormalReadyThisView = true;
	return didMerge;
}

static bool RB_RHI_EnsureSsaoTargets( rhi::RHI *r, int w, int h ) {
	return RB_RHI_EnsurePair( r, rhiSsaoRT, rhiSsaoBlurRT, rhiSsaoW, rhiSsaoH, rhi::IF_RGBA8, w, h );
}

// SSAO Phase 1: (re)allocate the prefiltered linear-depth mip target at the AO size.
// Returns false when the backend has no mipped-target capability (CreateRenderTargetMipped
// returns 0), so the caller silently falls back to the full-res raw-depth march.
static bool RB_RHI_EnsureSsaoDepthMip( rhi::RHI *r, int w, int h ) {
	// enough levels to cover the horizon radius in coarse mips, but no more than the march
	// can ever read: r_ssaoDepthMipMaxLod clamps its LOD, so levels past the cap would be
	// rendered every frame and never sampled. 6 levels (1/32 footprint) stays the ceiling.
	const int maxLevels = idMath::ClampInt( 2, 6, r_ssaoDepthMipMaxLod.GetInteger() + 1 );
	// R16F: only .r is ever written/read (linear eye depth), so single-channel half-float
	// is bit-identical to RGBA16F at a quarter the bandwidth.
	return RB_RHI_EnsureMippedRT( r, rhiSsaoDepthMipRT, rhiSsaoDepthMipW, rhiSsaoDepthMipH,
			rhiSsaoDepthMipLevels, rhi::IF_R16F, w, h, maxLevels );
}

// Ensure the two ping-ponged temporal-history buffers exist at the AO size. Any
// (re)create -- first use, resolution change, or a lost context -- invalidates the
// history so the resolve falls back to the current frame rather than blending stale
// or garbage data. Only called while r_ssaoTemporal is on.
static bool RB_RHI_EnsureSsaoHistory( rhi::RHI *r, int w, int h ) {
	return RB_RHI_EnsureHistoryPair( r, rhiSsaoHistRT, rhiSsaoHistW, rhiSsaoHistH,
			rhiSsaoHistValid, rhi::IF_RGBA8, w, h );
}

// Invert a GL column-major 4x4 (float[16]) into out (also GL column-major). idMat4 is
// row-major, so transpose the array in and back out; the algorithm is layout-agnostic
// as long as read/write are consistent. Returns false on a singular matrix.
static bool R_InvertGLMatrix( const float in[16], float out[16] ) {
	float m[4][4];
	for ( int c = 0; c < 4; ++c ) {
		for ( int rr = 0; rr < 4; ++rr ) {
			m[rr][c] = in[c * 4 + rr];		// GL(col,row) -> row-major [row][col]
		}
	}
	idMat4 mat( m );
	if ( !mat.InverseSelf() ) {
		return false;
	}
	for ( int c = 0; c < 4; ++c ) {
		for ( int rr = 0; rr < 4; ++rr ) {
			out[c * 4 + rr] = mat[rr][c];	// back to GL column-major
		}
	}
	return true;
}

// One fullscreen NDC quad (identity mvp, st 0..1) through a post shader. Any engine
// (idImage) inputs must already be bound by the caller; rtInput0 (0 = none) is an
// RHI render-target texture bound on unit 0. extraStateBits ORs blend modes on top
// of the replace-mode default (the SSR composite draws additively).
// unit13 / unit14 (VK): images for sampler units 13 / 14, which the unit table never carries (DrawArgs shadowMask / decalMask);
// 0 = the backend's white default, as before
static void RB_RHI_DrawFullscreen( rhi::RHI *r, rhi::ShaderHandle prog,
                                   const rhi::RenderParams &parms, rhi::ImageHandle rtInput0,
                                   int extraStateBits = 0, rhi::ImageHandle unit13 = 0, rhi::ImageHandle unit14 = 0 ) {
	idDrawVert quad[4];
	memset( quad, 0, sizeof( quad ) );
	quad[0].xyz.Set( -1.0f, -1.0f, 0.0f ); quad[0].st[0] = 0.0f; quad[0].st[1] = 0.0f;
	quad[1].xyz.Set(  1.0f, -1.0f, 0.0f ); quad[1].st[0] = 1.0f; quad[1].st[1] = 0.0f;
	quad[2].xyz.Set(  1.0f,  1.0f, 0.0f ); quad[2].st[0] = 1.0f; quad[2].st[1] = 1.0f;
	quad[3].xyz.Set( -1.0f,  1.0f, 0.0f ); quad[3].st[0] = 0.0f; quad[3].st[1] = 1.0f;
	glIndex_t idx[6] = { 0, 1, 2, 0, 2, 3 };

	rhi::BufferHandle vb, ib, ub;
	int vertOfs = r->AllocVertices( quad, sizeof( quad ), &vb );
	int idxOfs  = r->AllocIndices( idx, sizeof( idx ), &ib );
	int uniOfs  = r->AllocUniforms( &parms, sizeof( parms ), &ub );

	rhi::PipelineDesc pd;
	pd.stateBits = GLS_DEPTHFUNC_ALWAYS | GLS_DEPTHMASK | extraStateBits;
	pd.shader = prog;
	pd.vertexLayout = rhi::VL_DRAWVERT;
	pd.cullType = CT_TWO_SIDED;
	r->BindPipeline( pd );

	rhi::DrawArgs da;
	memset( &da, 0, sizeof( da ) );
	da.vertexBuffer = vb;
	da.vertexOffset = vertOfs;
	da.indexBuffer = ib;
	da.firstIndex = idxOfs / (int)sizeof( glIndex_t );
	da.indexCount = 6;
	da.uniformBuffer = ub;
	da.uniformOffset = uniOfs;
	da.uniformSize = sizeof( parms );
	da.textures[0] = rtInput0;		// 0 = leave unit 0 as the caller bound it
	RB_RHI_VkTextures( da );			// VK: pull units 1-10 the caller recorded via RB_RHI_BindRTUnit
	if ( rtInput0 != 0 ) {
		da.textures[0] = rtInput0;	// the unit-0 param wins on both backends
	}
	da.shadowMask = unit13;
	da.decalMask  = unit14;
	r->Draw( da );

	backEnd.pc.c_drawElements++;
}

/*
=============
RB_RHI_SmokeScenePyramid

DUDE environment-aware smoke (softparticle.frag): a mip pyramid of the pre-smoke scene capture
(_currentRender, just taken by RB_RHI_RenderSoftParticleStage), level 0 at half its size, down to
1/32. The density blur and the lit-smoke light read the scene behind a puff at a level as coarse as
the gaps between their taps, so the taps overlap into a smooth blur; read at full size, a small
bright thing behind the smoke came back as one sharp copy per tap. Built once per view on the GPU
(five small passes, nested in the scene pass like a shadow map's), only when smoke draws with
density or lit smoke on. viewW/H = the view's size in the capture (its bottom-left corner). Returns
the pyramid (0 = none: the backend has no mipped targets or the capture is missing; the shader then
reads the capture as before), maxLod = its last level.
=============
*/
rhi::ImageHandle RB_RHI_SmokeScenePyramid( rhi::RHI *r, int viewW, int viewH, float &maxLod ) {
	maxLod = 0.0f;
	idImage *cap = globalImages->currentRenderImage;
	const bool vkMode = rhi::GetActiveBackendType() == rhi::BT_VULKAN;
	if ( cap == NULL || cap->uploadWidth <= 1 || cap->uploadHeight <= 1 || ( vkMode && !cap->rhiCaptured ) ) {
		return 0;
	}
	rhi::ShaderHandle prog = r->LoadShader( "smoke_down" );
	if ( !prog ) {
		return 0;
	}
	const int capW = cap->uploadWidth, capH = cap->uploadHeight;
	if ( !RB_RHI_EnsureMippedRT( r, rhiSmokePyrRT, rhiSmokePyrW, rhiSmokePyrH, rhiSmokePyrLevels,
			rhi::IF_RGBA16F, ( capW + 1 ) / 2, ( capH + 1 ) / 2, 5 ) ) {
		return 0;
	}

	rhi::RenderParams cp;
	memset( &cp, 0, sizeof( cp ) );
	RB_RHI_IdentityMvp( cp.mvpMatrix );
	// level 0: 2x2 box of the capture, the view's edge repeated past its corner of an oversized capture
	cp.localParam0[1] = 0.0f;
	cp.localParam0[2] = 1.0f / capW;
	cp.localParam0[3] = 1.0f / capH;
	cp.localParam1[0] = (float)( Max( 1, Min( viewW, capW ) ) - 1 ) / capW;
	cp.localParam1[1] = (float)( Max( 1, Min( viewH, capH ) ) - 1 ) / capH;
	r->BeginTargetPass( rhiSmokePyrRT, NULL );
	if ( vkMode ) {
		RB_RHI_DrawFullscreen( r, prog, cp, cap->rhiHandle );
	} else {
		RB_RHI_BindUnit( 0, cap );
		RB_RHI_DrawFullscreen( r, prog, cp, 0 );
	}
	r->EndPass();
	// levels 1..N: 2x2 box of the previous level (as the SSR glossy pyramid)
	for ( int L = 1; L < rhiSmokePyrLevels; L++ ) {
		rhi::RenderParams dp = cp;
		dp.localParam0[0] = vkMode ? 0.0f : (float)( L - 1 );
		dp.localParam0[1] = 1.0f;
		rhi::ImageHandle src = r->GetRenderTargetMipImage( rhiSmokePyrRT, L - 1 );
		r->BeginTargetMipPass( rhiSmokePyrRT, L, NULL );
		RB_RHI_DrawFullscreen( r, prog, dp, src );
		r->EndPass();
	}
	if ( !vkMode ) {
		backEnd.glState.tmu[0].current2DMap = -1;	// direct binds bypassed the tmu cache
	}
	maxLod = (float)( rhiSmokePyrLevels - 1 );
	return r->GetRenderTargetImage( rhiSmokePyrRT );
}

// Decal surface mask -> SSR. The reflection passes read roughness/metalness from the G-buffer's
// material attachment, which knows nothing about decals; resolve it through this view's decal
// retention buffer once (decalmat.frag) and hand every consumer the result, so a stain that is
// dull under direct light is not a mirror in the reflection. Returns matImg untouched when no
// decal drew this view.
static rhi::RenderTargetHandle rhiDecalMatRT = 0;
static int rhiDecalMatW = 0, rhiDecalMatH = 0;

static rhi::ImageHandle RB_RHI_DecalResolveMaterial( rhi::RHI *r, rhi::ImageHandle matImg, int w, int h ) {
	if ( rhiDecalMaskImage == 0 || matImg == 0 ) {
		return matImg;
	}
	rhi::ShaderHandle prog = r->LoadShader( "decalmat" );
	if ( !prog ) {
		return matImg;
	}
	if ( !RB_RHI_EnsureRT( r, rhiDecalMatRT, rhiDecalMatW, rhiDecalMatH, rhi::IF_RGBA8, w, h ) ) {
		return matImg;
	}
	rhi::RenderParams parms;
	memset( &parms, 0, sizeof( parms ) );
	RB_RHI_IdentityMvp( parms.mvpMatrix );
	r->BeginTargetPass( rhiDecalMatRT, NULL );
	r->SetViewport( 0, 0, w, h );
	r->SetScissor( 0, 0, w, h );
	RB_RHI_BindRTImage( r, 1, rhiDecalMaskImage );
	RB_RHI_DrawFullscreen( r, prog, parms, matImg );
	r->EndPass();
	if ( rhi::GetActiveBackendType() != rhi::BT_VULKAN ) {
		rhi::gl3ActiveTexture( GL_TEXTURE0 );
		backEnd.glState.currenttmu = 0;
		backEnd.glState.tmu[0].current2DMap = -1;	// direct binds bypassed the tmu cache
	}
	RB_RHI_ForgetTexBinds();
	return r->GetRenderTargetImage( rhiDecalMatRT );
}

// (re)allocate the berserk temporal trail ping-pong. Both slots are cleared to black on
// creation so the first history read is defined on Vulkan (an unwritten color target's
// layout is UNDEFINED and would trip validation) and starts from nothing on GL.
static bool RB_RHI_EnsureBerserkTrail( rhi::RHI *r, int w, int h ) {
	bool kept = true;	// cleared by a (re)allocation: fresh slots need their first clear + the reset below
	if ( !RB_RHI_EnsurePair( r, rhiBerserkTrailRT[0], rhiBerserkTrailRT[1], rhiBerserkW, rhiBerserkH, rhi::IF_RGBA8, w, h, &kept ) ) {
		return false;
	}
	if ( kept ) {
		return true;
	}
	rhi::ClearArgs clear;
	memset( &clear, 0, sizeof( clear ) );
	clear.color = true;
	r->BeginTargetPass( rhiBerserkTrailRT[0], &clear ); r->EndPass();
	r->BeginTargetPass( rhiBerserkTrailRT[1], &clear ); r->EndPass();
	rhiBerserkIdx = 0;			rhiBerserkValid = false;
	rhiBerserkLastTick = -100000;
	return true;
}

/*
===================
RB_RHI_BerserkAccum

Advance the berserk-vision feedback buffer one frame and return it for the display blit
in RB_RHI_RenderShaderPasses. A faithful port of the stock ARB material
textures/decals/berserk (materials/decals.mtr): each frame folds the freshly captured
scene with the PREVIOUS frame magnified ~3% about the centre (centerscale 0.97), gated by
the berserk2 texture's alpha (a radial mask — sharp at the centre, feedback at the edges;
rotated over time). The recursion runs in a ping-pong render target — the reliable flavour
of cross-frame feedback (same as the SSAO/SSR history) — because the stock recursive
_scratch capture doesn't accumulate on the RHI path.

baseScale = per-60fps-frame centerscale (0.95 baked in the caller; stock is 0.97), feedback =
mask/feedback strength, fade = 0..1 wind-down (1 active; as it falls the
zoom relaxes to identity and the feedback drops, so the streaks settle and merge back into
the sharp scene). Returns the accumulated image (bound on unit 1 for the display draw) or 0.
===================
*/
rhi::ImageHandle RB_RHI_BerserkAccum( rhi::RHI *r, const viewDef_t *viewDef,
                                      float baseScale, float feedback, float fade,
                                      int trailDiv, int timeMs ) {
	const int fullW = viewDef->viewport.x2 - viewDef->viewport.x1 + 1;
	const int fullH = viewDef->viewport.y2 - viewDef->viewport.y1 + 1;
	int div = ( trailDiv < 1 ) ? 1 : trailDiv;
	int tw = fullW / div;	if ( tw < 1 ) tw = 1;
	int th = fullH / div;	if ( th < 1 ) th = 1;
	if ( !RB_RHI_EnsureBerserkTrail( r, tw, th ) ) {
		return 0;
	}

	rhi::ShaderHandle accumProg = r->LoadShader( "berserk_accum" );
	if ( !accumProg ) {
		return 0;
	}

	// the rotating radial mask (stock stage 0 = maskcolor berserk2). Cached once; clamp
	// addressing + linear filtering, matching the material's `clamp`.
	static idImage *maskImg = NULL;
	if ( maskImg == NULL ) {
		maskImg = globalImages->ImageFromFile( "textures/decals/berserk2", TF_LINEAR, false,
		                                       TR_CLAMP, TD_HIGH_QUALITY );
	}
	if ( maskImg == NULL || maskImg == globalImages->defaultImage ) {
		return 0;
	}

	const bool vkMode = rhi::GetActiveBackendType() == rhi::BT_VULKAN;

	// a large gap since the last frame means the held trail is stale — berserk was
	// re-entered, or the wind-down ended and a new one began. Drop it so this frame
	// re-seeds from the clean scene instead of recirculating a scene from seconds ago.
	int dt = timeMs - rhiBerserkLastTick;
	if ( dt > 1000 || dt < 0 ) {
		rhiBerserkValid = false;
		dt = 16;
	}
	if ( dt < 1 ) { dt = 1; }

	// framerate-independent zoom: the stock effect magnified 0.97/frame at its ~60fps, so
	// normalise to a 60fps (16.67ms) reference — otherwise it rushes outward at high fps.
	// Wind-down (fade<1) relaxes the magnify toward identity so the streaks stop growing.
	float frameScale = idMath::Pow( baseScale, (float)dt / 16.6667f );
	float scale = 1.0f + ( frameScale - 1.0f ) * fade;

	// mask rotation (stock `rotate time*3`, value in cycles -> radians)
	float ang = idMath::TWO_PI * ( (float)timeMs * 0.001f * 3.0f );

	const int writeIdx = rhiBerserkIdx;
	const int readIdx  = 1 - rhiBerserkIdx;

	rhi::RenderParams parms;
	memset( &parms, 0, sizeof( parms ) );
	RB_RHI_IdentityMvp( parms.mvpMatrix );
	parms.localParam0[0] = scale;
	parms.localParam0[1] = feedback * fade;					// wind-down fades the feedback out
	parms.localParam0[2] = rhiBerserkValid ? 1.0f : 0.0f;
	// _scratch is a POT full-res capture (no crop) — the scene fills only [0,shiftScale] of it.
	// Screen-correct the scene sample so the whole render maps to the trail's [0,1] (.w on both).
	parms.localParam0[3] = ( globalImages->scratchImage->uploadWidth  > 0 )
		? (float)fullW / globalImages->scratchImage->uploadWidth  : 1.0f;
	parms.localParam1[3] = ( globalImages->scratchImage->uploadHeight > 0 )
		? (float)fullH / globalImages->scratchImage->uploadHeight : 1.0f;
	parms.localParam1[0] = cosf( ang );
	parms.localParam1[1] = sinf( ang );
	// Vulkan writes this fullscreen pass through a flipY viewport while _scratch is captured
	// top-down; the shader works in _scratch space so the feedback stays coherent (no per-frame
	// vertical flip). GL has no flipY, so leave it off there.
	parms.localParam1[2] = vkMode ? 1.0f : 0.0f;

	r->BeginTargetPass( rhiBerserkTrailRT[writeIdx], NULL );
	RB_RHI_BindUnit( 0, globalImages->scratchImage );		// current scene (both backends)
	RB_RHI_BindRTUnit( r, 1, rhiBerserkTrailRT[readIdx] );	// previous frame (cleared -> valid on first use)
	RB_RHI_BindUnit( 2, maskImg );							// berserk2 radial mask
	RB_RHI_DrawFullscreen( r, accumProg, parms, 0 );
	r->EndPass();

	rhiBerserkIdx  = readIdx;		// next frame writes the other slot
	rhiBerserkValid = true;
	rhiBerserkLastTick = timeMs;

	rhi::ImageHandle trailImg = r->GetRenderTargetImage( rhiBerserkTrailRT[writeIdx] );

	// bind it on unit 1 for the display draw that follows in the surface loop: GL keeps
	// the binding live; the Vulkan caller re-supplies it via DrawArgs.textures[1].
	RB_RHI_BindRTImage( r, 1, trailImg );
	return trailImg;
}

// (re)allocate the hell-time temporal trail ping-pong (mirrors RB_RHI_EnsureBerserkTrail).
static bool RB_RHI_EnsureHelltimeTrail( rhi::RHI *r, int w, int h ) {
	bool kept = true;	// cleared by a (re)allocation: fresh slots need their first clear + the reset below
	if ( !RB_RHI_EnsurePair( r, rhiHelltimeTrailRT[0], rhiHelltimeTrailRT[1], rhiHelltimeW, rhiHelltimeH, rhi::IF_RGBA8, w, h, &kept ) ) {
		return false;
	}
	if ( kept ) {
		return true;
	}
	rhi::ClearArgs clear;
	memset( &clear, 0, sizeof( clear ) );
	clear.color = true;
	r->BeginTargetPass( rhiHelltimeTrailRT[0], &clear ); r->EndPass();
	r->BeginTargetPass( rhiHelltimeTrailRT[1], &clear ); r->EndPass();
	rhiHelltimeIdx = 0;			rhiHelltimeValid = false;
	rhiHelltimeLastTick = -100000;
	return true;
}

/*
===================
RB_RHI_HelltimeAccum

Advance the D3XP hell-time (Artifact) feedback buffer one frame and return it for the display
composite in RB_RHI_RenderShaderPasses (the bloodorbN/cr_draw blit). Faithful port of the stock
recursive _accum zoom-feedback (materials/smf.mtr) — see helltime_accum.frag. `level` selects the
per-level look (0 = HELLTIME/Artifact, 1 = BERSERK, 2 = INVULNERABILITY), which the caller reads
from the bloodorb1/2/3 material name. The scene input is _currentRender (captured by the fx
manager's CaptureCurrentRender before the accum pass). Returns the trail image, or 0.
===================
*/
rhi::ImageHandle RB_RHI_HelltimeAccum( rhi::RHI *r, const viewDef_t *viewDef, int level, int timeMs ) {
	const int fullW = viewDef->viewport.x2 - viewDef->viewport.x1 + 1;
	const int fullH = viewDef->viewport.y2 - viewDef->viewport.y1 + 1;
	int tw = fullW;	if ( tw < 1 ) tw = 1;
	int th = fullH;	if ( th < 1 ) th = 1;
	if ( !RB_RHI_EnsureHelltimeTrail( r, tw, th ) ) {
		return 0;
	}

	rhi::ShaderHandle accumProg = r->LoadShader( "helltime_accum" );
	if ( !accumProg ) {
		return 0;
	}

	// the radial gate (stock maskcolor stage = bloodorb3.tga). Cached once; clamp + linear,
	// matching the material's `clamp`. Its alpha is ~1 at the centre, ~0 at the edges.
	static idImage *maskImg = NULL;
	if ( maskImg == NULL ) {
		maskImg = globalImages->ImageFromFile( "textures/smf/bloodorb3", TF_LINEAR, false,
		                                       TR_CLAMP, TD_HIGH_QUALITY );
	}
	if ( maskImg == NULL || maskImg == globalImages->defaultImage ) {
		return 0;
	}

	// current scene is _currentRender (the fx manager captured it before this pass); if it was
	// never captured on Vulkan, bail so the display falls back to the plain scene.
	idImage *sceneImg = globalImages->currentRenderImage;
	const bool vkMode = rhi::GetActiveBackendType() == rhi::BT_VULKAN;
	if ( vkMode && ( !sceneImg->rhiCaptured || !sceneImg->rhiHandle ) ) {
		return 0;
	}

	// re-seed after a large gap (re-entry / a new powerup window) so we don't recirculate a
	// scene from seconds ago.
	int dt = timeMs - rhiHelltimeLastTick;
	if ( dt > 1000 || dt < 0 ) {
		rhiHelltimeValid = false;
		dt = 16;
	}
	if ( dt < 1 ) { dt = 1; }
	const float dtNorm = (float)dt / 16.6667f;

	// per-level baked params (materials/smf.mtr bloodorb1/2/3). Scales/tints authored per-60fps
	// frame; framerate-normalise the magnify like berserk. Rotation is a per-frame increment
	// that accumulates through the recursion (stock `rotate 0.005` is a fixed per-frame spin).
	// tint = the stock cr_capture colour (the dominant per-level scene tint on the injected
	// _currentRender), NOT the subtle ac_capture accum tint — that's what colours the whole view.
	float baseScale = 0.995f;
	float rotCyclesPerFrame = 0.0f;
	float tint[3] = { 1.0f, 1.0f, 1.0f };
	const float sPulse = sinf( (float)timeMs * 0.001f * 0.5f * idMath::TWO_PI );	// stock sintable[time*0.5]
	switch ( level ) {
	default:
	case 0:	// HELLTIME / Artifact — neutral (bloodorb1 cr_capture 1,1,1), gentle zoom, no rotation
		baseScale = 0.995f;
		break;
	case 1:	// BERSERK — warm (bloodorb2 cr_capture 1,0.8,0.8), slow spin, subtle scale pulse
		baseScale = 0.990f + sPulse * 0.004f;
		rotCyclesPerFrame = 0.005f;
		tint[0] = 1.0f; tint[1] = 0.8f; tint[2] = 0.8f;
		break;
	case 2:	// INVULNERABILITY — red (bloodorb3 cr_capture 0.8,0.5,0.5), slow spin
		baseScale = 0.995f + sPulse * 0.004f;
		rotCyclesPerFrame = 0.005f;
		tint[0] = 0.8f; tint[1] = 0.5f; tint[2] = 0.5f;
		break;
	}

	const float scale = idMath::Pow( baseScale, dtNorm );
	const float ang = idMath::TWO_PI * rotCyclesPerFrame * dtNorm;		// per-frame spin increment

	const int writeIdx = rhiHelltimeIdx;
	const int readIdx  = 1 - rhiHelltimeIdx;

	// _currentRender is POT-oversized; the scene lives in [0..shiftScale]. Pass shiftScale so the
	// accum un-squashes it into the full trail (helltime_accum.frag scales the scene read by it).
	const int potW = sceneImg->uploadWidth;
	const int potH = sceneImg->uploadHeight;

	rhi::RenderParams parms;
	memset( &parms, 0, sizeof( parms ) );
	RB_RHI_IdentityMvp( parms.mvpMatrix );
	parms.screenCorrection[0] = ( potW > 0 ) ? (float)fullW / potW : 1.0f;
	parms.screenCorrection[1] = ( potH > 0 ) ? (float)fullH / potH : 1.0f;
	parms.localParam0[0] = scale;
	parms.localParam0[1] = 1.0f;						// feedback strength (full mask gate)
	parms.localParam0[2] = rhiHelltimeValid ? 1.0f : 0.0f;
	parms.localParam0[3] = 1.0f;						// maskInvert (bloodorb3 alpha is high-centre)
	parms.localParam1[0] = cosf( ang );
	parms.localParam1[1] = sinf( ang );
	parms.localParam1[2] = vkMode ? 1.0f : 0.0f;		// flipY (see helltime_accum.frag)
	parms.color[0] = tint[0];
	parms.color[1] = tint[1];
	parms.color[2] = tint[2];
	parms.color[3] = 1.0f;

	r->BeginTargetPass( rhiHelltimeTrailRT[writeIdx], NULL );
	RB_RHI_BindUnit( 0, sceneImg );							// _currentRender (both backends)
	RB_RHI_BindRTUnit( r, 1, rhiHelltimeTrailRT[readIdx] );	// previous frame
	RB_RHI_BindUnit( 2, maskImg );							// bloodorb3 radial mask
	RB_RHI_DrawFullscreen( r, accumProg, parms, 0 );
	r->EndPass();

	rhiHelltimeIdx  = readIdx;
	rhiHelltimeValid = true;
	rhiHelltimeLastTick = timeMs;

	rhi::ImageHandle trailImg = r->GetRenderTargetImage( rhiHelltimeTrailRT[writeIdx] );
	RB_RHI_BindRTImage( r, 1, trailImg );
	return trailImg;
}

static bool RB_RHI_EnsureSsrTarget( rhi::RHI *r, int w, int h ) {
	return RB_RHI_EnsureRT( r, rhiSsrRT, rhiSsrW, rhiSsrH, rhi::IF_RGBA16F, w, h );
}

// SSR temporal history ping-pong; resolution changes invalidate the history so a
// re-enable / res switch starts clean instead of blending stale or mis-sized data.
static bool RB_RHI_EnsureSsrHistory( rhi::RHI *r, int w, int h ) {
	return RB_RHI_EnsureHistoryPair( r, rhiSsrHistRT, rhiSsrHistW, rhiSsrHistH,
			rhiSsrHistValid, rhi::IF_RGBA16F, w, h );
}

// RR6: (re)allocate the RT-reflection contribution target (this frame's ssr_rt output before temporal).
// RGBA16F to carry HDR reflected radiance; alpha holds the hit mask ssr_temporal's hit-aware feedback
// reads. Sized to the SSR march resolution so RT and SSR share a grain. Mirrors RB_RHI_EnsureSsrTarget.
static bool RB_RHI_EnsureRtReflTarget( rhi::RHI *r, int w, int h ) {
	return RB_RHI_EnsureRT( r, rhiRtReflRT, rhiRtReflW, rhiRtReflH, rhi::IF_RGBA16F, w, h );
}

// RR6: (re)allocate the RT-reflection temporal history ping-pong. Mirrors RB_RHI_EnsureSsrHistory —
// two RGBA16F slots, invalidated (rhiRtReflHistValid=false) on realloc so the first blend reprojects
// nothing and just passes the current frame through.
static bool RB_RHI_EnsureRtReflHistory( rhi::RHI *r, int w, int h ) {
	return RB_RHI_EnsureHistoryPair( r, rhiRtReflHistRT, rhiRtReflHistW, rhiRtReflHistH,
			rhiRtReflHistValid, rhi::IF_RGBA16F, w, h );
}

// SSR Hi-Z (docs/ssao-perf-optimization.md, r_ssrHiZ): (re)allocate the min-Z depth pyramid
// at the SSR march resolution. Mirrors RB_RHI_EnsureSsaoDepthMip exactly; returns false when
// the backend has no mipped-target capability (CreateRenderTargetMipped -> 0), so the caller
// silently falls back to the exact full-res march.
static bool RB_RHI_EnsureSsrDepthMin( rhi::RHI *r, int w, int h ) {
	// 6 levels leaps across the march radius in coarse blocks (1/32 footprint) without an
	// over-long chain.
	return RB_RHI_EnsureMippedRT( r, rhiSsrDepthMinRT, rhiSsrDepthMinW, rhiSsrDepthMinH,
			rhiSsrDepthMinLevels, rhi::IF_R16F, w, h, 6 );
}

// r_ssrGlossy: (re)create the reflection colour mip pyramid at the SSR march resolution.
// RGBA16F to preserve HDR reflected energy across the downsample. Returns false when the
// backend has no mipped-target capability (CreateRenderTargetMipped -> 0), so the caller
// falls back to the exact sharp composite. Mirrors RB_RHI_EnsureSsrDepthMin.
static bool RB_RHI_EnsureSsrColorMip( rhi::RHI *r, int w, int h ) {
	// 6 levels give a broad glossy blur (1/32 footprint ≈ mirror -> fully diffuse across
	// the roughness cutoff) without an over-long chain.
	return RB_RHI_EnsureMippedRT( r, rhiSsrColorMipRT, rhiSsrColorMipW, rhiSsrColorMipH,
			rhiSsrColorMipLevels, rhi::IF_RGBA16F, w, h, 6 );
}

// RR16: gather the lights that can illuminate the reflection into the ring buffer's current slot; return
// the count and point *outAddr at that slot's device address (0 = nothing to light with). We iterate the
// WHOLE render world's lightDefs, NOT viewDef->viewLights: the latter is frustum-culled, so a light whose
// volume doesn't reach the on-screen frustum is dropped even though the reflection can see a surface it
// lights (the user's "off-screen lights are evicted in the reflection"). Instead relevance-cull by distance
// so an off-screen light near the player still lights the reflection. (No shadow rays yet, so a light behind
// a wall can leak - that is the RR16d follow-up; the falloff radius bounds most of it.) Point-light model:
// world origin + reach radius + colour (constant-register lights: summed stage colour; the common
// shaderParm-driven lights: the base RGB parms). fog/blend/ambient cast no directional diffuse -> skipped.
// RR16c: the 4 world-space lightProject planes (S, T, Q, falloff) ride along so the shader can confine each
// light to its real volume - a Doom light only reaches inside its projection frustum (a spot's pyramid, a
// point light's BOX), which the origin+radius sphere over-reaches.
// cull[] = bounding sphere of the light volume, first in the row so the shader rejects a light that cannot
// reach the hit after reading 16 B (the full row per light per pixel cost ~1.5 ms).
// std430, 128 B. projTex / falloffTex = bindless slot+1 (rhiHandle) of the light stage's projection cookie and
// the light's falloff ramp - the SAME two images the forward interaction draw samples (tr_render.cpp
// inter.lightImage / lightFalloffImage), so a textured consumer (rt_light_tex.glsl) reproduces the shaped /
// coloured light exactly. 0 = none (consumer falls back to the analytic frustum attenuation). projTex's high bits carry the
// cookie's size (RB_RHI_LightCookieWord): consumers mask the slot with 0xFFFF.
struct RtReflLightGPU { float cull[4]; float pos[3]; float radius; float color[3]; unsigned int flags; float proj[4][4]; unsigned int projTex; unsigned int falloffTex; unsigned int pad0; unsigned int pad1; };

// Bake a light stage's evaluated texture matrix into the light's world-space S/T projection planes - the
// RB_BakeTextureMatrixIntoTexgen (draw_common.cpp) math on a local matrix instead of the backEnd global, so
// the scene-light buffer carries a scrolling / rotating cookie (texgen) exactly as the forward draw does.
static void RB_RHI_BakeLightTextureMatrix( float proj[4][4], const float textureMatrix[16] ) {
	float genMatrix[16], fin[16];
	genMatrix[0] = proj[0][0];	genMatrix[4] = proj[0][1];	genMatrix[8]  = proj[0][2];	genMatrix[12] = proj[0][3];
	genMatrix[1] = proj[1][0];	genMatrix[5] = proj[1][1];	genMatrix[9]  = proj[1][2];	genMatrix[13] = proj[1][3];
	genMatrix[2] = 0.0f;		genMatrix[6] = 0.0f;		genMatrix[10] = 0.0f;		genMatrix[14] = 0.0f;
	genMatrix[3] = proj[2][0];	genMatrix[7] = proj[2][1];	genMatrix[11] = proj[2][2];	genMatrix[15] = proj[2][3];
	myGlMultMatrix( genMatrix, textureMatrix, fin );
	proj[0][0] = fin[0];	proj[0][1] = fin[4];	proj[0][2] = fin[8];	proj[0][3] = fin[12];
	proj[1][0] = fin[1];	proj[1][1] = fin[5];	proj[1][2] = fin[9];	proj[1][3] = fin[13];
}

// Bindless slot+1 of a light image for the scene-light buffer (0 = none). Vulkan demand-loads on Bind()
// (RB_RHI_BindUnit's idiom), and CreateTexture2D registers every image in the bindless array at its
// handle-1 (VulkanBackend::SyncBindlessSlot), so the handle IS the index - no separate residency step.
static unsigned int RB_RHI_LightImageIndex( idImage *img ) {
	if ( img == NULL || rhi::GetActiveBackendType() != rhi::BT_VULKAN ) {
		return 0;
	}
	img->Bind();
	return img->rhiHandle;
}

// The scene-light row's projTex word for a light's projection COOKIE: bits 0-15 = the bindless slot + 1 (RB_RHI_LightImageIndex;
// the array holds 8192), and for a power-of-two image its size - bits 16-19 / 20-23 = log2 of the width / height, bit 24 = present.
// rt_light_tex.glsl's cookie LOD needs that size for every ReSTIR DI candidate inside the light's box; carried here it is not
// queried (textureSize on a bindless image is a texture-unit round trip in the candidate loop's dependency chain). Exact: the
// same base level size the query returns (VulkanBackend::GetImageSize); any other image keeps the query.
static unsigned int RB_RHI_LightCookieWord( idImage *img ) {
	const unsigned int slot = RB_RHI_LightImageIndex( img );
	if ( slot == 0 || slot > 0xFFFFu ) {
		return 0;
	}
	rhi::RHI *r = rhi::GetRHI();
	int w = 0, h = 0;
	if ( r != NULL && r->GetImageSize( (rhi::ImageHandle)slot, w, h ) && w <= 32768 && h <= 32768
			&& ( w & ( w - 1 ) ) == 0 && ( h & ( h - 1 ) ) == 0 ) {
		return slot | ( (unsigned int)idMath::ILog2( w ) << 16 ) | ( (unsigned int)idMath::ILog2( h ) << 20 ) | ( 1u << 24 );
	}
	return slot;
}

// Per-view MEMBERSHIP of the scene-light buffer (ReSTIR DI Stage D): which lightDefs the fill below included,
// so the forward light loop can skip exactly the lights DI covers (RB_RHI_SceneLightCovered) - any mismatch
// is a light drawn twice (double-bright) or by neither (dark). Generation-stamped per lightDef index; valid
// only for the view + frame the cache holds.
static const viewDef_t *	s_sceneLightCacheView  = NULL;
static int					s_sceneLightCacheFrame = -1;
static unsigned int			s_sceneLightGen = 0;			// bumped on every refill
static int					s_diSkipEmissiveDrop = 0;		// E5: fixtured placed lights dropped this view (emissive mode)
static idList<unsigned int>	s_sceneLightCoveredGen;			// [lightDef index] = generation that included it

// ReSTIR DI forward-light classification (r_rtReStirDIDynamicForward): R6 keeps ONLY the first-person weapon lights
// (flashlight / muzzle flash) on the forward per-light path - they are masked out of DI's field anyway. The R1 gradient
// confidence resets history where any other light moves / switches / appears, so those ride DI + the gradient instead of
// flipping paths (the mode-1 fast-light rules + the handover crossfade they needed were removed at R6).
static bool RB_RHI_SceneLightCovered( const viewDef_t *viewDef, int lightDefIndex ) {
	return viewDef != NULL && s_sceneLightCacheView == viewDef && s_sceneLightCacheFrame == tr.frameCount
		&& lightDefIndex >= 0 && lightDefIndex < s_sceneLightCoveredGen.Num()
		&& s_sceneLightCoveredGen[ lightDefIndex ] == s_sceneLightGen;
}

// Shared by RT reflections (RR16) and volumetric lighting (docs/volumetric-lighting.md): the first caller in
// a view fills the slot, later callers in the same view get the cached address/count.
// Why an IN-VIEW light (one the frontend lit) did not reach the scene-light buffer this view - the coverage line
// (r_shadowMapDebug) prints them next to "not-in-buffer" so a forward residue under the DI apply can be read off.
// r_rtFlashBounce (docs/rtx-restir-di.md "Weapon-light bounce"): the light-buffer rows of this view's DIFORWARD lights (the
// first-person weapon lights), recorded by RB_RHI_GatherSceneLightsFill after its sort; valid with the cached fill of the view
static const int RT_FAST_ROWS_MAX = 2;
static int s_sceneFastRows[ RT_FAST_ROWS_MAX ] = { 0, 0 };
static int s_sceneFastDefs[ RT_FAST_ROWS_MAX ] = { -1, -1 };		// r_rtReStirDIFlashDirect: those rows' lightDef indices
static int s_sceneFastRowCount = 0;
// The forward loop's "the deferred path lights this light's opaque world surfaces" test: the lights ReSTIR DI covers (Stage D),
// plus, under r_rtReStirDIFlashDirect, the weapon lights restir_di_flashdirect.frag shades this view (s_sceneFastDefs, valid with
// the cached fill of the view). Both keep their view-weapon and translucent draws forward.
static bool RB_RHI_LightDeferred( const viewDef_t *viewDef, const viewLight_t *vl ) {
	if ( !rhiReStirDIApplyThisView || vl == NULL || vl->lightDef == NULL || vl->lightShader->IsAmbientLight() ) {
		return false;
	}
	const int idx = vl->lightDef->index;
	if ( RB_RHI_SceneLightCovered( viewDef, idx ) ) {
		return true;
	}
	if ( !rhiFlashDirectLitThisView || s_sceneLightCacheView != viewDef || s_sceneLightCacheFrame != tr.frameCount ) {
		return false;
	}
	for ( int k = 0; k < s_sceneFastRowCount && k < RT_FAST_ROWS_MAX; k++ ) {
		if ( s_sceneFastDefs[ k ] == idx ) {
			return true;
		}
	}
	return false;
}
static int s_diSkipDark = 0, s_diSkipSuppressed = 0, s_diSkipCapacity = 0, s_diSkipNoShader = 0, s_diSkipFogBlendAmb = 0;

// The hybrid RT shadow blur's per-light blur scale (docs/rtx-shadow-blur.md): a length in world units - the radius a
// physical light would need to cast that penumbra, but only a blur amount here. 3 at r_rtShadowBlurIntensity 1 for an
// ordinary fixture, growing with the light's own volume so a 5000-unit "sun replacement" omni doesn't get a bulb-sized
// blur; a parallel sun sits 100000 units out along its direction, so one degree of angular radius at intensity 1.
// Shared by RB_RHI_RtShadowBlurLight (the screen-space blur width) and RB_RHI_GatherSceneLights (packed into the light
// buffer for ReSTIR DI's soft grate coverage, restir_di_shade.glsl), so a grate's shadow softens identically on both tiers.
static float RB_RHI_RtShadowBlurLightRadius( const renderLight_t &lp, const idVec3 &lorg, const idVec3 &viewOrg ) {
	float lightRadius = 3.0f * r_rtShadowBlurIntensity.GetFloat();
	if ( lp.parallel ) {
		lightRadius = ( lorg - viewOrg ).Length() * idMath::Tan( DEG2RAD( 1.0f ) ) * r_rtShadowBlurIntensity.GetFloat();
	} else if ( lp.pointLight ) {
		const float maxAxis = Max( lp.lightRadius.x, Max( lp.lightRadius.y, lp.lightRadius.z ) );
		lightRadius *= Max( 1.0f, maxAxis / 256.0f );
	}
	return lightRadius;
}

// IEEE half-float bits of a finite non-negative float (GLSL unpackHalf2x16 reads it back); values below the half's
// smallest normal (6e-5) and above its max (65504) go to 0 / inf, so callers clamp. Blur scales are 0.05..a few thousand.
static unsigned int RB_RHI_FloatToHalfBits( float f ) {
	unsigned int x;
	memcpy( &x, &f, sizeof( x ) );
	const unsigned int sign = ( x >> 16 ) & 0x8000u;
	const int exp = (int)( ( x >> 23 ) & 0xFFu ) - 127 + 15;
	if ( exp <= 0 ) {
		return sign;								// underflow: zero
	}
	if ( exp >= 31 ) {
		return sign | 0x7C00u;						// overflow: infinity
	}
	return sign | ( (unsigned int)exp << 10 ) | ( ( x & 0x7FFFFFu ) >> 13 );
}


// Emissive mode: the LIVE colour luminance of each placed light, evaluated by the loop below in this call (stamp = the
// call's generation). An emitter that FOLLOWS a light (the Light Editor) lights at live / its time-average: that light's
// flash / flicker table.
static idList<float>		s_emDroppedLiveLum;
static idList<unsigned int>	s_emDroppedLiveGen;
// the running average of each noted light's live luminance (~2 s), for a follower whose light the material probe cannot
// average: a SOUND-driven light (lights/*_snd: the probe hears silence) or one the game drives at run time
static idList<float>		s_emLiveRunAvg;
static idList<int>			s_emLiveRunMs;		// last update (Sys_Milliseconds), 0 = never
static unsigned int			s_emLiveGen = 0;

// A stock fog volume's row (RB_RHI_GatherSceneLights): not a light, but volumetric lighting thickens its haze inside it.
// false = the volume has no hull or sits out of reach.
static bool RB_RHI_SceneFogRow( const idRenderLightLocal *ld, const idVec3 &viewOrg, float REACH, RtReflLightGPU &F ) {
	// A stock fog volume: not a light, but volumetric lighting thickens its haze inside it (the
	// point-light scale rises toward r_volFogPointLightScale). Row = volume sphere + the box planes +
	// color[0] = strength from the fog's own opaque distance (RB_FogPass: alpha <= 1 means the
	// 500-unit default); thicker fog = stronger. Rows go AFTER the lights, outside the light count,
	// so RT reflections never see them.
	if ( ld->frustumTris == NULL || ld->frustumTris->bounds.IsCleared() ) { return false; }
	const idVec3 fc = ld->frustumTris->bounds.GetCenter();
	const float  fr = ld->frustumTris->bounds.GetRadius( fc );
	if ( ( fc - viewOrg ).LengthSqr() > ( fr + REACH ) * ( fr + REACH ) ) { return false; }
	float fogDist = ld->parms.shaderParms[ SHADERPARM_ALPHA ];
	if ( fogDist <= 1.0f ) { fogDist = 500.0f; }
		memset( &F, 0, sizeof( F ) );
	F.cull[0] = fc[0]; F.cull[1] = fc[1]; F.cull[2] = fc[2]; F.cull[3] = fr;
	F.color[0] = idMath::ClampFloat( 0.2f, 1.0f, 500.0f / fogDist );
	F.flags = 16u;											// bit4 = fog volume
	for ( int p = 0; p < 4; p++ ) {
		F.proj[p][0] = ld->lightProject[p][0];	F.proj[p][1] = ld->lightProject[p][1];
		F.proj[p][2] = ld->lightProject[p][2];	F.proj[p][3] = ld->lightProject[p][3];
	}
	return true;
}

// What a placed light contributes to the scene-light buffer (RB_RHI_GatherSceneLights' per-light body): its row and sort
// key as a LIGHT, its row as an AMBIENT fold row, or nothing - with the skip counters, the DI coverage stamps and the
// emissive followers' live brightness updated on the way, exactly as the loop did inline.
enum sceneRowKind_t { SCENE_ROW_SKIP, SCENE_ROW_LIGHT, SCENE_ROW_AMBIENT };
struct sceneGatherCtx_t {
	const viewDef_t *			viewDef;
	const idRenderWorldLocal *	rw;
	idVec3						viewOrg;
	float						REACH;			// how far off-screen a light's reach may still touch the reflection
	bool						solo;			// the Light Editor's solo
	int							soloLight;
	bool						foldAmbient;	// r_rtgiAmbient fold: ambient lights become bounce-only rows
};
static sceneRowKind_t RB_RHI_SceneLightRow( const sceneGatherCtx_t &ctx, int i, const idRenderLightLocal *ld, const viewLight_t *vl,
                                            bool ambFull, RtReflLightGPU &L, float &sortKey ) {
	const viewDef_t *viewDef = ctx.viewDef;
	const idRenderWorldLocal *rw = ctx.rw;
	const idVec3 &viewOrg = ctx.viewOrg;
	const float REACH = ctx.REACH;
	const bool solo = ctx.solo;
	const int soloLight = ctx.soloLight;
	const bool foldAmbient = ctx.foldAmbient;
	const idMaterial *ls = ld->lightShader;
	if ( ls == NULL ) { if ( vl != NULL ) { s_diSkipNoShader++; } return SCENE_ROW_SKIP; }
	if ( solo && i != soloLight && !ls->IsBlendLight() ) { s_sceneLightCoveredGen[ i ] = s_sceneLightGen; return SCENE_ROW_SKIP; }	// soloing another light
	// an ambient light is not a light the DI / reflections / haze can use (no position the fill comes from); the
	// r_rtgiAmbient fold keeps it as a bounce-only AMBIENT row (collected apart, appended behind the emitters)
	const bool ambRow = ls->IsAmbientLight() && foldAmbient;
	if ( ls->IsBlendLight() || ( ls->IsAmbientLight() && !ambRow ) ) { if ( vl != NULL ) { s_diSkipFogBlendAmb++; } return SCENE_ROW_SKIP; }
	if ( ambRow && ambFull ) { return SCENE_ROW_SKIP; }
	// honour the per-view light gating exactly like the frontend (tr_light.cpp): the player's THIRD-person
	// flashlight / muzzle flash is suppressed in their own view, first-person weapon lights exist only in
	// it. Skipping this put the body-attached world flashlight (it bobs with the walk cycle) in the buffer.
	const int viewID = viewDef->renderView.viewID;
	if ( ld->parms.suppressLightInViewID && ld->parms.suppressLightInViewID == viewID ) { if ( vl != NULL ) { s_diSkipSuppressed++; } return SCENE_ROW_SKIP; }
	if ( ld->parms.allowLightInViewID && ld->parms.allowLightInViewID != viewID ) { if ( vl != NULL ) { s_diSkipSuppressed++; } return SCENE_ROW_SKIP; }
	const float lr = ld->parms.lightRadius.Length();
	idVec3 cullOrg = ld->globalLightOrigin;					// bounding sphere of the real light volume (frustum
	float  cullRad = ( lr > 1.0f ) ? lr : 320.0f;			// hull when built: a spot does not use lightRadius)
	if ( ld->frustumTris != NULL && !ld->frustumTris->bounds.IsCleared() ) {
		cullOrg = ld->frustumTris->bounds.GetCenter();
		cullRad = ld->frustumTris->bounds.GetRadius( cullOrg );
	}
	const float reach = cullRad + REACH;					// the light's own reach can bring it into play
		// A light the frontend lists as LIT in this view (it has interactions on screen) always enters the buffer: under the
	// ReSTIR DI apply the buffer IS the lit set, and a far light dropped here fell back to the forward path with its ray
	// shadows and blur - "not-in-buffer 10 of 21" down a long sight line (2026-10-12). The reach cull is for OFF-SCREEN
	// lights only (reflections, volumetric haze), where a far one truly cannot matter.
	// ... except to note its live brightness when an authored surface FOLLOWS it: the surface may be in view while the
	// light is far off screen (a big panel linked to a distant flickering light stayed steady, user 2026-11-30)
	bool followOnly = false;
	if ( vl == NULL && ( cullOrg - viewOrg ).LengthSqr() > reach * reach ) {						// off screen and too far to matter
		if ( !( ( r_rtEmissiveLighting.GetBool() || r_rtEmissiveBounce.GetBool() ) && R_EmAuthLightFollowed( rw, i ) ) ) { return SCENE_ROW_SKIP; }
		followOnly = true;
	}
	idVec3 col;
	const float *cregs = ( vl != NULL && vl->shaderRegisters != NULL ) ? vl->shaderRegisters : ls->ConstantRegisters();
	const int SCENE_LIGHT_MAX_REGS = 4096;		// == MAX_EXPRESSION_REGISTERS (ui/Window.h), not visible here
	if ( cregs == NULL && ls->GetNumRegisters() <= SCENE_LIGHT_MAX_REGS ) {
		// Not in the view's light list and not constant: evaluate the light shader here. "Not in the list"
		// does NOT mean off-screen - the frontend also DROPS a light whose stages evaluate to black
		// (tr_light.cpp), which is exactly a blinking light's off phase; falling back to its static
		// colour then lit the haze at full strength while the light was off.
		static float scratchRegs[ SCENE_LIGHT_MAX_REGS ];
		ls->EvaluateRegisters( scratchRegs, ld->parms.shaderParms, viewDef, ld->parms.referenceSound, &ld->parms.origin );
		cregs = scratchRegs;
	}
	if ( cregs != NULL ) {						// evaluated (in-view) or constant registers: sum the live stage colours
		col.Zero();
		for ( int s = 0; s < ls->GetNumStages(); s++ ) {
			const shaderStage_t *st = ls->GetStage( s );
			if ( st == NULL || cregs[ st->conditionRegister ] == 0.0f ) { continue; }
			col[0] += Max( cregs[ st->color.registers[0] ], 0.0f );
			col[1] += Max( cregs[ st->color.registers[1] ], 0.0f );
			col[2] += Max( cregs[ st->color.registers[2] ], 0.0f );
		}
	} else {									// parametric (the usual case): the light's base RGB shader parms
		col.Set( ld->parms.shaderParms[SHADERPARM_RED], ld->parms.shaderParms[SHADERPARM_GREEN], ld->parms.shaderParms[SHADERPARM_BLUE] );
	}
	// emissive mode: a light the map's authored setup DELETES (emissive/<map>.cfg, RtEmissiveAuthor.cpp - no heuristics).
	// Every evaluated light's live brightness is noted before the dark test (an OFF phase must reach a follower as 0):
	// an authored emitter may follow any of them, deleted or kept (the bounce-only rows of normal mode too)
	const bool emDropped = R_EmAuthLightDeleted( rw, i ) && !( solo && i == soloLight );	// a soloed light shines even if deleted
	if ( r_rtEmissiveLighting.GetBool() || r_rtEmissiveBounce.GetBool() ) {
		if ( s_emDroppedLiveLum.Num() < rw->lightDefs.Num() ) {
			const int was = s_emDroppedLiveLum.Num();
			s_emDroppedLiveLum.SetNum( rw->lightDefs.Num(), false );
			s_emDroppedLiveGen.SetNum( rw->lightDefs.Num(), false );
			s_emLiveRunAvg.SetNum( rw->lightDefs.Num(), false );
			s_emLiveRunMs.SetNum( rw->lightDefs.Num(), false );
			for ( int k = was; k < s_emDroppedLiveLum.Num(); k++ ) {
				s_emDroppedLiveLum[k] = 0.0f; s_emDroppedLiveGen[k] = 0u; s_emLiveRunAvg[k] = 0.0f; s_emLiveRunMs[k] = 0;
			}
		}
		const float liveLum = col[0] * 0.2126f + col[1] * 0.7152f + col[2] * 0.0722f;
		s_emDroppedLiveLum[ i ] = liveLum;
		s_emDroppedLiveGen[ i ] = s_emLiveGen;
		{
			// exponential running average, time-based (subviews gather again in the same frame: dt 0 changes nothing);
			// a gap of more than a second (the light was not evaluated) restarts it from the live value
			const int nowMs = Sys_Milliseconds();
			const int dt = nowMs - s_emLiveRunMs[ i ];
			if ( s_emLiveRunMs[ i ] == 0 || dt > 1000 || dt < 0 ) {
				s_emLiveRunAvg[ i ] = liveLum;
			} else if ( dt > 0 ) {
				const float a = 1.0f - idMath::Exp( -(float)dt / 2000.0f );
				s_emLiveRunAvg[ i ] += ( liveLum - s_emLiveRunAvg[ i ] ) * a;
			}
			s_emLiveRunMs[ i ] = nowMs;
		}
	}
	if ( followOnly ) { return SCENE_ROW_SKIP; }			// noted for its followers; still too far to be a row
	if ( col[0] < 0.001f && col[1] < 0.001f && col[2] < 0.001f ) { if ( vl != NULL ) { s_diSkipDark++; } return SCENE_ROW_SKIP; }	// dark / off (the frontend's own threshold)
	// order: projected/parallel (the authored feature lights) first, then nearest first - consumers that
	// keep only a short candidate list per ray (volumetrics) must not lose a spot to a crowd of fill lights
	if ( !ambRow ) {
		sortKey = ( ( ld->parms.pointLight && !ld->parms.parallel ) ? 1.0e9f : 0.0f )
		             + Max( ( cullOrg - viewOrg ).Length() - cullRad, 0.0f );
	}
	// R6: only the first-person weapon lights (flashlight / muzzle flash) stay forward - the R1 gradient confidence
	// now resets history where any other light moves / switches / appears, so those ride DI + the gradient instead of
	// flipping paths. DUDE's own fill lights (emissive screens, item glow) are never forced forward. 0 = none (all DI).
	const bool diFast = r_rtReStirDIDynamicForward.GetBool() && !ld->dudeFillLight
		&& ( ld->parms.allowLightInViewID != 0 );
	// E5 (docs/rtx-experimental-lighting.md): emissive mode DROPS a fixtured placed light - its surface is the light now.
	// Marked DI-covered so the forward path does not draw it either; it leaves every consumer of this buffer (DI, the
	// bounce, volumetrics, reflections). Ambience washes, suns, weapon lights and lights born after the build stay.
	if ( emDropped ) {
		s_sceneLightCoveredGen[ i ] = s_sceneLightGen;
		s_diSkipEmissiveDrop++;
		return SCENE_ROW_SKIP;
	}
		if ( !ambRow ) {
		s_sceneLightCoveredGen[ i ] = diFast ? 0u : s_sceneLightGen;	// Stage D membership: DI covers this lightDef in this view (a weapon light stays forward)
	}
	L.cull[0] = cullOrg[0]; L.cull[1] = cullOrg[1]; L.cull[2] = cullOrg[2]; L.cull[3] = cullRad;
	L.pos[0] = ld->globalLightOrigin[0];
	L.pos[1] = ld->globalLightOrigin[1];
	L.pos[2] = ld->globalLightOrigin[2];
	L.radius = ( lr > 1.0f ) ? lr : 320.0f;					// a sane reach for degenerate/zero radii
	L.color[0] = col[0]; L.color[1] = col[1]; L.color[2] = col[2];
	L.flags = ( ld->parms.parallel ? 1u : 0u )				// bit0 = parallel/sun (no distance falloff)
	        | ( ld->parms.pointLight ? 0u : 2u )			// bit1 = projected (spot) light: falloff runs along the frustum axis
	        | ( ( ld->parms.noShadows || !ls->LightCastsShadows() ) ? 4u : 0u )	// bit2 = casts no shadows in stock (the entity's
	                                                                        // noshadows OR a light material that casts none, as the forward
	                                                                        // path's lightMayShadow): DI / volumetrics skip its visibility ray
	        | ( ld->parms.allowLightInViewID ? 8u : 0u )	// bit3 = first-person weapon light (flashlight, muzzle flash)
	        | ( diFast ? 32u : 0u );						// bit5 = fast-changing: ReSTIR DI skips it, the forward path lights it
	if ( ambRow ) {
		L.flags = ( L.flags & 3u ) | 4u | 128u;	// parallel / projected kept; no shadows (vanilla's never cast any); BOUNCEONLY without EMISSIVE = ambient row; no haze
	} else {
		// bits 8..15 = volumetric haze scale (0..255). A HUGE light (a cave-wide "sky glow", an outdoor
		// fill) is ambience, not a shaft: integrated over its whole volume it washes the view in its own
		// colour. Its haze fades with size beyond r_volLargeLightRadius; room-scale lights stay at 1.
		const float ref = r_volLargeLightRadius.GetFloat();
		float vs = ( ref > 0.0f && cullRad > ref ) ? ( ref / cullRad ) : 1.0f;
		vs *= vs;
		L.flags |= ( (unsigned int)idMath::ClampInt( 0, 255, (int)( vs * 255.0f + 0.5f ) ) ) << 8;
	}
	// bits 16..31 = the hybrid shadow blur's per-light blur scale (world units) as a half float, for the ReSTIR DI
	// visibility ray's soft grate coverage (restir_di_shade.glsl traceVisibility): the very number
	// RB_RHI_RtShadowBlurLight derives for this light, so a grate's shadow softens identically on both tiers.
	// 0 (hard texels) while r_rtShadowBlur is off. (The retired reservoir's stable lightDef id lived here before.)
	if ( !ambRow && r_rtShadowBlur.GetBool() && r_rtShadowBlurIntensity.GetFloat() > 0.0f ) {
		const float bs = RB_RHI_RtShadowBlurLightRadius( ld->parms, ld->globalLightOrigin, viewOrg );
		L.flags |= RB_RHI_FloatToHalfBits( idMath::ClampFloat( 0.0f, 65000.0f, bs ) ) << 16;
	}
	for ( int p = 0; p < 4; p++ ) {							// RR16c: global-space S/T/Q/falloff planes
		L.proj[p][0] = ld->lightProject[p][0];
		L.proj[p][1] = ld->lightProject[p][1];
		L.proj[p][2] = ld->lightProject[p][2];
		L.proj[p][3] = ld->lightProject[p][3];
	}
	// The light's TEXTURES (r_rtLightTextures): the projection cookie of its first live stage + its falloff
	// ramp, as bindless slots, with the stage's texture matrix (a scrolling / rotating cookie) baked into
	// the S/T planes exactly as the forward draw does (tr_render.cpp). A multi-stage light (rare) sums all
	// its stage colours above but carries the first live stage's cookie - the other stages' shapes are
	// approximated by it. 0 = untextured -> the consumer's analytic frustum attenuation.
	L.projTex = L.falloffTex = L.pad0 = L.pad1 = 0;
	L.pad0 = ambRow ? 0u : (unsigned int)i + 1u;	// R1: lightDef index + 1 (the table key; 0 = not a DI light: fog / ambient rows)
	L.pad1 = ambRow ? 0u : ld->dudeSerial;		// R1: creation serial - the lightDef slot is reused on free, the serial never is
	if ( r_rtLightTextures.GetBool() ) {
		const shaderStage_t *liveStage = NULL;
		for ( int s = 0; s < ls->GetNumStages(); s++ ) {
			const shaderStage_t *st = ls->GetStage( s );
			if ( st == NULL || ( cregs != NULL && cregs[ st->conditionRegister ] == 0.0f ) ) { continue; }
			liveStage = st;
			break;
		}
		// only a plain 2D texture can ride the sampler2D bindless array: a cube map or a video (cinematic)
		// stage has no written slot there (RB_RHI_RtShadowBlurLight applies the same filter), so such a
		// light keeps the analytic attenuation instead of sampling an unwritten descriptor
		if ( liveStage != NULL && liveStage->texture.image != NULL && liveStage->texture.image->type == TT_2D
				&& liveStage->texture.cinematic == NULL ) {
			L.projTex = RB_RHI_LightCookieWord( liveStage->texture.image );	// slot + 1 | the cookie's size (rt_light_tex.glsl)
			// Bake the stage's texture matrix ONLY into a zero-clamped cookie. The consumer (rt_light_tex.glsl)
			// treats s/t outside [0,1] as black - exact for a CLAMP_TO_ZERO cookie, where a scroll/rotate really
			// moves its black border - but a REPEATING cookie (lights/cloudscroll*: no zeroClamp, "translate
			// time * .03") tiles forever: baked, its time-growing offset pushed the WHOLE box outside [0,1] after
			// ~30 s and the light went dark everywhere under DI / GI bounce / reflections / haze (hell1's red
			// cave wash, 2026-10-22). Unbaked, s/t stay the light box's own [0,1] (an exact box clip) and the
			// cookie lights its whole volume; the trade-off is a static pattern (no spare room in the 128 B row
			// to carry the offset separately).
			const textureRepeat_t cookieWrap = liveStage->texture.image->repeat;
			const bool cookieZeroClamped = cookieWrap == TR_CLAMP_TO_ZERO || cookieWrap == TR_CLAMP_TO_ZERO_ALPHA
				|| cookieWrap == TR_CLAMP_TO_BORDER;
			if ( L.projTex != 0 && liveStage->texture.hasMatrix && cregs != NULL && cookieZeroClamped ) {
				float texMat[16];
				RB_GetShaderTextureMatrix( cregs, &liveStage->texture, texMat );
				RB_RHI_BakeLightTextureMatrix( L.proj, texMat );
			}
		}
		if ( ld->falloffImage != NULL && ld->falloffImage->type == TT_2D ) {
			L.falloffTex = RB_RHI_LightImageIndex( ld->falloffImage );
		}
	}
	return ambRow ? SCENE_ROW_AMBIENT : SCENE_ROW_LIGHT;
}

// E2 v3: the EMITTER rows of the scene-light buffer (RB_RHI_GatherSceneLights), written to dst (the slots behind the
// lights and the fog rows), at most roomLeft of them. Returns the count; nEmTotal / nEmCandidates feed the mode log.
static int RB_RHI_SceneEmitterRows( const idRenderWorldLocal *rw, const idVec3 &viewOrg, bool solo, unsigned long long soloFixture,
                                    int roomLeft, RtReflLightGPU *dst, int &nEmTotal, int &nEmCandidates ) {
	int nEm = 0;
	nEmTotal = 0;
	nEmCandidates = 0;
	if ( r_rtEmissiveLighting.GetBool() || r_rtEmissiveBounce.GetBool() ) {
		const rtEmissiveRow_t *rows = NULL;
		int emTris = 0; float emTotal = 0.0f, emMean = 0.0f;
		const int nRows = R_RtEmissiveRows( &rows );
		const unsigned long long tAddr = R_RtEmissiveTableAddress( &emTris, &emTotal, &emMean );
		if ( nRows > 0 && rows != NULL && tAddr != 0 && emTris > 0 ) {
			nEmTotal = nRows;
			const float intensity = idMath::ClampFloat( 0.0f, 64.0f, r_rtEmissiveIntensity.GetFloat() );
			const int   cap       = Min( idMath::ClampInt( 0, RT_EMIT_MAX_ROWS, r_rtEmissiveMaxRows.GetInteger() ), roomLeft );
			const float cullE     = Max( r_rtEmissiveCullIrradiance.GetFloat(), 1e-5f );
			// how far a row may sit from the camera and still enter the buffer. A tight camera-distance cutoff switched
			// distant fixtures OFF and blinked them as the player moved among lights (user, 2026-10-21). Use the LIGHT
			// GRID's own extent: a fixture the grid can place in a cell must be in the buffer, or near surfaces go dark.
			// Beyond the grid, far surfaces light exhaustively over the buffer, so gridExtent + a row's reach is the bound.
			float gridExtent = 8192.0f;												// the grid off: a generous fixed range
			if ( rhiRtLightGrid.readyThisView && rhiRtLightGrid.parms.cascades > 0 ) {
				const rtLightGridParms_t &gpx = rhiRtLightGrid.parms;
				gridExtent = gpx.cellBase * (float)( 1 << ( gpx.cascades - 1 ) ) * ( (float)gpx.res * 0.5f );	// half-extent of the coarsest cascade
			}
			static int   pick[ RT_EMIT_MAX_ROWS ];
			static float pickImp[ RT_EMIT_MAX_ROWS ];
			int np = 0;
			// The rows are the AUTHORED emitters (docs/rtx-light-editor.md): only fixtures the map's emissive/<map>.cfg makes emit
			// enter the buffer (an unauthored map: none), in emissive mode and for normal mode's bounce-only rows
			// (r_rtEmissiveBounce) alike - since the census went (2026-10-31) nothing else says which surfaces are lights.
			// Brightness: the authored RADIANCE (physical: a multiplier on the glow's mean), else a light of the surface's own
			// colour at the fixture's reach (the power match, standalone) - times the fixture's scale. The appearance (tint,
			// emission profile, two-sided) rides on the row, so every edit is live.
			auto authoredRowScale = [&]( const rtEmissiveRow_t &row, const rtEmAuthEmit_t &ap ) -> float {
				if ( ap.radiance > 0.0f ) { return ap.radiance * ap.scale; }
				return R_RtEmissiveMatchedScale( row, ap.reach, 0.0f ) * ap.scale;		// own colour; reach 0 = r_rtEmissiveReachDefault
			};
			auto tintLum = []( const rtEmAuthEmit_t &ap ) -> float { return ap.tint[0] * 0.2126f + ap.tint[1] * 0.7152f + ap.tint[2] * 0.0722f; };
			for ( int i = 0; i < nRows && cap > 0; i++ ) {
				const rtEmissiveRow_t &row = rows[i];
				if ( row.dark || !( row.flux > 0.0f ) || row.numTris <= 0 || row.firstTri < 0 || row.firstTri + row.numTris > emTris ) { continue; }
				// an INDICATOR (effective area below the fixture floor: a LED, a button) is not a light: it never enters the
				// buffer. After the per-fixture split a map has hundreds of them and they crowded the 511-row ceiling out of
				// the fixtures that light the far end of a corridor (Access Hall, 2026-10-20)
				if ( solo && row.fixtureId != soloFixture ) { continue; }			// the Light Editor's solo: another light / surface
				rtEmAuthEmit_t ap;
				if ( !R_EmAuthFixtureEmits( rw, row.fixtureId, row.mat, &ap, row.tagged ) ) { continue; }
				{
					float at[3];
					if ( R_RtEmissiveRowAnimTint( i, at ) ) { ap.tint[0] *= at[0]; ap.tint[1] *= at[1]; ap.tint[2] *= at[2]; }	// an animated glow, this frame
				}
				// every emitter is PHYSICAL (user, 2026-11-30): its light ends where its irradiance L A / d^2 drops below
				// r_rtEmissiveCullIrradiance - no reach. The pick ranks on the placed lights' scale (C x radius^2 / d^2)
				const float meanLum = row.meanRadiance.x * 0.2126f + row.meanRadiance.y * 0.7152f + row.meanRadiance.z * 0.0722f;
				const float LrowP = meanLum * authoredRowScale( row, ap ) * tintLum( ap ) * intensity;
				const float radius = idMath::ClampFloat( 32.0f, 4096.0f, idMath::Sqrt( Max( LrowP * row.area, 0.0f ) / cullE ) );
				const float dist   = Max( ( row.centroid - viewOrg ).Length() - row.boundRadius, 0.0f );
				if ( dist > gridExtent + radius ) { continue; }							// beyond the light grid's reach: a far surface there lights exhaustively, not from a near cell
				const float imp = 16.0f * LrowP * row.area / Max( dist * dist, 64.0f * 64.0f );	// 16 L A / d^2: the placed lights' proxy scale
				if ( !( imp > 0.0f ) ) { continue; }
				nEmCandidates++;
				if ( np < RT_EMIT_MAX_ROWS ) { pick[ np ] = i; pickImp[ np ] = imp; np++; }
			}
			if ( np > cap ) {
				// over the cap: keep the strongest at the eye - a partial sort of the candidates (thousands after the per-fixture
				// split; the old linear weakest search was O(rows x cap) per frame)
				static int ord[ RT_EMIT_MAX_ROWS ];
				for ( int k = 0; k < np; k++ ) { ord[k] = k; }
				std::nth_element( ord, ord + cap, ord + np, [&]( int a, int b ) { return pickImp[a] > pickImp[b]; } );
				static int   pick2[ RT_EMIT_MAX_ROWS ];
				static float pickImp2[ RT_EMIT_MAX_ROWS ];
				for ( int k = 0; k < cap; k++ ) { pick2[k] = pick[ ord[k] ]; pickImp2[k] = pickImp[ ord[k] ]; }
				for ( int k = 0; k < cap; k++ ) { pick[k] = pick2[k]; pickImp[k] = pickImp2[k]; }
				np = cap;
			}
			// strongest at the eye FIRST: the volumetric haze (vol_march.frag) reads only the first few emitter rows, so the
			// ones that matter to this view are those (DI, the grid and the bounce do not depend on the order)
			{
				static int ordS[ RT_EMIT_MAX_ROWS ];
				for ( int k = 0; k < np; k++ ) { ordS[k] = k; }
				std::sort( ordS, ordS + np, [&]( int a, int b ) { return pickImp[a] > pickImp[b]; } );
				static int   pickS[ RT_EMIT_MAX_ROWS ];
				static float pickImpS[ RT_EMIT_MAX_ROWS ];
				for ( int k = 0; k < np; k++ ) { pickS[k] = pick[ ordS[k] ]; pickImpS[k] = pickImp[ ordS[k] ]; }
				for ( int k = 0; k < np; k++ ) { pick[k] = pickS[k]; pickImp[k] = pickImpS[k]; }
			}
			const unsigned int tLo = (unsigned int)( tAddr & 0xFFFFFFFFull ), tHi = (unsigned int)( tAddr >> 32 );
			for ( int k = 0; k < np; k++ ) {
				const rtEmissiveRow_t &row = rows[ pick[k] ];
				rtEmAuthEmit_t ap;
				R_EmAuthFixtureEmits( rw, row.fixtureId, row.mat, &ap, row.tagged );
				// a TIME-animated glow stage (a pulse, a flicker table): this frame's live / baked colour rides the tint, so the
				// shade, the grid's proxy and the haze all follow it; its luminance joins projF.y for the R1 gradient below
				float animLum = 1.0f;
				{
					float at[3];
					if ( R_RtEmissiveRowAnimTint( pick[k], at ) ) {
						ap.tint[0] *= at[0]; ap.tint[1] *= at[1]; ap.tint[2] *= at[2];
						animLum = at[0] * 0.2126f + at[1] * 0.7152f + at[2] * 0.0722f;
					}
				}
				RtReflLightGPU &L = dst[ nEm ];
				memset( &L, 0, sizeof( L ) );
				// the row occupies the VOLUME of the light it replaced: cut at ONE reach like a Doom light (the shade fades out
				// over the last quarter). A 2 x reach sphere put eight times the volume - and several times the candidates - of
				// the placed lights into every grid cell, which overflowed the cell's slots (the blocky shadows of 2026-10-20).
				// pos = the emitting normals' cone AXIS (unit; set with the cone below), NOT the centroid: an emitter row's centroid
				// is its cull centre (cull.xyz, written below from the same row.centroid), which every emitter consumer reads instead
				// (rt_emissive.glsl, vol_scatter.glsl, light_grid_fill.comp) - so the axis needs no per-candidate decode
				// The row's radiance multiplier on its glow mean (the row's intensity field = the global intensity x it; the shade
				// multiplies the triangle's own mean radiance by it): the authored radiance (physical), else the POWER MATCH - a Doom 3
				// light of colour C and radius R delivers C/2 at d = R/2, this row (reach boost 2 there) 8 L A / R^2, so L = C R^2 /
				// (16 A) for a light of the surface's own colour at its reach (R_RtEmissiveMatchedScale)
				const float meanLum = row.meanRadiance.x * 0.2126f + row.meanRadiance.y * 0.7152f + row.meanRadiance.z * 0.0722f;
				const float rowScale    = authoredRowScale( row, ap );
				const float rowIntensity = intensity * rowScale;
				const float Lrow        = meanLum * rowScale * intensity * tintLum( ap );	// the row's luminance as lit (the tint included)
				// PHYSICAL (every emitter, 2026-11-30): no reach, no boost, no fade - the row ends where its irradiance L A / d^2
				// drops below r_rtEmissiveCullIrradiance; the grid proxy then reads 16 L A / d^2, the placed lights' own scale
				const float radiusRow = idMath::ClampFloat( 32.0f, 4096.0f, idMath::Sqrt( Max( Lrow * row.area, 0.0f ) / cullE ) );
				const float knee = 0.0f;
				const bool  noFade = true;
				const float Ceq = 16.0f * Lrow * row.area / ( radiusRow * radiusRow );	// the row's colour on the PLACED lights' scale
				// cull.xyz == pos (both the centroid): rt_emissive.glsl rtEmissiveTargetRow takes the distance to the centre as dl
				L.cull[0] = row.centroid.x; L.cull[1] = row.centroid.y; L.cull[2] = row.centroid.z; L.cull[3] = row.boundRadius + radiusRow;
				L.radius = radiusRow;
				const float kc = ( meanLum > 1e-6f ) ? Ceq / meanLum : 0.0f;	// the emitter's own tint at that luminance
				const float tl = Max( tintLum( ap ), 1e-4f );						// Ceq has the tint's luminance; the colour its hue
				L.color[0] = row.meanRadiance.x * kc * ap.tint[0] / tl; L.color[1] = row.meanRadiance.y * kc * ap.tint[1] / tl; L.color[2] = row.meanRadiance.z * kc * ap.tint[2] / tl;
				L.flags = 64u | ( r_rtEmissiveLighting.GetBool() ? 0u : 128u );	// bit6 = emissive row, bit7 = bounce-only (normal mode)
				// the live flicker of the light the fixture FOLLOWS (emitFollow / the Light Editor), at live / its time-average -
				// 1 when it follows none, does not animate or was not evaluated this call; projF.y carries it for the R1 gradient
				// (an emitter's change is its factor's change, restir_di_gradient.frag)
				float flicker = 1.0f;
				const int fl = ap.followLight;
				if ( fl >= 0 && fl < s_emDroppedLiveGen.Num() && s_emDroppedLiveGen[ fl ] == s_emLiveGen ) {
					const float avg = R_EmAuthLightAnimAverage( rw, fl );
					if ( avg > 0.0f ) { flicker = idMath::ClampFloat( 0.0f, 4.0f, s_emDroppedLiveLum[ fl ] / avg ); }
					else if ( s_emLiveRunAvg[ fl ] > 1e-4f ) {
						// the material probe found no time animation (a sound-driven light hears silence there, a script-driven
						// one has none): live / its running average - the same mean, the light's real flicker (user, 2026-11-30:
						// alphalabs1's panel following lights/biground1_snd stayed steady). Steady lights stay at 1.
						flicker = idMath::ClampFloat( 0.0f, 2.5f, s_emDroppedLiveLum[ fl ] / s_emLiveRunAvg[ fl ] );
					}
				}
				L.proj[0][0] = ap.tint[0]; L.proj[0][1] = ap.tint[1]; L.proj[0][2] = ap.tint[2];	// projS.xyz = the tint (rt_emissive.glsl)
				L.proj[0][3] = rowIntensity * flicker;
				L.proj[1][2] = (float)ap.profile;									// projT.z = the emission profile
				L.proj[1][3] = ap.twoSided ? 1.0f : 0.0f;							// projT.w = both faces emit
				L.proj[3][1] = flicker * animLum;									// the R1 gradient's "this emitter changed" factor
				L.proj[3][2] = flicker;												// projF.z: the follow flicker alone (the haze; its colour already carries the animated tint)
				// The emitting normals' cone for the DI target's orientation bound (rt_emissive.glsl rtEmissiveOrientBound): pos =
				// the unit axis (above), projF.w = cos of the half-angle (+ 4 when the material emits from both faces), projF.x = its
				// sine - both stored, not decoded / derived for every candidate in the DI loop and the GI bounce (2026-11-03; the
				// axis rode octahedral snorm16 in projF.x before). coneCos carries a 1e-3 margin (R_RtEmissiveBuildRows), so the bound
				// stays conservative whatever the rounding.
				{
					const idVec3 &a = row.coneAxis;
					L.pos[0] = a.x; L.pos[1] = a.y; L.pos[2] = a.z;
					const float co = row.coneCos;
					L.proj[3][0] = sqrtf( Max( 1.0f - co * co, 0.0f ) );
					L.proj[3][3] = co + ( row.twoSidedTris ? 4.0f : 0.0f );
				}
				memcpy( &L.proj[1][0], &tLo, sizeof( tLo ) );
				memcpy( &L.proj[1][1], &tHi, sizeof( tHi ) );
				const unsigned int first = (unsigned int)row.firstTri, num = (unsigned int)row.numTris;
				memcpy( &L.proj[2][0], &first, sizeof( first ) );
				memcpy( &L.proj[2][1], &num, sizeof( num ) );
				L.proj[2][2] = knee;												// the reach-boost knee (rt_emissive.glsl; 0 = none)
				L.proj[2][3] = noFade ? 1.0f : 0.0f;								// physical: no fade at the radius (a hard, negligible cut)
				L.pad0 = 0u;
				L.pad1 = (unsigned int)pick[k] + 1u;
				nEm++;
			}
		}
	}
	return nEm;
}

// E5: say how many fixtured placed lights this view drops whenever that changes (the proof the drop is live).
static void RB_RHI_SceneEmissiveModeLog( int n, int nEm, int nEmCandidates, int nEmTotal, int roomBeforeEmitters ) {
	// E5: say how many fixtured placed lights this view drops whenever that changes (the proof the drop is live)
	{
		// once when the mode comes on and once per table rebuild - not on every change of the in-view count (that
		// spammed a line every time a light entered or left the view, 2026-10-20)
		static bool lastMode = false;
		static unsigned long long lastTable = 0;
		static unsigned int lastGen = 0;
		const bool mode = r_rtEmissiveLighting.GetBool();
		const unsigned long long table = mode ? R_RtEmissiveTableAddress( NULL, NULL, NULL ) : 0;
		const unsigned int gen = R_EmAuthGeneration();
		if ( mode && ( !lastMode || table != lastTable || gen != lastGen ) && table != 0 ) {
			R_RtEmissiveLog( "emissive mode (authored): %d placed lights deleted in this view, %d kept; %d emitter rows (%d authored fixtures in reach of the view; %d glowing fixtures in the map; cap %d)%s\n",
				s_diSkipEmissiveDrop, n, nEm, nEmCandidates, nEmTotal, Min( r_rtEmissiveMaxRows.GetInteger(), roomBeforeEmitters ),
				( nEmCandidates > nEm ) ? " - CAP HIT: the weakest fixtures at the eye are missing" : "" );
		}
		lastMode = mode; lastTable = table; lastGen = gen;
	}
}

// R1 (docs/rtx-restir-di.md Plan R1): the lightDef -> row table for THIS frame's buffer (RTXDI's light index mapping
// buffer), so next frame's gradient pass can find "the same light" after the sort reshuffles the rows. row + 1 per
// lightDef, 0 = not in the buffer this frame (switched off / culled). Same ring slot idiom as the light buffer.
static void RB_RHI_SceneLightMapUpload( rhi::RHI *r, int slot, const RtReflLightGPU *sorted, int n, int numDefs ) {
	// R1 (docs/rtx-restir-di.md Plan R1): the lightDef -> row table for THIS frame's buffer (RTXDI's light index
	// mapping buffer), so next frame's gradient pass can find "the same light" after the sort reshuffles the rows.
	// row + 1 per lightDef, 0 = not in the buffer this frame (switched off / culled). Same ring slot idiom as the
	// light buffer; the slot's addresses + frame stamp are kept so the DI pass can name LAST frame's pair.
	if ( numDefs <= DI_LIGHTMAP_MAX ) {
		if ( s_diLightMapBuf == 0 ) {
			s_diLightMapBuf  = r->CreateBuffer( rhi::BU_STORAGE_UPLOAD,	// CPU-write-only (as the rows above)
				RT_REFL_LIGHT_SLOTS * DI_LIGHTMAP_MAX * (int)sizeof( unsigned int ), NULL );
			s_diLightMapAddr = ( s_diLightMapBuf != 0 ) ? r->GetBufferDeviceAddress( s_diLightMapBuf ) : 0;
		}
		if ( s_diLightMapAddr != 0 ) {
			static unsigned int mapData[ DI_LIGHTMAP_MAX ];
			memset( mapData, 0, numDefs * sizeof( unsigned int ) );
			for ( int i = 0; i < n; i++ ) {
				const unsigned int defPlus1 = sorted[ i ].pad0;
				if ( defPlus1 != 0 && (int)defPlus1 <= numDefs ) { mapData[ defPlus1 - 1 ] = (unsigned int)i + 1u; }
			}
			const int mapOfs = slot * DI_LIGHTMAP_MAX * (int)sizeof( unsigned int );
			r->UpdateBuffer( s_diLightMapBuf, mapOfs, numDefs * (int)sizeof( unsigned int ), mapData );
			s_diLightMapSlotAddr[ slot ] = s_diLightMapAddr + (unsigned long long)mapOfs;
		}
	}
}

static int RB_RHI_GatherSceneLightsFill( rhi::RHI *r, const viewDef_t *viewDef, unsigned long long *outAddr );

// r_frameTrace: the fill's CPU time, and its row count (placed lights + fog + emitter + ambient rows) once per fresh fill
// (a cached same-frame call adds no rows)
static int RB_RHI_GatherSceneLights( rhi::RHI *r, const viewDef_t *viewDef, unsigned long long *outAddr ) {
	if ( !g_frameTraceOn ) {
		return RB_RHI_GatherSceneLightsFill( r, viewDef, outAddr );
	}
	const bool fresh = !( viewDef != NULL && s_sceneLightCacheView == viewDef && s_sceneLightCacheFrame == tr.frameCount && s_rtReflLightBuf != 0 );
	const double t0 = Sys_MillisecondsPrecise();
	const int n = RB_RHI_GatherSceneLightsFill( r, viewDef, outAddr );
	R_FrameTraceAdd( FTS_BE_SCENELIGHTS, Sys_MillisecondsPrecise() - t0, fresh ? s_sceneRowCount : 0 );	// every row: lights, fog, emitters
	return n;
}

static int RB_RHI_GatherSceneLightsFill( rhi::RHI *r, const viewDef_t *viewDef, unsigned long long *outAddr ) {
	static int                 cacheCount = 0;
	static unsigned long long  cacheAddr  = 0;
	// (s_sceneFogCount is part of the cached state: it is only rewritten when the slot is refilled below)
	if ( viewDef != NULL && s_sceneLightCacheView == viewDef && s_sceneLightCacheFrame == tr.frameCount && s_rtReflLightBuf != 0 ) {
		*outAddr = cacheAddr;
		return cacheCount;
	}
	s_sceneLightCacheView = viewDef;	s_sceneLightCacheFrame = tr.frameCount;	cacheCount = 0;	cacheAddr = 0;	s_sceneRowCount = 0;
	s_sceneFastRowCount = 0;
	s_sceneLightGen++;		// every lightDef's stamp is now stale until the fill below re-includes it
	s_sceneFogCount = 0;
	s_sceneEmitterCount = 0;
	s_sceneAmbStart = s_sceneAmbCount = 0;
	*outAddr = 0;
	s_diSkipDark = s_diSkipSuppressed = s_diSkipCapacity = s_diSkipNoShader = s_diSkipFogBlendAmb = 0;
	s_diSkipEmissiveDrop = 0;
	if ( viewDef == NULL || viewDef->renderWorld == NULL ) {
		return 0;
	}
	if ( s_rtReflLightBuf == 0 ) {
		// CPU-write-only, read by the ray passes every frame: in VRAM where the CPU can still write it (BU_STORAGE_UPLOAD;
		// the user's A/B 2026-10-27: lightgrid.fill 1.46 -> 0.99 ms, the gather and boost a little faster)
		s_rtReflLightBuf  = r->CreateBuffer( rhi::BU_STORAGE_UPLOAD,
			RT_REFL_LIGHT_SLOTS * RT_SCENE_MAX_ROWS * (int)sizeof( RtReflLightGPU ), NULL );
		s_rtReflLightAddr = ( s_rtReflLightBuf != 0 ) ? r->GetBufferDeviceAddress( s_rtReflLightBuf ) : 0;
	}
	if ( s_rtReflLightBuf == 0 || s_rtReflLightAddr == 0 ) {
		return 0;
	}
	const idRenderWorldLocal *rw = viewDef->renderWorld;
	const idVec3 viewOrg = viewDef->renderView.vieworg;
	const float  REACH   = 2048.0f;					// how far off-screen a light's reach may still touch the reflection
	static RtReflLightGPU lights[ RT_REFL_MAX_LIGHTS ];
	static RtReflLightGPU sorted[ RT_SCENE_MAX_ROWS ];
	static float          sortKey[ RT_REFL_MAX_LIGHTS ];
	static int            rowDef[ RT_REFL_MAX_LIGHTS ];		// lights[ k ]'s lightDef index (s_sceneFastDefs)
	int n = 0;
	// Lights that are ALSO in this view carry evaluated shader registers: use them so a flickering /
	// strobing / fading light does the same in the reflection and in its volumetric shaft. Off-view lights
	// have no registers this frame and fall back to their static colour below.
	const int numDefs = rw->lightDefs.Num();
	s_emLiveGen++;											// this call's stamp for the dropped lights' live brightness
	if ( s_sceneLightCoveredGen.Num() < numDefs ) {
		const int first = s_sceneLightCoveredGen.Num();
		s_sceneLightCoveredGen.SetNum( numDefs );
		for ( int k = first; k < numDefs; k++ ) {
			s_sceneLightCoveredGen[ k ] = 0;		// 0 never equals a live generation
		}
	}
	const viewLight_t **viewLightOf = (const viewLight_t **)_alloca( ( numDefs + 1 ) * sizeof( viewLight_t * ) );
	memset( viewLightOf, 0, ( numDefs + 1 ) * sizeof( viewLight_t * ) );
	for ( const viewLight_t *vl = viewDef->viewLights; vl != NULL; vl = vl->next ) {
		if ( vl->lightDef != NULL && vl->lightDef->index >= 0 && vl->lightDef->index < numDefs ) {
			viewLightOf[ vl->lightDef->index ] = vl;
		}
	}
	static RtReflLightGPU fogs[ SCENE_FOG_MAX ];
	int nFog = 0;
	static RtReflLightGPU ambRows[ RT_AMB_MAX_ROWS ];
	int nAmb = 0;
	const int ambMode = r_rtgiAmbient.GetInteger();
	const bool foldAmbient = r_rtgi.GetBool() && ( ambMode == 2 || ambMode == 3 );
	// Two passes: the lights the frontend LIT in this view first - under the ReSTIR DI apply the buffer IS the lit set, and a
	// 256-entry buffer filled in lightDef order from everything within reach was full before some on-screen lights got their
	// turn ("not-in-buffer 6 of 18: capacity 7", 2026-10-12) - then the off-screen ones (reflections, haze) until it is full.
	// the Light Editor's SOLO (RtEmissiveAuthor.cpp): only that placed light - or only that emitter row - lights the scene.
	// Every other light is marked DI-covered and left out, like a deleted one, so the forward pass skips it too.
	int soloLight = -1;
	unsigned long long soloFixture = 0;
	const bool solo = R_EmAuthSolo( rw, &soloLight, &soloFixture );
	sceneGatherCtx_t ctx;
	ctx.viewDef = viewDef; ctx.rw = rw; ctx.viewOrg = viewOrg; ctx.REACH = REACH;
	ctx.solo = solo; ctx.soloLight = soloLight; ctx.foldAmbient = foldAmbient;
	for ( int pass = 0; pass < 2; pass++ ) {
	for ( int i = 0; i < rw->lightDefs.Num(); i++ ) {
		if ( ( viewLightOf[ i ] != NULL ) != ( pass == 0 ) ) { continue; }	// pass 0 = in view, pass 1 = off screen
		if ( n >= RT_REFL_MAX_LIGHTS - SCENE_FOG_MAX ) {
			if ( viewLightOf[ i ] != NULL ) { s_diSkipCapacity++; }		// in view, no room left
			continue;
		}
		const idRenderLightLocal *ld = rw->lightDefs[ i ];
		if ( ld == NULL ) { continue; }
		const idMaterial *ls = ld->lightShader;
		if ( ls != NULL && ls->IsFogLight() ) {
			// rows go AFTER the lights, outside the light count, so RT reflections never see them
			if ( nFog < SCENE_FOG_MAX && RB_RHI_SceneFogRow( ld, viewOrg, REACH, fogs[ nFog ] ) ) { nFog++; }
			continue;
		}
		RtReflLightGPU row;
		float key = 0.0f;
		switch ( RB_RHI_SceneLightRow( ctx, i, ld, viewLightOf[ i ], nAmb >= RT_AMB_MAX_ROWS, row, key ) ) {
		case SCENE_ROW_LIGHT:	lights[ n ] = row; sortKey[ n ] = key; rowDef[ n ] = i; n++; break;
		case SCENE_ROW_AMBIENT:	ambRows[ nAmb++ ] = row; break;
		default:				break;
		}
	}
	}
	int order[ RT_REFL_MAX_LIGHTS ];
	for ( int i = 0; i < n; i++ ) {					// insertion sort of indices by key (n <= 256, mostly a handful)
		int j = i;
		while ( j > 0 && sortKey[ order[ j - 1 ] ] > sortKey[ i ] ) { order[ j ] = order[ j - 1 ]; j--; }
		order[ j ] = i;
	}
	for ( int i = 0; i < n; i++ ) { sorted[ i ] = lights[ order[ i ] ]; }
	for ( int i = 0; i < nFog; i++ ) { sorted[ n + i ] = fogs[ i ]; }		// fog volumes ride behind the lights
	// r_rtFlashBounce: the first DIFORWARD rows (the flashlight, a muzzle flash) in buffer order, so the VPL pass reads them directly
	for ( int i = 0; i < n && s_sceneFastRowCount < RT_FAST_ROWS_MAX; i++ ) {
		if ( ( sorted[ i ].flags & 32u ) != 0u ) {
			s_sceneFastDefs[ s_sceneFastRowCount ] = rowDef[ order[ i ] ];
			s_sceneFastRows[ s_sceneFastRowCount++ ] = i;
		}
	}
	s_sceneFogCount = nFog;
	// E2 v3: the EMITTER rows, behind the fog rows (the fog consumers index [n, n + nFog) and never see them; DI, the
	// grid fill and the bounce iterate every row and skip the fog rows by flag). One row per emissive surface run
	// (tr_main.cpp R_RtEmissiveRows): a DUDE_LIGHT_EMISSIVE light whose "shade" draws a triangle of its run by flux
	// and a point on it by solid angle (rt_emissive.glsl rtEmissiveShadeRow). radius = where the row's irradiance L A / d^2
	// drops below r_rtEmissiveCullIrradiance (every emitter is physical since 2026-11-30: no reach, no boost, no fade) - the
	// grid's importance (lum x radius^2 / d^2) reads it. colour = the row's irradiance proxy at
	// distance radius (mean radiance x intensity x area / radius^2), so the grid ranks it against the placed lights by
	// what it actually delivers. The projection planes (unused by an emitter) carry: projS.w = intensity, projT.xy = the
	// table's device address, projQ.x/y = first triangle / count (bits), projQ.z = the reach-boost knee (0 = off).
	// pad0 = 0: not a lightDef (the gradient pass skips emissive rows outright); pad1 = row index + 1 (debugging).
	// cull.xyz = the row's CENTROID (pos carries its cone axis since 2026-11-03): the light direction and the visibility ray aim at the fixture, the receiver cosine is per area
	// sample (rt_emissive.glsl). The paired placed light lends only its reach and power (2026-10-29: aiming at its authored
	// origin painted its hot spot on the wall behind it and blacked the emitter out wherever that origin was hidden).
	// With emissive mode OFF and r_rtEmissiveBounce on, the rows are BOUNCEONLY: the DI gather skips them (the placed
	// lights keep the direct term), the bounce lights its hits with them. Capped at r_rtEmissiveMaxRows per view by
	// importance at the eye; a row whose reach cannot touch the view (centre farther than reach + REACH) is left out.
	int nEmTotal = 0, nEmCandidates = 0;
	const int nEm = RB_RHI_SceneEmitterRows( rw, viewOrg, solo, soloFixture, RT_SCENE_MAX_ROWS - n - nFog - nAmb,
	                                         sorted + n + nFog, nEmTotal, nEmCandidates );
	RB_RHI_SceneEmissiveModeLog( n, nEm, nEmCandidates, nEmTotal, RT_SCENE_MAX_ROWS - n - nFog );
	// r_rtgiAmbient fold: the ambient rows go LAST, behind the emitter rows (the emitter cap above left them room)
	nAmb = Min( nAmb, RT_SCENE_MAX_ROWS - n - nFog - nEm );
	for ( int k = 0; k < nAmb; k++ ) { sorted[ n + nFog + nEm + k ] = ambRows[ k ]; }
	s_sceneEmitterCount = nEm;
	if ( n + nFog + nEm + nAmb == 0 ) {
		return 0;
	}
	const int slot      = (int)( tr.frameCount % RT_REFL_LIGHT_SLOTS );
	const int slotBytes = RT_SCENE_MAX_ROWS * (int)sizeof( RtReflLightGPU );
	r->UpdateBuffer( s_rtReflLightBuf, slot * slotBytes, ( n + nFog + nEm + nAmb ) * (int)sizeof( RtReflLightGPU ), sorted );
	*outAddr = s_rtReflLightAddr + (unsigned long long)( slot * slotBytes );
	cacheCount = n;	cacheAddr = *outAddr;
	s_sceneRowCount = n + nFog + nEm + nAmb;
	s_sceneAmbStart = n + nFog + nEm;
	s_sceneAmbCount = nAmb;
	s_sceneLightSlotAddr[ slot ]  = *outAddr;
	s_sceneLightSlotFrame[ slot ] = tr.frameCount;
	s_sceneLightSlotCount[ slot ] = n + nFog + nEm + nAmb;	// EVERY row (the gradient's stored rows may be emitter rows)
	s_diLightMapSlotAddr[ slot ]  = 0;
	RB_RHI_SceneLightMapUpload( r, slot, sorted, n, numDefs );
	return n;
}

// E2 v3: every row of the scene-light buffer the last RB_RHI_GatherSceneLights wrote for this view (placed lights + fog
// rows + emitter rows): the count the DI gather, the light-grid fill and the combined bounce iterate. The placed-light
// count the gather RETURNS stays the reflections' / volumetrics' count (they never see an emitter row).
static int RB_RHI_SceneRowCount( void ) { return s_sceneRowCount; }
// r_rtgiAmbient fold: the ambient rows of the current slot for the bounce, packed ( first row << 8 ) | count (count <= 64,
// first < 2^24) and bit-cast into a float uniform; 0 = none. rtgi_bounce.glsl RtgiBounceParms.ambientRows unpacks it.
static float RB_RHI_SceneAmbientRowsBits( void ) {
	const unsigned int bits = ( s_sceneAmbCount > 0 ) ? ( ( (unsigned int)s_sceneAmbStart << 8 ) | (unsigned int)s_sceneAmbCount ) : 0u;
	float f;
	memcpy( &f, &bits, sizeof( f ) );
	return f;
}

/*
===================
RB_RHI_ScreenSpaceReflections

DUDE screen-space reflections (docs/ssr.md, PBR Phase C.2/C.2.1). Called by
RB_RHI_DrawView at the translucent split point: lit opaque geometry, emissive
panels/screens and decals are already down, translucents will draw over the result.
Three stages:
  1. march (ssr.frag) into an offscreen buffer at r_ssrResScale of the view;
  2. optional temporal accumulation (ssr_temporal.frag, r_ssrTemporal) blending
     against the camera-reprojected previous frame — resolves the march grain;
  3. full-resolution additive composite (ssr_composite.frag) applying the
     Fresnel/gloss/intensity weight from the G-buffer, so a low-res march only
     softens the reflected image, never the material response.
Fullscreen primary views only — the depth capture, G-buffer and screen mapping all
assume the whole framebuffer at the origin (same rule as SSAO).
===================
*/
// General 4x4 inverse (column-major float[16], the GL matrix layout in/out). Returns false on a
// singular matrix. RR2 uses it to invert the view matrix (view->world) so the RT reflection shader
// can lift a reconstructed view-space hit back to the world-space TLAS. Standard cofactor expansion.
static bool RB_RHI_InvertMatrix( const float m[16], float invOut[16] ) {
	float inv[16];
	inv[0]  =  m[5]*m[10]*m[15] - m[5]*m[11]*m[14] - m[9]*m[6]*m[15] + m[9]*m[7]*m[14] + m[13]*m[6]*m[11] - m[13]*m[7]*m[10];
	inv[4]  = -m[4]*m[10]*m[15] + m[4]*m[11]*m[14] + m[8]*m[6]*m[15] - m[8]*m[7]*m[14] - m[12]*m[6]*m[11] + m[12]*m[7]*m[10];
	inv[8]  =  m[4]*m[9]*m[15]  - m[4]*m[11]*m[13] - m[8]*m[5]*m[15] + m[8]*m[7]*m[13] + m[12]*m[5]*m[11] - m[12]*m[7]*m[9];
	inv[12] = -m[4]*m[9]*m[14]  + m[4]*m[10]*m[13] + m[8]*m[5]*m[14] - m[8]*m[6]*m[13] - m[12]*m[5]*m[10] + m[12]*m[6]*m[9];
	inv[1]  = -m[1]*m[10]*m[15] + m[1]*m[11]*m[14] + m[9]*m[2]*m[15] - m[9]*m[3]*m[14] - m[13]*m[2]*m[11] + m[13]*m[3]*m[10];
	inv[5]  =  m[0]*m[10]*m[15] - m[0]*m[11]*m[14] - m[8]*m[2]*m[15] + m[8]*m[3]*m[14] + m[12]*m[2]*m[11] - m[12]*m[3]*m[10];
	inv[9]  = -m[0]*m[9]*m[15]  + m[0]*m[11]*m[13] + m[8]*m[1]*m[15] - m[8]*m[3]*m[13] - m[12]*m[1]*m[11] + m[12]*m[3]*m[9];
	inv[13] =  m[0]*m[9]*m[14]  - m[0]*m[10]*m[13] - m[8]*m[1]*m[14] + m[8]*m[2]*m[13] + m[12]*m[1]*m[10] - m[12]*m[2]*m[9];
	inv[2]  =  m[1]*m[6]*m[15]  - m[1]*m[7]*m[14]  - m[5]*m[2]*m[15] + m[5]*m[3]*m[14] + m[13]*m[2]*m[7]  - m[13]*m[3]*m[6];
	inv[6]  = -m[0]*m[6]*m[15]  + m[0]*m[7]*m[14]  + m[4]*m[2]*m[15] - m[4]*m[3]*m[14] - m[12]*m[2]*m[7]  + m[12]*m[3]*m[6];
	inv[10] =  m[0]*m[5]*m[15]  - m[0]*m[7]*m[13]  - m[4]*m[1]*m[15] + m[4]*m[3]*m[13] + m[12]*m[1]*m[7]  - m[12]*m[3]*m[5];
	inv[14] = -m[0]*m[5]*m[14]  + m[0]*m[6]*m[13]  + m[4]*m[1]*m[14] - m[4]*m[2]*m[13] - m[12]*m[1]*m[6]  + m[12]*m[2]*m[5];
	inv[3]  = -m[1]*m[6]*m[11]  + m[1]*m[7]*m[10]  + m[5]*m[2]*m[11] - m[5]*m[3]*m[10] - m[9]*m[2]*m[7]   + m[9]*m[3]*m[6];
	inv[7]  =  m[0]*m[6]*m[11]  - m[0]*m[7]*m[10]  - m[4]*m[2]*m[11] + m[4]*m[3]*m[10] + m[8]*m[2]*m[7]   - m[8]*m[3]*m[6];
	inv[11] = -m[0]*m[5]*m[11]  + m[0]*m[7]*m[9]   + m[4]*m[1]*m[11] - m[4]*m[3]*m[9]  - m[8]*m[1]*m[7]   + m[8]*m[3]*m[5];
	inv[15] =  m[0]*m[5]*m[10]  - m[0]*m[6]*m[9]   - m[4]*m[1]*m[10] + m[4]*m[2]*m[9]  + m[8]*m[1]*m[6]   - m[8]*m[2]*m[5];
	float det = m[0]*inv[0] + m[1]*inv[4] + m[2]*inv[8] + m[3]*inv[12];
	if ( det == 0.0f ) {
		return false;
	}
	det = 1.0f / det;
	for ( int i = 0; i < 16; i++ ) {
		invOut[i] = inv[i] * det;
	}
	return true;
}

// Radical-inverse Halton sample in [0,1). RR6c uses Halton(2,3) as the per-frame sub-texel jitter for
// the RT-reflection temporal upscale — a low-discrepancy 2D walk covers the sample grid evenly over a
// short cycle (the same family the R1 FSR jitter uses).
static float RB_RHI_Halton( int index, int base ) {
	float f = 1.0f, r = 0.0f;
	while ( index > 0 ) {
		f /= (float)base;
		r += f * (float)( index % base );
		index /= base;
	}
	return r;
}

// What every stage of RB_RHI_ScreenSpaceReflections shares (the structural pass split the pass by stage).
struct ssrCtx_t {
	rhi::RHI *			r;
	const viewDef_t *	viewDef;
	bool				vkMode;
	int					fullW, fullH;		// the view
	int					ssrW, ssrH;			// the march / trace resolution (an integer divisor of the view)
	int					uploadW, uploadH;	// the depth capture
	float				invP00, invP11;		// the projection's inverse scale (view-space reconstruction)
	float				viewYSign;			// +1 GL (bottom-up) / -1 VK (top-down FB)
	rhi::ImageHandle	matImg;				// rough/metal as the decals left it
};

// SSR stage 0 (RB_RHI_ScreenSpaceReflections): the Hi-Z min-Z pyramid at the march resolution, or its reclaim when
// r_ssrHiZ is off. Returns whether the march may leap through it; ssrHiZLod = the leap level.
static bool RB_RHI_SsrHiZBuild( const ssrCtx_t &c, int &ssrHiZLod ) {
	rhi::RHI *r = c.r;
	const int fullW = c.fullW;
	const int fullH = c.fullH;
	const int ssrW = c.ssrW;
	const int ssrH = c.ssrH;
	const int uploadW = c.uploadW;
	const int uploadH = c.uploadH;
	// ---- Hi-Z (r_ssrHiZ, docs/ssao-perf-optimization.md): build a min-Z (nearest-surface)
	// linear-depth pyramid at the SSR march resolution so the march can leap provably-empty
	// span (see ssr.frag hiZMin). Mirrors the SSAO depth-mip build with a MIN downsample.
	// Done BEFORE the scene snapshot below so the pyramid passes' unit-0 binds are then
	// re-established as _currentRender by CopyFramebuffer (the GL march samples it on unit 0). ----
	bool doSsrHiZ  = false;
	ssrHiZLod = 0;
	if ( r_ssrHiZ.GetBool() ) {
		if ( RB_RHI_EnsureSsrDepthMin( r, ssrW, ssrH ) ) {
			rhi::ShaderHandle minProg  = r->LoadShader( "ssr_depthmin" );	// linearize into level 0
			rhi::ShaderHandle downProg = r->LoadShader( "ssr_depthdown" );	// min-downsample the chain
			doSsrHiZ = ( minProg != 0 && downProg != 0 && rhiSsrDepthMinLevels >= 2 );
			if ( doSsrHiZ ) {
				rhi::RenderParams pyr;
				memset( &pyr, 0, sizeof( pyr ) );
				RB_RHI_IdentityMvp( pyr.mvpMatrix );
				pyr.depthTexRecip[0] = ( (float)fullW / ssrW ) / uploadW;	// SSR frag -> depth tc
				rhi::FillDepthParms( pyr, backEnd.viewDef ? backEnd.viewDef->projectionMatrix : NULL );	// this view's depth -> view z pair (cinematics cram the near plane)
				pyr.depthTexRecip[1] = ( (float)fullH / ssrH ) / uploadH;
				// level 0: linearize _currentDepth into the min-Z target
				r->BeginTargetPass( rhiSsrDepthMinRT, NULL );
				RB_RHI_BindUnit( 0, globalImages->currentDepthImage );
				RB_RHI_DrawFullscreen( r, minProg, pyr, 0 );
				r->EndPass();
				// levels 1..N-1: MIN (nearest) downsample from the previous level. localParam0.x
				// = the source mip level (VK binds a single-level view -> 0; GL binds the whole
				// texture -> the real level for texelFetch), exactly like ssao_depthdown.
				const bool vkBackend = ( rhi::GetActiveBackendType() == rhi::BT_VULKAN );
				for ( int L = 1; L < rhiSsrDepthMinLevels; L++ ) {
					rhi::RenderParams dp = pyr;
					dp.localParam0[0] = vkBackend ? 0.0f : (float)( L - 1 );
					rhi::ImageHandle src = r->GetRenderTargetMipImage( rhiSsrDepthMinRT, L - 1 );
					r->BeginTargetMipPass( rhiSsrDepthMinRT, L, NULL );
					RB_RHI_DrawFullscreen( r, downProg, dp, src );
					r->EndPass();
				}
				backEnd.glState.tmu[0].current2DMap = -1;	// direct binds bypassed the tmu cache
				ssrHiZLod = idMath::ClampInt( 1, rhiSsrDepthMinLevels - 1, r_ssrHiZLevel.GetInteger() );
			}
		}
	} else if ( rhiSsrDepthMinRT ) {
		// toggled off: reclaim the target so it isn't left resident (mirrors SSAO)
		r->DestroyRenderTarget( rhiSsrDepthMinRT );
		rhiSsrDepthMinRT = 0;
		rhiSsrDepthMinW = rhiSsrDepthMinH = rhiSsrDepthMinLevels = 0;
	}
	return doSsrHiZ;
}

// SSR stage 1 (RB_RHI_ScreenSpaceReflections): snapshot the lit scene and march the reflection into rhiSsrRT. parms
// carries the march's uniforms out for the temporal stage.
static void RB_RHI_SsrMarch( const ssrCtx_t &c, rhi::ShaderHandle marchProg, bool doSsrHiZ, int ssrHiZLod, rhi::RenderParams &parms ) {
	rhi::RHI *r = c.r;
	const viewDef_t *viewDef = c.viewDef;
	const bool vkMode = c.vkMode;
	const int fullW = c.fullW;
	const int fullH = c.fullH;
	const int ssrW = c.ssrW;
	const int ssrH = c.ssrH;
	const int uploadW = c.uploadW;
	const int uploadH = c.uploadH;
	const float invP00 = c.invP00;
	const float invP11 = c.invP11;
	const float viewYSign = c.viewYSign;
	const rhi::ImageHandle matImg = c.matImg;
	// snapshot the lit opaque scene; on GL CopyFramebuffer leaves _currentRender bound
	// on the active unit — exactly where ssr.frag samples it (unit 0), and re-establishes it
	// after the Hi-Z build above bound depth there. On VK the copy routes through the RHI
	// capture path and unit 0 is recorded via rhiVkUnits below, so skip the raw
	// gl3ActiveTexture (a NULL qgl pointer on the Vulkan backend).
	if ( !vkMode ) {
		rhi::gl3ActiveTexture( GL_TEXTURE0 );
		backEnd.glState.currenttmu = 0;
	}
	globalImages->currentRenderImage->CopyFramebuffer( viewDef->viewport.x1,
		viewDef->viewport.y1, fullW, fullH, true );

	// ---- stage 1: march into the offscreen buffer (cleared to 0 = miss) ----
	memset( &parms, 0, sizeof( parms ) );
	RB_RHI_IdentityMvp( parms.mvpMatrix );
	// the real view->clip matrix projects march points back to screen; the inverse
	// factors reconstruct view-space positions (same recipe as ssao.frag)
	memcpy( parms.projectionMatrix, viewDef->projectionMatrix, sizeof( parms.projectionMatrix ) );
	parms.localParam0[0] = invP00;
	parms.localParam0[1] = invP11;
	parms.localParam0[2] = idMath::ClampFloat( 64.0f, 8192.0f, r_ssrMaxDistance.GetFloat() );
	parms.localParam0[3] = idMath::ClampFloat( 1.0f, 256.0f, r_ssrThickness.GetFloat() );
	parms.localParam1[0] = (float)idMath::ClampInt( 4, 64, r_ssrSteps.GetInteger() );
	parms.localParam1[2] = idMath::ClampFloat( 0.02f, 1.0f, r_ssrMaxRoughness.GetFloat() );
	parms.screenCorrection[0] = 1.0f / ssrW;
	parms.screenCorrection[1] = 1.0f / ssrH;
	const int potW = globalImages->currentRenderImage->uploadWidth;
	const int potH = globalImages->currentRenderImage->uploadHeight;
	parms.screenCorrection[2] = potW > 0 ? (float)fullW / potW : 1.0f;
	parms.screenCorrection[3] = potH > 0 ? (float)fullH / potH : 1.0f;
	parms.depthTexRecip[0] = ( (float)fullW / ssrW ) / uploadW;		// gl_FragCoord (SSR) -> depth tc
	rhi::FillDepthParms( parms, backEnd.viewDef ? backEnd.viewDef->projectionMatrix : NULL );	// this view's depth -> view z pair (cinematics cram the near plane)
	parms.depthTexRecip[1] = ( (float)fullH / ssrH ) / uploadH;
	// per-frame jitter rotation so temporal accumulation averages different march
	// offsets (golden-ratio walk, same scheme as SSAO); 0 keeps the static dither
	if ( r_ssrTemporal.GetBool() ) {
		rhiSsrJitterPhase += 0.61803399f;
		rhiSsrJitterPhase -= (float)(int)rhiSsrJitterPhase;
		parms.windowCoord[1] = rhiSsrJitterPhase;
	}
	// view-Y sign (u_windowCoord.z): +1 on GL (gl_FragCoord.y bottom-up, agrees with
	// view +Y and the bottom-up _currentRender capture), -1 on Vulkan (top-down
	// framebuffer). Flips the reconstructed view-space Y and the project-to-screen /
	// capture-sample rows so the march matches the G-buffer normals (same idea as
	// ssao.frag's u_windowCoord.z). Inert at +1 on GL.
	parms.windowCoord[2] = viewYSign;		// viewYSign hoisted above the #4a guard
	// Hi-Z leap LOD for ssr.frag (u_localParam1.w); 0 = feature off -> exact full-res march
	parms.localParam1[3] = (float)ssrHiZLod;

	rhi::ClearArgs clear;
	memset( &clear, 0, sizeof( clear ) );
	clear.color = true;		// rgba 0 = miss everywhere the march discards

	r->BeginTargetPass( rhiSsrRT, &clear );
	// unit 0 = _currentRender; unit 1 = depth; units 2/3 = the G-buffer attachments.
	// GL: the copy above left _currentRender bound on unit 0, units 2/3 raw-bind (tmu
	// cache entries invalidated below). VK: record all four into rhiVkUnits so
	// RB_RHI_DrawFullscreen carries them via DrawArgs.
	if ( vkMode ) {
		RB_RHI_BindRTImage( r, 0, globalImages->currentRenderImage->rhiHandle );
	}
	RB_RHI_BindUnit( 1, globalImages->currentDepthImage );
	if ( vkMode ) {
		RB_RHI_BindRTUnit( r, 2, rhiNormalResultRT );
		RB_RHI_BindRTImage( r, 3, matImg );
	} else {
		rhi::gl3ActiveTexture( GL_TEXTURE0 + 2 );
		qglBindTexture( GL_TEXTURE_2D, (GLuint)r->GetRenderTargetImage( rhiNormalResultRT ) );
		rhi::gl3ActiveTexture( GL_TEXTURE0 + 3 );
		qglBindTexture( GL_TEXTURE_2D, (GLuint)matImg );
		rhi::gl3ActiveTexture( GL_TEXTURE0 );
		backEnd.glState.currenttmu = 0;
		backEnd.glState.tmu[2].current2DMap = -1;
		backEnd.glState.tmu[3].current2DMap = -1;
	}
	// Hi-Z min-Z pyramid on unit 4 for the march's leap test. When off, bind _currentDepth
	// as an unused dummy so the descriptor slot stays valid on VK (ssr.frag routes to the
	// exact march via u_localParam1.w = 0 and never samples it). Mirrors the SSAO unit-2 idiom.
	if ( doSsrHiZ ) {
		RB_RHI_BindRTUnit( r, 4, rhiSsrDepthMinRT );
	} else {
		RB_RHI_BindUnit( 4, globalImages->currentDepthImage );
	}
	RB_RHI_DrawFullscreen( r, marchProg, parms, 0 );
	r->EndPass();
}

// SSR stage 2 (RB_RHI_ScreenSpaceReflections): temporal accumulation of the march into the history ring; resultRT =
// the target the later stages read (the written history slot, or the raw march when temporal is off).
static void RB_RHI_SsrTemporal( const ssrCtx_t &c, const rhi::RenderParams &parms, rhi::RenderTargetHandle &resultRT ) {
	rhi::RHI *r = c.r;
	const viewDef_t *viewDef = c.viewDef;
	const bool vkMode = c.vkMode;
	const int ssrW = c.ssrW;
	const int ssrH = c.ssrH;
	resultRT = rhiSsrRT;

	// ---- stage 2: temporal accumulation (docs/ssr.md; mirrors the SSAO history) ----
	if ( r_ssrTemporal.GetBool() && RB_RHI_EnsureSsrHistory( r, ssrW, ssrH ) ) {
		rhi::ShaderHandle tempProg = r->LoadShader( "ssr_temporal" );
		if ( tempProg ) {
			// reproject last frame's reflection by camera motion; the shared camera state
			// (docs/fsr-temporal-pipeline.md A1) advances prev<-cur once per rendered frame
			float reproj[16];
			bool prevUsable;
			const bool haveInv = RB_RHI_TemporalReproj( viewDef, reproj, &prevUsable );
			const bool historyUsable = rhiSsrHistValid && prevUsable && haveInv;

			const int writeIdx = rhiSsrHistIdx;
			const int readIdx  = 1 - rhiSsrHistIdx;

			rhi::RenderParams tempParms = parms;
			if ( haveInv ) {
				memcpy( tempParms.modelViewMatrix, reproj, sizeof( reproj ) );
			}
			tempParms.localParam0[2] = idMath::ClampFloat( 0.0f, 0.97f, r_ssrTemporalFeedback.GetFloat() );
			tempParms.localParam0[3] = historyUsable ? 1.0f : 0.0f;
			tempParms.localParam1[1] = 1.0f;		// history == march resolution: clip taps one texel apart
			tempParms.localParam1[2] = tempParms.localParam1[3] = 0.0f;	// no sample-grid jitter to undo

			// R1/A2 consumption: reproject the reflection history by the per-object velocity buffer
			// when it exists (r_motionVectors, VK) so moving objects stop dragging a reflection
			// ghost. Falls back to the camera-only matrix reproj (localParam1.x = 0).
			rhi::ImageHandle velImg = ( rhiNormalVelThisView && rhiNormalReadyThisView )
				? r->GetRenderTargetImage3( rhiNormalResultRT ) : 0;
			tempParms.localParam1[0] = velImg ? 1.0f : 0.0f;

			// unit 0 = current march (via DrawFullscreen), unit 1 = history read slot,
			// unit 2 = depth, unit 3 = velocity (R1/A2)
			r->BeginTargetPass( rhiSsrHistRT[writeIdx], NULL );
			RB_RHI_BindUnit( 2, globalImages->currentDepthImage );
			if ( vkMode ) {
				// First frame after (re)alloc the read slot was never rendered, so its
				// real layout is still UNDEFINED (the color target's tracker claims
				// SHADER_READ_ONLY only after a write). The shader early-outs on
				// historyUsable=0, but u_history is a statically-used sampler that VK
				// validates regardless — bind the just-marched result (a written,
				// SHADER_READ_ONLY target) until a real history slot exists.
				rhi::RenderTargetHandle histRT = historyUsable ? rhiSsrHistRT[readIdx] : rhiSsrRT;
				RB_RHI_BindRTUnit( r, 1, histRT );			// history read (VK rhiVkUnits[1])
			} else {
				rhi::gl3ActiveTexture( GL_TEXTURE0 + 1 );
				qglBindTexture( GL_TEXTURE_2D, (GLuint)r->GetRenderTargetImage( rhiSsrHistRT[readIdx] ) );
				rhi::gl3ActiveTexture( GL_TEXTURE0 );
				backEnd.glState.currenttmu = 0;
				backEnd.glState.tmu[1].current2DMap = -1;	// direct bind bypassed the tmu cache
			}
			// unit 3 = velocity MRT, or a dummy (u_velocity is a statically-used sampler VK validates)
			if ( velImg ) { RB_RHI_BindRTImage( r, 3, velImg ); }
			else          { RB_RHI_BindUnit( 3, globalImages->currentDepthImage ); }
			RB_RHI_DrawFullscreen( r, tempProg, tempParms, r->GetRenderTargetImage( rhiSsrRT ) );
			r->EndPass();

			resultRT = rhiSsrHistRT[writeIdx];
			rhiSsrHistIdx = readIdx;
			RB_RHI_TemporalStageCur( viewDef );
			rhiSsrHistValid  = true;
		}
	} else {
		// temporal off (or history alloc failed): drop any stale history so a later
		// re-enable starts clean instead of blending garbage
		rhiSsrHistValid = false;
	}
}

// SSR stage 2.5 (RB_RHI_ScreenSpaceReflections): the glossy colour pyramid of the result, or its reclaim; glossySrcRT /
// glossyMaxLod = what the composite samples and how deep it may go by roughness (0 = sharp).
static void RB_RHI_SsrGlossyPyramid( const ssrCtx_t &c, rhi::RenderTargetHandle resultRT, rhi::RenderTargetHandle &glossySrcRT, float &glossyMaxLod ) {
	rhi::RHI *r = c.r;
	const bool vkMode = c.vkMode;
	const int ssrW = c.ssrW;
	const int ssrH = c.ssrH;
	// ---- stage 2.5: glossy reflection pyramid (r_ssrGlossy, docs/ssr.md) ----
	// Build a colour mip pyramid of the reflection result so the composite can read it at a
	// roughness-proportional LOD (rough surfaces blur, sharp stay sharp). The sharp path is
	// left exactly as before: glossySrcRT stays the single-level resultRT and glossyMaxLod 0
	// tells ssr_composite.frag to sample level 0 with plain texture().
	glossySrcRT = resultRT;
	glossyMaxLod = 0.0f;
	if ( r_ssrGlossy.GetBool() && RB_RHI_EnsureSsrColorMip( r, ssrW, ssrH ) ) {
		rhi::ShaderHandle downProg = r->LoadShader( "ssr_colordown" );
		if ( downProg && rhiSsrColorMipLevels >= 2 ) {
			rhi::RenderParams cp;
			memset( &cp, 0, sizeof( cp ) );
			RB_RHI_IdentityMvp( cp.mvpMatrix );
			// level 0: 1:1 copy of the reflection result into the pyramid base (mode 0).
			// Level 0 uses BeginTargetPass (its framebuffer is the base colorFb) — NOT
			// BeginTargetMipPass, which only creates per-level framebuffers for L>=1 and
			// rejects level 0 (a no-op that would leave the base black). Mirrors the Hi-Z
			// build, whose level-0 linearize also uses BeginTargetPass.
			cp.localParam0[0] = 0.0f;	// single-level source -> level 0
			cp.localParam0[1] = 0.0f;	// mode 0 = copy
			r->BeginTargetPass( rhiSsrColorMipRT, NULL );
			RB_RHI_DrawFullscreen( r, downProg, cp, r->GetRenderTargetImage( resultRT ) );
			r->EndPass();
			// levels 1..N: 2x2 box average of the previous level (mode 1). localParam0.x =
			// source level (VK binds a single-level view -> 0; GL binds the whole texture).
			const bool vkBackend = ( rhi::GetActiveBackendType() == rhi::BT_VULKAN );
			for ( int L = 1; L < rhiSsrColorMipLevels; L++ ) {
				rhi::RenderParams dp = cp;
				dp.localParam0[0] = vkBackend ? 0.0f : (float)( L - 1 );
				dp.localParam0[1] = 1.0f;	// mode 1 = downsample
				rhi::ImageHandle src = r->GetRenderTargetMipImage( rhiSsrColorMipRT, L - 1 );
				r->BeginTargetMipPass( rhiSsrColorMipRT, L, NULL );
				RB_RHI_DrawFullscreen( r, downProg, dp, src );
				r->EndPass();
			}
			if ( !vkMode ) {
				backEnd.glState.tmu[0].current2DMap = -1;	// direct binds bypassed the tmu cache
			}
			glossySrcRT  = rhiSsrColorMipRT;
			// max LOD the composite may reach at the roughness cutoff, scaled by r_ssrGlossyScale
			glossyMaxLod = (float)( rhiSsrColorMipLevels - 1 )
			             * idMath::ClampFloat( 0.0f, 1.0f, r_ssrGlossyScale.GetFloat() );
		}
	} else if ( rhiSsrColorMipRT && !r_ssrGlossy.GetBool() ) {
		// toggled off: reclaim the pyramid so it isn't left resident (mirrors the Hi-Z reclaim)
		r->DestroyRenderTarget( rhiSsrColorMipRT );
		rhiSsrColorMipRT = 0;
		rhiSsrColorMipW = rhiSsrColorMipH = rhiSsrColorMipLevels = 0;
	}
}

// SSR stage 3 (RB_RHI_ScreenSpaceReflections): the full-res additive composite of the reflection over the lit scene.
static void RB_RHI_SsrComposite( const ssrCtx_t &c, rhi::ShaderHandle compProg, rhi::RenderTargetHandle glossySrcRT, float glossyMaxLod ) {
	rhi::RHI *r = c.r;
	const viewDef_t *viewDef = c.viewDef;
	const bool vkMode = c.vkMode;
	const int fullW = c.fullW;
	const int fullH = c.fullH;
	const int uploadW = c.uploadW;
	const int uploadH = c.uploadH;
	const float invP00 = c.invP00;
	const float invP11 = c.invP11;
	const float viewYSign = c.viewYSign;
	const rhi::ImageHandle matImg = c.matImg;
	// ---- stage 3: full-res additive composite over the lit scene (inside the #4a !rtWillRender guard) ----
	rhi::RenderParams compParms;
	memset( &compParms, 0, sizeof( compParms ) );
	RB_RHI_IdentityMvp( compParms.mvpMatrix );
	compParms.localParam0[0] = invP00;
	compParms.localParam0[1] = invP11;
	compParms.localParam0[2] = idMath::ClampFloat( 0.05f, 0.95f, r_ssrRoughnessFade.GetFloat() );	// roughness fade start
	compParms.localParam0[3] = idMath::ClampFloat( 0.0f, 64.0f, r_ssrFireflyClamp.GetFloat() );	// reflected-radiance cap (fireflies)
	compParms.localParam1[1] = r_ssrIntensity.GetFloat();
	compParms.localParam1[2] = idMath::ClampFloat( 0.02f, 1.0f, r_ssrMaxRoughness.GetFloat() );
	compParms.localParam1[3] = glossyMaxLod;	// r_ssrGlossy: >0 = sample the pyramid by roughness; 0 = sharp
	// RR14 specular occlusion strength (localParam1.x): 0 when no AO ran this view so ssr_composite is a no-op
	compParms.localParam1[0] = ( rhiSsaoAppliedThisView ? idMath::ClampFloat( 0.0f, 1.0f, r_specOcclusion.GetFloat() ) : 0.0f );
	compParms.screenCorrection[0] = 1.0f / fullW;
	compParms.screenCorrection[1] = 1.0f / fullH;
	compParms.depthTexRecip[0] = 1.0f / uploadW;
	rhi::FillDepthParms( compParms, backEnd.viewDef ? backEnd.viewDef->projectionMatrix : NULL );	// this view's depth -> view z pair (cinematics cram the near plane)
	compParms.depthTexRecip[1] = 1.0f / uploadH;
	compParms.windowCoord[2] = viewYSign;		// view-Y sign for the NdotV reconstruction (VK)

	// EndPass restored the view scissor; keep the CPU cache in step, and cover the
	// whole view in case the last surface left a crop before the target passes
	r->SetScissor( tr.viewportOffset[0] + viewDef->viewport.x1,
	               tr.viewportOffset[1] + viewDef->viewport.y1, fullW, fullH );
	backEnd.currentScissor = viewDef->scissor;

	// unit 0 = SSR result (via DrawFullscreen, a color target -> VK cancels the scene
	// flip), unit 1 = depth, units 2/3 = G-buffer
	RB_RHI_BindUnit( 1, globalImages->currentDepthImage );
	if ( vkMode ) {
		RB_RHI_BindRTUnit( r, 2, rhiNormalResultRT );
		RB_RHI_BindRTImage( r, 3, matImg );
	} else {
		rhi::gl3ActiveTexture( GL_TEXTURE0 + 2 );
		qglBindTexture( GL_TEXTURE_2D, (GLuint)r->GetRenderTargetImage( rhiNormalResultRT ) );
		rhi::gl3ActiveTexture( GL_TEXTURE0 + 3 );
		qglBindTexture( GL_TEXTURE_2D, (GLuint)matImg );
		rhi::gl3ActiveTexture( GL_TEXTURE0 );
		backEnd.glState.currenttmu = 0;
		backEnd.glState.tmu[2].current2DMap = -1;
		backEnd.glState.tmu[3].current2DMap = -1;
	}
	// RR14: AO buffer on unit 4 for specular occlusion. When AO ran this view bind it (roughness-aware
	// dim in ssr_composite.frag); otherwise bind white so ao = 1 leaves the reflection unchanged.
	if ( rhiSsaoAppliedThisView ) {
		RB_RHI_BindRTUnit( r, 4, rhiSsaoResultRT );
	} else {
		RB_RHI_BindUnit( 4, globalImages->whiteImage );
	}
	RB_RHI_DrawFullscreen( r, compProg, compParms, r->GetRenderTargetImage( glossySrcRT ),
	                       GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE );
}

// RR2/RR6/RR7: RT reflections on monsters + world (docs/rtx-reflections.md), the arm that REPLACES the SSR composite
// (RB_RHI_ScreenSpaceReflections): the trace + hit shading into the RT target, the temporal accumulation + upscale to
// full res, and the additive composite. Preconditions were front-loaded by the caller (rtWillRender).
static void RB_RHI_RtReflections( const ssrCtx_t &c, rhi::ShaderHandle rtProg, rhi::ShaderHandle copyProg, const float invView[16],
                                  unsigned long long tlasAddr, unsigned long long geoAddr ) {
	rhi::RHI *r = c.r;
	const viewDef_t *viewDef = c.viewDef;
	const int fullW = c.fullW;
	const int fullH = c.fullH;
	const int ssrW = c.ssrW;
	const int ssrH = c.ssrH;
	const int uploadW = c.uploadW;
	const int uploadH = c.uploadH;
	const float invP00 = c.invP00;
	const float invP11 = c.invP11;
	const float viewYSign = c.viewYSign;
	const rhi::ImageHandle matImg = c.matImg;
	// item 6: the _currentRender snapshot #4a kept here (a safety net for downstream refraction /
	// heat-haze, which sample _currentRender) is dropped — no pass in this function reads it under RT,
	// and those materials re-capture _currentRender on demand. Saves the full-res blit. If a heat-haze /
	// refraction surface ever reads a stale through-glass scene under RT, restore the CopyFramebuffer.
	{
		// RR6c per-frame sub-texel jitter for the temporal UPSCALE (Halton(2,3), in RT-target texels,
		// scaled by r_rtReflJitter). Shifting the low-res sample grid each frame moves the fractional-
		// upscale beat (the "striped" reflection at e.g. 3/4 res) to a different phase every frame, so the
		// full-res history averages it out. Only meaningful WITH temporal accumulation, so zero when off.
		const bool rtTemporal = r_rtReflTemporal.GetBool();
		float jitterX = 0.0f, jitterY = 0.0f;
		if ( rtTemporal ) {
			const int   jidx   = ( tr.frameCount & 15 ) + 1;			// 16-frame Halton cycle (avoid index 0)
			const float jscale = idMath::ClampFloat( 0.0f, 4.0f, r_rtReflJitter.GetFloat() );
			jitterX = ( RB_RHI_Halton( jidx, 2 ) - 0.5f ) * jscale;		// ±0.5 texel at scale 1
			jitterY = ( RB_RHI_Halton( jidx, 3 ) - 0.5f ) * jscale;
		}

		rhi::RenderParams rp;
		memset( &rp, 0, sizeof( rp ) );
		RB_RHI_IdentityMvp( rp.mvpMatrix );
		memcpy( rp.modelViewMatrix, invView, sizeof( rp.modelViewMatrix ) );	// u_modelViewMatrix = view->world (invView is a parameter here: size by the destination)
		rp.localParam0[0] = invP00;
		rp.localParam0[1] = invP11;
		rp.localParam0[2] = idMath::ClampFloat( 0.05f, 0.95f, r_ssrRoughnessFade.GetFloat() );	// roughness fade start
		rp.localParam1[1] = r_ssrIntensity.GetFloat();				// reflection strength (shared with SSR)
		rp.localParam1[2] = idMath::ClampFloat( 0.02f, 1.0f, r_ssrMaxRoughness.GetFloat() );
		// RR6c sample-grid jitter (windowCoord.xy, in RT-target texels): ssr_rt offsets its whole
		// reconstruction by this, shifting the low-res grid so the fractional-upscale beat averages out
		// across the full-res history (see ssr_rt.frag).
		rp.windowCoord[0] = jitterX;
		rp.windowCoord[1] = jitterY;
		// RR6: the ssr_rt TRACE runs at the SSR march resolution (cheap ray-query; shares SSR's grain and
		// scales with r_ssrResScale). RR6c then temporally upscales the result to full res, so the
		// composite reads a full-res history — no bilinear upscale of the fractional-res buffer (the beat).
		rp.screenCorrection[0] = 1.0f / ssrW;
		rp.screenCorrection[1] = 1.0f / ssrH;
		rp.depthTexRecip[0] = ( (float)fullW / ssrW ) / uploadW;
		rhi::FillDepthParms( rp, backEnd.viewDef ? backEnd.viewDef->projectionMatrix : NULL );	// this view's depth -> view z pair (cinematics cram the near plane)
		rp.depthTexRecip[1] = ( (float)fullH / ssrH ) / uploadH;
		rp.windowCoord[2] = viewYSign;
		// TLAS + geo-table device addresses, bit-cast into the float slots (floatBitsToUint in the shader)
		memcpy( &rp.rtParms[0], &tlasAddr, sizeof( tlasAddr ) );		// rtParms.x/y = TLAS
		memcpy( &rp.rtParms[2], &geoAddr,  sizeof( geoAddr ) );		// rtParms.z/w = geo table
		// RR16: gather the scene's real lights into the ring buffer; ssr_rt loops them to light the hit
		// (so an off-screen-reflected surface is lit correctly, not by a fixed key light). color = (light-
		// buffer device addr lo/hi bit-cast, count, ambient); diffuseModifier = (RR16f emissive glow scale,
		// light brightness scale, RR16c frustum gate, real-lights enable). The r_rtReflRealLights 0 key light
		// is a fixed dir hardcoded in-shader.
		unsigned long long rtLightAddr = 0;
		const int rtNumLights = r_rtReflRealLights.GetBool() ? RB_RHI_GatherSceneLights( r, viewDef, &rtLightAddr ) : 0;
		memcpy( &rp.color[0], &rtLightAddr, sizeof( rtLightAddr ) );	// color.xy = light-buffer device address
		rp.color[2] = (float)rtNumLights;
		rp.color[3] = 0.28f;										// ambient term
		rp.diffuseModifier[0] = idMath::ClampFloat( 0.0f, 16.0f, r_rtReflEmissive.GetFloat() );	// RR16f: self-illumination glow scale
		rp.diffuseModifier[1] = idMath::ClampFloat( 0.0f, 8.0f, r_rtReflLightScale.GetFloat() );	// RR16: real-light diffuse brightness scale
		rp.diffuseModifier[2] = r_rtReflLightFrustum.GetBool() ? 1.0f : 0.0f;	// RR16c: confine each light to its projection frustum
		rp.diffuseModifier[3] = ( rtNumLights > 0 ) ? 1.0f : 0.0f;	// real-lights enable (else the fixed key-light fallback)
		rp.localParam1[3] = idMath::ClampFloat( 0.0f, 1.0f, r_rtReflBump.GetFloat() );	// RR10: bump-normal warp amount
		rp.localParam1[0] = ( rhiSsaoAppliedThisView ? idMath::ClampFloat( 0.0f, 1.0f, r_specOcclusion.GetFloat() ) : 0.0f );	// RR14 specular occlusion strength (0 when no AO this view)

		// RR12 lit-scene reuse RETIRED 2026-09-23: RT now shades every reflective pixel at the hit (real
		// lights + per-pixel diffuse + emissive) with ONE consistent model, so there is no on-screen reuse
		// to feed, no reuse<->shade seam, and no dependency on a sampleable scene buffer. localParam0.w /
		// windowCoord.w (the old reuse-enable + reused-HDR firefly clamp) stay 0 from the memset; ssr_rt
		// no longer reads them.

		// ---- Pass A: trace + shade into the dedicated RT target (replace; cleared to 0 = no
		// contribution). unit 0 is an unused-but-bound dummy (reuse retired): bind the normal G-buffer so
		// the fixed VK_TEX_BINDINGS slot holds a valid image. 1 = depth, 2/3 = G-buffer, 4 = AO (RR14).
		rhi::ClearArgs rtClear;
		memset( &rtClear, 0, sizeof( rtClear ) );
		rtClear.color = true;
		r->GpuScopeBegin( "rtrefl.trace" );		// RT reflection ray trace + hit shading (ssrRes)
		r->BeginTargetPass( rhiRtReflRT, &rtClear );
		RB_RHI_BindUnit( 1, globalImages->currentDepthImage );
		RB_RHI_BindRTUnit( r, 2, rhiNormalResultRT );
		RB_RHI_BindRTImage( r, 3, matImg );
		// RR14: AO buffer on unit 4 for specular occlusion (VK-only RT path; white dummy when no AO ran)
		if ( rhiSsaoAppliedThisView ) {
			RB_RHI_BindRTUnit( r, 4, rhiSsaoResultRT );
		} else {
			RB_RHI_BindUnit( 4, globalImages->whiteImage );
		}
		RB_RHI_DrawFullscreen( r, rtProg, rp, r->GetRenderTargetImage( rhiNormalResultRT ) );
		r->EndPass();
		r->GpuScopeEnd();

		rhi::RenderTargetHandle rtResultRT = rhiRtReflRT;
		int rtResW = ssrW, rtResH = ssrH;		// resolution of rtResultRT (ssrRes until the upscale runs)

		// ---- Pass B: temporal accumulation + UPSCALE (r_rtReflTemporal) — the SAME ssr_temporal
		// machinery as SSR stage 2, but the history is FULL res: the ssrRes trace (unit 0) is bilinear-
		// upsampled into a reprojected full-res history, and the per-frame sample-grid jitter makes the
		// accumulation both resolve the firefly grid AND average away the fractional-upscale beat.
		if ( rtTemporal && RB_RHI_EnsureRtReflHistory( r, fullW, fullH ) ) {
			rhi::ShaderHandle tempProg = r->LoadShader( "ssr_temporal" );
			if ( tempProg ) {
				// reproject last frame by camera motion; RB_RHI_TemporalReproj advances prev<-staged
				// only for the first temporal consumer of a frame, so calling it after SSR/SSAO
				// already did just rebuilds this frame's reproj against the same prev (correct).
				float reproj[16];
				bool prevUsable;
				const bool haveInv = RB_RHI_TemporalReproj( viewDef, reproj, &prevUsable );
				const bool historyUsable = rhiRtReflHistValid && prevUsable && haveInv;

				const int writeIdx = rhiRtReflHistIdx;
				const int readIdx  = 1 - rhiRtReflHistIdx;

				rhi::RenderParams tempParms = rp;
				if ( haveInv ) {
					memcpy( tempParms.modelViewMatrix, reproj, sizeof( reproj ) );
				}
				// RR6c: this resolve + the history run at FULL res; the current RT buffer (unit 0) is the
				// ssrRes trace, bilinear-upsampled by the sampler. The 3x3 clip neighbourhood + depth
				// reprojection are therefore full-res (override rp's ssrRes screen/depth mapping).
				tempParms.screenCorrection[0] = 1.0f / fullW;
				tempParms.screenCorrection[1] = 1.0f / fullH;
				tempParms.depthTexRecip[0] = 1.0f / uploadW;
				rhi::FillDepthParms( tempParms, backEnd.viewDef ? backEnd.viewDef->projectionMatrix : NULL );	// this view's depth -> view z pair (cinematics cram the near plane)
				tempParms.depthTexRecip[1] = 1.0f / uploadH;
				// DLSS RR (RR3): Ray Reconstruction keeps the history; a second one here only adds lag, so the pass just upscales
				const bool rrRefl = rhiDlssRRNoisyThisView && viewDef == tr.primaryView;
				tempParms.localParam0[2] = rrRefl ? 0.0f : idMath::ClampFloat( 0.0f, 0.97f, r_ssrTemporalFeedback.GetFloat() );
				tempParms.localParam0[3] = historyUsable ? 1.0f : 0.0f;
				// reproject moving objects by the per-object velocity MRT when it exists (R1/A2), else
				// fall back to the camera-only matrix (localParam1.x = 0).
				rhi::ImageHandle velImg = ( rhiNormalVelThisView && rhiNormalReadyThisView )
					? r->GetRenderTargetImage3( rhiNormalResultRT ) : 0;
				tempParms.localParam1[0] = velImg ? 1.0f : 0.0f;
				// The clip neighbourhood steps in TRACE texels (Quarter: 4 output px) so its taps are distinct
				// traced samples, and the trace's sample-grid jitter is undone when reading it - without
				// both, a Quarter trace never accumulates and shimmers.
				tempParms.localParam1[1] = (float)fullW / (float)ssrW;
				tempParms.localParam1[2] = jitterX / (float)ssrW;
				tempParms.localParam1[3] = jitterY / (float)ssrH;

				// unit 0 = current RT contribution (via DrawFullscreen), 1 = history read slot,
				// 2 = depth, 3 = velocity
				r->GpuScopeBegin( "rtrefl.temporal" );		// temporal accumulate + upscale to full res
				r->BeginTargetPass( rhiRtReflHistRT[writeIdx], NULL );
				RB_RHI_BindUnit( 2, globalImages->currentDepthImage );
				// first frame after (re)alloc the read slot was never written (VK layout UNDEFINED);
				// bind the just-rendered cur (a written, SHADER_READ_ONLY target) until a real
				// history slot exists — the shader early-outs on historyUsable = 0 anyway.
				rhi::RenderTargetHandle histRT = historyUsable ? rhiRtReflHistRT[readIdx] : rhiRtReflRT;
				RB_RHI_BindRTUnit( r, 1, histRT );
				if ( velImg ) { RB_RHI_BindRTImage( r, 3, velImg ); }
				else          { RB_RHI_BindUnit( 3, globalImages->currentDepthImage ); }
				RB_RHI_DrawFullscreen( r, tempProg, tempParms, r->GetRenderTargetImage( rhiRtReflRT ) );
				r->EndPass();
				r->GpuScopeEnd();

				rtResultRT = rhiRtReflHistRT[writeIdx];
				rtResW = fullW; rtResH = fullH;		// the result is now the full-res upscaled history
				rhiRtReflHistIdx = readIdx;
				RB_RHI_TemporalStageCur( viewDef );
				rhiRtReflHistValid = true;
			}
		} else {
			rhiRtReflHistValid = false;		// temporal off: drop stale history so a re-enable starts clean
		}

		// ---- Pass C: additive composite of the (smoothed) RT reflection onto the lit scene.
		// EndPass left the target's scissor; restore the full view before drawing to the scene
		// (mirrors the SSR composite scissor set above).
		r->SetScissor( tr.viewportOffset[0] + viewDef->viewport.x1,
		               tr.viewportOffset[1] + viewDef->viewport.y1, fullW, fullH );
		backEnd.currentScissor = viewDef->scissor;
		rhi::RenderParams cp;
		memset( &cp, 0, sizeof( cp ) );
		RB_RHI_IdentityMvp( cp.mvpMatrix );
		// RR6b: box-blur strength + tap spacing; screenCorrection = the RESULT target's texel size so
		// the blur offsets are in its texels (full-res after the RR6c upscale, ssrRes if temporal off).
		// At r_rtReflBlur 0 the frag is a 1:1 additive passthrough.
		cp.localParam0[0] = idMath::ClampFloat( 0.0f, 1.0f, r_rtReflBlur.GetFloat() );
		cp.localParam0[1] = 1.0f;			// tap spacing (texels); ±2 taps -> a 5px spread at scale 1
		// RR8: full-res material mask (roughness fade start + cutoff) so the low-res reflection can't
		// halo past a reflective monster onto the non-reflective background (unit 1 = the G-buffer MRT).
		cp.localParam0[2] = idMath::ClampFloat( 0.05f, 0.95f, r_ssrRoughnessFade.GetFloat() );
		cp.localParam1[2] = idMath::ClampFloat( 0.02f, 1.0f, r_ssrMaxRoughness.GetFloat() );
		cp.screenCorrection[0] = 1.0f / rtResW;
		cp.screenCorrection[1] = 1.0f / rtResH;
		RB_RHI_BindRTImage( r, 1, matImg );		// full-res roughness/metalness for the silhouette mask
		r->GpuScopeBegin( "rtrefl.composite" );	// RR6b blur + additive composite onto the scene
		RB_RHI_DrawFullscreen( r, copyProg, cp, r->GetRenderTargetImage( rtResultRT ),
		                       GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE );
		r->GpuScopeEnd();
	}
}

void RB_RHI_ScreenSpaceReflections( rhi::RHI *r, const viewDef_t *viewDef ) {
	if ( !R_BackendSupportsEnhancements() ) {
		return;
	}
	// M7: SSR runs on both backends now. On Vulkan the G-buffer / scene-copy binds
	// route through RB_RHI_BindRTUnit/Image into rhiVkUnits (like SSAO) instead of
	// raw GL multitexture, and the shaders carry a view-Y sign + capture row-flip
	// for VK's top-down framebuffer vs the GL-layout _currentRender snapshot.
	const bool vkMode = ( rhi::GetActiveBackendType() == rhi::BT_VULKAN );
	// RR7/#4a: RT reflections (VK + ray-query) REPLACE the SSR composite rather than riding it, and when RT
	// will render this frame the entire SSR march chain (Hi-Z, scene snapshot, march, temporal, glossy) is
	// SKIPPED — post-RR7 ssr_rt traces every reflective pixel itself and reads none of the march's output, so
	// that whole pass is dead work under RT (no double-reflection, no fractional-res strobing). rtWants is the
	// intent; rtWillRender (computed below, before the march) also checks TLAS/targets so a misconfigured RT
	// (no TLAS) with r_ssr on cleanly falls back to the full SSR path.
	// Decoupled from r_ssr 2026-09-23: RT reflections no longer RIDE the SSR pass — they own every reflective
	// pixel, so the pass runs when EITHER SSR or RT wants it, and RT works with r_ssr off entirely. The shared
	// G-buffer/depth RT needs is built by the normal prepass (which now also runs for RT, not just r_ssr).
	const bool rtWants = vkMode && r_rtReflections.GetBool() && r->SupportsRayQuery();
	if ( !r_ssr.GetBool() && !rtWants ) {
		return;
	}
	if ( vkMode && r_ssr.GetBool() ) {
		static bool ssrLiveLogged = false;
		if ( !ssrLiveLogged ) {
			ssrLiveLogged = true;
			common->Printf( "RHI backend: VK SSR (r_ssr) live - G-buffer march + composite\n" );
		}
	}
	if ( !viewDef->viewEntitys || viewDef->isSubview ) {
		return;
	}
	const bool fullscreenView = viewDef->isWindowView;	// the primary scene view (set by RenderScene)
	if ( !fullscreenView ) {
		return;
	}
	// needs this view's MRT G-buffer (normals + rough/metal) and captured depth. The result
	// handle is the standalone rhiNormalRT or, under r_ssaoMergeNormal, the merged handle —
	// both expose GetRenderTargetImage (normal) + GetRenderTargetImage2 (rough/metal).
	if ( !rhiNormalReadyThisView || !rhiNormalMrtThisView || rhiNormalResultRT == 0 ) {
		return;
	}
	// rough/metal as the decals left it (dirt is no mirror); the raw attachment when none drew
	const rhi::ImageHandle matImg = RB_RHI_DecalResolveMaterial( r, r->GetRenderTargetImage2( rhiNormalResultRT ),
		viewDef->viewport.x2 - viewDef->viewport.x1 + 1, viewDef->viewport.y2 - viewDef->viewport.y1 + 1 );
	// depth capture: uploadWidth on GL; rhiCaptured on VK (a demand-load can set
	// uploadWidth there without a real capture), matching the soft-particle idiom
	const bool depthCaptured = vkMode ? globalImages->currentDepthImage->rhiCaptured
	                                  : globalImages->currentDepthImage->uploadWidth > 0;
	if ( matImg == 0 || !depthCaptured ) {
		return;
	}
	rhi::ShaderHandle marchProg = r->LoadShader( "ssr" );
	rhi::ShaderHandle compProg  = r->LoadShader( "ssr_composite" );
	if ( !marchProg || !compProg ) {
		return;
	}

	const int fullW = viewDef->viewport.x2 - viewDef->viewport.x1 + 1;
	const int fullH = viewDef->viewport.y2 - viewDef->viewport.y1 + 1;
	// Snap the reflection resolution to an INTEGER DIVISOR of the view (full, 1/2, 1/4). A fractional ratio
	// (2/3, 3/4) makes the low-res reflection upscale BEAT into strobing/stripes that even the RT temporal
	// upscale doesn't fully resolve (user-confirmed 2026-09-20), so both paths only ever pick clean 2:1 / 4:1
	// divisors. RT uses its OWN scale (r_rtReflResScale) so the trace resolution is independent of the SSR
	// march resolution (r_ssrResScale); everything else (targets, temporal upscale to full res) follows ssrW/H.
	const float resScale = idMath::ClampFloat( 0.25f, 1.0f,
		rtWants ? r_rtReflResScale.GetFloat() : r_ssrResScale.GetFloat() );
	const int resDiv = ( resScale >= 0.75f ) ? 1 : ( resScale >= 0.375f ) ? 2 : 4;
	int ssrW = fullW / resDiv;
	int ssrH = fullH / resDiv;
	if ( ssrW < 1 ) ssrW = 1;
	if ( ssrH < 1 ) ssrH = 1;
	if ( !RB_RHI_EnsureSsrTarget( r, ssrW, ssrH ) ) {
		return;
	}

	const int uploadW = globalImages->currentDepthImage->uploadWidth;
	const int uploadH = globalImages->currentDepthImage->uploadHeight;
	const float invP00 = ( viewDef->projectionMatrix[0] != 0.0f ) ? 1.0f / viewDef->projectionMatrix[0] : 1.0f;
	const float invP11 = ( viewDef->projectionMatrix[5] != 0.0f ) ? 1.0f / viewDef->projectionMatrix[5] : 1.0f;
	const float viewYSign = vkMode ? -1.0f : 1.0f;		// +1 GL (bottom-up) / -1 VK (top-down FB): flips reconstructed Y
	ssrCtx_t ctx;
	ctx.r = r; ctx.viewDef = viewDef; ctx.vkMode = vkMode;
	ctx.fullW = fullW; ctx.fullH = fullH; ctx.ssrW = ssrW; ctx.ssrH = ssrH;
	ctx.uploadW = uploadW; ctx.uploadH = uploadH;
	ctx.invP00 = invP00; ctx.invP11 = invP11; ctx.viewYSign = viewYSign; ctx.matImg = matImg;

	// #4a: decide RT-vs-SSR BEFORE the march so the whole SSR march chain below can be gated off when RT
	// replaces the composite (post-RR7 ssr_rt reads none of the march's output — it's dead work under RT).
	// Preconditions mirror the old post-march front-load (TLAS/geo device addrs, RT target, invertible view);
	// all inputs are available here (ssrW/ssrH set + EnsureSsrTarget already ran). If RT is enabled but can't
	// run, rtWillRender = false and the SSR path runs exactly as before.
	const unsigned long long tlasAddr = rtWants ? r->GetTlasAddress() : 0;
	const unsigned long long geoAddr  = rtWants ? r->GetRtGeoTableAddress() : 0;
	rhi::ShaderHandle rtProg   = ( rtWants && tlasAddr != 0 && geoAddr != 0 ) ? r->LoadShader( "ssr_rt" ) : 0;
	rhi::ShaderHandle copyProg = rtProg ? r->LoadShader( "ssr_rt_composite" ) : 0;	// RR6 additive re-composite (+blur)
	float invView[16];
	const bool rtWillRender = ( rtProg != 0 && copyProg != 0
		&& RB_RHI_EnsureRtReflTarget( r, ssrW, ssrH )
		&& RB_RHI_InvertMatrix( viewDef->worldSpace.modelViewMatrix, invView ) );

	// ==== SSR march chain + composite: only when screen-space SSR is enabled AND RT isn't replacing it (#4a).
	// Gated on r_ssr so RT-only mode (r_ssr off, r_rtReflections on) never runs the march even on a frame RT
	// can't render (no TLAS yet) — that frame simply has no reflection, no stray SSR. Interior keeps its
	// indentation to match the existing composite-gate style below. ====
	if ( r_ssr.GetBool() && !rtWillRender ) {

	int ssrHiZLod = 0;
	const bool doSsrHiZ = RB_RHI_SsrHiZBuild( ctx, ssrHiZLod );

	rhi::RenderParams parms;
	RB_RHI_SsrMarch( ctx, marchProg, doSsrHiZ, ssrHiZLod, parms );

	rhi::RenderTargetHandle resultRT;
	RB_RHI_SsrTemporal( ctx, parms, resultRT );

	rhi::RenderTargetHandle glossySrcRT;
	float glossyMaxLod;
	RB_RHI_SsrGlossyPyramid( ctx, resultRT, glossySrcRT, glossyMaxLod );

	RB_RHI_SsrComposite( ctx, compProg, glossySrcRT, glossyMaxLod );
	}	// end #4a guard — entire SSR march chain + composite skipped when RT replaces it

	// ---- RR2/RR6/RR7: RT reflections on monsters + world (docs/rtx-reflections.md) ----
	// RT traces EVERY reflective pixel itself (RR7: no SSR miss-gate — the gate made RT inherit SSR's
	// fractional-res coverage strobing/striping) and shades the hit from its gpuSkinVB (monster) / world
	// attributes. The contribution renders into its OWN target (a = hit mask), is temporally accumulated
	// and UPSCALED to full res (RR6a/c) so it neither fireflies nor stripes, then composited additively —
	// REPLACING the SSR composite above. Preconditions were front-loaded into rtWillRender, so tlasAddr /
	// geoAddr / rtProg / copyProg / invView are ready.
	if ( rtWillRender ) {
		RB_RHI_RtReflections( ctx, rtProg, copyProg, invView, tlasAddr, geoAddr );
	}
	RB_RHI_ForgetTexBinds();
}

/*
===================
RB_RHI_VolumetricLighting

DUDE volumetric lighting, Route A (docs/volumetric-lighting.md): the air scatters the scene's real lights
toward the camera - visible cones under spots, shafts through grates, occluders cutting dark wedges.
  1. march (vol_march.frag) at r_volResScale: per pixel, step the view ray to the opaque depth; each step
     evaluates the shared scene-light buffer (RB_RHI_GatherSceneLights - the same rows RT reflections
     use) and, with r_volShadows, one any-hit visibility ray per reaching light against the scene TLAS.
  2. composite (vol_composite.frag) into the live scene target: scene * transmittance + in-scatter.
The per-sample shading is vol_scatter.glsl, deliberately stage-agnostic so the future froxel route
(Route B) moves it into a compute inject kernel unchanged; everything in THIS function is Route A only.

Vulkan + ray-query hardware, HDR scene buffer (the in-scatter is additive HDR radiance), fullscreen primary
view. Visibility needs the RT scene (a TLAS - r_rtSunShadows / r_rtAllLights / r_rtao build it); without
one the march still runs, unshadowed. Opt-in, no preset enables it (fidelity: adds light stock never had).
===================
*/
bool RB_RHI_VolumetricLighting( rhi::RHI *r, const viewDef_t *viewDef ) {
	if ( !r_volumetrics.GetBool() || rhi::GetActiveBackendType() != rhi::BT_VULKAN || !r->SupportsRayQuery() ) {
		return false;
	}
	const bool fullscreenView = viewDef->isWindowView;	// the primary scene view (set by RenderScene)
	if ( !viewDef->viewEntitys || viewDef->isSubview || !fullscreenView || !RB_RHI_HdrCaptureActive() ) {
		return false;
	}
	if ( !globalImages->currentDepthImage->rhiCaptured ) {
		return false;
	}
	unsigned long long lightAddr = 0;
	const int numLights = RB_RHI_GatherSceneLights( r, viewDef, &lightAddr );
	if ( numLights <= 0 || lightAddr == 0 ) {
		return false;
	}
	rhi::ShaderHandle marchProg = r->LoadShader( "vol_march" );
	rhi::ShaderHandle compProg  = r->LoadShader( "vol_composite" );
	float invView[16];
	if ( !marchProg || !compProg || !RB_RHI_InvertMatrix( viewDef->worldSpace.modelViewMatrix, invView ) ) {
		return false;
	}

	const int fullW = viewDef->viewport.x2 - viewDef->viewport.x1 + 1;
	const int fullH = viewDef->viewport.y2 - viewDef->viewport.y1 + 1;
	// integer divisors only (Half / Quarter), like the reflection buffers: fractional ratios beat on upscale
	const int resDiv = ( r_volResScale.GetFloat() >= 0.375f ) ? 2 : 4;
	const int volW = Max( 1, fullW / resDiv );
	const int volH = Max( 1, fullH / resDiv );
	if ( rhiVolRT && r->GetRenderTargetImage( rhiVolRT ) == 0 ) {
		rhiVolRT = 0;	rhiVolBlurRT = 0;	rhiVolW = rhiVolH = 0;			// lost context (vid_restart)
	}
	if ( rhiVolRT && ( rhiVolW != volW || rhiVolH != volH ) ) {
		r->DestroyRenderTarget( rhiVolRT );
		rhiVolRT = 0;
		if ( rhiVolBlurRT ) { r->DestroyRenderTarget( rhiVolBlurRT ); rhiVolBlurRT = 0; }
	}
	if ( !rhiVolRT ) {
		rhiVolRT = r->CreateRenderTarget( rhi::IF_RGBA16F, volW, volH );
		if ( !rhiVolRT ) {
			rhiVolW = rhiVolH = 0;
			return false;
		}
		rhiVolW = volW;	rhiVolH = volH;
	}

	// Temporal history + (OLD path) the full-res upsample target. r_volFastResolve accumulates the history
	// in the LOW-res march grid and upsamples ONCE at composite (Wronski/Hillaire froxel pattern); the old
	// path upsamples to full res first, then runs temporal + composite at full res. The history group is
	// sized per path (histW/histH) and torn down when the size OR the path changes.
	const bool wantTemporal = r_volTemporal.GetBool();
	const bool fastResolve  = r_volFastResolve.GetBool();
	const int  histW = fastResolve ? volW : fullW;
	const int  histH = fastResolve ? volH : fullH;
	if ( ( rhiVolUpRT && r->GetRenderTargetImage( rhiVolUpRT ) == 0 )
			|| ( rhiVolHistRT[0] && r->GetRenderTargetImage( rhiVolHistRT[0] ) == 0 ) ) {
		rhiVolUpRT = 0;	rhiVolHistRT[0] = rhiVolHistRT[1] = 0;	rhiVolFullW = rhiVolFullH = 0;	// lost context
	}
	if ( ( rhiVolUpRT || rhiVolHistRT[0] || rhiVolHistRT[1] )
			&& ( rhiVolFullW != histW || rhiVolFullH != histH || rhiVolFastPrev != fastResolve ) ) {
		if ( rhiVolUpRT ) { r->DestroyRenderTarget( rhiVolUpRT ); rhiVolUpRT = 0; }
		for ( int i = 0; i < 2; i++ ) {
			if ( rhiVolHistRT[i] ) { r->DestroyRenderTarget( rhiVolHistRT[i] ); rhiVolHistRT[i] = 0; }
		}
		rhiVolHistValid = false;
	}
	rhiVolFastPrev = fastResolve;
	rhiVolFullW = histW;	rhiVolFullH = histH;
	// OLD path only: the full-res upsample target that feeds the full-res temporal pass as its "current".
	if ( !fastResolve && !rhiVolUpRT ) {
		rhiVolUpRT = r->CreateRenderTarget( rhi::IF_RGBA16F, fullW, fullH );
		rhiVolHistValid = false;
		if ( !rhiVolUpRT ) {
			rhiVolFullW = rhiVolFullH = 0;
			return false;
		}
	}
	if ( wantTemporal && ( !rhiVolHistRT[0] || !rhiVolHistRT[1] ) ) {
		for ( int i = 0; i < 2; i++ ) {
			if ( !rhiVolHistRT[i] ) { rhiVolHistRT[i] = r->CreateRenderTarget( rhi::IF_RGBA16F, histW, histH ); }
		}
		rhiVolHistValid = false;
	}
	rhi::ShaderHandle upProg   = r->LoadShader( "vol_upsample" );
	rhi::ShaderHandle tempProg = wantTemporal ? r->LoadShader( "ssr_temporal" ) : 0;
	if ( !upProg ) {
		return false;
	}
	const bool doTemporal = wantTemporal && tempProg && rhiVolHistRT[0] && rhiVolHistRT[1];
	if ( doTemporal ) {
		// fresh, UNCORRELATED sample offsets every frame (vol_march.frag hashes pixel + this index); a
		// structured dither animated per frame left drifting, then striped, residue in the accumulation
		rhiVolJitterPhase = (float)( tr.frameCount & 1023 );
	} else {
		rhiVolHistValid = false;
	}

	const unsigned long long tlasAddr = r->GetTlasAddress();
	const int uploadW = globalImages->currentDepthImage->uploadWidth;
	const int uploadH = globalImages->currentDepthImage->uploadHeight;

	rhi::RenderParams mp;
	memset( &mp, 0, sizeof( mp ) );
	RB_RHI_IdentityMvp( mp.mvpMatrix );
	memcpy( mp.modelViewMatrix, invView, sizeof( invView ) );			// view -> world
	memcpy( &mp.rtParms[0], &tlasAddr, sizeof( tlasAddr ) );			// bit-cast device addresses
	memcpy( &mp.color[0], &lightAddr, sizeof( lightAddr ) );
	mp.color[2] = (float)numLights;
	mp.color[3] = (float)s_sceneFogCount;								// fog-volume rows follow the lights
	// emissive mode: the strongest emitter rows (they follow the fog rows, strongest at the eye first) light the haze too -
	// the placed lights they replaced did (rtParms.z = how many to consider, rtParms.w = their haze scale; 0 = none)
	{
		const float emHaze = idMath::ClampFloat( 0.0f, 8.0f, r_volEmissiveScale.GetFloat() );
		const int   VOL_EM_MAX = 32;
		mp.rtParms[2] = ( r_rtEmissiveLighting.GetBool() && emHaze > 0.0f ) ? (float)Min( s_sceneEmitterCount, VOL_EM_MAX ) : 0.0f;
		mp.rtParms[3] = emHaze;
		// equi-angular samples per emitter row (vol_march.frag; 0 = the emitters ride the march steps)
		mp.specularModifier[0] = ( mp.rtParms[2] > 0.0f ) ? (float)idMath::ClampInt( 0, 16, r_volEmitterSamples.GetInteger() ) : 0.0f;
	}
	mp.localParam0[0] = ( viewDef->projectionMatrix[0] != 0.0f ) ? 1.0f / viewDef->projectionMatrix[0] : 1.0f;
	mp.localParam0[1] = ( viewDef->projectionMatrix[5] != 0.0f ) ? 1.0f / viewDef->projectionMatrix[5] : 1.0f;
	// r_volDensity 1 = a scattering coefficient of 0.001 per world unit: a ~500-unit room scatters about
	// half of a full-strength light toward the eye - thin haze, by design
	mp.localParam0[2] = 0.001f * idMath::ClampFloat( 0.0f, 16.0f, r_volDensity.GetFloat() );
	mp.localParam0[3] = idMath::ClampFloat( 0.0f, 16.0f, r_volIntensity.GetFloat() );
	mp.localParam1[0] = (float)idMath::ClampInt( 4, 64, r_volSteps.GetInteger() );
	mp.localParam1[1] = idMath::ClampFloat( 128.0f, 16384.0f, r_volMaxDist.GetFloat() );
	mp.localParam1[2] = idMath::ClampFloat( -0.9f, 0.9f, r_volAnisotropy.GetFloat() );
	mp.localParam1[3] = ( r_volShadows.GetBool() && tlasAddr != 0 ) ? 1.0f : 0.0f;
	mp.windowCoord[0] = rhiVolJitterPhase;								// advances per frame only while the temporal pass runs
	mp.windowCoord[1] = ( r_volLights.GetInteger() >= 2 ) ? 2.0f : 1.0f;
	mp.windowCoord[2] = -1.0f;											// VK-only pass: top-down view-Y sign
	mp.windowCoord[3] = idMath::ClampFloat( 0.0f, 4.0f, r_volExtinction.GetFloat() );
	mp.diffuseModifier[0] = idMath::ClampFloat( 0.0f, 4.0f, r_volPointLightScale.GetFloat() );
	mp.diffuseModifier[1] = idMath::ClampFloat( 0.0f, 4.0f, r_volFlashlightScale.GetFloat() );
	mp.diffuseModifier[2] = r_volPointShadows.GetBool() ? 1.0f : 0.0f;
	mp.diffuseModifier[3] = idMath::ClampFloat( 0.0f, 4.0f, r_volFogPointLightScale.GetFloat() );	// point-light scale inside fog volumes
	mp.screenCorrection[0] = 1.0f / volW;
	mp.screenCorrection[1] = 1.0f / volH;
	mp.depthTexRecip[0] = ( (float)fullW / volW ) / uploadW;
	mp.depthTexRecip[1] = ( (float)fullH / volH ) / uploadH;
	rhi::FillDepthParms( mp, backEnd.viewDef ? backEnd.viewDef->projectionMatrix : NULL );	// cinematics cram the near plane

	// ---- 1. march
	rhi::ClearArgs clear;
	memset( &clear, 0, sizeof( clear ) );
	clear.color = true;
	r->GpuScopeBegin( "vol.march" );		// r_vkGpuTime 2: the low-res ray march (shadow-map / ray-query visibility per step)
	r->BeginTargetPass( rhiVolRT, &clear );
	RB_RHI_BindUnit( 0, globalImages->currentDepthImage );
	RB_RHI_DrawFullscreen( r, marchProg, mp, 0 );
	r->EndPass();
	r->GpuScopeEnd();

	// ---- 1b. low-res depth-aware blur (vol_blur.frag): resolves the march's per-pixel dither spatially, so
	// the temporal pass only has to clean up the remainder (r_volBlur = radius in low-res texels, 0 = off)
	rhi::RenderTargetHandle volLowRT = rhiVolRT;
	const int blurRadius = idMath::ClampInt( 0, 3, r_volBlur.GetInteger() );
	if ( blurRadius > 0 ) {
		rhi::ShaderHandle blurProg = r->LoadShader( "vol_blur" );
		if ( blurProg && !rhiVolBlurRT ) {
			rhiVolBlurRT = r->CreateRenderTarget( rhi::IF_RGBA16F, volW, volH );
		}
		if ( blurProg && rhiVolBlurRT ) {
			rhi::RenderParams bp;
			memset( &bp, 0, sizeof( bp ) );
			RB_RHI_IdentityMvp( bp.mvpMatrix );
			bp.localParam0[0] = (float)volW;
			bp.localParam0[1] = (float)volH;
			bp.localParam0[2] = (float)resDiv;
			bp.localParam0[3] = (float)blurRadius;
			bp.depthTexRecip[0] = 1.0f / uploadW;
			bp.depthTexRecip[1] = 1.0f / uploadH;
			rhi::FillDepthParms( bp, backEnd.viewDef ? backEnd.viewDef->projectionMatrix : NULL );
			r->GpuScopeBegin( "vol.blur" );		// r_vkGpuTime 2
			r->BeginTargetPass( rhiVolBlurRT, NULL );
			RB_RHI_BindUnit( 1, globalImages->currentDepthImage );
			RB_RHI_DrawFullscreen( r, blurProg, bp, r->GetRenderTargetImage( rhiVolRT ) );
			r->EndPass();
			r->GpuScopeEnd();
			volLowRT = rhiVolBlurRT;
		}
	}

	// ---- 2. depth-aware upsample (vol_upsample.frag): no shaft bleed across silhouettes. These params serve
	// both the OLD standalone full-res pass AND the fast path's fused upsample-at-composite below.
	rhi::RenderParams up;
	memset( &up, 0, sizeof( up ) );
	RB_RHI_IdentityMvp( up.mvpMatrix );
	up.localParam0[0] = (float)volW;
	up.localParam0[1] = (float)volH;
	up.localParam0[2] = (float)resDiv;
	up.depthTexRecip[0] = 1.0f / uploadW;
	up.depthTexRecip[1] = 1.0f / uploadH;
	rhi::FillDepthParms( up, backEnd.viewDef ? backEnd.viewDef->projectionMatrix : NULL );
	// the signal the temporal pass accumulates: fast path keeps it in the LOW-res grid (upsample deferred to
	// composite); old path upsamples to full res first.
	rhi::RenderTargetHandle volResultRT = volLowRT;
	if ( !fastResolve ) {
		r->GpuScopeBegin( "vol.upsample" );	// r_vkGpuTime 2 (old path only: r_volFastResolve 0)
		r->BeginTargetPass( rhiVolUpRT, NULL );
		RB_RHI_BindUnit( 1, globalImages->currentDepthImage );
		RB_RHI_DrawFullscreen( r, upProg, up, r->GetRenderTargetImage( volLowRT ) );
		r->EndPass();
		r->GpuScopeEnd();
		volResultRT = rhiVolUpRT;
	}
	const rhi::RenderTargetHandle volCurRT = fastResolve ? volLowRT : rhiVolUpRT;	// temporal's "current" input

	// ---- 3. temporal accumulation (the shared ssr_temporal): resolves the per-frame-jittered march grain.
	// Reprojected by the OPAQUE surface behind the fog - the wrong depth for the medium itself, harmless for
	// a signal this low-frequency (docs/volumetric-lighting.md). The clip taps step by the march texel so
	// they land on distinct marched samples (the Quarter-res lesson from the RT reflections).
	r->GpuScopeBegin( "vol.temporal" );	// r_vkGpuTime 2
	if ( doTemporal ) {
		float reproj[16];
		bool prevUsable;
		const bool haveInv = RB_RHI_TemporalReproj( viewDef, reproj, &prevUsable );
		const bool historyUsable = rhiVolHistValid && prevUsable && haveInv;
		const int writeIdx = rhiVolHistIdx;
		const int readIdx  = 1 - rhiVolHistIdx;

		rhi::RenderParams tp;
		memset( &tp, 0, sizeof( tp ) );
		RB_RHI_IdentityMvp( tp.mvpMatrix );
		if ( haveInv ) {
			memcpy( tp.modelViewMatrix, reproj, sizeof( reproj ) );
		}
		tp.localParam0[0] = mp.localParam0[0];
		tp.localParam0[1] = mp.localParam0[1];
		tp.localParam0[2] = idMath::ClampFloat( 0.0f, 0.97f, r_volTemporalFeedback.GetFloat() );
		tp.localParam0[3] = historyUsable ? 1.0f : 0.0f;
		rhi::ImageHandle velImg = ( rhiNormalVelThisView && rhiNormalReadyThisView )
			? r->GetRenderTargetImage3( rhiNormalResultRT ) : 0;
		tp.localParam1[0] = velImg ? 1.0f : 0.0f;
		// fast path: temporal runs in the native LOW-res grid, so neighbours are distinct marched samples
		// (tap step 1) and the depth fetch carries the march's low->full stretch; old path upscales a full-res
		// buffer that still only holds resDiv-distinct samples, so taps step by resDiv.
		tp.localParam1[1] = fastResolve ? 1.0f : (float)resDiv;
		tp.particleRadius[0] = 1.0f;									// volumetric buffer: accumulate sky pixels too (lit air in front of the sky)
		tp.windowCoord[2] = -1.0f;
		tp.screenCorrection[0] = 1.0f / ( fastResolve ? volW : fullW );
		tp.screenCorrection[1] = 1.0f / ( fastResolve ? volH : fullH );
		tp.depthTexRecip[0] = ( fastResolve ? ( (float)fullW / volW ) : 1.0f ) / uploadW;
		tp.depthTexRecip[1] = ( fastResolve ? ( (float)fullH / volH ) : 1.0f ) / uploadH;
		rhi::FillDepthParms( tp, backEnd.viewDef ? backEnd.viewDef->projectionMatrix : NULL );

		r->BeginTargetPass( rhiVolHistRT[writeIdx], NULL );
		RB_RHI_BindUnit( 2, globalImages->currentDepthImage );
		RB_RHI_BindRTUnit( r, 1, historyUsable ? rhiVolHistRT[readIdx] : volCurRT );	// never an unwritten slot
		if ( velImg ) { RB_RHI_BindRTImage( r, 3, velImg ); }
		else          { RB_RHI_BindUnit( 3, globalImages->currentDepthImage ); }
		RB_RHI_DrawFullscreen( r, tempProg, tp, r->GetRenderTargetImage( volCurRT ) );
		r->EndPass();

		volResultRT = rhiVolHistRT[writeIdx];
		rhiVolHistIdx = readIdx;
		RB_RHI_TemporalStageCur( viewDef );
		rhiVolHistValid = true;
	}

	r->GpuScopeEnd();	// vol.temporal

	// ---- 4. composite onto the scene: dst * transmittance + in-scatter.
	// Fast path: the result is still LOW-res, so the composite IS the depth-aware upsample (vol_upsample with
	// the composite blend) - one full-res pass instead of a separate upsample + a full-res composite.
	r->GpuScopeBegin( "vol.composite" );	// r_vkGpuTime 2 (fast path: the upsample is fused in here)
	r->SetScissor( tr.viewportOffset[0] + viewDef->viewport.x1,
	               tr.viewportOffset[1] + viewDef->viewport.y1, fullW, fullH );
	backEnd.currentScissor = viewDef->scissor;
	if ( fastResolve ) {
		RB_RHI_BindUnit( 1, globalImages->currentDepthImage );
		RB_RHI_DrawFullscreen( r, upProg, up, r->GetRenderTargetImage( volResultRT ),
		                       GLS_SRCBLEND_ONE | GLS_DSTBLEND_SRC_ALPHA );
	} else {
		rhi::RenderParams cp;
		memset( &cp, 0, sizeof( cp ) );
		RB_RHI_IdentityMvp( cp.mvpMatrix );
		RB_RHI_DrawFullscreen( r, compProg, cp, r->GetRenderTargetImage( volResultRT ),
		                       GLS_SRCBLEND_ONE | GLS_DSTBLEND_SRC_ALPHA );
	}
	r->GpuScopeEnd();	// vol.composite
	RB_RHI_ForgetTexBinds();
	return true;
}

/*
===================
RB_RHI_SSAOPass

GTAO screen-space ambient occlusion (docs/ssao-gtao.md). Runs right after the depth
prepass, once globalImages->currentDepthImage holds this view's depth, and before the
ambient/interaction passes that consume the AO buffer. Two fullscreen passes: the
horizon search (ssao) then a bilateral denoise (ssao_blur). Only ever active with
r_ssao on an enhancement backend, and only for the fullscreen primary view (the depth
capture and screen mapping assume the whole framebuffer at the origin).
===================
*/
static void RB_RHI_SSAOPass( rhi::RHI *r, const viewDef_t *viewDef ) {
	// RTGI supersedes screen-space AO: it grounds the scene with real one-bounce occlusion + bounce light, and
	// the fake cube-map ambient GTAO used to darken is fully replaced by GI. So AO is one
	// technique at a time — RTAO already stands down for r_rtgi, and GTAO stands down here too (no wasted pass;
	// consumers gate on rhiSsaoAppliedThisView so they simply apply no AO this view).
	if ( !r_ssao.GetBool() || r_rtgi.GetBool() || !R_BackendSupportsEnhancements() ) {
		return;
	}
	// H4d (docs/rtx-rtao.md): RTAO produced, denoised and composited this view's AO —
	// the whole GTAO chain (depth mip, horizon march, blur, temporal) is skipped. RTAO
	// failing for any reason leaves the flag false and GTAO runs exactly as before.
	if ( rhiRtaoDenoisedThisView ) {
		return;
	}
	const bool fullscreenView = viewDef->isWindowView;	// the primary scene view (set by RenderScene)
	if ( !viewDef->viewEntitys || viewDef->isSubview || !fullscreenView ) {
		return;
	}
	if ( globalImages->currentDepthImage->uploadWidth <= 0 ) {
		return;		// no depth captured yet (shouldn't happen after the prepass)
	}

	rhi::ShaderHandle ssaoProg = r->LoadShader( "ssao" );
	rhi::ShaderHandle blurProg = r->LoadShader( "ssao_blur" );
	if ( !ssaoProg || !blurProg ) {
		return;
	}

	const int   fullW    = viewDef->viewport.x2 - viewDef->viewport.x1 + 1;
	const int   fullH    = viewDef->viewport.y2 - viewDef->viewport.y1 + 1;
	const float resScale = idMath::ClampFloat( 0.25f, 1.0f, r_ssaoResScale.GetFloat() );
	int aoW = (int)( fullW * resScale + 0.5f );
	int aoH = (int)( fullH * resScale + 0.5f );
	if ( aoW < 1 ) aoW = 1;
	if ( aoH < 1 ) aoH = 1;
	if ( !RB_RHI_EnsureSsaoTargets( r, aoW, aoH ) ) {
		return;
	}

	// SSAO Phase 1 (docs/ssao-perf-optimization.md): build the prefiltered linear-depth
	// mip chain when enabled and the backend supports mipped targets. depthTexRecip.z
	// carries the max LOD to ssao.frag (0 = off -> the raw full-res path).
	bool doDepthMip = false;
	rhi::ShaderHandle depthMipProg = 0, depthDownProg = 0;
	if ( r_ssaoDepthMip.GetBool() ) {
		if ( RB_RHI_EnsureSsaoDepthMip( r, aoW, aoH ) ) {
			depthMipProg  = r->LoadShader( "ssao_depthmip" );	// linearize into level 0
			depthDownProg = r->LoadShader( "ssao_depthdown" );	// max-downsample the chain
			doDepthMip = ( depthMipProg != 0 && depthDownProg != 0 );
		}
	} else if ( rhiSsaoDepthMipRT ) {
		// toggled off: reclaim the target so it isn't left resident
		r->DestroyRenderTarget( rhiSsaoDepthMipRT );
		rhiSsaoDepthMipRT = 0;
		rhiSsaoDepthMipW = rhiSsaoDepthMipH = rhiSsaoDepthMipLevels = 0;
	}

	// horizon-search sample budget (clamped to the shader's MAX_SLICES / MAX_STEPS).
	// r_ssaoTemporalTrade (A/B, docs/ssao-perf-optimization.md Phase 4) overrides it with
	// a fixed 4x6 budget funded by forced temporal accumulation, so the brute-force
	// preset budgets can be compared live against the cheaper temporal look.
	const bool temporalTrade = r_ssaoTemporalTrade.GetBool();
	const bool temporalOn    = r_ssaoTemporal.GetBool() || temporalTrade;
	const int slices = temporalTrade ? 4 : idMath::ClampInt( 1, 8,  r_ssaoSlices.GetInteger() );
	const int steps  = temporalTrade ? 6 : idMath::ClampInt( 1, 12, r_ssaoSteps.GetInteger() );

	const float *proj  = viewDef->projectionMatrix;
	const float invP00 = ( proj[0] != 0.0f ) ? 1.0f / proj[0] : 1.0f;
	const float invP11 = ( proj[5] != 0.0f ) ? 1.0f / proj[5] : 1.0f;
	const float radius = r_ssaoRadius.GetFloat();
	// a world length maps to AO-target pixels at depth d as radiusPixFactor / d
	const float radiusPixFactor = 0.5f * radius * proj[5] * (float)aoH;

	const int uploadW = globalImages->currentDepthImage->uploadWidth;
	const int uploadH = globalImages->currentDepthImage->uploadHeight;

	rhi::RenderParams parms;
	memset( &parms, 0, sizeof( parms ) );
	RB_RHI_IdentityMvp( parms.mvpMatrix );
	parms.depthTexRecip[0]    = ( (float)fullW / aoW ) / uploadW;	// gl_FragCoord (AO) -> depth tc
	rhi::FillDepthParms( parms, backEnd.viewDef ? backEnd.viewDef->projectionMatrix : NULL );	// this view's depth -> view z pair (cinematics cram the near plane)
	parms.depthTexRecip[1]    = ( (float)fullH / aoH ) / uploadH;
	// SSAO Phase 1: .z = depth-mip max LOD (0 = off, ssao.frag uses the raw path), .w = LOD bias.
	// r_ssaoDepthMipMaxLod caps how coarse the march may go — the coarsest (box-averaged) mips are
	// where occlusion smears across silhouettes into halos. Clamp to the built chain and keep >= 1
	// when on, since ssao.frag treats .z < 0.5 as the feature-off flag.
	float mipMaxLod = (float)( rhiSsaoDepthMipLevels - 1 );
	mipMaxLod = idMath::ClampFloat( 1.0f, mipMaxLod, (float)r_ssaoDepthMipMaxLod.GetInteger() );
	parms.depthTexRecip[2]    = doDepthMip ? mipMaxLod : 0.0f;
	parms.depthTexRecip[3]    = r_ssaoDepthMipBias.GetFloat();
	parms.screenCorrection[0] = 1.0f / aoW;				// gl_FragCoord -> [0,1] uv
	parms.screenCorrection[1] = 1.0f / aoH;
	parms.localParam0[0] = invP00;
	parms.localParam0[1] = invP11;
	parms.localParam0[2] = radius;
	parms.localParam0[3] = RB_RHI_AoIntensityWithVolumetrics( r, r_ssaoIntensity.GetFloat() );
	parms.localParam1[0] = radiusPixFactor;
	parms.localParam1[1] = (float)steps;
	parms.localParam1[2] = (float)slices;
	parms.localParam1[3] = ( r_ssaoBentNormal.GetBool() || r_aoLightAware.GetFloat() > 0.0f ) ? 1.0f : 0.0f;	// light-aware AO reads the bent cone too
	// use the bump-mapped normal G-buffer (unit 1) if the normal prepass produced one this
	// view; otherwise ssao.frag reconstructs the normal from depth (windowCoord.x = flag)
	const bool useNormalBuf = rhiNormalReadyThisView && rhiNormalResultRT != 0 && r_ssaoNormalBuffer.GetBool();
	parms.windowCoord[0] = useNormalBuf ? 1.0f : 0.0f;
	// view-Y sign for ssao.frag's position reconstruction: +1 on GL (gl_FragCoord.y
	// bottom-up), -1 on Vulkan (top-down) so reconstructed positions match the view-
	// space G-buffer normal — otherwise AO is wrong on floors/ceilings
	parms.windowCoord[2] = ( rhi::GetActiveBackendType() == rhi::BT_VULKAN ) ? -1.0f : 1.0f;
	// per-frame noise rotation for temporal accumulation: advance a golden-ratio walk so
	// each frame's horizon search jitters differently, giving the temporal pass distinct
	// samples to average. 0 when temporal is off -> ssao.frag falls back to the plain dither.
	if ( temporalOn ) {
		rhiSsaoJitterPhase += 0.61803399f;
		rhiSsaoJitterPhase -= (float)(int)rhiSsaoJitterPhase;	// keep in [0,1)
		parms.windowCoord[1] = rhiSsaoJitterPhase;
	}

	// SSAO Phase 1: linearize _currentDepth into level 0 of the depth-mip target, then
	// box-average it down the chain. Done before the horizon search so ssao.frag can
	// textureLod a coarser mip for its far steps (the cache win).
	if ( doDepthMip ) {
		// level 0: linearize _currentDepth into the mip target. The normal G-buffer rides
		// on unit 1 so ssao_depthmip.frag bakes the weapon mask into the chain (weapon
		// texels -> far depth) and the horizon march skips its per-tap full-res mask
		// fetch; a dummy when no normal buffer exists this view (the shader gates on
		// windowCoord.x and never samples it, but Vulkan validates the descriptor slot).
		r->BeginTargetPass( rhiSsaoDepthMipRT, NULL );
		RB_RHI_BindUnit( 0, globalImages->currentDepthImage );
		if ( useNormalBuf ) {
			RB_RHI_BindRTUnit( r, 1, rhiNormalResultRT );
		} else {
			RB_RHI_BindUnit( 1, globalImages->currentDepthImage );
		}
		RB_RHI_DrawFullscreen( r, depthMipProg, parms, 0 );
		r->EndPass();
		// levels 1..N-1: max-downsample from the previous level (a conservative farthest-
		// depth filter that avoids the foreground/background averaging halo). Source level
		// bound on unit 0 via DrawFullscreen; localParam0.x = the source mip level the
		// downsample shader texelFetches (Vulkan binds a single-level view -> 0; GL3 binds
		// the whole texture -> the real level).
		const bool vkBackend = ( rhi::GetActiveBackendType() == rhi::BT_VULKAN );
		for ( int L = 1; L < rhiSsaoDepthMipLevels; L++ ) {
			rhi::RenderParams dp = parms;
			dp.localParam0[0] = vkBackend ? 0.0f : (float)( L - 1 );
			rhi::ImageHandle src = r->GetRenderTargetMipImage( rhiSsaoDepthMipRT, L - 1 );
			r->BeginTargetMipPass( rhiSsaoDepthMipRT, L, NULL );
			RB_RHI_DrawFullscreen( r, depthDownProg, dp, src );
			r->EndPass();
		}
		// direct binds bypassed the tmu cache; forget unit 0 so the horizon search's
		// cache-aware depth bind below actually re-issues.
		backEnd.glState.tmu[0].current2DMap = -1;
	}

	// horizon search: _currentDepth (unit 0) [+ normal G-buffer on unit 1] -> raw AO
	r->BeginTargetPass( rhiSsaoRT, NULL );
	RB_RHI_BindUnit( 0, globalImages->currentDepthImage );
	if ( useNormalBuf ) {
		RB_RHI_BindRTUnit( r, 1, rhiNormalResultRT );	// normal G-buffer (GL raw bind / VK rhiVkUnits[1])
	}
	// SSAO Phase 1: the prefiltered depth mip on unit 2 for the far-step taps. When off,
	// bind _currentDepth there as an unused dummy so the descriptor slot stays valid
	// (ssao.frag routes to the raw path via depthTexRecip.z, never sampling it).
	if ( doDepthMip ) {
		RB_RHI_BindRTUnit( r, 2, rhiSsaoDepthMipRT );
	} else {
		RB_RHI_BindUnit( 2, globalImages->currentDepthImage );
	}
	RB_RHI_DrawFullscreen( r, ssaoProg, parms, 0 );
	r->EndPass();

	// separable bilateral denoise: horizontal (rhiSsaoRT -> rhiSsaoBlurRT) then vertical
	// (rhiSsaoBlurRT -> rhiSsaoRT), so the finished AO lands back in rhiSsaoRT. Half the
	// tap count of the old NxN box for the same reach. localParam0.x picks the axis; the
	// AO texture is unit 0 (via DrawFullscreen), depth is unit 1 — the linear mip's
	// level 0 when it exists (already linear, AO-res, R16F: cheaper than re-deriving
	// from full-res _currentDepth per tap; blurParms.depthTexRecip.z routes the shader),
	// _currentDepth otherwise.
	rhi::RenderParams blurParms = parms;
	blurParms.localParam0[0] = 0.0f;	// horizontal
	r->BeginTargetPass( rhiSsaoBlurRT, NULL );
	if ( doDepthMip ) {
		RB_RHI_BindRTUnit( r, 1, rhiSsaoDepthMipRT );
	} else {
		RB_RHI_BindUnit( 1, globalImages->currentDepthImage );
	}
	RB_RHI_DrawFullscreen( r, blurProg, blurParms, r->GetRenderTargetImage( rhiSsaoRT ) );
	r->EndPass();

	blurParms.localParam0[0] = 1.0f;	// vertical
	r->BeginTargetPass( rhiSsaoRT, NULL );
	if ( doDepthMip ) {
		RB_RHI_BindRTUnit( r, 1, rhiSsaoDepthMipRT );
	} else {
		RB_RHI_BindUnit( 1, globalImages->currentDepthImage );
	}
	RB_RHI_DrawFullscreen( r, blurProg, blurParms, r->GetRenderTargetImage( rhiSsaoBlurRT ) );
	r->EndPass();

	rhiSsaoResultRT = rhiSsaoRT;		// finished AO the ambient/interaction passes sample

	// temporal accumulation (docs/ssao-gtao.md, r_ssaoTemporal): blend this frame's
	// denoised AO (in rhiSsaoRT) with the previous frame's result reprojected by camera
	// motion, into a ping-ponged history buffer that then feeds the lighting. Static
	// world -> the only motion is the camera, so a single reproj matrix (current view
	// space -> previous clip) suffices; the shader neighbourhood-clamps to kill ghosting.
	if ( temporalOn && RB_RHI_EnsureSsaoHistory( r, aoW, aoH ) ) {
		rhi::ShaderHandle tempProg = r->LoadShader( "ssao_temporal" );
		if ( tempProg ) {
			// reproject last frame's AO by camera motion; the shared camera state
			// (docs/fsr-temporal-pipeline.md A1) advances prev<-cur once per rendered frame
			float reproj[16];
			bool prevUsable;
			const bool haveInv = RB_RHI_TemporalReproj( viewDef, reproj, &prevUsable );
			const bool historyUsable = rhiSsaoHistValid && prevUsable && haveInv;

			const int writeIdx = rhiSsaoHistIdx;
			const int readIdx  = 1 - rhiSsaoHistIdx;

			rhi::RenderParams tempParms = parms;
			if ( haveInv ) {
				memcpy( tempParms.modelViewMatrix, reproj, sizeof( reproj ) );
			}
			tempParms.localParam0[2] = idMath::ClampFloat( 0.0f, 0.97f, r_ssaoTemporalFeedback.GetFloat() );
			tempParms.localParam0[3] = historyUsable ? 1.0f : 0.0f;

			// R1/A2 consumption: reproject the AO history by the per-object velocity buffer when it
			// exists (r_motionVectors, VK) so moving objects stop dragging their AO. Falls back to
			// the camera-only matrix reproj (localParam1.x = 0).
			rhi::ImageHandle velImg = ( rhiNormalVelThisView && rhiNormalReadyThisView )
				? r->GetRenderTargetImage3( rhiNormalResultRT ) : 0;
			tempParms.localParam1[0] = velImg ? 1.0f : 0.0f;

			// unit 0 = current AO (rhiSsaoRT, via DrawFullscreen), unit 1 = history read
			// slot (a render target, direct-bound like the normal buffer), unit 2 = depth,
			// unit 3 = velocity (R1/A2)
			r->BeginTargetPass( rhiSsaoHistRT[writeIdx], NULL );
			RB_RHI_BindUnit( 2, globalImages->currentDepthImage );
			RB_RHI_BindRTUnit( r, 1, rhiSsaoHistRT[readIdx] );	// history read (GL raw / VK rhiVkUnits[1])
			// unit 3 = velocity MRT, or a dummy (u_velocity is a statically-used sampler VK validates)
			if ( velImg ) { RB_RHI_BindRTImage( r, 3, velImg ); }
			else          { RB_RHI_BindUnit( 3, globalImages->currentDepthImage ); }
			RB_RHI_DrawFullscreen( r, tempProg, tempParms, r->GetRenderTargetImage( rhiSsaoRT ) );
			r->EndPass();

			rhiSsaoResultRT = rhiSsaoHistRT[writeIdx];	// accumulated AO the lighting samples
			rhiSsaoHistIdx  = readIdx;					// next frame writes the other slot
			RB_RHI_TemporalStageCur( viewDef );
			rhiSsaoHistValid  = true;					// the write slot now holds a usable history
		}
	} else {
		// temporal off (or history alloc failed): use the plain denoised AO and drop any
		// stale history so a later re-enable starts clean instead of blending garbage
		rhiSsaoHistValid = false;
	}

	// tell the ambient pass (RB_RHI_DrawInteraction) an AO buffer is ready for this
	// view; the screen->AO uv mapping needs the full view size
	rhiSsaoViewW = fullW;
	rhiSsaoViewH = fullH;
	rhiSsaoAppliedThisView = true;

	// our fullscreen draws bind textures directly (da.textures + RB_RHI_BindUnit),
	// leaving the tmu cache disagreeing with GL; forget them so the per-light binds
	// that follow re-issue instead of skipping a needed unit-0 rebind
	RB_RHI_ForgetTexBinds();

	// EndPass restored the PRE-PASS scissor - the last depth-prepass surface's rect, not the
	// view's. Reset cache AND hardware to the view rect: a cache-only write left the cache
	// saying "full view" while the GPU kept that surface's rect, so the next draw whose rect
	// equalled the view skipped SetScissor and was clipped (see RB_RHI_ApplyViewScissor)
	backEnd.currentScissor = viewDef->scissor;
	r->SetScissor( viewDef->viewport.x1 + backEnd.currentScissor.x1,
	               viewDef->viewport.y1 + backEnd.currentScissor.y1,
	               backEnd.currentScissor.x2 + 1 - backEnd.currentScissor.x1,
	               backEnd.currentScissor.y2 + 1 - backEnd.currentScissor.y1 );
}

// R6: fwd decl - RtaoPass / RtgiPass (below) end their target-pass chain with it, but it is defined later.
static void RB_RHI_ApplyViewScissor( rhi::RHI *r, const viewDef_t *viewDef );

/*
===================
RB_RHI_RtaoPass

H4a of RTAO (docs/rtx-rtao.md): the noisy ray pass. One cosine-weighted hemisphere
occlusion ray per pixel against the scene TLAS, written to an R16F target as NRD's
normalized hit distance (miss/sky/weapon = 1.0). Runs right after the GTAO pass point,
once _currentDepth and the normal G-buffer exist for this view. Produces INPUT for the
H4c NRD denoise — nothing consumes it yet beyond the r_rtaoDebug overlay, so H4a is
visually inert in normal play. VK + RT hardware only; the TLAS is auto-built because
r_rtao joined the RT-world implication gate (tr_main R_RtWorldUpdate).
===================
*/
static void RB_RHI_RtaoPass( rhi::RHI *r, const viewDef_t *viewDef ) {
	rhiRtaoRanThisView = false;
	rhiRtaoDenoisedThisView = false;	// reset on EVERY early-out path — RB_RHI_SSAOPass gates on it
	// H6b (docs/rtx-rtgi.md): when r_rtgi is on, GI REPLACES RTAO — the single NRD instance denoises GI this
	// frame (never both denoisers in one frame), and screen-space GTAO (RB_RHI_SSAOPass, which runs next)
	// fills the scalar AO the ambient/reflections still consume. RTAO stands down whenever GI is active.
	// ReSTIR DI auto-claim (docs/rtx-restir-di.md): likewise stand down while DI is enabled - DI borrows the
	// same single NRD instance, so RTAO yields the slot to it (interim; DI is debug-only for now).
	if ( !r_rtao.GetBool() || !r_ssao.GetBool() || r_rtgi.GetBool() || r_rtReStirDI.GetBool() || rhi::GetActiveBackendType() != rhi::BT_VULKAN ) {
		return;
	}
	const bool fullscreenView = viewDef->isWindowView;	// the primary scene view (set by RenderScene)
	if ( !viewDef->viewEntitys || viewDef->isSubview || !fullscreenView ) {
		return;
	}
	if ( globalImages->currentDepthImage->uploadWidth <= 0
			|| !rhiNormalReadyThisView || rhiNormalResultRT == 0 ) {
		return;		// needs the sealed depth + the bump-mapped normal G-buffer
	}
	const unsigned long long tlas = r->GetTlasAddress();
	if ( tlas == 0 ) {
		return;		// no RT scene (non-RT hardware, or the world build hasn't run yet)
	}
	rhi::ShaderHandle prog = r->LoadShader( "rtao_ray" );
	if ( !prog ) {
		return;
	}
	// The traced rays are only ever CONSUMED through the NRD denoise + resolve below, which needs the
	// velocity MRT (r_motionVectors / r_fsr). Without it the screen-space GTAO
	// chain runs instead (RB_RHI_SSAOPass) - so do not trace a full-res ray pass first just to throw it
	// away: that was the one case where BOTH AO producers cost GPU time in the same frame. The raw-ray debug
	// overlay (r_rtaoDebug 1) is the only consumer of an un-denoised ray buffer.
	{
		const bool canDenoise = rhiNormalVelThisView
			&& r->GetRenderTargetImage3( rhiNormalResultRT ) != 0;
		if ( !canDenoise && r_rtaoDebug.GetInteger() != 1 ) {
			return;
		}
	}

	const int w = viewDef->viewport.x2 - viewDef->viewport.x1 + 1;
	const int h = viewDef->viewport.y2 - viewDef->viewport.y1 + 1;
	// r_rtaoResScale: trace the rays AND run the NRD denoiser (the bulk of RTAO's cost) at a
	// fraction of the screen, then bilinearly upscale the denoised occlusion in the resolve. AO is
	// low-frequency so a fractional scale is fine here. 1.0 -> rw==w: the path below is byte-identical.
	const float resScale = idMath::ClampFloat( 0.25f, 1.0f, r_rtaoResScale.GetFloat() );
	int rw = (int)( w * resScale + 0.5f ), rh = (int)( h * resScale + 0.5f );
	if ( rw < 1 ) rw = 1;
	if ( rh < 1 ) rh = 1;
	bool rtaoScaled = ( rw != w || rh != h );
	// scaled velocity for NRD's IN_MV FIRST: NRD runs at the ray resolution, so its motion-vector
	// input must match. Downsample the full-res velocity (normal prepass attachment) with a plain
	// copy. If the target can't be allocated, fall back to full res this frame (a full-res velocity
	// must never feed a scaled NRD).
	if ( !rtaoScaled ) {
		RB_RHI_ReleaseRT( r, rhiRtaoVelRT, rhiRtaoVelW, rhiRtaoVelH );
	} else if ( !RB_RHI_EnsureRT( r, rhiRtaoVelRT, rhiRtaoVelW, rhiRtaoVelH, rhi::IF_RG16F, rw, rh ) ) {
		rw = w; rh = h; rtaoScaled = false;		// OOM: this frame runs full res
	}
	// (re)create the R16F ray target on first use / resize / scale change / lost context
	// The ray target is a 3-attachment MRT: the ray pass writes the two NRD guides itself (view z @1, packed
	// world normal @2) - it already fetches depth + normal per pixel - instead of two more fullscreen passes.
	// A scale change (a live target at another size - not a lost context) resets NRD's history: it is sized to the ray
	// resolution, so the old-res reprojection would be wrong. The resolve target is full-res and recreates only if lost.
	if ( rhiRtaoRayRT && r->GetRenderTargetImage( rhiRtaoRayRT ) != 0 && ( rhiRtaoW != rw || rhiRtaoH != rh ) ) {
		rhiRtaoPrevValid = false;
	}
	if ( !RB_RHI_EnsureRTWith( r, rhiRtaoRayRT, rhiRtaoW, rhiRtaoH, rw, rh, false, [&]() { return r->CreateRenderTargetRtaoMrt( rw, rh ); } ) ) {
		return;
	}

	float invView[16];
	if ( !RB_RHI_InvertMatrix( viewDef->worldSpace.modelViewMatrix, invView ) ) {
		return;
	}

	const float *proj  = viewDef->projectionMatrix;
	const float invP00 = ( proj[0] != 0.0f ) ? 1.0f / proj[0] : 1.0f;
	const float invP11 = ( proj[5] != 0.0f ) ? 1.0f / proj[5] : 1.0f;
	const float radius = r_rtaoRadius.GetFloat();

	// per-frame index for rtao_ray's IGN reorientation (the temporal accumulation sees a differently
	// oriented dither each frame - no 45-degree residue to survive the r_rtaoResScale upscale)
	const float rtaoFrameIndex = (float)( tr.frameCount & 0xFFFF );

	const int uploadW = globalImages->currentDepthImage->uploadWidth;
	const int uploadH = globalImages->currentDepthImage->uploadHeight;

	rhi::RenderParams parms;
	memset( &parms, 0, sizeof( parms ) );
	RB_RHI_IdentityMvp( parms.mvpMatrix );
	memcpy( parms.modelViewMatrix, invView, sizeof( invView ) );	// u_modelViewMatrix = view->world
	// TLAS device address: bit-cast into the rtParms lanes (ssr_rt idiom, NOT a value cast)
	RB_RHI_PackAddr( &parms.rtParms[0], tlas );	// bit-cast, NOT a value cast
	parms.localParam0[0] = invP00;
	parms.localParam0[1] = invP11;
	parms.localParam0[2] = radius;
	parms.localParam0[3] = 0.5f * radius;			// hitDist normalization A — MUST match the
	parms.localParam1[1] = 0.1f;					// ... ReblurHitDistanceParameters (H4c)
	parms.localParam1[0] = rtaoFrameIndex;
	parms.localParam1[3] = 0.004f;					// ray origin pulled toward the eye, per unit of view depth (no crease leak; see rtao_ray.frag)
	// the ray pass runs at rw x rh: gl_FragCoord -> [0,1] uv is 1/rw, and -> the full-res depth tc
	// carries the (w/rw) stretch (mirrors RB_RHI_SSAOPass's scaled march). At scale 1 this is 1/w, 1/uploadW.
	parms.screenCorrection[0] = 1.0f / rw;
	parms.screenCorrection[1] = 1.0f / rh;
	parms.depthTexRecip[0] = ( (float)w / rw ) / uploadW;
	rhi::FillDepthParms( parms, backEnd.viewDef ? backEnd.viewDef->projectionMatrix : NULL );	// this view's depth -> view z pair (cinematics cram the near plane)
	parms.depthTexRecip[1] = ( (float)h / rh ) / uploadH;
	parms.windowCoord[2] = -1.0f;					// VK-only pass: top-down view-Y sign

	r->BeginTargetPass( rhiRtaoRayRT, NULL );
	RB_RHI_BindUnit( 0, globalImages->currentDepthImage );
	RB_RHI_BindRTUnit( r, 1, rhiNormalResultRT );
	RB_RHI_DrawFullscreen( r, prog, parms, 0 );
	r->EndPass();
	rhiRtaoRanThisView = true;

	// ---- H4b guide inputs + H4c NRD denoise (docs/rtx-rtao.md) ----
	// The denoiser needs motion vectors for its reprojection; without the velocity MRT
	// (r_motionVectors / r_fsr off) only the raw ray pass runs (r_rtaoDebug 1).
	rhi::ImageHandle velImg = ( rhiNormalVelThisView && rhiNormalReadyThisView )
		? r->GetRenderTargetImage3( rhiNormalResultRT ) : 0;
	if ( velImg != 0 ) {
		// (H4b guide inputs: written by the ray pass above into attachments 1/2 of rhiRtaoRayRT)

		// r_rtaoResScale: NRD's IN_MV must match the ray/denoise resolution. Downsample the full-res
		// velocity into rhiRtaoVelRT with a plain copy (smaa_copy = texture(src, uv)). u_screenCorrection
		// (1,1) makes it sample the whole source; the smaller target bilinearly downsamples.
		rhi::ImageHandle nrdVel = velImg;
		if ( rtaoScaled && rhiRtaoVelRT != 0 ) {
			rhi::ShaderHandle copyProg = r->LoadShader( "smaa_copy" );
			if ( copyProg != 0 ) {
				rhi::RenderParams cp;
				memset( &cp, 0, sizeof( cp ) );
				RB_RHI_IdentityMvp( cp.mvpMatrix );
				cp.screenCorrection[0] = 1.0f; cp.screenCorrection[1] = 1.0f;
				r->BeginTargetPass( rhiRtaoVelRT, NULL );
				RB_RHI_DrawFullscreen( r, copyProg, cp, velImg );
				r->EndPass();
				nrdVel = r->GetRenderTargetImage( rhiRtaoVelRT );
			}
		}

		// H4c: the ReBLUR denoise on the frame command buffer
		rhi::RtaoDenoiseArgs da;
		memset( &da, 0, sizeof( da ) );
		da.rayRT = rhiRtaoRayRT;
		da.viewzRT  = rhiRtaoRayRT;		da.viewzAtt  = 1;		// the guides are attachments 1/2 of the ray target
		da.normalRT = rhiRtaoRayRT;		da.normalAtt = 2;
		da.velImage = nrdVel;
		da.w = rw;
		da.h = rh;
		// NRD requires NON-JITTERED matrices (the FSR2 Halton jitter lives in the shear
		// terms of projectionMatrix); the jitter itself rides cameraJitter below
		memcpy( da.viewToClip, viewDef->unjitteredProjectionMatrix, sizeof( da.viewToClip ) );
		memcpy( da.worldToView, viewDef->worldSpace.modelViewMatrix, sizeof( da.worldToView ) );
		memcpy( da.viewToClipPrev, rhiRtaoPrevValid ? rhiRtaoPrevProj : da.viewToClip, sizeof( da.viewToClipPrev ) );
		memcpy( da.worldToViewPrev, rhiRtaoPrevValid ? rhiRtaoPrevView : da.worldToView, sizeof( da.worldToViewPrev ) );
		// jitter: engine +Y-up pixels -> the top-left convention (the FSR2-verified mapping). NRD's
		// cameraJitter is in pixels of the render (ray) resolution, so scale by resScale when reduced.
		da.jitterX = -viewDef->jitter[0] * resScale;
		da.jitterY = viewDef->jitter[1] * resScale;
		da.jitterPrevX = rhiRtaoPrevValid ? -rhiRtaoPrevJitter[0] * resScale : da.jitterX;
		da.jitterPrevY = rhiRtaoPrevValid ?  rhiRtaoPrevJitter[1] * resScale : da.jitterY;
		// engine velocity = (currUV - prevUV) in +Y-up UV; NRD wants prevUV = uv + mv in
		// top-down UV: x negates, y's two flips cancel -> scale (-1, +1)
		da.mvScaleX = -1.0f;
		da.mvScaleY = 1.0f;
		da.hitDistA = 0.5f * radius;			// mirrors rtao_ray.frag's normalization
		da.hitDistB = 0.1f;
		da.denoisingRange = 20000.0f;			// < the ~30000 sky depth: sky excluded
		da.frameIndex = (unsigned int)tr.frameCount;
		da.reset = !rhiRtaoPrevValid || RB_RHI_NrdHistoryReset( viewDef );	// R0: + camera cut / teleport
		// RTAO ReBLUR accumulation window (r_rtaoHistory): 0 keeps NRD's default (~30), >0 overrides
		// it so the 1-spp occlusion can accumulate longer (smoother, less noise) or shorter (snappier).
		// R0: r_rtaoHistoryMs converts a time window to frames; the lag knobs default to today's values.
		{
			int mainF = 0, fastF = 0;
			RB_RHI_NrdHistoryFrames( r_rtaoHistory.GetInteger(), r_rtaoHistoryMs.GetFloat(), 6, mainF, fastF );
			da.maxAccumFrames = mainF;
			da.fastFrames = ( r_rtaoHistoryMs.GetFloat() > 0.0f ) ? fastF : 0;		// frames mode: NRD default (6), as before
		}
		da.fastClampSigma     = r_rtaoFastClamp.GetFloat();
		da.historyFixFrameNum = r_rtaoHistoryFix.GetInteger();
		rhiRtaoDenoisedThisView = r->RtaoDenoise( da );

		// ---- H4d: composite into the STANDARD AO buffer and hand it to the lighting ----
		// After this, RB_RHI_SSAOPass (which runs next) sees rhiRtaoDenoisedThisView and
		// skips the whole GTAO chain — RTAO owns this view's AO.
		rhi::ShaderHandle resProg = rhiRtaoDenoisedThisView ? r->LoadShader( "rtao_resolve" ) : 0;
		if ( resProg != 0 && r->GetRtaoOutputImage() != 0 ) {
			// the resolve target is FULL-res (it upscales the scaled NRD output) - independent of the ray/NRD
			// scale, so it recreates only on a lost context or a real view resize
			RB_RHI_EnsureRTWith( r, rhiRtaoResolveRT, rhiRtaoResolveW, rhiRtaoResolveH, w, h, false,
				[&]() { return r->CreateRenderTargetMipped( rhi::IF_RGBA8, w, h, 1 ); } );
			if ( rhiRtaoResolveRT != 0 ) {
				rhi::RenderParams rp;
				memset( &rp, 0, sizeof( rp ) );
				RB_RHI_IdentityMvp( rp.mvpMatrix );
				// RTAO's own intensity (default neutral 1.0) — r_ssaoIntensity's 1.2 compensates
				// for the screen-space march and stays GTAO-only (user decision 2026-09-17)
				rp.localParam0[0] = RB_RHI_AoIntensityWithVolumetrics( r, r_rtaoIntensity.GetFloat() );
				rp.screenCorrection[0] = 1.0f / w;
				rp.screenCorrection[1] = 1.0f / h;
				rp.depthTexRecip[0] = 1.0f / uploadW;
				rhi::FillDepthParms( rp, backEnd.viewDef ? backEnd.viewDef->projectionMatrix : NULL );	// this view's depth -> view z pair (cinematics cram the near plane)
				rp.depthTexRecip[1] = 1.0f / uploadH;
				r->BeginTargetPass( rhiRtaoResolveRT, NULL );
				RB_RHI_BindRTUnit( r, 1, rhiNormalResultRT );
				RB_RHI_BindUnit( 2, globalImages->currentDepthImage );
				RB_RHI_DrawFullscreen( r, resProg, rp, r->GetRtaoOutputImage() );
				r->EndPass();

				// the consumers' contract (identical to the GTAO tail of RB_RHI_SSAOPass)
				rhiSsaoResultRT = rhiRtaoResolveRT;
				rhiSsaoViewW = w;
				rhiSsaoViewH = h;
				rhiSsaoAppliedThisView = true;
			} else {
				rhiRtaoDenoisedThisView = false;	// no resolve target -> let GTAO run instead
			}
		} else if ( rhiRtaoDenoisedThisView ) {
			rhiRtaoDenoisedThisView = false;		// no resolve program -> let GTAO run instead
		}
	} else {
		// bring-up observability: the debug overlay falls back to the raw rays when the
		// denoise can't run, which looks like "denoiser broken" — say why, once
		static bool warnedPrereq = false;
		if ( !warnedPrereq ) {
			warnedPrereq = true;
			common->Warning( "RTAO: denoise prerequisite missing (velocity buffer: r_motionVectors / r_fsr)" );
		}
	}
	// stage this frame's camera for next frame's reprojection (un-jittered, as passed)
	memcpy( rhiRtaoPrevProj, viewDef->unjitteredProjectionMatrix, sizeof( rhiRtaoPrevProj ) );
	memcpy( rhiRtaoPrevView, viewDef->worldSpace.modelViewMatrix, sizeof( rhiRtaoPrevView ) );
	rhiRtaoPrevJitter[0] = viewDef->jitter[0];
	rhiRtaoPrevJitter[1] = viewDef->jitter[1];
	rhiRtaoPrevValid = true;

	RB_RHI_ForgetTexBinds();
	RB_RHI_ApplyViewScissor( r, viewDef );	// R6: re-apply the live scissor (cache + hw); a bare cache write leaves the
}											// last zfill surface's rect live, clipping a later Equals-cache draw (the weapon-dark bug class)

/*
===================
RB_RHI_RtgiPass

H6a of RT GI (docs/rtx-rtgi.md): the noisy radiance-gather pass. One cosine-weighted hemisphere ray
per pixel against the scene TLAS - the SAME ray as RTAO, but the hit is SHADED (bindless albedo *
scene lights + emissive, lifted from ssr_rt) and its incoming radiance returned into an RGBA16F target
instead of an occlusion scalar. Produces the noisy INPUT for the H6b NRD DIFFUSE denoise; for now the
only consumer is the r_rtgiDebug overlay, so with r_rtgi 0 (default) the pass never runs and both
normal play and the shipped RTAO path are untouched. VK + RT hardware only; shares RTAO's TLAS
(r_rtgi joined the RT-world implication gate + the per-frame-rebuild exception in tr_main).
===================
*/
// H6g (RB_RHI_RtgiPass): the full-res NRD guides for the checkerboard gather, a ray-free pass over depth + normal.
// Returns the guide target, 0 when it could not be made.
static rhi::RenderTargetHandle RB_RHI_RtgiGuides( rhi::RHI *r, const float invView[16], int w, int h, int rw, int rh, int uploadW, int uploadH ) {
	// H6g: full-res NRD guides for checkerboard (the half-packed gather can't carry them). Ray-free pass over
	// depth + normal into a full-res MRT (att1 viewZ, att2 normal), which the denoise points NRD's guides at.
	rhi::RenderTargetHandle giGuideRT = 0;
	{
		// the guides are NRD's "full resolution" for checkerboard = the rw x rh gather resolution (the radiance
		// is the half-packed part). Same coordinate mapping as the gather so guide and radiance line up.
		RB_RHI_EnsureRTWith( r, rhiRtgiGuideRT, rhiRtgiGuideW, rhiRtgiGuideH, rw, rh, false, [&]() { return r->CreateRenderTargetRtgiMrt( rw, rh ); } );
		rhi::ShaderHandle guideProg = rhiRtgiGuideRT ? r->LoadShader( "rtgi_guides" ) : 0;
		if ( guideProg != 0 ) {
			rhi::RenderParams gp;
			memset( &gp, 0, sizeof( gp ) );
			RB_RHI_IdentityMvp( gp.mvpMatrix );
			memcpy( gp.modelViewMatrix, invView, sizeof( gp.modelViewMatrix ) );	// u_modelViewMatrix = view->world (normal encode)
			gp.screenCorrection[0] = 1.0f / rw;	gp.screenCorrection[1] = 1.0f / rh;
			gp.depthTexRecip[0] = ( (float)w / rw ) / uploadW;	gp.depthTexRecip[1] = ( (float)h / rh ) / uploadH;
			r->GpuScopeBegin( "rtgi.guides" );		// r_vkGpuTime 2: full-res NRD guide fill (checkerboard only)
			r->BeginTargetPass( rhiRtgiGuideRT, NULL );
			RB_RHI_BindUnit( 0, globalImages->currentDepthImage );
			RB_RHI_BindRTUnit( r, 1, rhiNormalResultRT );
			RB_RHI_DrawFullscreen( r, guideProg, gp, 0 );
			r->EndPass();
			r->GpuScopeEnd();
			giGuideRT = rhiRtgiGuideRT;
		}
	}
	return giGuideRT;
}

// RB_RHI_RtgiPass: the full-res velocity MRT at the GI resolution for NRD's IN_MV (the full-res image itself at scale 1).
static rhi::ImageHandle RB_RHI_RtgiVelocityAtRes( rhi::RHI *r, rhi::ImageHandle giVelImg, int w, int h, int rw, int rh ) {
	rhi::ImageHandle nrdVel = giVelImg;
	if ( rw != w || rh != h ) {
		// downsample the full-res velocity to the GI ray/NRD resolution (smaa_copy = texture(src, uv))
		RB_RHI_EnsureRT( r, rhiRtgiVelRT, rhiRtgiVelW, rhiRtgiVelH, rhi::IF_RG16F, rw, rh );
		rhi::ShaderHandle copyProg = rhiRtgiVelRT ? r->LoadShader( "smaa_copy" ) : 0;
		if ( copyProg != 0 ) {
			rhi::RenderParams cp;
			memset( &cp, 0, sizeof( cp ) );
			RB_RHI_IdentityMvp( cp.mvpMatrix );
			cp.screenCorrection[0] = 1.0f; cp.screenCorrection[1] = 1.0f;
			r->GpuScopeBegin( "rtgi.vel" );		// r_vkGpuTime 2: velocity downsample to GI res (resScale only)
			r->BeginTargetPass( rhiRtgiVelRT, NULL );
			RB_RHI_DrawFullscreen( r, copyProg, cp, giVelImg );
			r->EndPass();
			r->GpuScopeEnd();
			nrdVel = r->GetRenderTargetImage( rhiRtgiVelRT );
		}
	}
	return nrdVel;
}

// H6f (RB_RHI_RtgiPass): the history-confidence pass, or 0 when it does not run this frame.
static rhi::ImageHandle RB_RHI_RtgiConfidence( rhi::RHI *r, int rw, int rh, bool cbActive, rhi::ImageHandle nrdVel ) {
	// H6f: history-confidence pass (docs/rtx-rtgi.md). Compare this frame's raw bounce luminance against
	// last frame's DENOISED GI reprojected by the motion vectors, and write a per-pixel confidence that
	// tells NRD to drop history where the lighting moved (a lit silhouette under the camera) but keep it
	// on stable surfaces — killing the edge smear without the flat dimming a global antilag would cause.
	// Needs a prior denoised frame (GetRtgiOutputImage != 0, still last frame's until RtaoDenoise below
	// overwrites it) and the velocity we just resolved. r_rtgiConfidence 0 disables it (NRD antilag only).
	rhi::ImageHandle giConfImg = 0;
	const rhi::ImageHandle giPrevDenoised = r->GetRtgiOutputImage();
	// Runs for both paths. In checkerboard the raw is half-packed, so the shader (u_localParam0.w = parity)
	// only computes confidence at this frame's TRACED cells (reading the packed sample) and trusts history
	// on the reconstructed cells.
	if ( r_rtgiConfidence.GetFloat() > 0.0f && rhiRtgiPrevValid && giPrevDenoised != 0 ) {
		RB_RHI_EnsureRT( r, rhiRtgiConfRT, rhiRtgiConfW, rhiRtgiConfH, rhi::IF_R16F, rw, rh );	// R8+ per NRD; R16F is the single-channel target we have
		rhi::ShaderHandle confProg = rhiRtgiConfRT ? r->LoadShader( "rtgi_confidence" ) : 0;
		if ( confProg != 0 ) {
			rhi::RenderParams confParms;
			memset( &confParms, 0, sizeof( confParms ) );
			RB_RHI_IdentityMvp( confParms.mvpMatrix );
			confParms.screenCorrection[0] = 1.0f / rw;			// texel size for the 3x3 tap of the noisy current signal
			confParms.screenCorrection[1] = 1.0f / rh;
			confParms.localParam0[0] = idMath::ClampFloat( 0.0f, 16.0f, r_rtgiConfidence.GetFloat() );	// sensitivity
			confParms.localParam0[1] = 0.1f;					// confidence floor: never fully reject history (avoids edge frying)
			confParms.localParam0[2] = 0.35f;					// noise deadzone: ignore sub-noise relative diffs so stable surfaces keep full history
			confParms.localParam0[3] = cbActive ? (float)( 1 + ( (int)tr.frameCount & 1 ) ) : 0.0f;	// H6g: checkerboard parity (0 = off, packed-read for traced cells)
			confParms.windowCoord[2] = -1.0f;					// VK top-down: flip the velocity row (ssr_temporal convention)
			r->GpuScopeBegin( "rtgi.conf" );		// r_vkGpuTime 2: H6f history-confidence pass
			r->BeginTargetPass( rhiRtgiConfRT, NULL );
			RB_RHI_BindRTImage( r, 1, giPrevDenoised );			// unit 1 = last frame's denoised GI (YCoCg)
			RB_RHI_BindRTImage( r, 2, nrdVel );					// unit 2 = motion vectors at GI res
			RB_RHI_DrawFullscreen( r, confProg, confParms, r->GetRenderTargetImage( rhiRtgiRayRT ) );	// unit 0 = this frame's raw gather
			r->EndPass();
			r->GpuScopeEnd();
			giConfImg = r->GetRenderTargetImage( rhiRtgiConfRT );
		}
	}
	return giConfImg;
}

// H6b (RB_RHI_RtgiPass): the NRD REBLUR_DIFFUSE denoise of the gather, mirroring RB_RHI_RtaoPass's; sets
// rhiRtgiDenoisedThisView.
static void RB_RHI_RtgiDenoise( rhi::RHI *r, const viewDef_t *viewDef, int rw, int rh, float resScale, float radius, bool cbActive,
                                rhi::RenderTargetHandle giGuideRT, rhi::ImageHandle nrdVel, rhi::ImageHandle giConfImg ) {
	rhi::RtaoDenoiseArgs da;
	memset( &da, 0, sizeof( da ) );
	da.giMode = true;								// denoise GI radiance (REBLUR_DIFFUSE), not RTAO occlusion
	da.rayRT = rhiRtgiRayRT;						// att0 = RGBA16F radiance+hitdist; guides in att1/att2
	// resScale path: guides ride in the gather MRT (att1/att2). Checkerboard: radiance is half-packed, so
	// the guides come from the full-res rtgi_guides pass instead (same att1/att2 layout). da.checkerboard =
	// constant BLACK (1); the gather already packed the left half to match NRD's frameIndex parity.
	const bool cbDenoise = cbActive && giGuideRT != 0;
	da.viewzRT  = cbDenoise ? giGuideRT : rhiRtgiRayRT;	da.viewzAtt  = 1;
	da.normalRT = cbDenoise ? giGuideRT : rhiRtgiRayRT;	da.normalAtt = 2;
	da.checkerboard = cbDenoise ? 1 : 0;			// 1 = BLACK (constant); NRD flips per frameIndex
	da.velImage = nrdVel;
	da.w = rw;	da.h = rh;
	memcpy( da.viewToClip,  viewDef->unjitteredProjectionMatrix, sizeof( da.viewToClip ) );
	memcpy( da.worldToView, viewDef->worldSpace.modelViewMatrix, sizeof( da.worldToView ) );
	memcpy( da.viewToClipPrev,  rhiRtgiPrevValid ? rhiRtgiPrevProj : da.viewToClip,  sizeof( da.viewToClipPrev ) );
	memcpy( da.worldToViewPrev, rhiRtgiPrevValid ? rhiRtgiPrevView : da.worldToView, sizeof( da.worldToViewPrev ) );
	da.jitterX = -viewDef->jitter[0] * resScale;
	da.jitterY =  viewDef->jitter[1] * resScale;
	da.jitterPrevX = rhiRtgiPrevValid ? -rhiRtgiPrevJitter[0] * resScale : da.jitterX;
	da.jitterPrevY = rhiRtgiPrevValid ?  rhiRtgiPrevJitter[1] * resScale : da.jitterY;
	da.mvScaleX = -1.0f;	da.mvScaleY = 1.0f;
	da.hitDistA = 0.5f * radius;	da.hitDistB = 0.1f;		// MUST match rtgi_ray.frag's normHitDist
	{	// GI ReBLUR history cap (ghosting vs noise lever); R0: r_rtgiHistoryMs = the same window in time
		int mainF = 0, fastF = 0;
		RB_RHI_NrdHistoryFrames( r_rtgiHistory.GetInteger(), r_rtgiHistoryMs.GetFloat(), 6, mainF, fastF );
		da.maxAccumFrames = mainF;
		da.fastFrames = ( r_rtgiHistoryMs.GetFloat() > 0.0f ) ? fastF : 0;
	}
	da.fastClampSigma = r_rtgiFastClamp.GetFloat();			// R0: 2.0 = NRD default (today)
	da.confImage = giConfImg;								// H6f: IN_DIFF_CONFIDENCE (0 = not provided this frame)
	da.denoisingRange = 20000.0f;
	da.frameIndex = (unsigned int)tr.frameCount;
	da.reset = !rhiRtgiPrevValid || RB_RHI_NrdHistoryReset( viewDef );	// R0: + camera cut / teleport
	r->GpuScopeBegin( "rtgi.denoise" );						// r_vkGpuTime 2: NRD REBLUR_DIFFUSE denoise dispatches
	rhiRtgiDenoisedThisView = r->RtaoDenoise( da );			// giMode -> GI diffuse denoise into GetRtgiOutputImage
	r->GpuScopeEnd();
}

static bool RB_RHI_FlashBounceEnsure( rhi::RHI *r, int gw, int gh, const char *gatherShader,
		rhi::ShaderHandle &vplProg, rhi::ShaderHandle &gatherProg, rhi::ShaderHandle &upProg );
static void RB_RHI_FlashBounceVpls( rhi::RHI *r, rhi::RenderParams &fp, rhi::ShaderHandle vplProg, idImage *depthImg, const char *scope );
static void RB_RHI_FlashBounceGather( rhi::RHI *r, rhi::RenderParams &fp, rhi::ShaderHandle gatherProg, rhi::ShaderHandle upProg,
		idImage *depthImg, rhi::ImageHandle albedoImg, rhi::ImageHandle matImg, const char *gatherScope, const char *upScope );

static void RB_RHI_RtgiPass( rhi::RHI *r, const viewDef_t *viewDef ) {
	rhiRtgiFlashThisView = false;		// r_rtFlashBounce on the RT tier: decided with the lights, below
	rhiRtgiRanThisView = false;
	rhiRtgiDenoisedThisView = false;	// reset on every early-out (the apply gates on it)
	rhiRtgiAppliedThisView = false;		// re-armed each view: the apply fires once from whichever site is first
	// ReSTIR DI auto-claim (docs/rtx-restir-di.md): DI borrows the single shared REBLUR_GI NRD instance, so GI
	// stands down entirely while DI is enabled - DI then reliably owns the slot without the user juggling cvars.
	// Interim: GI and DI are mutually exclusive until DI gets its own NRD instance (DI is debug-only for now).
	if ( !r_rtgi.GetBool() || r_rtReStirDI.GetBool() || rhi::GetActiveBackendType() != rhi::BT_VULKAN ) {
		return;
	}
	const bool fullscreenView = viewDef->isWindowView;	// the primary scene view (set by RenderScene)
	if ( !viewDef->viewEntitys || viewDef->isSubview || !fullscreenView ) {
		return;
	}
	if ( globalImages->currentDepthImage->uploadWidth <= 0
			|| !rhiNormalReadyThisView || rhiNormalResultRT == 0 ) {
		return;		// needs the sealed depth + the bump-mapped normal G-buffer (same as RTAO)
	}
	const unsigned long long tlas = r->GetTlasAddress();
	const unsigned long long geoTable = r->GetRtGeoTableAddress();
	if ( tlas == 0 || geoTable == 0 ) {
		return;		// no RT scene / geo table yet (non-RT hardware, or the world build hasn't run)
	}
	rhi::ShaderHandle prog = r->LoadShader( "rtgi_ray" );
	if ( !prog ) {
		return;
	}

	const int w = viewDef->viewport.x2 - viewDef->viewport.x1 + 1;
	const int h = viewDef->viewport.y2 - viewDef->viewport.y1 + 1;
	// r_rtgiResScale: trace the gather at a fraction of the screen - bounce light is very low-frequency, so
	// a reduced-res gather + bilinear upscale is nearly free of visible quality but the biggest cost lever (a
	// full-res single sample was ~4 ms). The debug overlay upscales via smaa_copy; H6b's NRD runs at this res.
	// H6g checkerboard: trace a full-res horizontal checkerboard (half the pixels, packed left) instead of a
	// uniform downscale — sharp edges at ~half the rays. Needs the velocity MRT (NRD IN_MV) and a full-res
	// guide pass; falls back to resScale if the velocity is missing. When active the gather target is FULL res
	// (the left half holds the packed samples), so the resScale downscale is bypassed.
	const bool cbActive = r_rtgiCheckerboard.GetBool() && rhiNormalVelThisView && rhiNormalReadyThisView;
	const float resScale = idMath::ClampFloat( 0.25f, 1.0f, r_rtgiResScale.GetFloat() );
	// resScale is the RTGI internal resolution for BOTH paths; checkerboard just traces half of those pixels
	// (so its sharp-edge win is greatest at resScale 1, softer as resScale drops - it is a res, not a fixed).
	int rw = (int)( w * resScale + 0.5f );
	int rh = (int)( h * resScale + 0.5f );
	if ( rw < 1 ) rw = 1;
	if ( rh < 1 ) rh = 1;
	if ( cbActive ) { rw &= ~1; if ( rw < 2 ) rw = 2; }		// even width: the 2x1 checkerboard packs cleanly into the left half
	// (re)create the RGBA16F radiance MRT on first use / resize / scale change / lost context.
	if ( !RB_RHI_EnsureRTWith( r, rhiRtgiRayRT, rhiRtgiW, rhiRtgiH, rw, rh, false, [&]() { return r->CreateRenderTargetRtgiMrt( rw, rh ); } ) ) {
		return;
	}

	float invView[16];
	if ( !RB_RHI_InvertMatrix( viewDef->worldSpace.modelViewMatrix, invView ) ) {
		return;
	}
	const float *proj  = viewDef->projectionMatrix;
	const float invP00 = ( proj[0] != 0.0f ) ? 1.0f / proj[0] : 1.0f;
	const float invP11 = ( proj[5] != 0.0f ) ? 1.0f / proj[5] : 1.0f;
	const float radius = idMath::ClampFloat( 8.0f, 4096.0f, r_rtgiRadius.GetFloat() );
	const float giFrameIndex = (float)( tr.frameCount & 0xFFFF );	// IGN reorientation, same as RTAO
	const int uploadW = globalImages->currentDepthImage->uploadWidth;
	const int uploadH = globalImages->currentDepthImage->uploadHeight;

	rhi::RenderParams parms;
	memset( &parms, 0, sizeof( parms ) );
	RB_RHI_IdentityMvp( parms.mvpMatrix );
	memcpy( parms.modelViewMatrix, invView, sizeof( invView ) );	// u_modelViewMatrix = view->world
	RB_RHI_PackAddr( &parms.rtParms[0], tlas );	// bit-cast, NOT a value cast
	memcpy( &parms.rtParms[2], &geoTable, sizeof( geoTable ) );		// rtParms.z/w = geo table (bit-cast)
	parms.localParam0[0] = invP00;
	parms.localParam0[1] = invP11;
	parms.localParam0[2] = radius;
	parms.localParam0[3] = idMath::ClampFloat( 0.0f, 16.0f, r_rtgiEmissiveClamp.GetFloat() );	// emissive peak clamp (pre-NRD variance cut)
	parms.localParam1[0] = giFrameIndex;
	parms.localParam1[1] = r_rtgiShadow.GetBool() ? 1.0f : 0.0f;	// H6d: dominant-light shadow ray at the bounce hit
	// H6g checkerboard parity: 0 = off (resScale path), 1 = even frame, 2 = odd frame. The gather packs the
	// left half of the rw x rh buffer accordingly; NRD's constant BLACK mode + frameIndex reconstructs it (the
	// screenCorrection/depthTexRecip below are the same resScale mapping). MUST use the same frameIndex NRD gets.
	parms.localParam1[2] = cbActive ? (float)( 1 + ( (int)tr.frameCount & 1 ) ) : 0.0f;
	parms.localParam1[3] = 0.004f;					// ray origin pulled toward the eye per unit depth (crease-leak fix)
	// the bounce direction uses an R2 low-discrepancy sequence advanced by the frame index (rtgi_bounce.glsl); the
	// frame index already rides u_localParam1.x (set above), so nothing to hoist here. (Replaced the IGN golden-angle
	// reorientation, whose diagonal streaked - see rtgi_bounce.glsl.)
	// the gather runs at rw x rh: gl_FragCoord -> [0,1] uv is 1/rw, and -> the full-res depth tc carries
	// the (w/rw) stretch (mirrors RB_RHI_RtaoPass / RB_RHI_SSAOPass's scaled march). At scale 1: 1/w, 1/uploadW.
	parms.screenCorrection[0] = 1.0f / rw;
	parms.screenCorrection[1] = 1.0f / rh;
	parms.depthTexRecip[0] = ( (float)w / rw ) / uploadW;
	rhi::FillDepthParms( parms, backEnd.viewDef ? backEnd.viewDef->projectionMatrix : NULL );	// this view's depth -> view z pair
	parms.depthTexRecip[1] = ( (float)h / rh ) / uploadH;
	parms.windowCoord[2] = -1.0f;					// VK-only pass: top-down view-Y sign
	parms.windowCoord[3] = r_rtLightTextures.GetBool() ? 1.0f : 0.0f;	// Stage G: the bounce hit samples each light's cookie + falloff textures

	// scene lights to shade the hit (shared buffer with RT reflections / volumetrics; cached per view)
	unsigned long long giLightAddr = 0;
	const int giNumLights = RB_RHI_GatherSceneLights( r, viewDef, &giLightAddr );
	memcpy( &parms.color[0], &giLightAddr, sizeof( giLightAddr ) );	// color.xy = light-buffer device address
	parms.color[2] = (float)giNumLights;
	parms.color[3] = RB_RHI_SceneAmbientRowsBits();	// r_rtgiAmbient fold: the ambient rows the hit is also lit by (bit-cast; 0 = none)
	parms.diffuseModifier[0] = idMath::ClampFloat( 0.0f, 16.0f, r_rtgiEmissive.GetFloat() );	// self-illum glow scale
	if ( r_rtEmissiveLighting.GetBool() && R_RtEmissiveTableAddress( NULL, NULL, NULL ) != 0 ) {
		parms.diffuseModifier[0] = 0.0f;			// emissive mode: the emitters are sampled as lights; glow at a bounce hit would count them twice
	}
	parms.diffuseModifier[1] = idMath::ClampFloat( 0.0f, 8.0f, r_rtgiLightScale.GetFloat() );	// diffuse brightness at the hit
	parms.diffuseModifier[2] = 1.0f;				// confine each light to its Doom projection volume (RR16c-style)
	parms.diffuseModifier[3] = ( giNumLights > 0 ) ? 1.0f : 0.0f;	// real-lights enable
	// r_rtFlashBounce on the RT tier (docs/rtx-restir-di.md "Weapon-light bounce"): the weapon lights' bounce is rebuilt every
	// frame from virtual point lights (no history, no lag), so this gather - whose result goes through the GI denoiser and
	// trails the beam - skips them (u_particleRadius.x, rtgi_ray.frag). Decided before the trace, resources included, so a
	// failed allocation leaves them in the GI as before instead of dropping their bounce.
	rhi::ShaderHandle flashVplProg = 0, flashGatherProg = 0, flashUpProg = 0;
	const bool flashRt = r_rtFlashBounce.GetBool() && r_rtReStirDIDynamicForward.GetBool() && r_rtgiDebug.GetInteger() == 0
		&& giLightAddr != 0 && s_sceneFastRowCount > 0
		&& RB_RHI_FlashBounceEnsure( r, rw, rh, "rtgi_flashbounce", flashVplProg, flashGatherProg, flashUpProg );
	parms.particleRadius[0] = flashRt ? 1.0f : 0.0f;
	// RT irradiance cache (docs/rtx-irradiance-cache.md): the bounce's multi-bounce feedback; slot address in u_alphaTest.xy
	// (u_particleRadius carries the IGN rotation here). Off (default) packs nothing and the shader never touches it.
	const bool giCache = RB_RHI_RtgiCacheBegin( r, viewDef, false );	// the standalone RTGI pass has no DI direct estimate at P: indirect-only (C2)
	// movers never teach the cache: the gather tells them from the camera's own motion (last frame's view matrix + the
	// full-res velocity MRT on unit 10, flag 8); without a velocity this view every pixel may teach (static scenes)
	const rhi::ImageHandle giCacheVel = ( giCache && rhiNormalVelThisView ) ? r->GetRenderTargetImage3( rhiNormalResultRT ) : 0;
	if ( giCache ) {
		memcpy( parms.prevMvpMatrix, rhiRtgiPrevValid ? rhiRtgiPrevView : viewDef->worldSpace.modelViewMatrix, sizeof( parms.prevMvpMatrix ) );
		if ( giCacheVel != 0 ) { rhiRtgiCache.parms.flags |= 8u; }
		RB_RHI_RtgiCachePack( parms, rhiRtgiCache.parms, false );
	}

	r->GpuScopeBegin( "rtgi.ray" );					// r_vkGpuTime 2: the one-bounce ray trace + hit shading
	// Checkerboard packs every traced sample into the LEFT HALF of the buffer; NRD (BLACK mode, x>>1) and
	// the confidence pass read only that half, so the right half is written and immediately thrown away —
	// its fragments sample depth+normal and early-out (rtgi_ray.frag) for nothing. Restrict the draw to the
	// left half: mathematically identical (the right half is unread), skipping ~half the ray-pass fragments.
	// The shader keeps its own right-half early-out as the correctness guarantee if a backend ignores this.
	// Skipped under r_rtgiDebug (the overlay blits the whole gather buffer, so the right half must stay valid).
	if ( cbActive && r_rtgiDebug.GetInteger() == 0 ) {
		r->SetNextTargetPassArea( 0, 0, rw / 2, rh );
	}
	r->BeginTargetPass( rhiRtgiRayRT, NULL );
	RB_RHI_BindUnit( 0, globalImages->currentDepthImage );
	RB_RHI_BindRTUnit( r, 1, rhiNormalResultRT );
	// unit 10 = the velocity for the cache's mover test (white placeholder keeps the set complete; sampled only with flag 8)
	if ( giCacheVel != 0 ) { RB_RHI_BindRTImage( r, 10, giCacheVel ); } else { RB_RHI_BindUnit( 10, globalImages->whiteImage ); }
	RB_RHI_DrawFullscreen( r, prog, parms, 0 );		// set 2 (bindless materials) is auto-bound by the backend
	r->EndPass();
	r->GpuScopeEnd();
	rhiRtgiRanThisView = true;
	rhiRtgiDenoisedThisView = false;
	if ( giCache ) {
		RB_RHI_RtgiCacheResolve( r );				// fold this frame's accumulated bounce estimates into the cells
	}
	if ( flashRt ) {
		// the gather rebuilds each pixel exactly as the ray pass does (its packing: inverse view, inverse projection, the
		// rw x rh -> depth / normal mapping, the view-Y sign), unpacked even under checkerboard: every rw x rh pixel, the
		// size of the denoised GI the apply reads. The VPL pass reads the DI gather's packing: the geometry table moves to
		// u_particleRadius.xy and the bounce light scale to u_pbrParms.w.
		rhi::RenderParams fp = parms;
		fp.particleRadius[0] = fp.particleRadius[1] = fp.particleRadius[2] = fp.particleRadius[3] = 0.0f;
		memcpy( &fp.particleRadius[0], &geoTable, sizeof( geoTable ) );
		fp.pbrParms[3] = parms.diffuseModifier[1];
		RB_RHI_FlashBounceVpls( r, fp, flashVplProg, globalImages->currentDepthImage, "rtgi.flash.vpl" );
		RB_RHI_FlashBounceGather( r, fp, flashGatherProg, flashUpProg, globalImages->currentDepthImage, 0, 0, "rtgi.flash.gather", "rtgi.flash.up" );
		rhiRtgiFlashThisView = true;
	}

	// H6g: full-res NRD guides for checkerboard (the half-packed gather can't carry them)
	const rhi::RenderTargetHandle giGuideRT = cbActive ? RB_RHI_RtgiGuides( r, invView, w, h, rw, rh, uploadW, uploadH ) : 0;

	// ---- H6b: NRD REBLUR_DIFFUSE denoise (docs/rtx-rtgi.md), mirroring RB_RHI_RtaoPass's denoise ----
	// Needs the velocity MRT (r_fsr / r_motionVectors) for IN_MV; without it the raw gather is used (grainy).
	rhi::ImageHandle giVelImg = ( rhiNormalVelThisView && rhiNormalReadyThisView )
		? r->GetRenderTargetImage3( rhiNormalResultRT ) : 0;
	if ( giVelImg != 0 ) {
		const rhi::ImageHandle nrdVel = RB_RHI_RtgiVelocityAtRes( r, giVelImg, w, h, rw, rh );

		const rhi::ImageHandle giConfImg = RB_RHI_RtgiConfidence( r, rw, rh, cbActive, nrdVel );

		RB_RHI_RtgiDenoise( r, viewDef, rw, rh, resScale, radius, cbActive, giGuideRT, nrdVel, giConfImg );
	}
	// stage this frame's camera for next frame's GI reprojection (un-jittered, as passed)
	memcpy( rhiRtgiPrevProj, viewDef->unjitteredProjectionMatrix, sizeof( rhiRtgiPrevProj ) );
	memcpy( rhiRtgiPrevView, viewDef->worldSpace.modelViewMatrix, sizeof( rhiRtgiPrevView ) );
	rhiRtgiPrevJitter[0] = viewDef->jitter[0];
	rhiRtgiPrevJitter[1] = viewDef->jitter[1];
	rhiRtgiPrevValid = true;

	RB_RHI_ForgetTexBinds();
	RB_RHI_ApplyViewScissor( r, viewDef );	// R6: re-apply the live scissor (cache + hw), see RB_RHI_RtaoPass
}

/*
===================
RB_RHI_ReStirDIPass

ReSTIR DI (docs/rtx-restir-di.md), RTGI architecture: a FRESH 1-spp direct-lighting gather each frame
(no persistent reservoir, no hand-rolled temporal), then the shared NRD REBLUR_DIFFUSE denoise + a
history-confidence pass own ALL the temporal accumulation (that is what kills the moving-object trails).
Per pixel the gather masks the view weapon, picks ONE light from the in-range set by weighted reservoir
sampling over M candidates, traces ONE visibility ray, and writes the unbiased direct irradiance into an
NRD guide MRT (YCoCg radiance+hitdist / viewZ / normal). The denoise borrows the GI slot (NRD_ID_REBLUR_GI
-> GetRtgiOutputImage), so it stands down unless RTGI and RTAO both stood down this frame (one instance,
shared history) and the velocity MRT is present (r_fsr / r_motionVectors). Nothing in the lit scene
consumes the result yet - the scene is byte-identical unless r_rtReStirDIDebug shows the buffer. Gated
behind r_rtReStirDI; VK + RT hardware only; needs the sealed depth + bump-normal G-buffer (shared with RTAO).
===================
*/
// Re-apply the full view scissor FOR REAL (cache + hardware). A mid-scene pass chain that ends with a bare
// `backEnd.currentScissor = viewDef->scissor` only updates the cache: the backend saves / restores the scissor around
// each target pass, so after the chain the live scissor is whatever the last scene draw before it set - under the DI
// apply that is the last world zfill surface's rect. The deferred weapon depth fill (phase 1) then draws a surface whose
// rect EQUALS the cached full view, skips SetScissor, and lands clipped to that prop's rect: a black weapon except where
// the rect happened to cover it, with straight "scissor" cuts (2026-10-12).
static void RB_RHI_ApplyViewScissor( rhi::RHI *r, const viewDef_t *viewDef ) {
	backEnd.currentScissor = viewDef->scissor;
	r->SetScissor( viewDef->viewport.x1 + backEnd.currentScissor.x1,
	               viewDef->viewport.y1 + backEnd.currentScissor.y1,
	               backEnd.currentScissor.x2 + 1 - backEnd.currentScissor.x1,
	               backEnd.currentScissor.y2 + 1 - backEnd.currentScissor.y1 );
}

// RB_RHI_ReStirDIPass: the view-level constants its stage helpers share (filled once per view, read-only after -
// RB_RHI_ReStirDIApplyParms fills the three apply fields)
/*
===================
DLSS Ray Reconstruction: the noisy path (docs/dlss-ray-reconstruction.md RR2)

r_dlssRR hands the Path Tracing tier's frame to Ray Reconstruction at the DLSS resolve instead of Super Resolution.
RR denoises and upscales in one network, so the DI pass keeps its 1-spp signal raw for it: the gather runs at the full
render resolution with no checkerboard, NRD (direct light + the separate GI bounce), the history gradient and the
disocclusion boost are skipped, and the bounce / light-pick random numbers are re-seeded every frame (the per-pixel
low-discrepancy sequence is correlated across frames, which RR would keep as a pattern). The apply then lights the scene
with the raw gathers. Needs the DLSS path (r_dlss, the PT tier's DI apply) on the primary view; off, nothing changes.
===================
*/
idCVar r_dlssRR( "r_dlssRR", "0", CVAR_RENDERER | CVAR_ARCHIVE | CVAR_BOOL,
	"DLSS Ray Reconstruction (Vulkan, NVIDIA RTX, Path Tracing tier, with r_dlss): denoise + upscale the raw path-traced "
	"lighting in one network instead of NRD + DLSS Super Resolution. Uses r_dlssMode for the render size. Off = unchanged" );
idCVar r_dlssRRPreset( "r_dlssRRPreset", "0", CVAR_RENDERER | CVAR_ARCHIVE | CVAR_INTEGER,
	"DLSS Ray Reconstruction model: 0 the library's default, 1 D, 2 E, 3 F", 0, 3 );


// RR runs on this view: the primary scene view, DLSS selected, RR available, and the PT tier's DI lights the scene.
// While r_dlssRR is on, the console says once per change whether it is active or what it waits for.
static bool RB_RHI_DlssRRWanted( rhi::RHI *r, const viewDef_t *viewDef ) {
	static int lastWhy = -1;
	if ( !r_dlssRR.GetBool() ) {
		lastWhy = -1;
		return false;
	}
	if ( viewDef != tr.primaryView || !viewDef->isWindowView || viewDef->isSubview ) {
		return false;
	}
	int why = 0;
	if ( rhi::GetActiveBackendType() != rhi::BT_VULKAN ) {
		why = 1;
	} else if ( !r_rtReStirDI.GetBool() || !r_rtReStirDIApply.GetBool() || r_rtReStirDIDebug.GetBool() ) {
		why = 2;
	} else if ( R_TemporalUpscaler() != TU_DLSS ) {
		why = 3;
	} else if ( !r->RayReconstructionAvailable() ) {
		why = 4;
	}
	if ( why != lastWhy ) {
		static const char *msg[5] = {
			"active - Ray Reconstruction denoises + upscales the Path Tracing tier at the DLSS resolve",
			"inactive - Vulkan only",
			"inactive - needs the Path Tracing tier's direct lighting (r_rtReStirDI 1, r_rtReStirDIApply 1, r_rtReStirDIDebug 0)",
			"inactive - the DLSS path is not running this frame",
			"inactive - Ray Reconstruction is unavailable here (see the line above)"
		};
		common->Printf( "r_dlssRR: %s\n", msg[why] );
		lastWhy = why;
	}
	return why == 0;
}

// a per-frame random seed in the 16-bit range the gather's frame-index uniform carries (murmur3's finalizer)
static float RB_RHI_DlssRRFrameSeed( void ) {
	unsigned int h = (unsigned int)tr.frameCount;
	h ^= h >> 16;	h *= 0x85ebca6bu;	h ^= h >> 13;	h *= 0xc2b2ae35u;	h ^= h >> 16;
	return (float)( h & 0xFFFFu );
}

struct diPassCtx_t {
	const viewDef_t *viewDef;
	idImage *diDepthImg;
	int w, h, rw, rh, uploadW, uploadH;
	float resScale, cbParity;
	bool cbActive, shMode, diFullTarget, combineGI, diApply;
	unsigned long long lightAddr, tlas, geoTable;
	int numLights;
	float invView[16];
	float invP00, invP11;
	float diHitScale;
	rhi::ImageHandle diAlbedoImg, diMatImg;
};

// RB_RHI_ReStirDIPass: the R3a disocclusion boost's per-view state (RB_RHI_ReStirDIBoostBegin / BoostParms / BoostSide fill it)
struct diBoost_t {
	int boostK;
	rhi::ShaderHandle boostProg, youngProg;
	bool boostWant, boostAll, boostSide, boostRun, diGiSide;
};

// the gather MRT pair at the gather res (recreated on loss / resize); false = no targets this frame
static bool RB_RHI_ReStirDIEnsureTargets( rhi::RHI *r, int rw, int rh ) {
	// the pair lives and dies together (a lost context, a resolution change); the caller picks this frame's slot
	// (rhiReStirDIRT / PrevRT) from the pair right after, so only the failure path has to zero them
	bool kept = true;
	if ( !RB_RHI_EnsurePairWith( r, rhiReStirDIPairRT[0], rhiReStirDIPairRT[1], rhiReStirDIW, rhiReStirDIH, rw, rh, &kept,
			[&]() { return r->CreateRenderTargetReStirDIMrt( rw, rh ); } ) ) {
		rhiReStirDIRT = 0;	rhiReStirDIPrevRT = 0;	rhiReStirDILastWritten = -1;	rhiReStirDIGatherPrevValid = false;
		return false;
	}
	if ( !kept ) {		// a fresh pair: no side data from last frame, the first gather writes slot 0
		rhiReStirDILastWritten = -1;
		rhiReStirDIGatherPrevValid = false;
	}
	return true;
}

// the gather's uniforms: lights, visibility ray, resolution, cookies, perforated casters, the SH / spec-reshade mode
static void RB_RHI_ReStirDIGatherParms( const diPassCtx_t &c, rhi::RenderParams &parms ) {
	const int w = c.w;
	const int h = c.h;
	const int rw = c.rw;
	const int rh = c.rh;
	const int uploadW = c.uploadW;
	const int uploadH = c.uploadH;
	const float cbParity = c.cbParity;
	const bool shMode = c.shMode;
	const unsigned long long lightAddr = c.lightAddr;
	const unsigned long long tlas = c.tlas;
	const unsigned long long geoTable = c.geoTable;
	const int numLights = c.numLights;
	const float *invView = c.invView;
	const float invP00 = c.invP00;
	const float invP11 = c.invP11;
	const float diHitScale = c.diHitScale;
	memset( &parms, 0, sizeof( parms ) );
	RB_RHI_IdentityMvp( parms.mvpMatrix );
	memcpy( parms.modelViewMatrix, invView, sizeof( parms.modelViewMatrix ) );		// u_modelViewMatrix = view->world
	memcpy( &parms.color[0], &lightAddr, sizeof( lightAddr ) );			// color.xy = light-buffer device address
	parms.color[2] = (float)numLights;									// color.z = light count
	// visibility ray: scene TLAS into rtParms.xy (bit-cast, rtao/interaction idiom), .z = normal offset,
	// .w = max length. 0 (no RT scene this frame) leaves rtParms.xy = 0 -> the shader skips the ray (unshadowed).
	if ( tlas != 0 ) {
		RB_RHI_PackAddr( &parms.rtParms[0], tlas );	// bit-cast, NOT a value cast
		parms.rtParms[2] = r_rtSunShadowOffset.GetFloat();				// ray-origin normal offset (shared with mode 4)
		parms.rtParms[3] = 100000.0f;									// max shadow-ray length
	}
	// the projection's shear terms = this frame's FSR2 jitter: diSurfacePw unprojects the ray origin with them, like
	// rtshadow_ray.frag (u_contactParms2 is the contact-shadow lane, unused by the DI shaders). Without the jitter the
	// rebuilt origin swims under the depth texel each frame and far terrain self-shadows in a crawl (issue #25).
	if ( c.viewDef != NULL ) {
		parms.contactParms2[0] = c.viewDef->projectionMatrix[8];
		parms.contactParms2[1] = c.viewDef->projectionMatrix[9];
	}
	parms.contactParms2[3] = idMath::ClampFloat( 0.0f, 0.02f, r_rtShadowOriginDistScale.GetFloat() );	// origin offset per unit of view distance
	// NRD ReblurHitDistanceParameters for direct lighting: the "hit distance" is the distance to the chosen
	// light, so A sets the world-space blur scale (ReBLUR divides by A+|viewZ|*B). Shader and denoise MUST use
	// the same A/B. A = 0.5*diHitScale, B = 0.1 (as rtgi_ray.frag). diHitScale ~ a room so typical light
	// distances don't saturate the normalized value.
	parms.localParam0[0] = invP00;
	parms.localParam0[1] = invP11;
	parms.localParam0[2] = (float)idMath::ClampInt( 0, 128, r_rtReStirDICandidates.GetInteger() );	// M candidates (0 = every light, exhaustive RIS)
	parms.localParam0[3] = diHitScale;									// NRD hit-distance A = 0.5 * this
	parms.localParam1[0] = rhiDlssRRNoisyThisView ? RB_RHI_DlssRRFrameSeed()	// RR2: re-seeded every frame (white in time)
		: (float)( tr.frameCount & 0xFFFF );							// RNG decorrelation per frame
	parms.texGen0S[0] = (float)idMath::ClampInt( 1, 16, r_rtEmissiveSamples.GetInteger() );	// emitter area samples averaged per shade (far-field, restir_di_shade.glsl)
	parms.texGen0S[1] = r_rtEmissiveCheapTarget.GetBool() ? 1.0f : 0.0f;	// emitter candidates weighed analytically (diTargetLight)
	parms.texGen0S[2] = (float)idMath::ClampInt( 0, 511, r_rtDiGatherProfile.GetInteger() );	// DIAG: restir_di_prof's removal bits (0 in every other program)
	parms.texGen0S[3] = 0.0f;	// restir_di.frag diOpaqueZero: ALWAYS 0 (an exact late re-derivation the shader compiler cannot merge away)
	parms.localParam1[2] = cbParity;									// checkerboard parity (0 = off)
	// gather runs at rw x rh: gl_FragCoord -> [0,1] uv is 1/rw, -> the full-res depth tc carries the (w/rw)
	// stretch (mirrors RB_RHI_RtgiPass). At scale 1 + no checkerboard: 1/w, 1/uploadW (unchanged).
	parms.screenCorrection[0] = 1.0f / rw;
	parms.screenCorrection[1] = 1.0f / rh;
	parms.depthTexRecip[0] = ( (float)w / rw ) / uploadW;
	parms.depthTexRecip[1] = ( (float)h / rh ) / uploadH;
	rhi::FillDepthParms( parms, backEnd.viewDef ? backEnd.viewDef->projectionMatrix : NULL );
	parms.windowCoord[2] = -1.0f;										// VK-only pass: top-down view-Y sign
	parms.windowCoord[3] = r_rtLightTextures.GetBool() ? 1.0f : 0.0f;	// Stage G: sample each light's cookie + falloff textures

	// Perforated casters (r_rtPerforatedShadows): every visibility ray takes the grate-aware walk (restir_di_shade.glsl
	// traceVisibility) - no per-view box list, every pixel picks its own light and the hardware BVH is the gate.
	// windowCoord.x = grates on, .y = strength; particleRadius.xy = geo table (grate candidates -> coverage texture).
	if ( tlas != 0 && geoTable != 0 && r_rtPerforatedShadows.GetBool() && r_shadowMapPerforated.GetBool() ) {
		parms.windowCoord[0] = 1.0f;
		parms.windowCoord[1] = idMath::ClampFloat( 0.0f, 1.0f, r_shadowMapPerforatedStrength.GetFloat() );
	}
	// Soft grate shadows (r_rtShadowBlur parity, restir_di_shade.glsl traceVisibility): the visibility ray averages a
	// grate's coverage over the footprint the hybrid blur would spread its shadow across - same intensity (per light, in
	// the light buffer's flags bits 16-31) and curve. .x = on, .y = r_rtShadowBlurCurve. Off -> the hard texel test.
	if ( parms.windowCoord[0] > 0.5f && r_rtShadowBlur.GetBool() && r_rtShadowBlurIntensity.GetFloat() > 0.0f ) {
		parms.specularModifier[0] = 1.0f;
		parms.specularModifier[1] = r_rtShadowBlurCurve.GetFloat();
	}
	// the geo table rides particleRadius.xy for BOTH the grate candidates and the combined-GI bounce hits
	if ( geoTable != 0 ) {
		const unsigned int geoLo = (unsigned int)( geoTable & 0xFFFFFFFFull ), geoHi = (unsigned int)( geoTable >> 32 );
		memcpy( &parms.particleRadius[0], &geoLo, sizeof( geoLo ) );		// bit-cast, NOT a value cast
		memcpy( &parms.particleRadius[1], &geoHi, sizeof( geoHi ) );
	}
	// the direct term's light scale: the forward path's lightColor = lightScale * stage colour, the buffer carries
	// the raw stage colour, so the gather scales (the apply then remultiplies material + AO only)
	parms.shadowFalloffS[0] = backEnd.lightScale;
	// cookie mip selection (rt_light_tex.glsl): world size of one FULL-RES screen pixel per unit depth, so the
	// gather lands on the same mip the forward draw's screen-derivative LOD picks (Doom's black-bordered
	// cookies read dimmer on the blurred mips; mip 0 made DI brighter than forward on big floors)
	parms.shadowFalloffS[1] = 2.0f * invP00 / (float)w;
	// SH mode: no cosine in the gather, SH1 on loc 3. 2 = + full-res specular re-shade (r_rtReStirDISpecReshade): the
	// gather shades DIFFUSE-ONLY and demodulates by the diffuse share, so the buffer is pure incoming irradiance and the
	// apply can rebuild a sharp GGX highlight at full res. The gradient inherits this (gp = parms), so its re-shade matches.
	const bool specReshade = shMode && r_rtReStirDISpecReshade.GetBool();
	parms.shadowFalloffS[2] = specReshade ? 2.0f : ( shMode ? 1.0f : 0.0f );
	parms.shadowFalloffS[3] = 1.0f;										// R2: linear + raw hitDist out (ReLAX input)
}

// the folded RTGI one-bounce's uniforms (RB_RHI_RtgiPass's packing), when combineGI
static void RB_RHI_ReStirDIBounceParms( const diPassCtx_t &c, rhi::RenderParams &parms ) {
	const viewDef_t *viewDef = c.viewDef;
	const bool combineGI = c.combineGI;
	// With r_rtgi on, the RTGI one-bounce is folded into this gather (rtgi_bounce.glsl) so ONE NRD denoise and ONE
	// apply serve direct + indirect. RB_RHI_RtgiPass stands down while DI is on (the shared NRD slot), so this is the
	// ONLY place the bounce is produced under DI - r_rtgi alone switches it (the separate r_rtReStirDICombineGI knob is
	// retired: its 0 meant "no GI" while r_rtgi still stood RTAO down and the ambient reconcile still assumed GI). Uniforms mirror RB_RHI_RtgiPass's packing
	// (radius / emissive / clamp / light scale / shadow ray / eye pullback / the CPU-hoisted IGN rotation) plus
	// rtgi_apply's intensity and fog fade, so the bounce comes out as RTGI's own pass + apply would have made it.
	parms.specularParms[0] = combineGI ? 1.0f : 0.0f;
	if ( combineGI ) {
		RB_RHI_RtgiFogCoefs( viewDef, parms.specularParms[1], parms.specularParms[2] );
		// fast-changing lights stay forward for the DIRECT term (no lag); their one-bounce would still trail in the
		// shared NRD history, so the bounce skips them too - the forward path never had a bounce for them anyway
		parms.specularParms[3] = r_rtReStirDIDynamicForward.GetBool() ? 1.0f : 0.0f;
		parms.pbrParms[0] = r_rtgiRadius.GetFloat();
		parms.pbrParms[1] = idMath::ClampFloat( 0.0f, 16.0f, r_rtgiEmissive.GetFloat() );
		// EMISSIVE MODE (docs/rtx-experimental-lighting.md E2 v3): the emitters are rows of the scene-light buffer (gathered
		// above), nothing more to pack. While they light the scene the bounce's per-pixel "glow at the hit" term is OFF
		// (pbrParms.y = 0): a bounce ray landing on an emitter is the same direct emitter->P path the DI now estimates
		// properly, and would count it twice.
		if ( r_rtEmissiveLighting.GetBool() && R_RtEmissiveTableAddress( NULL, NULL, NULL ) != 0 ) {
			parms.pbrParms[1] = 0.0f;
		}
		parms.pbrParms[2] = idMath::ClampFloat( 0.0f, 16.0f, r_rtgiEmissiveClamp.GetFloat() );
		parms.pbrParms[3] = idMath::ClampFloat( 0.0f, 8.0f, r_rtgiLightScale.GetFloat() );
		parms.pbrParms2[0] = RB_RHI_SceneAmbientRowsBits();					// r_rtgiAmbient fold: the ambient rows (as RB_RHI_RtgiPass; bit-cast)
		parms.pbrParms2[1] = r_rtgiShadow.GetBool() ? 1.0f : 0.0f;			// H6d dominant-light shadow ray at the hit
		parms.pbrParms2[2] = 0.004f;										// eye pullback per unit depth (crease-leak fix)
		parms.pbrParms2[3] = idMath::ClampFloat( 0.0f, 8.0f, r_rtgiIntensity.GetFloat() );
		// the bounce direction uses an R2 low-discrepancy sequence advanced by the frame index (rtgi_bounce.glsl),
		// which already rides u_localParam1.x (set above) - nothing to hoist. (Replaced the IGN golden-angle
		// reorientation, whose diagonal streaked.)
	}
}

// Stage D: decides whether DI LIGHTS this view (c.diApply + the G-buffer albedo / material it shades with) and packs the material uniforms
static void RB_RHI_ReStirDIApplyParms( rhi::RHI *r, diPassCtx_t &c, rhi::RenderParams &parms ) {
	// Stage D apply mode (r_rtReStirDIApply): DI will LIGHT this view, so the gather shades with the G-buffer material
	// (albedo att3 + rough/metal/spec att1) and writes the demodulated radiance; the apply (RB_RHI_ReStirDIApply)
	// remultiplies and adds it at the opaque/translucent split, and RB_RHI_DrawWorld skips the forward draws of
	// every light the scene-light buffer covers. Needs the albedo prepass (wantAlbedo widened for it) and the apply
	// shader; the debug overlay owns the screen instead when it is on. Decided HERE (before the light loop) so the
	// suppression and the apply can never disagree within a view.
	c.diAlbedoImg = rhiNormalAlbedoThisView ? r->GetRenderTargetImage4( rhiNormalResultRT ) : 0;
	// NOTE: the gather runs BEFORE the decal-mask pass, so it cannot decal-resolve the material here. In the shipping
	// SH + spec-reshade path the gather's radiance is material-INDEPENDENT (it demodulates the diffuse share and strips
	// the cosine), so only the APPLY's material has to be decal-resolved -- done after the mask pass (RB_RHI_DrawView).
	c.diMatImg = rhiNormalAlbedoThisView ? r->GetRenderTargetImage2( rhiNormalResultRT ) : 0;
	c.diApply = r_rtReStirDIApply.GetBool() && !r_rtReStirDIDebug.GetBool()
		&& c.diAlbedoImg != 0 && c.diMatImg != 0 && r->LoadShader( "restir_di_apply" ) != 0;
	parms.localParam1[1] = r_pbr.GetBool() ? 1.0f : 0.0f;				// GGX metalness workflow vs Lambert-only
	// apply mode + the cheap-RIS-target flag packed in one slot: 0 = no apply, 1 = apply + cheap target, 2 = apply + full target.
	// Existing applyMode readers key on > 0.5, so 1 and 2 both read as "apply"; only the gather's candidate loop splits 1 vs 2.
	parms.localParam1[3] = c.diApply ? ( r_rtReStirDICheapTarget.GetBool() ? 1.0f : 2.0f ) : 0.0f;
	parms.diffuseModifier[0] = 1.0f - r_pbrMetalDiffuse.GetFloat();		// kd (interaction.frag u_pbrParms2.x)
	parms.diffuseModifier[1] = r_pbrSpecScale.GetFloat();				// dielectric-weighted lobe scale (u_pbrParms.w)
	parms.diffuseModifier[2] = r_pbrFireflyClamp.GetFloat();			// lobe ceiling (u_localParam1.w there)
	parms.diffuseModifier[3] = r_pbrEnvScale.GetFloat();				// metal environment floor (u_occlusionParms.w there)
}

// the velocity at the gather res: the full-res MRT velocity, downsampled to rw x rh when the gather runs reduced
static rhi::ImageHandle RB_RHI_ReStirDIVelocityAtRes( rhi::RHI *r, rhi::ImageHandle diVelImg, bool nrdFree, int w, int h, int rw, int rh ) {
	rhi::ImageHandle nrdVel = diVelImg;
	if ( diVelImg != 0 && nrdFree && ( rw != w || rh != h ) ) {
		// velocity for NRD IN_MV + the gradient / confidence reproject. At reduced res, downsample the full-res velocity
		// to rw x rh (smaa_copy = texture(src, uv)); at full res (rw==w) it is used directly.
		RB_RHI_EnsureRT( r, rhiReStirDIVelRT, rhiReStirDIVelW, rhiReStirDIVelH, rhi::IF_RG16F, rw, rh );
		rhi::ShaderHandle copyProg = rhiReStirDIVelRT ? r->LoadShader( "smaa_copy" ) : 0;
		if ( copyProg != 0 ) {
			rhi::RenderParams cp;
			memset( &cp, 0, sizeof( cp ) );
			RB_RHI_IdentityMvp( cp.mvpMatrix );
			cp.screenCorrection[0] = 1.0f; cp.screenCorrection[1] = 1.0f;
			r->GpuScopeBegin( "restir.di.vel" );		// r_vkGpuTime 2: velocity downsample to the gather res
			r->BeginTargetPass( rhiReStirDIVelRT, NULL );
			RB_RHI_DrawFullscreen( r, copyProg, cp, diVelImg );
			r->EndPass();
			r->GpuScopeEnd();
			nrdVel = r->GetRenderTargetImage( rhiReStirDIVelRT );
		}
	}
	return nrdVel;
}

// R3a boost: K, its two programs and the young ping-pong targets -> b.boostWant
static void RB_RHI_ReStirDIBoostBegin( rhi::RHI *r, int rw, int rh, bool diFullTarget, rhi::ImageHandle nrdVel, bool nrdFree, diBoost_t &b ) {
	// ---- R3a disocclusion boost (docs/rtx-restir-di.md Plan R3, r_rtReStirDIBoost): K picks + rays on YOUNG pixels. Needs
	// last frame's denoised output (still in the shared slot until this frame's denoise), the velocity at the gather res and,
	// for the same-surface test + the hysteresis bit, last frame's side copies (made below, as for the gradient) ----
	b.boostK = ( r_rtReStirDIBoost.GetInteger() > 1 ) ? idMath::ClampInt( 2, 4, r_rtReStirDIBoost.GetInteger() ) : 0;
	// the boost is a compiled VARIANT of the gather (restir_di_boost.frag): its K-pick arrays cost the plain gather ~0.7 ms
	// of occupancy even with nothing boosted, so the plain program carries none of it
	b.boostProg = ( b.boostK > 0 ) ? r->LoadShader( diFullTarget ? "restir_di_boost_full" : "restir_di_boost" ) : 0;
	b.youngProg = ( b.boostK > 0 ) ? r->LoadShader( "restir_di_young" ) : 0;
	// the per-pixel young reason (R8, gather layout) the boost pass reads back clustered (3x3 majority)
	if ( b.boostK > 0 && b.youngProg != 0 ) {
		RB_RHI_EnsurePair( r, rhiReStirDIYoungRT[0], rhiReStirDIYoungRT[1], rhiReStirDIYoungW, rhiReStirDIYoungH, rhi::IF_RGBA8, rw, rh, &rhiReStirDIYoungValid );
	}
	b.boostWant = b.boostK > 0 && b.boostProg != 0 && b.youngProg != 0 && rhiReStirDIYoungRT[0] != 0 && rhiReStirDIYoungRT[1] != 0 && nrdVel != 0 && nrdFree
		&& !rhiDlssRRNoisyThisView;		// RR2: no NRD history to be young against
	if ( !b.boostWant ) { rhiReStirDIYoungValid = false; }		// a gap breaks the age chain: next run starts with no holds
}

// R3a boost: the all / side verdicts and the hysteresis uniforms (u_tessParms) + last frame's view
static void RB_RHI_ReStirDIBoostParms( rhi::RHI *r, const viewDef_t *viewDef, bool diCut, bool diPrevSideValid, float diPrevCb, int diMainF, diBoost_t &b, rhi::RenderParams &parms ) {
	// R3a boost uniforms: everything is young on a cut / first DI frame / when the slot holds someone else's output (the
	// thresholds go to 1e6 and the side data is declared absent); otherwise ON below BoostHistory, OFF once past twice
	// that (capped at the history length, never below ON) - the hysteresis band that keeps a pixel's ray count steady.
	b.boostAll = b.boostWant && ( !rhiReStirDIPrevValid || diCut || r->GetRtgiOutputImage() == 0 );
	b.boostSide = b.boostWant && !b.boostAll && diPrevSideValid;
	{
		// r_rtReStirDIBoostHistory <= 0: the NRD-history trigger is OFF (only true disocclusion + screen entry count; the history
		// still ends the hysteresis) - a short NRD history over whole areas is what flickering / animated lights leave every
		// frame on purpose (the gradient resets them), and boosting those footprints cost ~1.4 ms standing still in a cave
		const bool  hTrig = r_rtReStirDIBoostHistory.GetFloat() > 0.0f;
		const float hOn   = hTrig ? idMath::ClampFloat( 1.0f, 63.0f, r_rtReStirDIBoostHistory.GetFloat() ) : 0.0f;	// 0: trigger off
		const float hBase = hTrig ? 2.0f * hOn : 4.0f;		// HOLD: frames a young pixel stays boosted (its own age, young ping-pong)
		const float hold  = idMath::ClampFloat( 1.0f, 63.0f, ( hBase < (float)diMainF ) ? hBase : (float)diMainF );
		parms.tessParms[0] = b.boostWant ? (float)b.boostK : 0.0f;
		parms.tessParms[1] = b.boostAll ? 1.0e6f : hOn;
		parms.tessParms[2] = hold;
		parms.tessParms[3] = b.boostSide ? diPrevCb : -1.0f;
		memcpy( parms.prevMvpMatrix, rhiReStirDIPrevValid ? rhiReStirDIPrevView : viewDef->worldSpace.modelViewMatrix, sizeof( parms.prevMvpMatrix ) );
	}
}

// R3a boost: the per-texel side record buffer -> b.boostRun, its address in u_texGen0T
static void RB_RHI_ReStirDIBoostSide( rhi::RHI *r, int rw, int rh, bool giSepWant, diBoost_t &b, rhi::RenderParams &parms ) {
	// The R3a boost's SIDE RECORD per texel (rhiReStirDIGiBuf, restir_di.frag DI_BOOST_SIDE_FLOATS): the plain gather writes it
	// for the clustered-young texels - the GI term it added (2026-11-02: the boost re-traced the whole bounce to rebuild it,
	// 2.4 ms of a 3.8 ms boost) and, since 2026-11-03, its candidate loop's result: the RIS numerator, its pick and the boost's
	// K - 1 extra picks, drawn in that same loop (the boost's own candidate loop was ~1.5 ms of its ~1.6 ms). The boost shades
	// the K picks from it: no candidate loop, no bounce. u_texGen0T = ( address lo, hi, row stride, cells ) bit-cast, all 0 =
	// off; the boost needs the record, so no buffer = no boost this frame.
	// FragmentStorageBarrier on both sides: this gather's writes after last frame's boost reads, the boost's reads after them.
	// The separate bounce (r_rtReStirDIGiSeparate, giSepWant) rides the same record: the gather stores [0..5] + [10] for EVERY texel
	// and restir_di_gicopy.frag reads them, so the buffer is needed with the boost off too.
	b.diGiSide = false;
	if ( b.boostWant || giSepWant ) {
		const int cells = rw * rh;
		if ( rhiReStirDIGiBuf != 0 && rhiReStirDIGiCells != cells ) {
			r->DestroyBuffer( rhiReStirDIGiBuf );
			rhiReStirDIGiBuf = 0;	rhiReStirDIGiAddr = 0;	rhiReStirDIGiCells = 0;
		}
		if ( rhiReStirDIGiBuf == 0 && cells > 0 ) {
			rhiReStirDIGiBuf   = RB_RHI_CreateDeviceBuffer( r, cells * 44, rhiReStirDIGiAddr );	// restir_di.frag DI_BOOST_SIDE_FLOATS 11
			rhiReStirDIGiCells = ( rhiReStirDIGiBuf != 0 ) ? cells : 0;
		}
		b.diGiSide = rhiReStirDIGiAddr != 0 && rhiReStirDIGiCells == cells;
	}
	b.boostRun = b.boostWant && b.diGiSide;
	if ( !b.boostRun ) { rhiReStirDIYoungValid = false; }		// no young pass this frame: the age chain restarts
	{
		unsigned int gs[4] = { 0u, 0u, 0u, 0u };
		if ( b.diGiSide ) {
			gs[0] = (unsigned int)( rhiReStirDIGiAddr & 0xFFFFFFFFull );	gs[1] = (unsigned int)( rhiReStirDIGiAddr >> 32 );
			gs[2] = (unsigned int)rw;										gs[3] = (unsigned int)rhiReStirDIGiCells;
			r->FragmentStorageBarrier();
		}
		memcpy( parms.texGen0T, gs, sizeof( gs ) );
	}
}

// the gather's inputs (units 0-10), bound once for the young pass and the gather alike
static void RB_RHI_ReStirDIBindGatherInputs( rhi::RHI *r, const diPassCtx_t &c, const diBoost_t &b, const rhi::ImageHandle diPrevSide[3], rhi::ImageHandle nrdVel ) {
	idImage *diDepthImg = c.diDepthImg;
	const bool diApply = c.diApply;
	const rhi::ImageHandle diAlbedoImg = c.diAlbedoImg;
	const rhi::ImageHandle diMatImg = c.diMatImg;
	const bool boostWant = b.boostWant;
	const bool boostAll = b.boostAll;
	const bool boostSide = b.boostSide;
	// the gather's inputs (units 0-10), bound once for the young pass and the gather alike (Vulkan binds are draw-time state)
	RB_RHI_BindUnit( 0, diDepthImg );
	RB_RHI_BindRTUnit( r, 1, rhiNormalResultRT );
	// units 2/3 = the G-buffer albedo + material for apply mode; white placeholders otherwise so the descriptor
	// set is always complete (the shader only samples them when u_localParam1.w > 0.5)
	if ( diApply ) {
		RB_RHI_BindRTImage( r, 2, diAlbedoImg );
		RB_RHI_BindRTImage( r, 3, diMatImg );
	} else {
		RB_RHI_BindUnit( 2, globalImages->whiteImage );
		RB_RHI_BindUnit( 3, globalImages->whiteImage );
	}
	// R3a inputs on units 4 / 5 / 6 / 9 / 10 / 11 - never 7 / 8 / 12, the interaction draws' depth-compare shadow samplers that
	// an unshadowed light inherits (the weapon-dark bug). White placeholders keep the descriptor set complete when the boost is
	// off or has no side data; the shaders sample them only when u_tessParms says so.
	{
		const rhi::ImageHandle prevDen = ( boostWant && !boostAll ) ? r->GetRtgiOutputImage() : 0;
		if ( prevDen ) { RB_RHI_BindRTImage( r, 4, prevDen ); } else { RB_RHI_BindUnit( 4, globalImages->whiteImage ); }
		if ( boostSide ) {
			RB_RHI_BindRTImage( r, 5, diPrevSide[0] );	// last frame's ( viewZ, lum )
			RB_RHI_BindRTImage( r, 6, diPrevSide[1] );	// last frame's packed normal
			RB_RHI_BindRTImage( r, 9, diPrevSide[2] );	// last frame's ( SH1, row + 1 [+ boost bit] )
		} else {
			RB_RHI_BindUnit( 5, globalImages->whiteImage );	RB_RHI_BindUnit( 6, globalImages->whiteImage );	RB_RHI_BindUnit( 9, globalImages->whiteImage );
		}
		// the velocity rides unit 10 whenever the view has one (the R3a boost AND the irradiance cache's mover test read it)
		if ( nrdVel != 0 ) { RB_RHI_BindRTImage( r, 10, nrdVel ); } else { RB_RHI_BindUnit( 10, globalImages->whiteImage ); }
	}
}

// the young pass, the 1-spp gather and the boost pass (R3a), in that order
static void RB_RHI_ReStirDIGatherDraw( rhi::RHI *r, const diPassCtx_t &c, const diBoost_t &b, rhi::ShaderHandle prog, const rhi::RenderParams &parms ) {
	const int rw = c.rw;
	const int rh = c.rh;
	const bool cbActive = c.cbActive;
	const rhi::ShaderHandle boostProg = b.boostProg;
	const rhi::ShaderHandle youngProg = b.youngProg;
	const bool boostAll = b.boostAll;
	const bool boostRun = b.boostRun;
	// fresh 1-spp gather -> NRD guide MRT (weapon masked inside the shader). NRD does the temporal below.
	// Checkerboard packs every traced sample into the LEFT HALF, so restrict the draw there - the right half is
	// written nothing and reconstructed by NRD, so ~half the gather fragments (and their visibility rays) run.
	// The shader keeps its own right-half early-out as the correctness guarantee.
	// R3a: the YOUNG pass writes every pixel's reason (cheap, uniform, no rays) into a target of the gather's layout, BEFORE
	// the gather (its inputs are last frame's side data + this frame's G-buffer / velocity, nothing the gather writes): the
	// plain gather reads the verdict back CLUSTERED (young + >= 5 of 9 neighbours young) to draw the boost's extra picks, and
	// the boost pass after it shades them on exactly those pixels (isolated specks never trigger it, which matters twice: they
	// are not worth rays, and one surviving lane keeps a whole warp running).
	const int yi = rhiReStirDIYoungIdx;
	if ( boostRun ) {
		r->GpuScopeBegin( "restir.di.young" );		// r_vkGpuTime 2: the per-pixel young test (+ its age from last frame's)
		if ( cbActive ) { r->SetNextTargetPassArea( 0, 0, rw / 2, rh ); }
		r->BeginTargetPass( rhiReStirDIYoungRT[ yi ], NULL );
		if ( rhiReStirDIYoungValid && !boostAll ) { RB_RHI_BindRTImage( r, 11, r->GetRenderTargetImage( rhiReStirDIYoungRT[ yi ^ 1 ] ) ); }	// last frame's young
		else { RB_RHI_BindUnit( 11, globalImages->blackImage ); }					// no history of holds: black = reason 0
		RB_RHI_DrawFullscreen( r, youngProg, parms, 0 );
		r->EndPass();
		r->GpuScopeEnd();
		rhiReStirDIYoungValid = true;
		rhiReStirDIYoungIdx = yi ^ 1;
	}
	r->GpuScopeBegin( "restir.di.gather" );			// r_vkGpuTime 2: the 1-spp DI resample + visibility ray (+ R3a's K rays on young pixels)
	if ( cbActive ) { r->SetNextTargetPassArea( 0, 0, rw / 2, rh ); }
	r->BeginTargetPass( rhiReStirDIRT, NULL );
	// unit 11: THIS frame's young verdict (the plain gather draws the boost's picks where it is clustered); black = none
	if ( boostRun ) { RB_RHI_BindRTImage( r, 11, r->GetRenderTargetImage( rhiReStirDIYoungRT[ yi ] ) ); }
	else { RB_RHI_BindUnit( 11, globalImages->blackImage ); }
	RB_RHI_DrawFullscreen( r, prog, parms, 0 );
	r->EndPass();
	r->GpuScopeEnd();
	if ( boostRun ) {
		// R3a, the BOOST pass after the plain gather: only the clustered-young pixels survive (the same verdict the gather
		// drew their extra picks by); they shade the K picks of their side record and overwrite their attachments (identical
		// guides). The plain gather carries none of the K picks' shading or rays, so its cost stays the same boost on or off.
		r->FragmentStorageBarrier();					// the plain gather's side records, visible to the boost
		r->GpuScopeBegin( "restir.di.boost" );		// r_vkGpuTime 2: K picks + rays on the clustered young pixels only
		if ( cbActive ) { r->SetNextTargetPassArea( 0, 0, rw / 2, rh ); }
		r->SetNextTargetPassLoad();
		r->BeginTargetPass( rhiReStirDIRT, NULL );
		RB_RHI_BindRTImage( r, 11, r->GetRenderTargetImage( rhiReStirDIYoungRT[ yi ] ) );	// THIS frame's young
		RB_RHI_DrawFullscreen( r, boostProg, parms, 0 );
		r->EndPass();
		r->GpuScopeEnd();
	}
}

// R1 gradient: the 2 x gradient (gw x gh, A-trous ping-pong) + 2 x confidence (rw x rh, temporal ping-pong) targets
static void RB_RHI_ReStirDIGradientTargets( rhi::RHI *r, int rw, int rh, int gw, int gh ) {
	// targets: 2 x RGBA16F gradient (gw x gh, A-trous ping-pong), 2 x RG16F confidence (rw x rh, temporal ping-pong)
	for ( int k = 0; k < 2; k++ ) {
		if ( rhiReStirDIGradRT[k] && r->GetRenderTargetImage( rhiReStirDIGradRT[k] ) == 0 ) { rhiReStirDIGradRT[k] = 0; }
		if ( rhiReStirDIGradConfRT[k] && r->GetRenderTargetImage( rhiReStirDIGradConfRT[k] ) == 0 ) { rhiReStirDIGradConfRT[k] = 0; rhiReStirDIGradConfValid = false; }
	}
	if ( rhiReStirDIGradW != gw || rhiReStirDIGradH != gh ) {
		for ( int k = 0; k < 2; k++ ) { if ( rhiReStirDIGradRT[k] ) { r->DestroyRenderTarget( rhiReStirDIGradRT[k] ); rhiReStirDIGradRT[k] = 0; } }
		rhiReStirDIGradW = rhiReStirDIGradH = 0;
	}
	if ( rhiReStirDIDisoccMixRT && r->GetRenderTargetImage( rhiReStirDIDisoccMixRT ) == 0 ) { rhiReStirDIDisoccMixRT = 0; }
	if ( rhiReStirDIGradConfW != rw || rhiReStirDIGradConfH != rh ) {
		if ( rhiReStirDIDisoccMixRT ) { r->DestroyRenderTarget( rhiReStirDIDisoccMixRT ); rhiReStirDIDisoccMixRT = 0; }
		for ( int k = 0; k < 2; k++ ) { if ( rhiReStirDIGradConfRT[k] ) { r->DestroyRenderTarget( rhiReStirDIGradConfRT[k] ); rhiReStirDIGradConfRT[k] = 0; } }
		rhiReStirDIGradConfW = rhiReStirDIGradConfH = 0;	rhiReStirDIGradConfValid = false;
	}
	for ( int k = 0; k < 2; k++ ) {
		if ( !rhiReStirDIGradRT[k] )     { rhiReStirDIGradRT[k]     = r->CreateRenderTarget( rhi::IF_RGBA16F, gw, gh ); }	// .z = exact relative change
		if ( !rhiReStirDIGradConfRT[k] ) { rhiReStirDIGradConfRT[k] = r->CreateRenderTarget( rhi::IF_RG16F, rw, rh ); }	// .x NRD, .y hold state
	}
}

// R1 gradient 1: re-shade last frame's chosen light per stratum under this frame's lights (restir_di_gradient.frag)
static void RB_RHI_ReStirDIGradientShade( rhi::RHI *r, const diPassCtx_t &c, const rhi::RenderParams &parms, rhi::ShaderHandle gradProg, int prevSlot, unsigned long long mapAddr, int stratum, float diPrevCb, const rhi::ImageHandle diPrevSide[3], rhi::ImageHandle nrdVel ) {
	idImage *diDepthImg = c.diDepthImg;
	const int rw = c.rw;
	const int rh = c.rh;
	const float cbParity = c.cbParity;
	const bool diApply = c.diApply;
	const float *invView = c.invView;
	const rhi::ImageHandle diAlbedoImg = c.diAlbedoImg;
	const rhi::ImageHandle diMatImg = c.diMatImg;
	// 1. the gradient: the gather's uniform packing + the R1 extras (restir_di_gradient.frag header)
	rhi::RenderParams gp = parms;
	const unsigned long long prevAddr = s_sceneLightSlotAddr[ prevSlot ];
	const unsigned int mapLo = (unsigned int)( mapAddr & 0xFFFFFFFFull ),  mapHi = (unsigned int)( mapAddr >> 32 );
	const unsigned int prvLo = (unsigned int)( prevAddr & 0xFFFFFFFFull ), prvHi = (unsigned int)( prevAddr >> 32 );
	memcpy( &gp.shadowParms[0], &mapLo, sizeof( mapLo ) );	memcpy( &gp.shadowParms[1], &mapHi, sizeof( mapHi ) );
	memcpy( &gp.shadowParms[2], &prvLo, sizeof( prvLo ) );	memcpy( &gp.shadowParms[3], &prvHi, sizeof( prvHi ) );
	gp.tessParms[0] = diPrevCb;
	gp.tessParms[3] = cbParity;				// this frame's parity (where this frame's picks sit)
	gp.tessParms[1] = (float)DI_LIGHTMAP_MAX;	// table capacity: bounds for stored lightDef indices
	gp.parallaxParms2[3] = (float)s_sceneLightSlotCount[ prevSlot ];	// last frame's light count: bounds for stored rows
	{	// last frame's lightDef -> row table (the second gradient direction looks the current light up in it)
		const unsigned long long prevMap = s_diLightMapSlotAddr[ prevSlot ];
		const unsigned int pmLo = (unsigned int)( prevMap & 0xFFFFFFFFull ), pmHi = (unsigned int)( prevMap >> 32 );
		memcpy( &gp.parallaxParms2[0], &pmLo, sizeof( pmLo ) );	memcpy( &gp.parallaxParms2[1], &pmHi, sizeof( pmHi ) );
	}
	gp.parallaxParms[0] = (float)stratum;	gp.parallaxParms[1] = (float)rw;	gp.parallaxParms[2] = (float)rh;
	gp.parallaxParms[3] = r_rtReStirDIGradientStatic.GetFloat();		// static threshold, full-res pixels
	gp.tessParms[2] = r_rtReStirDIGradientBias.GetFloat();			// weighs the two judgements as the confidence pass will
	memcpy( gp.prevMvpMatrix, rhiReStirDIPrevView, sizeof( gp.prevMvpMatrix ) );	// last frame's world -> view
	float prevInvView[16];
	if ( !RB_RHI_InvertMatrix( rhiReStirDIPrevView, prevInvView ) ) { memcpy( prevInvView, invView, sizeof( prevInvView ) ); }
	memcpy( gp.projectionMatrix, prevInvView, sizeof( gp.projectionMatrix ) );	// last frame's view -> world (exact static re-shade)
	r->GpuScopeBegin( "restir.di.grad" );		// r_vkGpuTime 2: 1/9-res re-shade of last frame's light + 1 ray
	r->BeginTargetPass( rhiReStirDIGradRT[0], NULL );
	RB_RHI_BindUnit( 0, diDepthImg );
	RB_RHI_BindRTUnit( r, 1, rhiNormalResultRT );
	if ( diApply ) { RB_RHI_BindRTImage( r, 2, diAlbedoImg ); RB_RHI_BindRTImage( r, 3, diMatImg ); }
	else { RB_RHI_BindUnit( 2, globalImages->whiteImage ); RB_RHI_BindUnit( 3, globalImages->whiteImage ); }
	RB_RHI_BindRTImage( r, 4, r->GetRenderTargetImage2( rhiReStirDIRT ) );		// THIS frame's ( viewZ, lum )
	RB_RHI_BindRTImage( r, 5, diPrevSide[0] );	// last frame's ( viewZ, lum )
	RB_RHI_BindRTImage( r, 6, diPrevSide[1] );	// last frame's packed normal
	// units 10 / 11, not 7 / 8: 7 / 8 are the interaction draws' shadow map / cube (depth-compare samplers) and an
	// unshadowed (DI-covered) light inherits them unchanged - a colour image there blanked the weapon's lit draws
	RB_RHI_BindRTImage( r, 10, nrdVel );
	RB_RHI_BindRTImage( r, 11, diPrevSide[2] );	// last frame's ( SH1, row + 1 )
	RB_RHI_BindRTImage( r, 9, r->GetRenderTargetImage4( rhiReStirDIRT ) );		// THIS frame's ( SH1, row + 1 )
	RB_RHI_DrawFullscreen( r, gradProg, gp, 0 );
	r->EndPass();
	r->GpuScopeEnd();
}

// R1 gradient 2: the A-trous passes, ending in rhiReStirDIGradThisView
static void RB_RHI_ReStirDIGradientFilter( rhi::RHI *r, rhi::ShaderHandle filtProg, int gw, int gh ) {
	// 2. four A-trous passes, strides 1 / 2 / 4 / 8, ping-pong ending back in [0]
	r->GpuScopeBegin( "restir.di.gradfilter" );
	int src = 0;
	const int filterPasses = idMath::ClampInt( 0, 4, r_rtReStirDIGradientFilterPasses.GetInteger() );
	for ( int pass = 0; pass < filterPasses; pass++ ) {
		rhi::RenderParams fp;
		memset( &fp, 0, sizeof( fp ) );
		RB_RHI_IdentityMvp( fp.mvpMatrix );
		fp.localParam0[0] = (float)( 1 << pass );
		fp.localParam0[1] = (float)gw;	fp.localParam0[2] = (float)gh;
		fp.localParam0[3] = ( pass == 0 ) ? 1.0f : 0.0f;	// max-dilate the exact relative change by one stratum, first pass only
		r->BeginTargetPass( rhiReStirDIGradRT[ src ^ 1 ], NULL );
		RB_RHI_DrawFullscreen( r, filtProg, fp, r->GetRenderTargetImage( rhiReStirDIGradRT[ src ] ) );
		r->EndPass();
		src ^= 1;
	}
	r->GpuScopeEnd();
	rhiReStirDIGradThisView = r->GetRenderTargetImage( rhiReStirDIGradRT[ src ] );
}

// R1 gradient 3 + 4: the NRD confidence at the gather res and the ReLAX history-reset mix (r_rtReStirDIGradientReset)
static rhi::ImageHandle RB_RHI_ReStirDIGradientConf( rhi::RHI *r, rhi::ShaderHandle confProg, int rw, int rh, rhi::ImageHandle nrdVel, int diMainF ) {
	// 3. the confidence at the gather res, fed to NRD. ReLAX applies confidence directly and expects small
	// values (the shader squares it), so the floor is the raw cvar (ReBLUR would need >= historyFix / history).
	const float mainF  = (float)Max( 1, ( diMainF > 0 ) ? diMainF : 30 );
	const float floorC = r_rtReStirDIGradientFloor.GetFloat();
	const float h      = r_rtReStirDIGradientHistory.GetFloat();
	rhi::RenderParams cp;
	memset( &cp, 0, sizeof( cp ) );
	RB_RHI_IdentityMvp( cp.mvpMatrix );
	cp.localParam0[0] = r_rtReStirDIGradientPower.GetFloat();
	cp.localParam0[1] = ( h > 0.0f ) ? 1.0f / ( 1.0f + h ) : 1.0f;
	cp.localParam0[2] = idMath::ClampFloat( 0.0f, 1.0f, floorC );
	cp.localParam0[3] = r_rtReStirDIGradientBias.GetFloat();
	cp.localParam1[0] = 0.5f / mainF;									// NRD: dither by 0.5 / maxAccumulatedFrameNum
	cp.localParam1[1] = rhiReStirDIGradConfValid ? 1.0f : 0.0f;
	cp.localParam1[2] = idMath::ClampFloat( 0.0f, 0.9f, r_rtReStirDIGradientDeadzone.GetFloat() );
	cp.localParam1[3] = 1.0f;											// R2: square the confidence for ReLAX (NRD sample)
	cp.windowCoord[2] = -1.0f;
	const int ci = rhiReStirDIGradConfIdx;
	r->GpuScopeBegin( "restir.di.gradconf" );
	r->BeginTargetPass( rhiReStirDIGradConfRT[ ci ], NULL );
	// last frame's confidence - only once it exists: the first frame after the targets are (re)created the partner was
	// never written (UNDEFINED layout at submit, validation 09600); the shader skips it then anyway (localParam1.y = 0)
	if ( rhiReStirDIGradConfValid ) { RB_RHI_BindRTImage( r, 1, r->GetRenderTargetImage( rhiReStirDIGradConfRT[ ci ^ 1 ] ) ); }
	else { RB_RHI_BindUnit( 1, globalImages->whiteImage ); }
	RB_RHI_BindRTImage( r, 2, nrdVel );
	RB_RHI_DrawFullscreen( r, confProg, cp, rhiReStirDIGradThisView );
	r->EndPass();
	r->GpuScopeEnd();
	const rhi::ImageHandle diGradConfImg = r->GetRenderTargetImage( rhiReStirDIGradConfRT[ ci ] );
	rhiReStirDIGradConfThisView = diGradConfImg;
	// 4. ReLAX history RESETS where an exact change is big (r_rtReStirDIGradientReset): the same shader in MIX mode
	// writes IN_DISOCCLUSION_THRESHOLD_MIX (1 = treat as disoccluded). Confidence alone only shortens ReLAX's window
	// for the frame, so the stale shadow behind a walking NPC kept fading out for ~100 ms (and a confidence of 0
	// without a history reset skips ReLAX's history fix, so it came out noisy).
	const float resetThr = r_rtReStirDIGradientReset.GetFloat();
	if ( resetThr > 0.0f ) {
		if ( !rhiReStirDIDisoccMixRT ) { rhiReStirDIDisoccMixRT = r->CreateRenderTarget( rhi::IF_R16F, rw, rh ); }
		if ( rhiReStirDIDisoccMixRT ) {
			rhi::RenderParams mp = cp;
			mp.windowCoord[0] = 1.0f;				// MIX mode
			mp.windowCoord[1] = resetThr;
			r->GpuScopeBegin( "restir.di.disoccmix" );
			r->BeginTargetPass( rhiReStirDIDisoccMixRT, NULL );
			RB_RHI_DrawFullscreen( r, confProg, mp, rhiReStirDIGradThisView );
			r->EndPass();
			r->GpuScopeEnd();
			rhiReStirDIDisoccMixThisView = r->GetRenderTargetImage( rhiReStirDIDisoccMixRT );
		}
	}
	rhiReStirDIGradConfIdx = ci ^ 1;
	rhiReStirDIGradConfValid = true;
	return diGradConfImg;
}

// R1 gradient confidence: the chain above, after the gather; 0 = none this frame
static rhi::ImageHandle RB_RHI_ReStirDIGradient( rhi::RHI *r, const diPassCtx_t &c, const rhi::RenderParams &parms, bool diPrevSideValid, const rhi::ImageHandle diPrevSide[3], float diPrevCb, rhi::ImageHandle nrdVel, int diMainF ) {
	const int rw = c.rw;
	const int rh = c.rh;
	// ---- R1 gradient confidence (docs/rtx-restir-di.md Plan R1) ----
	// Rev.2: AFTER the gather, with last frame's side data in the copies above (both frames' picks at hand): re-shade last frame's chosen light per 3x3 stratum at the reprojected
	// surface under this frame's lights (restir_di_gradient.frag), A-trous the change 4x (restir_di_gradient_filter),
	// and turn it into NRD IN_DIFF_CONFIDENCE at the gather res (restir_di_gradient_conf). Needs last frame's gather
	// side data at this rw x rh, last frame's light buffer + this frame's lightDef -> row table, the velocity, and the
	// NRD slot (no point computing a confidence nobody consumes). A camera cut resets NRD anyway: skip.
	rhi::ImageHandle diGradConfImg = 0;
	rhiReStirDIGradConfThisView = 0;
	rhiReStirDIGradThisView = 0;
	rhiReStirDIDisoccMixThisView = 0;
	{
		const int prevSlot = ( (int)( ( tr.frameCount + RT_REFL_LIGHT_SLOTS - 1 ) % RT_REFL_LIGHT_SLOTS ) );
		const bool prevLightsValid = s_sceneLightSlotFrame[ prevSlot ] == tr.frameCount - 1 && s_sceneLightSlotAddr[ prevSlot ] != 0;
		const int curSlot = (int)( tr.frameCount % RT_REFL_LIGHT_SLOTS );
		const unsigned long long mapAddr = ( s_sceneLightSlotFrame[ curSlot ] == tr.frameCount ) ? s_diLightMapSlotAddr[ curSlot ] : 0;
		const bool gradOn = diPrevSideValid && rhiReStirDIPrevValid && prevLightsValid && mapAddr != 0;
		const int stratum = idMath::ClampInt( 2, 6, r_rtReStirDIGradientStratum.GetInteger() );
		const int gw = ( rw + stratum - 1 ) / stratum, gh = ( rh + stratum - 1 ) / stratum;
		if ( gradOn ) {
			RB_RHI_ReStirDIGradientTargets( r, rw, rh, gw, gh );
			rhi::ShaderHandle gradProg = r->LoadShader( "restir_di_gradient" );
			rhi::ShaderHandle filtProg = r->LoadShader( "restir_di_gradient_filter" );
			rhi::ShaderHandle confProg = r->LoadShader( "restir_di_gradient_conf" );
			if ( rhiReStirDIGradRT[0] && rhiReStirDIGradRT[1] && rhiReStirDIGradConfRT[0] && rhiReStirDIGradConfRT[1]
					&& gradProg && filtProg && confProg ) {
				rhiReStirDIGradW = gw;	rhiReStirDIGradH = gh;
				rhiReStirDIGradConfW = rw;	rhiReStirDIGradConfH = rh;
				RB_RHI_ReStirDIGradientShade( r, c, parms, gradProg, prevSlot, mapAddr, stratum, diPrevCb, diPrevSide, nrdVel );
				RB_RHI_ReStirDIGradientFilter( r, filtProg, gw, gh );
				diGradConfImg = RB_RHI_ReStirDIGradientConf( r, confProg, rw, rh, nrdVel, diMainF );
				RB_RHI_ForgetTexBinds();
			}
		}
		if ( diGradConfImg == 0 ) { rhiReStirDIGradConfValid = false; }		// no continuous confidence history to smooth from
	}
	return diGradConfImg;
}

// checkerboard only: the full internal-res NRD guide MRT (rtgi_guides.frag); 0 = the gather's own att1/att2 guides
static rhi::RenderTargetHandle RB_RHI_ReStirDIGuides( rhi::RHI *r, const diPassCtx_t &c ) {
	idImage *diDepthImg = c.diDepthImg;
	const int w = c.w;
	const int h = c.h;
	const int rw = c.rw;
	const int rh = c.rh;
	const int uploadW = c.uploadW;
	const int uploadH = c.uploadH;
	const bool cbActive = c.cbActive;
	const float *invView = c.invView;
	// Checkerboard NRD guides: the half-packed gather can't carry per-reconstructed-cell guides, so a ray-free
	// pass (reuse rtgi_guides.frag; signal-agnostic - depth+normal -> att1 viewZ / att2 normal) fills a full
	// internal-res (rw x rh) MRT that NRD points its guides at. Non-cb keeps the gather's own att1/att2 guides.
	rhi::RenderTargetHandle diGuideRT = 0;
	if ( cbActive ) {
		RB_RHI_EnsureRTWith( r, rhiReStirDIGuideRT, rhiReStirDIGuideW, rhiReStirDIGuideH, rw, rh, false, [&]() { return r->CreateRenderTargetRtgiMrt( rw, rh ); } );
		rhi::ShaderHandle guideProg = rhiReStirDIGuideRT ? r->LoadShader( "rtgi_guides" ) : 0;
		if ( guideProg != 0 ) {
			rhi::RenderParams gp;
			memset( &gp, 0, sizeof( gp ) );
			RB_RHI_IdentityMvp( gp.mvpMatrix );
			memcpy( gp.modelViewMatrix, invView, sizeof( gp.modelViewMatrix ) );	// u_modelViewMatrix = view->world (normal encode)
			gp.screenCorrection[0] = 1.0f / rw;	gp.screenCorrection[1] = 1.0f / rh;
			gp.depthTexRecip[0] = ( (float)w / rw ) / uploadW;	gp.depthTexRecip[1] = ( (float)h / rh ) / uploadH;
			r->GpuScopeBegin( "restir.di.guides" );	// r_vkGpuTime 2: internal-res NRD guide fill (checkerboard only)
			r->BeginTargetPass( rhiReStirDIGuideRT, NULL );
			RB_RHI_BindUnit( 0, diDepthImg );
			RB_RHI_BindRTUnit( r, 1, rhiNormalResultRT );
			RB_RHI_DrawFullscreen( r, guideProg, gp, 0 );
			r->EndPass();
			r->GpuScopeEnd();
			diGuideRT = rhiReStirDIGuideRT;
		}
	}
	return diGuideRT;
}

// the NRD ReLAX denoise of the gather (the shared GI slot) -> rhiReStirDIDenoisedThisView
// r_rtReStirDIGiSeparate: the gather's side record -> rhiReStirDIGiRT (restir_di_gicopy.frag), texel for texel at the gather res
static bool RB_RHI_ReStirDIGiCopy( rhi::RHI *r, const diPassCtx_t &c ) {
	if ( rhiReStirDIGiAddr == 0 || rhiReStirDIGiCells != c.rw * c.rh ) {
		return false;
	}
	if ( !RB_RHI_EnsureRTWith( r, rhiReStirDIGiRT, rhiReStirDIGiW, rhiReStirDIGiH, c.rw, c.rh, false,
			[&]() { return r->CreateRenderTargetRtgiMrt( c.rw, c.rh ); } ) ) {
		return false;
	}
	rhi::ShaderHandle prog = r->LoadShader( "restir_di_gicopy" );
	if ( !prog ) {
		return false;
	}
	rhi::RenderParams gp;
	memset( &gp, 0, sizeof( gp ) );
	RB_RHI_IdentityMvp( gp.mvpMatrix );
	gp.localParam0[0] = c.cbActive ? 1.0f : 0.0f;		// checkerboard: black the untraced right half
	gp.localParam0[1] = 1.0f / (float)c.rw;
	unsigned int gs[4] = { (unsigned int)( rhiReStirDIGiAddr & 0xFFFFFFFFull ), (unsigned int)( rhiReStirDIGiAddr >> 32 ),
	                       (unsigned int)c.rw, (unsigned int)rhiReStirDIGiCells };
	memcpy( gp.texGen0T, gs, sizeof( gs ) );
	r->FragmentStorageBarrier();						// the gather's (fragment) record writes before these reads
	r->GpuScopeBegin( "restir.di.gicopy" );
	r->BeginTargetPass( rhiReStirDIGiRT, NULL );
	RB_RHI_DrawFullscreen( r, prog, gp, 0 );
	r->EndPass();
	r->GpuScopeEnd();
	return true;
}

// r_rtFlashBounce (docs/rtx-restir-di.md "Weapon-light bounce"): the first-person weapon lights' GI bounce, rebuilt EVERY frame
// with no random sampling, so it needs no denoiser and has no lag. The GI gather skips these lights (rtgi_bounce.glsl
// skipForwardLights: their bounce would trail in the history); this restores it.
//   1. restir_di_flashvpl.frag: a fixed N x N grid of rays from each weapon light (two at most: the flashlight + a muzzle flash)
//      -> one virtual point light per hit, written to rhiFlashVplBuf
//   2. restir_di_flashbounce.frag: every gather-res pixel sums every VPL analytically -> rhiFlashBounceRT, in the GI bounce's own
//      encoding (demodulated SH0 + SH1); the apply adds it beside the GI (restir_di_apply.frag u_aoParms.w)
// gp = the gather's uniforms (the surface reconstruction, the bounce scales, the light buffer, the TLAS + geometry table).
// Needs DI lighting the scene with the combined GI in SH mode, and the weapon lights on the forward path (only that marks
// their rows DIFORWARD - with r_rtReStirDIDynamicForward 0 they go through DI, bounce included).
// r_rtFlashBounce rides the ReSTIR DI apply (Path Tracing, dude_rtx 2) or the RT GI pass (RT tier, dude_rtx 1). Where it
// cannot run, say why once per cause (primary window view; re-armed when the cvar goes off or the cause changes).
static void RB_RHI_FlashBounceWarnInactive( rhi::RHI *r, const viewDef_t *viewDef, bool vkMode ) {
	static const char *lastWhy = NULL;
	if ( !r_rtFlashBounce.GetBool() ) {
		lastWhy = NULL;
		return;
	}
	if ( viewDef->isSubview || !viewDef->isWindowView ) {
		return;
	}
	const char *why = NULL;
	const bool pathTraced = r_rtReStirDI.GetBool();		// dude_rtx 2: the bounce rides the DI apply; else the RT GI pass
	if ( !vkMode || !r->SupportsRayQuery() ) {
		why = "needs Vulkan with ray tracing hardware";
	} else if ( !r_rtgi.GetBool() ) {
		why = "needs RT GI (r_rtgi 1: the RT or Path Tracing tier)";
	} else if ( !r_rtReStirDIDynamicForward.GetBool() ) {
		why = "needs Weapon Lights Forward (r_rtReStirDIDynamicForward 1)";
	} else if ( pathTraced && !r_rtReStirDIApply.GetBool() ) {
		why = "on Path Tracing it needs r_rtReStirDIApply 1";
	} else if ( pathTraced && !r_rtReStirDISH.GetBool() ) {
		why = "on Path Tracing it needs r_rtReStirDISH 1";
	} else if ( !pathTraced && r_rtgiDebug.GetInteger() != 0 ) {
		why = "off while r_rtgiDebug shows the raw GI";
	}
	if ( why != NULL && why != lastWhy ) {
		common->Warning( "r_rtFlashBounce is on but inactive: %s", why );
	}
	lastWhy = why;
}

// r_rtFlashBounce, both tiers: the VPL buffer, the VPL pass's dummy target and the gathered-bounce target at gw x gh, and the
// two programs (the gather's differs per tier). false = no bounce this frame (the caller then leaves the weapon lights in the
// GI as before).
static bool RB_RHI_FlashBounceEnsure( rhi::RHI *r, int gw, int gh, const char *gatherShader,
		rhi::ShaderHandle &vplProg, rhi::ShaderHandle &gatherProg, rhi::ShaderHandle &upProg ) {
	if ( rhiFlashVplBuf == 0 ) {
		rhiFlashVplBuf = RB_RHI_CreateDeviceBuffer( r, FLASH_VPL_BYTES, rhiFlashVplAddr );
		if ( rhiFlashVplBuf == 0 ) { rhiFlashVplAddr = 0; }
	}
	if ( rhiFlashVplAddr == 0 ) {
		return false;
	}
	if ( !RB_RHI_EnsureRTWith( r, rhiFlashVplRT, rhiFlashVplW, rhiFlashVplH, 32, 64, false,
			[&]() { return r->CreateRenderTarget( rhi::IF_R16F, 32, 64 ); } ) ) {
		return false;
	}
	if ( !RB_RHI_EnsureRTWith( r, rhiFlashBounceRT, rhiFlashBounceW, rhiFlashBounceH, gw, gh, false,
			[&]() { return r->CreateRenderTargetRtgiMrt( gw, gh ); } ) ) {
		return false;
	}
	// r_rtFlashBounceRes: the gather at 1/F per axis + the bilateral upsample (F = 1: the gather writes the grid itself)
	rhiFlashBounceF = idMath::ClampInt( 1, 4, r_rtFlashBounceRes.GetInteger() );
	if ( rhiFlashBounceF > 1 ) {
		const int lw = ( gw + rhiFlashBounceF - 1 ) / rhiFlashBounceF;
		const int lh = ( gh + rhiFlashBounceF - 1 ) / rhiFlashBounceF;
		if ( !RB_RHI_EnsureRTWith( r, rhiFlashLowRT, rhiFlashLowW, rhiFlashLowH, lw, lh, false,
				[&]() { return r->CreateRenderTargetRtgiMrt( lw, lh ); } ) ) {
			return false;
		}
	}
	vplProg    = r->LoadShader( "restir_di_flashvpl" );
	gatherProg = r->LoadShader( gatherShader );
	upProg     = r->LoadShader( "flash_upsample" );
	return vplProg && gatherProg && upProg;
}

// r_rtFlashBounce, both tiers: pack the VPL buffer / grid / light rows / scale into fp (u_clipPlane, u_parallaxParms2 - both
// gathers read the same) and run pass 1, the VPLs. fp must already carry restir_di_flashvpl.frag's inputs in the DI gather's
// packing (u_color.xy lights, u_rtParms.xy TLAS, u_particleRadius.xy geometry table, u_windowCoord.w light textures,
// u_pbrParms.w the bounce light scale).
static void RB_RHI_FlashBounceVpls( rhi::RHI *r, rhi::RenderParams &fp, rhi::ShaderHandle vplProg, idImage *depthImg, const char *scope ) {
	const int grid  = idMath::ClampInt( 4, 32, r_rtFlashBounceGrid.GetInteger() );
	const int nSlot = Min( s_sceneFastRowCount, RT_FAST_ROWS_MAX );
	RB_RHI_PackAddr( &fp.clipPlane[0], rhiFlashVplAddr );			// bit-cast, NOT a value cast
	fp.clipPlane[2] = (float)grid;
	fp.clipPlane[3] = (float)nSlot;
	const unsigned int rows[2] = { (unsigned int)s_sceneFastRows[0], (unsigned int)( nSlot > 1 ? s_sceneFastRows[1] : 0 ) };
	// only the VPL pass reads the rows (its copy below); the gathers read .y = r_rtFlashBounceRes (RB_RHI_FlashBounceGather)
	// .x = 1: the gathers fade each VPL by the receiver's GEOMETRIC facing (flash_gather.glsl flashGeomNormal)
	fp.parallaxParms2[0] = 1.0f;
	fp.parallaxParms2[1] = 0.0f;
	fp.parallaxParms2[2] = Max( 0.0f, r_rtFlashBounceScale.GetFloat() );
	// r_rtFlashBounceHaze: the beam's glow through the haze - sigma_s exactly as vol_march (0.001 per unit at
	// r_volDensity 1) times the haze's own weapon-light and intensity scales, so it matches the visible beam. Both gathers read
	// .w > 0 as "loop the haze records"; 0 = off (they never touch the region).
	float hazeCoef = 0.0f;
	if ( r_volumetrics.GetBool() && r_rtFlashBounceHaze.GetFloat() > 0.0f ) {
		hazeCoef = 0.001f * idMath::ClampFloat( 0.0f, 16.0f, r_volDensity.GetFloat() )
			* idMath::ClampFloat( 0.0f, 4.0f, r_volFlashlightScale.GetFloat() )
			* idMath::ClampFloat( 0.0f, 16.0f, r_volIntensity.GetFloat() )
			* idMath::ClampFloat( 0.0f, 8.0f, r_rtFlashBounceHaze.GetFloat() );
	}
	fp.parallaxParms2[3] = hazeCoef;
	// the VPL pass's own copy: the haze's reach (r_volMaxDist) and anisotropy, in fields its gathers read for other things
	rhi::RenderParams vp = fp;
	vp.pbrParms[0] = idMath::ClampFloat( 128.0f, 16384.0f, r_volMaxDist.GetFloat() );
	vp.pbrParms[1] = idMath::ClampFloat( -0.9f, 0.9f, r_volAnisotropy.GetFloat() );
	memcpy( &vp.parallaxParms2[0], rows, sizeof( rows ) );			// bit-cast row indices

	// Storage barriers on both sides: these writes after last frame's gather reads, the gather's reads after them.
	r->FragmentStorageBarrier();
	r->GpuScopeBegin( scope );
	r->BeginTargetPass( rhiFlashVplRT, NULL );
	RB_RHI_BindUnit( 0, depthImg );									// declared by the shader, unused
	RB_RHI_DrawFullscreen( r, vplProg, vp, 0 );
	r->EndPass();
	r->GpuScopeEnd();
	r->FragmentStorageBarrier();
}

// r_rtFlashBounce, both tiers: pass 2, the gather (units 0 depth, 1 normals, + the DI material images on Path Tracing), at 1/F
// of the gather grid when r_rtFlashBounceRes > 1, then pass 3, the joint-bilateral upsample (flash_upsample.frag) to the grid.
// Either way rhiFlashBounceRT ends up holding the bounce at the grid size the applies read.
static void RB_RHI_FlashBounceGather( rhi::RHI *r, rhi::RenderParams &fp, rhi::ShaderHandle gatherProg, rhi::ShaderHandle upProg,
		idImage *depthImg, rhi::ImageHandle albedoImg, rhi::ImageHandle matImg, const char *gatherScope, const char *upScope ) {
	const int F = rhiFlashBounceF;
	fp.parallaxParms2[1] = (float)F;
	r->GpuScopeBegin( gatherScope );
	r->BeginTargetPass( ( F > 1 ) ? rhiFlashLowRT : rhiFlashBounceRT, NULL );
	RB_RHI_BindUnit( 0, depthImg );
	RB_RHI_BindRTUnit( r, 1, rhiNormalResultRT );
	if ( albedoImg != 0 ) { RB_RHI_BindRTImage( r, 2, albedoImg ); }
	if ( matImg != 0 )    { RB_RHI_BindRTImage( r, 3, matImg ); }
	RB_RHI_DrawFullscreen( r, gatherProg, fp, 0 );
	r->EndPass();
	r->GpuScopeEnd();
	if ( F <= 1 ) {
		return;
	}
	rhi::RenderParams up = fp;
	up.clipPlane[0] = (float)F;
	up.clipPlane[1] = (float)rhiFlashLowW;
	up.clipPlane[2] = (float)rhiFlashLowH;
	up.clipPlane[3] = 0.0f;
	r->GpuScopeBegin( upScope );
	r->BeginTargetPass( rhiFlashBounceRT, NULL );
	RB_RHI_BindUnit( 0, depthImg );
	RB_RHI_BindRTUnit( r, 1, rhiNormalResultRT );
	RB_RHI_BindRTImage( r, 2, r->GetRenderTargetImage( rhiFlashLowRT ) );
	RB_RHI_BindRTImage( r, 3, r->GetRenderTargetImage3( rhiFlashLowRT ) );
	RB_RHI_DrawFullscreen( r, upProg, up, 0 );
	r->EndPass();
	r->GpuScopeEnd();
}

static void RB_RHI_ReStirDIFlashBounce( rhi::RHI *r, const diPassCtx_t &c, const rhi::RenderParams &gp ) {
	rhiFlashBounceThisView = false;
	if ( !r_rtFlashBounce.GetBool() || !c.diApply || !c.combineGI || !c.shMode || !r_rtReStirDIDynamicForward.GetBool()
			|| c.tlas == 0 || c.geoTable == 0 || c.lightAddr == 0 || s_sceneFastRowCount <= 0 ) {
		return;
	}
	rhi::ShaderHandle vplProg = 0, bounceProg = 0, upProg = 0;
	if ( !RB_RHI_FlashBounceEnsure( r, c.rw, c.rh, "restir_di_flashbounce", vplProg, bounceProg, upProg ) ) {
		return;
	}
	rhi::RenderParams fp = gp;
	// 1. the VPLs
	RB_RHI_FlashBounceVpls( r, fp, vplProg, c.diDepthImg, "restir.di.flash.vpl" );

	// 2. the gather on the DI grid, unpacked, on the gather's units 0-3 (+ 3. the upsample)
	RB_RHI_FlashBounceGather( r, fp, bounceProg, upProg, c.diDepthImg, c.diAlbedoImg, c.diMatImg, "restir.di.flash.gather", "restir.di.flash.up" );
	rhiFlashBounceThisView = true;
}

// r_rtReStirDIFlashDirect (docs/rtx-restir-di.md "Weapon-light direct term"): pack restir_di_flashdirect.frag's uniforms from the
// gather's (gp: the same lights, TLAS, cookies, grates and material inputs) for the FULL view, and decide whether it lights the
// weapon lights this view. Runs in the DI pass, BEFORE the light loop, so the forward skip (RB_RHI_LightDeferred) and the apply's
// draw can never disagree within a view. Debug views (no apply) get the uniforms too and draw the term as irradiance.
static void RB_RHI_ReStirDIFlashDirectPrep( rhi::RHI *r, const diPassCtx_t &c, const rhi::RenderParams &gp ) {
	rhiFlashDirectReadyThisView = false;
	rhiFlashDirectLitThisView = false;
	// needs the weapon lights out of DI (DIFORWARD rows to shade), an RT scene for the shadow ray, and the PBR material model
	// (r_pbr 0's Lambert-only DI material would drop the specular the forward path draws)
	if ( !r_rtReStirDIFlashDirect.GetBool() || !r_rtReStirDIDynamicForward.GetBool() || !r_pbr.GetBool()
			|| c.tlas == 0 || c.lightAddr == 0 || s_sceneFastRowCount <= 0
			|| c.w <= 0 || c.h <= 0 || c.uploadW <= 0 || c.uploadH <= 0
			|| r->LoadShader( "restir_di_flashdirect" ) == 0 ) {
		return;
	}
	rhi::RenderParams &fp = rhiFlashDirectParms;
	fp = gp;
	fp.screenCorrection[0] = 1.0f / c.w;							// one fragment = one view pixel
	fp.screenCorrection[1] = 1.0f / c.h;
	// the gather's convention (diSurfaceAt): SCREEN PIXEL -> depth tc, i.e. ( w / rw ) / uploadW with rw = w. NOT the apply's
	// uv -> tc ( w / uploadW ): with that every depth read landed w times too far out, clamped to the edge texel, and the
	// rebuilt surfaces sat nowhere near the light (2026-12-14: the term was ~black, only reflections lit shiny surfaces)
	fp.depthTexRecip[0] = 1.0f / c.uploadW;
	fp.depthTexRecip[1] = 1.0f / c.uploadH;
	fp.localParam1[2] = 0.0f;										// no checkerboard
	fp.shadowFalloffS[2] = 0.0f;									// the FULL material response (not the spec re-shade's irradiance)
	const int nSlot = Min( s_sceneFastRowCount, RT_FAST_ROWS_MAX );
	const unsigned int rows[2] = { (unsigned int)s_sceneFastRows[0], (unsigned int)( nSlot > 1 ? s_sceneFastRows[1] : 0 ) };
	memcpy( &fp.clipPlane[0], rows, sizeof( rows ) );				// bit-cast row indices
	fp.clipPlane[2] = (float)nSlot;
	fp.clipPlane[3] = 0.0f;
	memset( fp.parallaxParms2, 0, sizeof( fp.parallaxParms2 ) );
	memset( fp.aoParms, 0, sizeof( fp.aoParms ) );
	memset( fp.occlusionParms, 0, sizeof( fp.occlusionParms ) );
	rhiFlashDirectReadyThisView = true;
	rhiFlashDirectLitThisView = c.diApply;
}

// draws the weapon-light direct term into the open HDR scene pass (additive), lit = the apply's units (albedo / material / AO),
// else the debug views' irradiance. The caller has set the full-view viewport + scissor.
static void RB_RHI_ReStirDIFlashDirectDraw( rhi::RHI *r, const viewDef_t *viewDef, bool lit, rhi::ImageHandle albedoImg, rhi::ImageHandle matImg ) {
	rhi::ShaderHandle prog = r->LoadShader( "restir_di_flashdirect" );
	if ( !prog || !rhiFlashDirectReadyThisView || viewDef == NULL ) {
		return;
	}
	// only the screen the weapon lights reach: the union of their scissor rects (the frontend's, the very rect their forward
	// draws were clipped to). A light this view has no viewLight for lights nothing on screen.
	idScreenRect sc;
	sc.Clear();
	for ( const viewLight_t *vl = viewDef->viewLights; vl != NULL; vl = vl->next ) {
		if ( vl->lightDef == NULL ) {
			continue;
		}
		for ( int k = 0; k < s_sceneFastRowCount && k < RT_FAST_ROWS_MAX; k++ ) {
			if ( s_sceneFastDefs[ k ] == vl->lightDef->index ) {
				sc.Union( vl->scissorRect );
			}
		}
	}
	if ( sc.IsEmpty() ) {
		return;
	}
	rhi::RenderParams fp = rhiFlashDirectParms;
	fp.parallaxParms2[0] = lit ? 0.0f : 1.0f;
	fp.parallaxParms2[1] = 0.0f;
	bool aoOn = false;
	if ( lit ) {
		// AO on direct light, as RB_RHI_ReStirDIApply / RB_RHI_FillSsaoParms
		const float aoDirect = idMath::ClampFloat( 0.0f, 1.0f, r_ssaoDirectLight.GetFloat() );
		aoOn = rhiSsaoAppliedThisView && rhiSsaoResultRT != 0 && aoDirect > 0.0f;
		fp.occlusionParms[0] = aoOn ? 1.0f : 0.0f;
		fp.aoParms[0] = idMath::ClampFloat( 0.0f, 1.0f, r_aoLightAware.GetFloat() );
		fp.aoParms[1] = r_aoMicroShadows.GetBool() ? 1.0f : 0.0f;
		fp.aoParms[2] = aoDirect;
		fp.aoParms[3] = idMath::ClampFloat( 0.0f, 1.0f, r_ssaoFloor.GetFloat() );
		fp.occlusionParms[2] = ( r_occlusionMaps.GetBool() && R_BackendSupportsEnhancements() )
			? Max( RB_RHI_OcclusionSourceScale( true ), RB_RHI_OcclusionSourceScale( false ) )
			  * idMath::ClampFloat( 0.0f, 1.0f, r_occlusionMapDirect.GetFloat() )
			: 0.0f;
	}
	r->GpuScopeBegin( "restir.di.flash.direct" );
	RB_RHI_BindUnit( 0, globalImages->currentDepthImage );
	RB_RHI_BindRTUnit( r, 1, rhiNormalResultRT );
	if ( lit && albedoImg != 0 ) { RB_RHI_BindRTImage( r, 2, albedoImg ); } else { RB_RHI_BindUnit( 2, globalImages->whiteImage ); }
	if ( lit && matImg != 0 )    { RB_RHI_BindRTImage( r, 3, matImg ); }    else { RB_RHI_BindUnit( 3, globalImages->blackImage ); }
	if ( aoOn ) { RB_RHI_BindRTUnit( r, 5, rhiSsaoResultRT ); } else { RB_RHI_BindUnit( 5, globalImages->whiteImage ); }
	backEnd.currentScissor = sc;
	r->SetScissor( viewDef->viewport.x1 + sc.x1, viewDef->viewport.y1 + sc.y1, sc.x2 + 1 - sc.x1, sc.y2 + 1 - sc.y1 );
	RB_RHI_DrawFullscreen( r, prog, fp, 0, GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE );
	// back to the full view (RB_RHI_ReStirDIApply's rule: the next surface draw re-applies its own rect from there)
	RB_RHI_SetViewViewportScissor( r, viewDef, viewDef->viewport.x2 - viewDef->viewport.x1 + 1, viewDef->viewport.y2 - viewDef->viewport.y1 + 1 );
	r->GpuScopeEnd();
}

static void RB_RHI_ReStirDIDenoise( rhi::RHI *r, const diPassCtx_t &c, rhi::ImageHandle diConfImg, rhi::RenderTargetHandle diGuideRT, rhi::ImageHandle nrdVel, int diMainF, bool diCut, bool giSep ) {
	const viewDef_t *viewDef = c.viewDef;
	const int rw = c.rw;
	const int rh = c.rh;
	const float resScale = c.resScale;
	const bool cbActive = c.cbActive;
	const bool shMode = c.shMode;
	const float diHitScale = c.diHitScale;
	rhi::RtaoDenoiseArgs da;
	memset( &da, 0, sizeof( da ) );
	da.giMode = true;									// REBLUR_DIFFUSE into GetRtgiOutputImage (shared GI slot)
	da.shMode = shMode;									// REBLUR_DIFFUSE_SH: + att3 SH1 in, GetRtgiOutputSh1Image out
	da.shAtt  = 3;
	da.rayRT = rhiReStirDIRT;							// att0 = YCoCg radiance+hitdist (half-packed when cb); guides in att1/att2
	const bool cbDenoise = cbActive && diGuideRT != 0;	// guides ready -> NRD reconstructs the half-packed radiance
	da.viewzRT  = cbDenoise ? diGuideRT : rhiReStirDIRT;	da.viewzAtt  = 1;
	da.normalRT = cbDenoise ? diGuideRT : rhiReStirDIRT;	da.normalAtt = 2;
	da.checkerboard = cbDenoise ? 1 : 0;				// 1 = BLACK (constant); NRD flips per frameIndex to read the packed parity
	da.velImage = nrdVel;								// velocity at the gather res (downsampled when rw < w)
	da.w = rw;	da.h = rh;
	memcpy( da.viewToClip,  viewDef->unjitteredProjectionMatrix, sizeof( da.viewToClip ) );
	memcpy( da.worldToView, viewDef->worldSpace.modelViewMatrix, sizeof( da.worldToView ) );
	memcpy( da.viewToClipPrev,  rhiReStirDIPrevValid ? rhiReStirDIPrevProj : da.viewToClip,  sizeof( da.viewToClipPrev ) );
	memcpy( da.worldToViewPrev, rhiReStirDIPrevValid ? rhiReStirDIPrevView : da.worldToView, sizeof( da.worldToViewPrev ) );
	da.jitterX = -viewDef->jitter[0] * resScale;
	da.jitterY =  viewDef->jitter[1] * resScale;
	da.jitterPrevX = rhiReStirDIPrevValid ? -rhiReStirDIPrevJitter[0] * resScale : da.jitterX;
	da.jitterPrevY = rhiReStirDIPrevValid ?  rhiReStirDIPrevJitter[1] * resScale : da.jitterY;
	da.mvScaleX = -1.0f;	da.mvScaleY = 1.0f;			// engine (currUV-prevUV)*0.5 +Y-up -> NRD 2D screen-space
	da.hitDistA = 0.5f * diHitScale;	da.hitDistB = 0.1f;	// MUST match restir_di.frag's nhd normalization
	da.maxAccumFrames = diMainF;							// history cap (hoisted above: R0 seconds-based) - ReLAX diffuseMaxAccumulatedFrameNum
	rhiReStirDIHistFrames = diMainF;						// the debug overlay's history-length ramp divides by this
	// lag knobs still read by ReLAX (default to today's effective values); the ReBLUR-only ones were trimmed at R6
	da.fastClampSigma   = r_rtReStirDIFastClamp.GetFloat();	// ReLAX fastHistoryClampingSigmaScale
	// Interlock: the R1 gradient confidence is NRD's recommended replacement for the built-in antilag, not a
	// supplement - running both double-rejects history on every lighting change (the flat-area dimming the
	// gradient exists to avoid). So when the gradient is on it forces antilag off; antilag is the fallback only
	// when the gradient is off.
	da.antilagOff       = !r_rtReStirDIAntilag.GetBool() || r_rtReStirDIGradient.GetBool();
	da.disocclusionThreshold = r_rtReStirDIDisocclusion.GetFloat();	// 0.01 = NRD default
	da.returnHistoryLength = true;							// .w = accumulated frames (debug view 4; R3's disocclusion boost)
	da.validation       = ( r_rtReStirDIDebug.GetInteger() == 3 );	// NRD's validation overlay for debug view 3
	// R2 (Plan R2): ReLAX family + its settings (Remix direct-light preset / RTXDI sample as the starting values)
	da.denoiser            = 1;								// R6: DI is ReLAX-only
	da.fastFrames          = r_rtReStirDIRelaxFast.GetInteger();	// ReLAX diffuseMaxFastAccumulatedFrameNum (Remix direct: 1, "to reduce trail")
	if ( r_rtReStirDIRelaxFastMs.GetFloat() > 0.0f ) {
		// in TIME, like the main history: 8 frames were 200 ms of trail at 40 fps but 55 ms at 144
		const float fps = 1000.0f / RB_RHI_SmoothedFrameMs();
		da.fastFrames = Max( 1, (int)( r_rtReStirDIRelaxFastMs.GetFloat() * 0.001f * fps + 0.5f ) );
	}
	da.relaxPrepass        = r_rtReStirDIRelaxPrepass.GetFloat();
	da.relaxPhiLuminance   = r_rtReStirDIRelaxPhi.GetFloat();
	da.relaxAtrous         = r_rtReStirDIRelaxAtrous.GetInteger();
	da.relaxVarianceHistory = r_rtReStirDIRelaxVarianceHist.GetInteger();
	da.relaxConfRelax      = r_rtReStirDIRelaxConfRelax.GetFloat();
	da.relaxAntiFirefly    = r_rtReStirDIRelaxFirefly.GetBool();
	// DI spatial-cleanup overrides still read by ReLAX (the ReBLUR-only prepass/blur-radius were trimmed at R6). 0 = NRD default.
	da.historyFixFrameNum = r_rtReStirDIHistoryFix.GetInteger();	// spatial reconstruction on thin/disoccluded (moving) history
	da.edgeStopScale      = r_rtReStirDIEdgeStop.GetFloat();		// >1 blurs across detail edges (grate-noise lever; costs detail)
	da.confImage = diConfImg;							// IN_DIFF_CONFIDENCE (0 = not provided this frame)
	da.disoccMixImage = ( diConfImg != 0 ) ? rhiReStirDIDisoccMixThisView : 0;	// R1: forced ReLAX history resets (r_rtReStirDIGradientReset)
	da.denoisingRange = 20000.0f;
	da.frameIndex = (unsigned int)tr.frameCount;
	da.reset = !rhiReStirDIPrevValid || diCut;			// first DI frame / interruption / R0: camera cut
	r->GpuScopeBegin( "restir.di.denoise" );			// r_vkGpuTime 2: NRD REBLUR_DIFFUSE dispatches
	rhiReStirDIDenoisedThisView = r->RtaoDenoise( da );	// -> GetRtgiOutputImage holds the denoised DI
	r->GpuScopeEnd();

	// r_rtReStirDIGiSeparate: the bounce on its OWN ReLAX SH (channel 1) - the same guides, motion, checkerboard, edge stopping
	// and forced resets as DI (the gradient's disocclusion mix: a light that really changed changes its bounce too), but its own,
	// longer history. No confidence input: the gradient measures the DIRECT light's change. Only after DI denoised (the
	// instance, the guides and the velocity staging are known good).
	if ( giSep && rhiReStirDIDenoisedThisView && rhiReStirDIGiRT != 0 ) {
		da.channel    = 1;
		da.rayRT      = rhiReStirDIGiRT;
		da.shAtt      = 2;								// the RTGI MRT layout: SH0 att0, SH1 att2 (restir_di_gicopy.frag)
		da.confImage  = 0;
		da.validation = false;
		int giMainF = 0, giFastUnused = 0;
		RB_RHI_NrdHistoryFrames( 63, r_rtReStirDIGiHistoryMs.GetFloat(), 0, giMainF, giFastUnused );
		da.maxAccumFrames = giMainF;
		da.fastFrames = r_rtReStirDIRelaxFast.GetInteger();
		if ( r_rtReStirDIGiFastMs.GetFloat() > 0.0f ) {
			const float fps = 1000.0f / RB_RHI_SmoothedFrameMs();
			da.fastFrames = Max( 1, (int)( r_rtReStirDIGiFastMs.GetFloat() * 0.001f * fps + 0.5f ) );
		}
		da.relaxAtrous = r_rtReStirDIGiAtrous.GetInteger();
		// the spatial / clamp knobs DI tuned for its clean, snappy direct signal are too tight for the sparse bounce (user test
		// 2026-12-12: separate + DI's knobs = "a little less" boiling; the calming test had the clamp at 2.5): its own
		da.relaxPrepass      = r_rtReStirDIGiPrepass.GetFloat();
		da.relaxPhiLuminance = r_rtReStirDIGiPhi.GetFloat();
		da.fastClampSigma    = r_rtReStirDIGiFastClamp.GetFloat();
		da.relaxAntiFirefly  = r_rtReStirDIGiFirefly.GetBool();
		da.reset = !rhiReStirDIGiPrevValid || diCut;
		r->GpuScopeBegin( "restir.di.denoise.gi" );		// r_vkGpuTime 2: the second ReLAX dispatch
		rhiReStirDIGiDenoisedThisView = r->RtaoDenoise( da );
		r->GpuScopeEnd();
	}
}

static void RB_RHI_ReStirDIPass( rhi::RHI *r, const viewDef_t *viewDef ) {
	// the world-only depth when the prepass deferred the weapon this view (same POT capture size), else _currentDepth
	idImage *diDepthImg = ( rhiWorldDepthThisView && globalImages->worldDepthImage->rhiHandle != 0 )
		? globalImages->worldDepthImage : globalImages->currentDepthImage;
	rhiReStirDIRanThisView = false;
	rhiReStirDIDenoisedThisView = false;	// reset on every early-out (the debug overlay gates on it)
	rhiReStirDIGiSepThisView = false;		// (the separate bounce: decided at the gather, below)
	rhiFlashBounceThisView = false;			// r_rtFlashBounce: decided after the gather, below
	rhiFlashDirectReadyThisView = false;	// r_rtReStirDIFlashDirect: decided after the gather, below
	rhiFlashDirectLitThisView = false;
	rhiReStirDIGiDenoisedThisView = false;
	rhiReStirDIApplyThisView = false;		// Stage D: set below only when DI will light this view (the forward loop + apply key off it)
	rhiReStirDIAppliedThisView = false;
	rhiDlssRRNoisyThisView = RB_RHI_DlssRRWanted( r, viewDef );	// RR2: keep the signal raw for Ray Reconstruction
	// ray_query in restir_di.frag (Stage 2 visibility) pipelines only on RT hardware, so gate on it here
	// (the shader won't even load otherwise). The TLAS itself may still be absent this frame -> unshadowed.
	if ( !r_rtReStirDI.GetBool() || rhi::GetActiveBackendType() != rhi::BT_VULKAN || !r->SupportsRayQuery() ) {
		return;
	}
	const bool fullscreenView = viewDef->isWindowView;	// the primary scene view
	if ( !viewDef->viewEntitys || viewDef->isSubview || !fullscreenView ) {
		return;
	}
	if ( diDepthImg->uploadWidth <= 0
			|| !rhiNormalReadyThisView || rhiNormalResultRT == 0 ) {
		return;		// needs the sealed depth + the bump-mapped normal G-buffer
	}
	unsigned long long lightAddr = 0;
	RB_RHI_GatherSceneLights( r, viewDef, &lightAddr );
	const int numLights = RB_RHI_SceneRowCount();		// E2 v3: EVERY row - placed lights, fog rows (skipped by flag), emitter rows
	if ( lightAddr == 0 || numLights <= 0 ) {
		return;		// no scene lights -> nothing to resample
	}
	// RT light grid (docs/rtx-light-grid.md): fill the per-cell candidate grid once this frame, before the gather that
	// consumes it (L2). Default off = no-op. The fill guards itself to once per frame across passes.
	RB_RHI_LightGridBegin( r, viewDef );
	RB_RHI_LightGridFill( r, lightAddr, numLights );
	// the gather's DEFAULT program assumes both cheap RIS targets (restir_di.frag DI_FULL_TARGET): the full-target paths - the
	// emitter area shade in the candidate loop, the material read before it - only compiled into restir_di_full, so the program
	// everybody runs does not carry their registers (2026-11-03). Either debug A/B off -> the full-target program.
	const bool diFullTarget = !r_rtEmissiveCheapTarget.GetBool() || !r_rtReStirDICheapTarget.GetBool();
	// DIAG r_rtDiGatherProfile: the default program with removable pieces (restir_di_prof.frag DI_PROFILE), cheap targets only
	const bool diProfile = !diFullTarget && r_rtDiGatherProfile.GetInteger() != 0;
	rhi::ShaderHandle prog = r->LoadShader( diFullTarget ? "restir_di_full" : diProfile ? "restir_di_prof" : "restir_di" );	// fresh 1-spp gather -> radiance
	if ( !prog ) {
		return;
	}

	const int w = viewDef->viewport.x2 - viewDef->viewport.x1 + 1;
	const int h = viewDef->viewport.y2 - viewDef->viewport.y1 + 1;

	// Resolution: r_rtReStirDIResScale runs the gather + NRD at a fraction of the screen (upscaled for display);
	// r_rtReStirDICheckerboard then traces half of THOSE pixels (packed left, NRD reconstructs the rest). Both
	// compose, exactly like RB_RHI_RtgiPass. Checkerboard needs the velocity MRT + an even internal width.
	// RR2: Ray Reconstruction wants every render pixel traced (no checkerboard, full render res)
	const bool  cbActive = r_rtReStirDICheckerboard.GetBool() && rhiNormalVelThisView && rhiNormalReadyThisView && !rhiDlssRRNoisyThisView;
	const float resScale = rhiDlssRRNoisyThisView ? 1.0f : idMath::ClampFloat( 0.25f, 1.0f, r_rtReStirDIResScale.GetFloat() );
	int rw = (int)( w * resScale + 0.5f );	if ( rw < 1 ) rw = 1;
	int rh = (int)( h * resScale + 0.5f );	if ( rh < 1 ) rh = 1;
	if ( cbActive ) { rw &= ~1; if ( rw < 2 ) rw = 2; }		// even internal width so the 2x1 checkerboard packs cleanly
	const float cbParity = cbActive ? (float)( 1 + ( (int)tr.frameCount & 1 ) ) : 0.0f;

	// (re)create the NRD guide MRT at the INTERNAL res (rw x rh). att0 = NRD-YCoCg radiance + normHitDist
	// (RGBA16F), att1 = viewZ (R16F), att2 = packed normal (RGBA16F) - the exact layout RtaoDenoise(giMode) reads,
	// so the shared REBLUR_DIFFUSE denoise drops in unchanged (CreateRenderTargetRtgiMrt is the RTGI gather's MRT).
	// SH mode (r_rtReStirDISH): the 4-attachment gather target (+SH1) and REBLUR_DIFFUSE_SH; the apply re-resolves the
	// cosine against the full-res normal so bump detail survives (docs/rtx-restir-di.md)
	// R1: the gather target is always the 4-attachment DI MRT (att1 RG16F = viewZ + gradient luminance, att3.w = the
	// chosen light's row) whether or not SH mode is on - the side data is what next frame's gradient pass re-shades.
	const bool shMode = r_rtReStirDISH.GetBool();
	if ( !RB_RHI_ReStirDIEnsureTargets( r, rw, rh ) ) {
		return;
	}
	// this gather writes the one it did not write last; the other is last frame's (a gather that never ran since leaves
	// rhiReStirDILastWritten unchanged, so a skipped frame never makes the side data two frames old or unwritten)
	rhiReStirDIRT     = rhiReStirDIPairRT[ ( rhiReStirDILastWritten == 0 ) ? 1 : 0 ];
	rhiReStirDIPrevRT = ( rhiReStirDILastWritten >= 0 ) ? rhiReStirDIPairRT[ rhiReStirDILastWritten ] : 0;
	rhiReStirDIShThisView = shMode;
	// R6: DI is ReLAX-only (ReBLUR still serves RTAO/RTGI): the gather writes the ReLAX encoding (linear + raw hitDist)
	// and the denoise, gradient confidence and apply all assume it

	float invView[16];
	if ( !RB_RHI_InvertMatrix( viewDef->worldSpace.modelViewMatrix, invView ) ) {
		return;
	}
	const float *proj  = viewDef->projectionMatrix;
	const float invP00 = ( proj[0] != 0.0f ) ? 1.0f / proj[0] : 1.0f;
	const float invP11 = ( proj[5] != 0.0f ) ? 1.0f / proj[5] : 1.0f;
	const int uploadW = diDepthImg->uploadWidth;
	const int uploadH = diDepthImg->uploadHeight;

	const unsigned long long tlas = r->GetTlasAddress();			// 0 = no RT scene this frame: the gather skips its visibility ray
	const unsigned long long geoTable = r->GetRtGeoTableAddress();
	const bool combineGI = r_rtgi.GetBool() && tlas != 0 && geoTable != 0;	// the RTGI one-bounce folds into this gather (RB_RHI_ReStirDIBounceParms)
	diPassCtx_t c;
	c.viewDef = viewDef;	c.diDepthImg = diDepthImg;
	c.w = w;	c.h = h;	c.rw = rw;	c.rh = rh;	c.uploadW = uploadW;	c.uploadH = uploadH;
	c.resScale = resScale;	c.cbParity = cbParity;	c.cbActive = cbActive;	c.shMode = shMode;	c.diFullTarget = diFullTarget;
	c.combineGI = combineGI;	c.diApply = false;	c.diAlbedoImg = 0;	c.diMatImg = 0;		// RB_RHI_ReStirDIApplyParms decides
	c.lightAddr = lightAddr;	c.numLights = numLights;	c.tlas = tlas;	c.geoTable = geoTable;
	memcpy( c.invView, invView, sizeof( c.invView ) );	c.invP00 = invP00;	c.invP11 = invP11;
	c.diHitScale = 1024.0f;	// NRD hit-distance A = 0.5 * this: the gather parms and the denoise MUST agree

	rhi::RenderParams parms;
	RB_RHI_ReStirDIGatherParms( c, parms );
	RB_RHI_ReStirDIBounceParms( c, parms );
	// (the RT irradiance cache is packed just before the gather draw, once the velocity at the gather res is known)

	RB_RHI_ReStirDIApplyParms( r, c, parms );
	const bool diApply = c.diApply;
	// ---- the velocity at the gather res + the NRD history window, hoisted (R1): the gradient chain below needs both
	// BEFORE the gather, the denoise after it ----
	rhi::ImageHandle diVelImg = ( rhiNormalVelThisView && rhiNormalReadyThisView )
		? r->GetRenderTargetImage3( rhiNormalResultRT ) : 0;
	const bool nrdFree = !rhiRtgiDenoisedThisView && !rhiRtaoDenoisedThisView;	// the shared NRD slot is ours this frame
	const rhi::ImageHandle nrdVel = RB_RHI_ReStirDIVelocityAtRes( r, diVelImg, nrdFree, w, h, rw, rh );
	int diMainF = 0, diFastUnused = 0;	// NRD history cap (DI's own; mirrors RTGI's History Length); R0: r_rtReStirDIHistoryMs
	RB_RHI_NrdHistoryFrames( r_rtReStirDIHistory.GetInteger(), r_rtReStirDIHistoryMs.GetFloat(),
		0, diMainF, diFastUnused );	// R6: DI is ReLAX-only; the fast history comes from r_rtReStirDIRelaxFast below
	const bool diCut = RB_RHI_NrdHistoryReset( viewDef );

	diBoost_t boost;
	memset( &boost, 0, sizeof( boost ) );
	RB_RHI_ReStirDIBoostBegin( r, rw, rh, diFullTarget, nrdVel, nrdFree, boost );
	// ---- R1 rev.2: last frame's side data (att1 viewZ+lum / att2 normal / att3 SH1+row) survives the gather, so the
	// gradient pass can run AFTER it and see BOTH frames' picks (RTXDI: the brightest sample of either frame). It is the
	// other gather MRT of the pair (rhiReStirDIPrevRT): no copies. ----
	const float diPrevCb = rhiReStirDIPrevCb;
	const bool diPrevSideValid = ( r_rtReStirDIGradient.GetBool() || boost.boostWant ) && rhiReStirDIGatherPrevValid
		&& rhiReStirDIPrevRT != 0 && rhiReStirDIPrevRT != rhiReStirDIRT && nrdVel != 0 && nrdFree && !diCut;
	const rhi::ImageHandle diPrevSide[3] = {
		diPrevSideValid ? r->GetRenderTargetImage2( rhiReStirDIPrevRT ) : 0,	// last frame's ( viewZ, lum )
		diPrevSideValid ? r->GetRenderTargetImage3( rhiReStirDIPrevRT ) : 0,	// last frame's packed normal
		diPrevSideValid ? r->GetRenderTargetImage4( rhiReStirDIPrevRT ) : 0 };	// last frame's ( SH1, row + 1 [+ boost bit] )

	RB_RHI_ReStirDIBoostParms( r, viewDef, diCut, diPrevSideValid, diPrevCb, diMainF, boost, parms );
	// RT irradiance cache (docs/rtx-irradiance-cache.md): the combined bounce learns the cache at every traced STATIC pixel
	// and reads it at its hit (multi-bounce). Only with the bounce; slot address in u_particleRadius.zw (.xy = the geo
	// table). Flag 8 = the velocity at the gather res rides unit 10 (bound below), so the gather tells movers from the
	// camera's own motion (u_prevMvpMatrix = last frame's view, set above) and never lets them teach. The gradient pass
	// inherits the packing (gp = parms) for its cell reset (C3). Off (default) packs nothing.
	const bool diCache = combineGI && RB_RHI_RtgiCacheBegin( r, viewDef, diApply && r_rtgiCacheTail.GetBool() );	// C6 tail only when DI lights the scene
	if ( diCache ) {
		if ( nrdVel != 0 ) { rhiRtgiCache.parms.flags |= 8u; }
		RB_RHI_RtgiCachePack( parms, rhiRtgiCache.parms, true );
	}
	// RT light grid (docs/rtx-light-grid.md L2): the grid vec4 into u_occlusionParms (free here) so the gather draws
	// candidates from each point's cell instead of every light. Begin + Fill ran above; readyThisView gates it off cleanly.
	if ( rhiRtLightGrid.readyThisView && rhiRtLightGrid.filledThisFrame ) {	// never hand a consumer an UNFILLED grid (garbage indices)
		RB_RHI_LightGridPack( parms, rhiRtLightGrid.parms );
	}
	// r_rtReStirDIGiSeparate: the bounce gets its own denoise (SH mode only - its NRD input is an SH pair - and only with the side
	// record, which carries it to the copy pass); otherwise it stays combined, exactly as before
	const bool giSepWant = combineGI && shMode && r_rtReStirDIGiSeparate.GetBool();
	RB_RHI_ReStirDIBoostSide( r, rw, rh, giSepWant, boost, parms );
	const bool giSep = giSepWant && boost.diGiSide;
	if ( giSep ) { parms.specularParms[0] = 2.0f; }		// restir_di.frag: combine on (> 0.5) + SEPARATE (> 1.5)
	rhiReStirDIGiSepThisView = giSep;
	rhiReStirDIGiDenoisedThisView = false;
	RB_RHI_ReStirDIBindGatherInputs( r, c, boost, diPrevSide, nrdVel );
	RB_RHI_ReStirDIGatherDraw( r, c, boost, prog, parms );
	rhiReStirDIRanThisView = true;
	rhiReStirDIApplyThisView = diApply;				// Stage D: from here on this view is DI-lit (forward loop + apply)
	rhiReStirDIGatherPrevValid = true;				// R1: the MRT now holds this frame's side data for next frame's gradient
	rhiReStirDILastWritten = ( rhiReStirDIRT == rhiReStirDIPairRT[1] ) ? 1 : 0;	// next gather writes the other of the pair
	rhiReStirDIPrevCb = cbParity;
	if ( giSep && !RB_RHI_ReStirDIGiCopy( r, c ) ) {
		rhiReStirDIGiSepThisView = false;		// no NRD input: the bounce of this view is lost (one frame), never mis-added
	}
	RB_RHI_ReStirDIFlashBounce( r, c, parms );		// r_rtFlashBounce: the weapon lights' bounce, every frame (default off: no-op)
	RB_RHI_ReStirDIFlashDirectPrep( r, c, parms );	// r_rtReStirDIFlashDirect: the weapon lights' direct term (default off: no-op)

	const rhi::ImageHandle diGradConfImg = rhiDlssRRNoisyThisView ? 0	// RR2: no NRD to feed
		: RB_RHI_ReStirDIGradient( r, c, parms, diPrevSideValid, diPrevSide, diPrevCb, nrdVel, diMainF );
	// RT irradiance cache: resolve AFTER the gather (its accumulation atomics) and the gradient (its C3 cell resets),
	// before the denoise - one compute dispatch mid-scene (docs/rtx-irradiance-cache.md)
	if ( diCache ) {
		RB_RHI_RtgiCacheResolve( r );
	}

	// ---- NRD REBLUR_DIFFUSE denoise (mirrors RB_RHI_RtgiPass's H6b) ----
	// DI borrows the SHARED GI denoiser (NRD_ID_REBLUR_GI) and its output image (GetRtgiOutputImage), so it can
	// run only when neither RTGI nor RTAO drove the single NRD instance this frame (one instance = one resolution
	// + shared REBLUR_GI history). For bring-up that means r_rtgi 0 and r_rtao 0; otherwise the raw 1-spp gather
	// is kept (grainy) and the debug overlay shows that. Also needs the velocity MRT for NRD IN_MV (diVelImg /
	// nrdVel / nrdFree were resolved above, before the gradient chain).
	if ( diVelImg != 0 && nrdFree && !rhiDlssRRNoisyThisView ) {	// RR2: Ray Reconstruction denoises instead
		// DI history confidence fed to NRD (IN_DIFF_CONFIDENCE) = the R1 gradient (r_rtReStirDIGradient) when it ran this
		// frame, else none. The old luminance-confidence fallback (rtgi_confidence.frag reuse, r_rtReStirDIConfidence) was
		// trimmed at R6 - it measured noise on the raw 1-spp signal; the gradient measures the actual lighting change.
		rhi::ImageHandle diConfImg = diGradConfImg;					// R1: the gradient confidence (0 = none this frame)

		const rhi::RenderTargetHandle diGuideRT = RB_RHI_ReStirDIGuides( r, c );
		RB_RHI_ReStirDIDenoise( r, c, diConfImg, diGuideRT, nrdVel, diMainF, diCut, rhiReStirDIGiSepThisView );
	}
	rhiReStirDIGiPrevValid = rhiReStirDIGiDenoisedThisView;

	// stage this frame's camera for next frame's DI reprojection (un-jittered, as passed). PrevValid tracks
	// whether DI specifically denoised this frame: if it did not (slot taken, or no velocity), next frame resets
	// so we never reproject against another signal's (GI's) output left in the shared slot.
	memcpy( rhiReStirDIPrevProj, viewDef->unjitteredProjectionMatrix, sizeof( rhiReStirDIPrevProj ) );
	memcpy( rhiReStirDIPrevView, viewDef->worldSpace.modelViewMatrix, sizeof( rhiReStirDIPrevView ) );
	rhiReStirDIPrevJitter[0] = viewDef->jitter[0];
	rhiReStirDIPrevJitter[1] = viewDef->jitter[1];
	rhiReStirDIPrevValid = rhiReStirDIDenoisedThisView;

	RB_RHI_ForgetTexBinds();
	RB_RHI_ApplyViewScissor( r, viewDef );		// the live scissor, not just the cache: phase 1 of the prepass draws next
}

/*
===================
RB_RHI_RtShadowBlurBegin / RB_RHI_RtShadowBlurLight

r_rtShadowBlur (docs/rtx-shadow-blur.md): a screen-space blur ON TOP of the hard ray-traced
shadows the engine already has (r_rtSunShadows, r_rtMovingLights - shader mode 4, one inline
ray per lit fragment). Which lights are ray-served, and everything about every other light, is
untouched; with the cvar off nothing here runs.

A forward, per-light renderer multiplies the shadow term into the light inside the interaction
shader, so "blur the shadow" needs the shadow as an image first. Per blurred light, right before
its interactions draw:
  1. rtshadow_ray   - the mode-4 ray for every screen pixel in the light's rect (closest hit, so
                      the occluder distance sizes the penumbra). Same ray count as the inline
                      path; the interactions then skip theirs.
  2. rtshadow_tiles - 8x8 tile classification (raw, then dilated by the blur's reach)
  3. rtshadow_blur  - horizontal then vertical; early-outs on one tile fetch wherever no shadow
                      edge is within reach, which is nearly everywhere
The mask is deterministic and lives for one light of one frame: no history, no noise.

Begin: once per view, before the light loop. Needs the normal G-buffer (ray-origin offset, the
view-weapon mask) - present whenever SSAO / RTAO / motion vectors run their prepass; without it
(or on any other failure) rhiRtBlurThisView stays false and every light keeps its inline ray.

Light: must NOT RB_RHI_ForgetTexBinds() - the loop's AO buffer rides unit 9 for every light.
Units 0-1 are rebound by each interaction draw (Vulkan binds record unconditionally).
===================
*/
static void RB_RHI_RtShadowBlurBegin( rhi::RHI *r, const viewDef_t *viewDef ) {
	rhiRtBlurThisView = false;
	RB_RHI_RtShadowDbgFrame( viewDef );
	if ( !r_rtShadowBlur.GetBool() || rhi::GetActiveBackendType() != rhi::BT_VULKAN
			|| r_skipInteractions.GetBool()
			|| !( r_rtSunShadows.GetBool() || r_rtMovingLights.GetBool() || r_rtAllLights.GetBool() ) ) {
		return;
	}
	const bool fullscreenView = viewDef->isWindowView;	// the primary scene view (set by RenderScene)
	if ( !viewDef->viewEntitys || viewDef->isSubview || !fullscreenView ) {
		return;		// the mask is addressed by gl_FragCoord of the main view
	}
	if ( globalImages->currentDepthImage->uploadWidth <= 0
			|| !rhiNormalReadyThisView || rhiNormalResultRT == 0 || r->GetTlasAddress() == 0 ) {
		return;
	}
	rhiRtBlur.rayProg  = r->LoadShader( "rtshadow_ray" );
	rhiRtBlur.tileProg = r->LoadShader( "rtshadow_tiles" );
	rhiRtBlur.blurProg = r->LoadShader( "rtshadow_blur" );
	if ( !rhiRtBlur.rayProg || !rhiRtBlur.tileProg || !rhiRtBlur.blurProg
			|| !RB_RHI_InvertMatrix( viewDef->worldSpace.modelViewMatrix, rhiRtBlur.invView ) ) {
		return;
	}

	const int w = viewDef->viewport.x2 - viewDef->viewport.x1 + 1;
	const int h = viewDef->viewport.y2 - viewDef->viewport.y1 + 1;
	if ( rhiRtBlurRayRT && r->GetRenderTargetImage( rhiRtBlurRayRT ) == 0 ) {
		rhiRtBlurRayRT = rhiRtBlurPingRT = rhiRtBlurMaskRT = rhiRtBlurTileRT[0] = rhiRtBlurTileRT[1] = 0;	// lost context
	}
	rhiRtBlurFrame++;
	myGlMultMatrix( viewDef->worldSpace.modelViewMatrix, viewDef->projectionMatrix, rhiRtBlur.viewProj );
	// staggered-mask slots: gone with a resize / lost context / the option; idle ones are freed
	for ( int i = 0; i < RT_BLUR_MAX_SLOTS; i++ ) {
		rtBlurSlot_t &sl = rhiRtBlurSlots[i];
		if ( sl.lastUsedFrame == 0 ) {
			continue;
		}
		const bool lost = sl.maskRT && r->GetRenderTargetImage( sl.maskRT ) == 0;
		if ( lost || w != rhiRtBlurW || h != rhiRtBlurH || !r_rtShadowBlurStagger.GetBool()
				|| rhiRtBlurFrame - sl.lastUsedFrame > RT_BLUR_SLOT_IDLE_FRAMES ) {
			if ( sl.maskRT && !lost ) { r->DestroyRenderTarget( sl.maskRT ); }
			memset( &sl, 0, sizeof( sl ) );
		}
	}
	if ( w != rhiRtBlurW || h != rhiRtBlurH ) {
		if ( rhiRtBlurRayRT )     { r->DestroyRenderTarget( rhiRtBlurRayRT );     rhiRtBlurRayRT = 0; }
		if ( rhiRtBlurPingRT )    { r->DestroyRenderTarget( rhiRtBlurPingRT );    rhiRtBlurPingRT = 0; }
		if ( rhiRtBlurMaskRT )    { r->DestroyRenderTarget( rhiRtBlurMaskRT );    rhiRtBlurMaskRT = 0; }
		if ( rhiRtBlurTileRT[0] ) { r->DestroyRenderTarget( rhiRtBlurTileRT[0] ); rhiRtBlurTileRT[0] = 0; }
		if ( rhiRtBlurTileRT[1] ) { r->DestroyRenderTarget( rhiRtBlurTileRT[1] ); rhiRtBlurTileRT[1] = 0; }
		rhiRtBlurW = w;
		rhiRtBlurH = h;
	}
	const int tw = ( w + 7 ) / 8, th = ( h + 7 ) / 8;
	if ( !rhiRtBlurRayRT ) {
		// the MRT variant carries the RG8 summary attachment for the fast tile pass; fall back to
		// the plain RGBA16F target (summary attachment absent -> the tile pass reads attachment 0)
		rhiRtBlurRayRT = r->CreateRenderTargetBlurRay( w, h );
		if ( !rhiRtBlurRayRT ) { rhiRtBlurRayRT = r->CreateRenderTargetMipped( rhi::IF_RGBA16F, w, h, 1 ); }
	}
	if ( !rhiRtBlurPingRT )    { rhiRtBlurPingRT    = r->CreateRenderTargetMipped( rhi::IF_RGBA16F, w, h, 1 ); }
	if ( !rhiRtBlurMaskRT )    { rhiRtBlurMaskRT    = r->CreateRenderTargetMipped( rhi::IF_R16F, w, h, 1 ); }
	if ( !rhiRtBlurTileRT[0] ) { rhiRtBlurTileRT[0] = r->CreateRenderTargetMipped( rhi::IF_RGBA8, tw, th, 1 ); }
	if ( !rhiRtBlurTileRT[1] ) { rhiRtBlurTileRT[1] = r->CreateRenderTargetMipped( rhi::IF_RGBA8, tw, th, 1 ); }
	rhiRtBlurThisView = rhiRtBlurRayRT && rhiRtBlurPingRT && rhiRtBlurMaskRT && rhiRtBlurTileRT[0] && rhiRtBlurTileRT[1];

}

// The screen rect the blur actually has to cover for one light. vLight->scissorRect is the union of
// its surfaces' SCISSORS, and a surface's scissor is its whole area's portal rect - so one wall of
// the room the viewer stands in makes the light "full screen" even if the lit surfaces fill a
// corner of it. The inline mode-4 ray never paid for that (it only runs on the fragments of lit
// surfaces); a screen-space pass does, for every pass. So: the union of the PROJECTED BOUNDS of the
// opaque interaction surfaces (the only fragments that sample the mask - translucent ones keep the
// inline ray), each clipped to its scissor. A surface crossing the near plane keeps its scissor.
static idScreenRect RB_RHI_RtShadowBlurRect( const viewDef_t *viewDef, const viewLight_t *vLight, int w, int h ) {
	idScreenRect u;
	u.Clear();
	const float *p = viewDef->projectionMatrix;
	const drawSurf_t *chains[2] = { vLight->localInteractions, vLight->globalInteractions };
	for ( int c = 0; c < 2; c++ ) {
		for ( const drawSurf_t *surf = chains[c]; surf; surf = surf->nextOnLight ) {
			idScreenRect sr = surf->scissorRect;
			const srfTriangles_t *tri = surf->geo;
			if ( tri != NULL && surf->space != NULL && !tri->bounds.IsCleared() ) {
				const float *mv = surf->space->modelViewMatrix;
				float minX = 1e30f, minY = 1e30f, maxX = -1e30f, maxY = -1e30f, minW = 1e30f;
				bool behind = false;
				for ( int i = 0; i < 8 && !behind; i++ ) {
					const float x = tri->bounds[i & 1][0], y = tri->bounds[( i >> 1 ) & 1][1], z = tri->bounds[( i >> 2 ) & 1][2];
					const float ex = mv[0] * x + mv[4] * y + mv[8] * z + mv[12];
					const float ey = mv[1] * x + mv[5] * y + mv[9] * z + mv[13];
					const float ez = mv[2] * x + mv[6] * y + mv[10] * z + mv[14];
					const float cw = p[3] * ex + p[7] * ey + p[11] * ez + p[15];
					if ( !( cw > 1.0f ) ) {
						behind = true;		// at / behind the near plane: the projection is meaningless
						break;
					}
					const float px = ( ( p[0] * ex + p[4] * ey + p[8] * ez + p[12] ) / cw * 0.5f + 0.5f ) * (float)w;
					const float py = ( ( p[1] * ex + p[5] * ey + p[9] * ez + p[13] ) / cw * 0.5f + 0.5f ) * (float)h;
					minW = Min( minW, cw );
					minX = Min( minX, px );	maxX = Max( maxX, px );
					minY = Min( minY, py );	maxY = Max( maxY, py );
				}
				if ( !behind ) {
					// pad: sub-pixel jitter, plus 4 world units at the nearest corner for geometry the
					// GPU moves past its CPU bounds (tessellation displacement)
					const float pad = 8.0f + 4.0f * p[0] * 0.5f * (float)w / minW;
					idScreenRect br;
					br.x1 = (short)idMath::ClampFloat( 0.0f, (float)( w - 1 ), minX - pad );
					br.y1 = (short)idMath::ClampFloat( 0.0f, (float)( h - 1 ), minY - pad );
					br.x2 = (short)idMath::ClampFloat( 0.0f, (float)( w - 1 ), maxX + pad );
					br.y2 = (short)idMath::ClampFloat( 0.0f, (float)( h - 1 ), maxY + pad );
					sr.Intersect( br );
				}
			}
			if ( sr.x2 >= sr.x1 && sr.y2 >= sr.y1 ) {
				u.Union( sr );
			}
		}
	}
	u.Intersect( vLight->scissorRect );
	return u;
}

// r_rtShadowBlurStagger (RB_RHI_RtShadowBlurLight): this light's mask slot, when staggering applies - returns the slot's
// REUSED mask when this frame may skip the refresh, else 0 with slot set (or NULL when the light refreshes every frame).
static rhi::ImageHandle RB_RHI_RtShadowBlurStagger( rhi::RHI *r, const viewDef_t *viewDef, const viewLight_t *vLight, int w, int h, rtBlurSlot_t *&slot ) {
	// ---- r_rtShadowBlurStagger: how often does this light's mask refresh? By the distance from the
	// viewer to the light's ORIGIN: nearer than StaggerNear every frame, up to StaggerFar every 2nd,
	// beyond every 3rd. (The first cut measured to the light's VOLUME, which is 0 for every light
	// you stand inside - indoors that is nearly all of them, so nothing was ever staggered and the
	// option saved nothing.) A parallel light's origin is a fiction 100000 units away and it shadows
	// everything around the viewer: it always refreshes every frame. Which frame a light refreshes
	// on is offset by its index, so the refreshes spread evenly instead of all landing on the same
	// frame. A mask is NEVER reused when the light itself moved or changed size, or when it is
	// older than its interval allows.
	//
	// A reused mask is a screen-space image reprojected through the camera it was made with, so it
	// only answers for points that were on screen then. When the CAMERA is discontinuous the
	// reprojection misses across most of the view and those pixels fall back to the hard ray
	// (interaction.frag mode 6) - the shadow flips soft<->hard at the stagger cadence, which reads
	// as flicker. That bites hardest in scripted cutscenes, where the director cuts between shots
	// (and the stagger is preset-on at Ultra Nightmare). So stand staggering down whenever the
	// camera cut this view, exactly as the HDR eye-adaptation pass does: every light then renders a
	// fresh, non-stale mask this frame (no reprojection). The perf saving is only forgone while a
	// cinematic camera / a jump is the main view, which is never frame-rate-critical.
	//   - RB_RHI_CinematicView(): a cinematic camera is the main view (covers shot cuts, including
	//     rotation-only cuts near the same origin that an origin-jump test can't see). Reliably
	//     latched at the top of RB_RHI_DrawView, before this lighting pass.
	//   - rhiTemporalCam.historyReset: a gameplay teleport this frame (origin jump > r_temporalResetDist).
	//     Best-effort bonus - its per-frame classify may trail this pass by a frame - so it only
	//     ever sharpens the teleport case, never the (reliably timed) cutscene one.
	const bool camDiscontinuity = RB_RHI_CinematicView() || rhiTemporalCam.historyReset;
	slot = NULL;
	if ( r_rtShadowBlurStagger.GetBool() && ictx.interactionRtProg != 0 && !camDiscontinuity ) {
		const float dist = vLight->lightDef->parms.parallel ? 0.0f
			: ( vLight->globalLightOrigin - viewDef->renderView.vieworg ).Length();
		const int interval = ( dist < r_rtShadowBlurStaggerNear.GetFloat() ) ? 1
		                   : ( dist < r_rtShadowBlurStaggerFar.GetFloat() ) ? 2 : 3;
		if ( interval > 1 ) {
			unsigned long long tok = 1469598103934665603ULL;
			tok = RB_RHI_HashBytes( tok, vLight->globalLightOrigin.ToFloatPtr(), 3 * sizeof( float ) );
			tok = RB_RHI_HashBytes( tok, vLight->lightDef->parms.lightCenter.ToFloatPtr(), 3 * sizeof( float ) );
			tok = RB_RHI_HashBytes( tok, &vLight->lightDef->parms.axis, sizeof( idMat3 ) );
			tok = RB_RHI_HashBytes( tok, vLight->lightDef->parms.lightRadius.ToFloatPtr(), 3 * sizeof( float ) );
			const int lightIndex = vLight->lightDef->index;
			int freeSlot = -1;
			for ( int i = 0; i < RT_BLUR_MAX_SLOTS; i++ ) {
				if ( rhiRtBlurSlots[i].lastUsedFrame != 0 && rhiRtBlurSlots[i].lightIndex == lightIndex ) {
					slot = &rhiRtBlurSlots[i];
					break;
				}
				if ( rhiRtBlurSlots[i].lastUsedFrame == 0 && freeSlot < 0 ) {
					freeSlot = i;
				}
			}
			if ( slot == NULL && freeSlot >= 0 ) {
				slot = &rhiRtBlurSlots[freeSlot];
				memset( slot, 0, sizeof( *slot ) );
				slot->lightIndex = lightIndex;
			}
			if ( slot != NULL ) {
				if ( !slot->maskRT ) {
					slot->maskRT = r->CreateRenderTargetMipped( rhi::IF_RGBA8, w, h, 1 );
					slot->lastUpdateFrame = 0;
				}
				if ( !slot->maskRT ) {
					slot = NULL;		// out of memory: this light simply refreshes every frame
				}
			}
			if ( slot != NULL ) {
				slot->lastUsedFrame = rhiRtBlurFrame;
				const int age = rhiRtBlurFrame - slot->lastUpdateFrame;
				const bool scheduled = ( ( rhiRtBlurFrame + lightIndex ) % interval ) == 0;
				const bool reusable = slot->lastUpdateFrame != 0 && age < interval && slot->poseTok == tok && !scheduled;
				if ( reusable ) {
					rhiRtBlurLastStale = true;
					memcpy( rhiRtBlurLastViewProj, slot->viewProj, sizeof( rhiRtBlurLastViewProj ) );
					return r->GetRenderTargetImage( slot->maskRT );
				}
				slot->poseTok = tok;
			}
		}
	}
	return 0;
}

// The ray pass's uniforms (RB_RHI_RtShadowBlurLight): the TLAS, the light's origin / projection / falloff, the blur
// scale and the per-pixel width factors, the perforated casters, the depth mapping.
static void RB_RHI_RtShadowBlurRayParms( rhi::RHI *r, const viewDef_t *viewDef, const viewLight_t *vLight, unsigned long long tlas,
                                         const idVec3 &lorg, float lightRadius, int w, int h, int blurTaps, rhi::RenderParams &parms ) {
	const float *proj = viewDef->projectionMatrix;
	const unsigned int tlasLo = (unsigned int)( tlas & 0xFFFFFFFFull );
	const unsigned int tlasHi = (unsigned int)( tlas >> 32 );
	memset( &parms, 0, sizeof( parms ) );
	RB_RHI_IdentityMvp( parms.mvpMatrix );
	memcpy( parms.modelViewMatrix, rhiRtBlur.invView, sizeof( rhiRtBlur.invView ) );	// view -> world
	memcpy( &parms.rtParms[0], &tlasLo, sizeof( tlasLo ) );		// bit-cast, NOT a value cast
	memcpy( &parms.rtParms[1], &tlasHi, sizeof( tlasHi ) );
	parms.rtParms[2] = r_rtSunShadowOffset.GetFloat();			// ray-origin normal offset, shared with mode 4
	parms.contactParms2[3] = idMath::ClampFloat( 0.0f, 0.02f, r_rtShadowOriginDistScale.GetFloat() );	// + this * view distance (issue #25)
	parms.localLightOrigin[0] = lorg.x;		// WORLD space here (fullscreen pass, no model)
	parms.localLightOrigin[1] = lorg.y;
	parms.localLightOrigin[2] = lorg.z;
	parms.localLightOrigin[3] = 1.0f;
	memcpy( parms.lightProjectionS, vLight->lightProject[0].ToFloatPtr(), 4 * sizeof( float ) );
	memcpy( parms.lightProjectionT, vLight->lightProject[1].ToFloatPtr(), 4 * sizeof( float ) );
	memcpy( parms.lightProjectionQ, vLight->lightProject[2].ToFloatPtr(), 4 * sizeof( float ) );
	memcpy( parms.lightFalloffS,    vLight->lightProject[3].ToFloatPtr(), 4 * sizeof( float ) );
	parms.localParam0[0] = ( proj[0] != 0.0f ) ? 1.0f / proj[0] : 1.0f;
	parms.localParam0[1] = ( proj[5] != 0.0f ) ? 1.0f / proj[5] : 1.0f;
	parms.localParam0[2] = lightRadius;
	parms.localParam0[3] = proj[0] * 0.5f * (float)w;			// world units -> pixels at view distance 1
	parms.localParam1[0] = (float)blurTaps;
	parms.localParam1[1] = proj[8];		// the projection's shear terms = this frame's FSR2 jitter
	parms.localParam1[2] = proj[9];
	parms.localParam1[3] = r_rtShadowBlurCurve.GetFloat();	// how the width grows with the gap (1 = geometric)
	RB_RHI_FillPerforatedParms( r, parms, vLight );
	parms.screenCorrection[0] = 1.0f / w;
	parms.screenCorrection[1] = 1.0f / h;
	parms.depthTexRecip[0] = 1.0f / globalImages->currentDepthImage->uploadWidth;
	rhi::FillDepthParms( parms, backEnd.viewDef ? backEnd.viewDef->projectionMatrix : NULL );	// this view's depth -> view z pair (cinematics cram the near plane)
	parms.depthTexRecip[1] = 1.0f / globalImages->currentDepthImage->uploadHeight;
}

// The rects of RB_RHI_RtShadowBlurLight's passes, all GL convention (bottom-up; the backend converts). Each stage reads
// blurTaps pixels beyond what the next one writes: v = the light's rect + 3 (what the interactions sample; the vertical
// blur writes it), h = v grown by blurTaps in y (the horizontal blur writes it), ray = the light's rect + blurTaps + 3
// grown to whole 8x8 tiles (rTop/rBot in top-down rows, ry in GL rows).
struct rtBlurRects_t { int vx1, vx2, vy1, vy2, hy1, hy2, rx1, rx2, rTop, rBot, ry1, ry2; };
static rtBlurRects_t RB_RHI_RtShadowBlurRects( const idScreenRect &lr, int w, int h, int blurTaps ) {
	const int wide = blurTaps + 3, tight = 3;
	const int vx1 = Max( 0, lr.x1 - tight ), vx2 = Min( w - 1, lr.x2 + tight );
	const int vy1 = Max( 0, lr.y1 - tight ), vy2 = Min( h - 1, lr.y2 + tight );
	const int hy1 = Max( 0, lr.y1 - wide ),  hy2 = Min( h - 1, lr.y2 + wide );
	const int rx1 = ( Max( 0, lr.x1 - wide ) / 8 ) * 8;
	const int rx2 = Min( w - 1, ( Min( w - 1, lr.x2 + wide ) / 8 ) * 8 + 7 );
	const int rTop = ( ( h - 1 - Min( h - 1, lr.y2 + wide ) ) / 8 ) * 8;				// top-down rows
	const int rBot = Min( h - 1, ( ( h - 1 - Max( 0, lr.y1 - wide ) ) / 8 ) * 8 + 7 );
	const int ry1 = h - 1 - rBot, ry2 = h - 1 - rTop;								// back to GL rows
	rtBlurRects_t rc = { vx1, vx2, vy1, vy2, hy1, hy2, rx1, rx2, rTop, rBot, ry1, ry2 };
	return rc;
}

// RB_RHI_RtShadowBlurLight: no ray where the light is black - the projection + falloff images the ray pass may test
// itself when the light has ONE active stage with a plain 2D projection image (parms.rtParms[3] = 1), white otherwise.
static void RB_RHI_RtShadowBlurLightImages( const viewLight_t *vLight, rhi::RenderParams &parms, idImage *&atProjImg, idImage *&atFalloffImg ) {
	atProjImg = globalImages->whiteImage;
	atFalloffImg = vLight->falloffImage ? vLight->falloffImage : globalImages->whiteImage;
	{
		const idMaterial *ls = vLight->lightShader;
		const float *lregs = vLight->shaderRegisters;
		const shaderStage_t *only = NULL;
		int active = 0;
		for ( int i = 0; ls && lregs && i < ls->GetNumStages(); i++ ) {
			const shaderStage_t *st = ls->GetStage( i );
			if ( lregs[st->conditionRegister] != 0 ) {
				only = st;
				active++;
			}
		}
		if ( active == 1 && vLight->falloffImage && only->texture.image && !only->texture.hasMatrix
				&& !only->texture.cinematic && only->texture.image->type == TT_2D ) {
			atProjImg = only->texture.image;
			parms.rtParms[3] = 1.0f;
		}
	}
}

// RB_RHI_RtShadowBlurLight: the two tile classification passes over the ray rect's 8x8 tiles.
static void RB_RHI_RtShadowBlurTiles( rhi::RHI *r, rhi::RenderTargetHandle srcRT, int h, const rtBlurRects_t &rc ) {
	const int rx1 = rc.rx1, rx2 = rc.rx2, rTop = rc.rTop, rBot = rc.rBot;
	rhi::ClearArgs clearZero;			// "never traced" for the tile targets (they clear whole)
	memset( &clearZero, 0, sizeof( clearZero ) );
	clearZero.color = true;
	rhi::RenderParams tp;
	memset( &tp, 0, sizeof( tp ) );
	RB_RHI_IdentityMvp( tp.mvpMatrix );
	for ( int pass = 0; pass < 2; pass++ ) {
		// exactly the ray rect's tiles, both passes (pass 1 reads 64 ray texels per tile; pass 2's
		// reach search reads tiles beyond them, which the full clear of these small targets left
		// at "no blur"). The tile targets are 1/64 of the view: they clear whole.
		const int th = ( h + 7 ) / 8;
		const int tyTop = rTop / 8, tyBot = rBot / 8;
		tp.localParam0[0] = (float)pass;
		// pass 0 reads the ray pass's compact RG8 summary (attachment 1, 2 B/texel) instead of the
		// 8-byte RGBA16F whenever the MRT target carried it (image-identical, ~0.3 ms cheaper - always on
		// since 2026-11-10; the RGBA16F read stays only as the fallback for a target without the summary)
		const rhi::ImageHandle summaryImg = r->GetRenderTargetImage2( srcRT );
		const bool fastTiles = ( pass == 0 ) && summaryImg != 0;
		tp.localParam0[1] = fastTiles ? 1.0f : 0.0f;
		r->GpuScopeBegin( "rtblur.tiles" );
		r->BeginTargetPass( rhiRtBlurTileRT[pass], &clearZero );
		r->SetScissor( rx1 / 8, th - 1 - tyBot, rx2 / 8 - rx1 / 8 + 1, tyBot - tyTop + 1 );
		RB_RHI_DrawFullscreen( r, rhiRtBlur.tileProg, tp,
			( pass == 0 ) ? ( fastTiles ? summaryImg : r->GetRenderTargetImage( srcRT ) )
			              : r->GetRenderTargetImage( rhiRtBlurTileRT[0] ) );
		r->EndPass();
		r->GpuScopeEnd();
	}
}

// RB_RHI_RtShadowBlurLight: the separable blur, horizontal into the ping target then vertical into the mask (a staggered
// light's own slot mask, cleared whole).
static void RB_RHI_RtShadowBlurSeparable( rhi::RHI *r, rhi::RenderTargetHandle srcRT, const rtBlurRects_t &rc, bool cbActive, rtBlurSlot_t *slot ) {
	const int vx1 = rc.vx1, vx2 = rc.vx2, vy1 = rc.vy1, vy2 = rc.vy2, hy1 = rc.hy1, hy2 = rc.hy2;
	rhi::ClearArgs clearLit;			// "lit, nothing to spread, never traced": what the big targets clear to
	memset( &clearLit, 0, sizeof( clearLit ) );
	clearLit.color = true;
	clearLit.rgba[0] = 1.0f;
	rhi::RenderParams bp;
	memset( &bp, 0, sizeof( bp ) );
	RB_RHI_IdentityMvp( bp.mvpMatrix );
	for ( int pass = 0; pass < 2; pass++ ) {
		const int py1 = ( pass == 0 ) ? hy1 : vy1, py2 = ( pass == 0 ) ? hy2 : vy2;
		bp.localParam0[0] = ( pass == 0 ) ? 1.0f : 0.0f;		// axis
		bp.localParam0[1] = ( pass == 0 ) ? 0.0f : 1.0f;
		bp.localParam0[3] = cbActive ? 1.0f : 0.0f;			// checkerboard: the horizontal pass reconstructs skipped pixels
		// a staggered light's final pass goes into ITS mask, cleared WHOLE (no area): outside this
		// frame's rect it must read "lit, view distance 1" = no valid data, never an older frame's
		// leftovers - a later frame may reproject anywhere onto it
		const bool intoSlot = ( pass == 1 && slot != NULL );
		bp.localParam0[2] = intoSlot ? 1.0f : 0.0f;			// pack the view distance into GB
		r->GpuScopeBegin( ( pass == 0 ) ? "rtblur.blurH" : ( intoSlot ? "rtblur.blurV(slot)" : "rtblur.blurV" ) );
		if ( !intoSlot ) {
			r->SetNextTargetPassArea( vx1, py1, vx2 - vx1 + 1, py2 - py1 + 1 );
		}
		r->BeginTargetPass( ( pass == 0 ) ? rhiRtBlurPingRT : ( intoSlot ? slot->maskRT : rhiRtBlurMaskRT ), &clearLit );
		r->SetScissor( vx1, py1, vx2 - vx1 + 1, py2 - py1 + 1 );
		RB_RHI_BindRTUnit( r, 1, rhiRtBlurTileRT[1] );
		RB_RHI_DrawFullscreen( r, rhiRtBlur.blurProg, bp,
			r->GetRenderTargetImage( ( pass == 0 ) ? srcRT : rhiRtBlurPingRT ) );
		r->EndPass();
		r->GpuScopeEnd();
	}
}

static rhi::ImageHandle RB_RHI_RtShadowBlurLight( rhi::RHI *r, const viewDef_t *viewDef, const viewLight_t *vLight ) {
	const unsigned long long tlas = r->GetTlasAddress();
	if ( tlas == 0 || !vLight->lightDef ) {
		return 0;
	}
	const int w = rhiRtBlurW, h = rhiRtBlurH;
	const idScreenRect lr = RB_RHI_RtShadowBlurRect( viewDef, vLight, w, h );
	if ( lr.x2 < lr.x1 || lr.y2 < lr.y1 ) {
		if ( r_rtShadowDebug.GetInteger() > 0 ) { rhiRtShadowDbg.maskSkipNoRect++; }
		return 0;		// no opaque surface of this light on screen: nothing would sample a mask
	}

	// How wide the blur gets. The width follows the geometry - 0 where the caster touches the
	// receiver, growing with the gap: halfWidth = blurScale * dOccluder / ( dLight - dOccluder ) -
	// and r_rtShadowBlurIntensity scales it. blurScale is a length in world units (it is the radius
	// a physical light would need to cast that penumbra, but it is only a blur amount here): 3 at
	// intensity 1 for ordinary fixtures, growing with the light's own volume so a 5000-unit "sun
	// replacement" omni doesn't get a bulb-sized blur. Parallel suns sit 100000 units out along
	// their direction: 1 degree of angular radius at intensity 1.
	const renderLight_t &lp = vLight->lightDef->parms;
	const idVec3 &lorg = vLight->globalLightOrigin;
	const float lightRadius = RB_RHI_RtShadowBlurLightRadius( lp, lorg, viewDef->renderView.vieworg );	// shared with the light gather (DI soft grates)

	// r_rtShadowBlurMinPenumbra: skip the blur entirely for a light whose penumbra is sub-pixel. A
	// distant and/or small light casts a shadow edge finer than one screen pixel, so softening it is
	// invisible yet still pays the full per-light ray + tiles + separable blur. Leave such a light on
	// its crisp inline hard ray instead (the caller falls back to it when this returns 0, and any
	// stagger slot it held ages out and frees itself in RB_RHI_RtShadowBlurBegin). The estimate
	// mirrors the shader's own width - penumbra(px) ~= 2 * lightRadius(world) * (proj[0]*0.5*w) /
	// receiverDepth - with a unit occluder/receiver gap ratio as the representative case, and takes the
	// nearest the lit geometry can sit (origin minus the light's own radius) as the receiver depth so a
	// large nearby light is never wrongly skipped. Parallel suns keep a fixed ~1deg angular penumbra
	// everywhere, so they are never skipped.
	const float minPenumbra = r_rtShadowBlurMinPenumbra.GetFloat();
	if ( minPenumbra > 0.0f && !lp.parallel ) {
		float depth = ( lorg - viewDef->renderView.vieworg ).Length();
		if ( lp.pointLight ) {
			depth -= Max( lp.lightRadius.x, Max( lp.lightRadius.y, lp.lightRadius.z ) );
		}
		if ( depth < 1.0f ) { depth = 1.0f; }
		const float pxPerUnit = viewDef->projectionMatrix[0] * 0.5f * (float)w;	// at view depth 1
		const float penumbraPx = 2.0f * lightRadius * pxPerUnit / depth;			// full width, gap ratio ~1
		if ( penumbraPx < minPenumbra ) {
			if ( r_rtShadowDebug.GetInteger() > 0 ) { rhiRtShadowDbg.maskSkipPenumbra++; }
			return 0;		// sub-pixel penumbra: the hard inline shadow is visually identical
		}
	}

	rhiRtBlurLastStale = false;

	rtBlurSlot_t *slot = NULL;
	{
		const rhi::ImageHandle reused = RB_RHI_RtShadowBlurStagger( r, viewDef, vLight, w, h, slot );
		if ( reused != 0 ) {
			if ( r_rtShadowDebug.GetInteger() > 0 ) { rhiRtShadowDbg.maskReused++; }
			return reused;
		}
	}
	const int blurTaps = 24;		// = K in rtshadow_blur.frag = HW_MAX in rtshadow_tiles.frag: the widest half-width, pixels

	// lp / lorg / lightRadius (the world-space blur scale) were computed above, before the stagger
	// and sub-pixel-penumbra early-outs.
	rhi::RenderParams parms;
	RB_RHI_RtShadowBlurRayParms( r, viewDef, vLight, tlas, lorg, lightRadius, w, h, blurTaps, parms );
	// "lit, nothing to spread, never traced": what the big targets clear to (color targets
	// always clear on begin) and what the tile + blur passes skip
	rhi::ClearArgs clearLit;
	memset( &clearLit, 0, sizeof( clearLit ) );
	clearLit.color = true;
	clearLit.rgba[0] = 1.0f;
	rhi::ClearArgs clearZero;
	memset( &clearZero, 0, sizeof( clearZero ) );
	clearZero.color = true;

	// The rects, all GL convention (bottom-up; the backend converts). Each stage reads blurTaps
	// pixels beyond what the next one writes:
	//   vRect  = the light's rect + 3            what the interactions sample; vertical blur writes it
	//   hRect  = vRect grown by blurTaps in y    horizontal blur writes it (the vertical pass reads that far)
	//   rayRect = the light's rect + blurTaps + 3, grown to whole 8x8 TILES (tiles count from the
	//            TOP row, so the alignment is done in top-down rows) - rays write it, and the tile
	//            classification reads exactly these tiles, never a pixel outside
	// Every pass on a view-sized target is restricted to its rect (SetNextTargetPassArea): with
	// every light ray-traced (r_rtAllLights) a view holds many of these per frame, and three
	// full-target clears per light were the bulk of a small light's cost. Outside a pass's area
	// the target is undefined - which is why no stage may read beyond the previous one's rect.
	const rtBlurRects_t rc = RB_RHI_RtShadowBlurRects( lr, w, h, blurTaps );
	const int rx1 = rc.rx1, rx2 = rc.rx2, ry1 = rc.ry1, ry2 = rc.ry2;
	RB_RHI_RtShadowDbgMaskRect( rx1, ry1, rx2, ry2, w, h );

	// No ray where the light is black: a light's volume is a box, its projection * falloff usually
	// round, so the box's corners receive exactly nothing - shadowed or not. The ray pass can test
	// that itself when the light has ONE active stage with a plain 2D projection image (no texture
	// matrix: a rotating gobo's lookup isn't the raw lightProject planes; no cinematic). Anything
	// else keeps tracing the whole volume, as before.
	idImage *atProjImg, *atFalloffImg;
	RB_RHI_RtShadowBlurLightImages( vLight, parms, atProjImg, atFalloffImg );

	// r_rtShadowBlurCheckerboard: trace a static screen checkerboard (half the rays, u_color.x). The skipped
	// pixels (ray target b < 0) are reconstructed INSIDE the horizontal blur pass from their two traced
	// horizontal neighbours (always the opposite parity in a (x^y) checkerboard), so there is no separate
	// fill pass; the tile classification already ignores holes (they read as "never traced").
	const bool cbActive = r_rtShadowBlurCheckerboard.GetBool();
	parms.color[0] = cbActive ? 1.0f : 0.0f;					// u_color.x = checkerboard enable (rtshadow_ray.frag)
	// u_color.y = 1: outside hits only; 2: that and the near ray start (r_rtShadowNearStart)
	parms.color[1] = !r_rtShadowOutsideHits.GetBool() ? 0.0f : ( RB_RHI_RtShadowNearStart() > 0 ) ? 2.0f : 1.0f;
	parms.color[2] = Max( r_rtShadowInsideSkip.GetFloat(), 0.0f );		// u_color.z = ... within this distance
	// u_color.w = the widest skin scatter wrap (RB_RHI_FillSkinSSS: flesh reaches r_skinScatter * 1.3): the ray pass
	// traces that far past the terminator, where skin is still lit and a shadow on it still shows
	parms.color[3] = ( r_skinShading.GetFloat() > 0.0f ) ? Max( r_skinScatter.GetFloat(), 0.0f ) * 1.30f : 0.0f;

	r->GpuScopeBegin( "rtblur.ray" );
	r->SetNextTargetPassArea( rx1, ry1, rx2 - rx1 + 1, ry2 - ry1 + 1 );
	r->BeginTargetPass( rhiRtBlurRayRT, &clearLit );
	r->SetScissor( rx1, ry1, rx2 - rx1 + 1, ry2 - ry1 + 1 );
	RB_RHI_BindUnit( 0, globalImages->currentDepthImage );
	RB_RHI_BindRTUnit( r, 1, rhiNormalResultRT );
	RB_RHI_BindUnit( 2, atFalloffImg );
	RB_RHI_BindUnit( 3, atProjImg );
	RB_RHI_DrawFullscreen( r, rhiRtBlur.rayProg, parms, 0 );
	r->EndPass();
	r->GpuScopeEnd();

	const rhi::RenderTargetHandle srcRT = rhiRtBlurRayRT;		// tiles + the horizontal blur read the (checkerboard) ray target directly

	RB_RHI_RtShadowBlurTiles( r, srcRT, h, rc );

	RB_RHI_RtShadowBlurSeparable( r, srcRT, rc, cbActive, slot );

	// drop the tile target from the recorded units: the next blurred light renders INTO it, and a
	// later draw that doesn't rebind unit 1 must not carry an attachment along
	RB_RHI_BindRTImage( r, 1, 0 );
	backEnd.currentScissor = viewDef->scissor;	// the loop re-applies the light's scissor right after
	if ( slot != NULL ) {
		slot->lastUpdateFrame = rhiRtBlurFrame;
		memcpy( slot->viewProj, rhiRtBlur.viewProj, sizeof( slot->viewProj ) );
		if ( r_rtShadowDebug.GetInteger() > 0 ) { rhiRtShadowDbg.maskMade++; }
		return r->GetRenderTargetImage( slot->maskRT );
	}
	if ( r_rtShadowDebug.GetInteger() > 0 ) { rhiRtShadowDbg.maskMade++; }
	return r->GetRenderTargetImage( rhiRtBlurMaskRT );
}

/*
===================
RB_RHI_RtaoDebugOverlay

r_rtaoDebug visualization: blit the RTAO chain's intermediates over the finished view
(1 = the raw noisy ray output; 2 = the NRD-denoised result once H4c lands). Reuses the
ssao_debug fullscreen program (mode 1 shows the red channel as the AO scalar).
===================
*/
void RB_RHI_RtaoDebugOverlay( rhi::RHI *r, const viewDef_t *viewDef ) {
	const int mode = r_rtaoDebug.GetInteger();
	if ( mode <= 0 || !rhiRtaoRanThisView || rhiRtaoRayRT == 0 ) {
		return;
	}
	// 1 = the raw noisy ray output; 2 = the NRD-denoised result (falls back to raw
	// while the denoiser hasn't run — no velocity buffer, non-RT hardware, etc.)
	rhi::ImageHandle srcImg = r->GetRenderTargetImage( rhiRtaoRayRT );
	if ( mode >= 2 && rhiRtaoDenoisedThisView && r->GetRtaoOutputImage() != 0 ) {
		srcImg = r->GetRtaoOutputImage();
	}
	if ( srcImg == 0 ) {
		return;
	}
	rhi::ShaderHandle prog = r->LoadShader( "ssao_debug" );
	if ( !prog ) {
		return;
	}
	const int w = viewDef->viewport.x2 - viewDef->viewport.x1 + 1;
	const int h = viewDef->viewport.y2 - viewDef->viewport.y1 + 1;

	rhi::RenderParams parms;
	memset( &parms, 0, sizeof( parms ) );
	RB_RHI_IdentityMvp( parms.mvpMatrix );
	parms.localParam0[0] = 1.0f;					// ssao_debug mode 1: show the AO scalar (.r)

	RB_RHI_SetViewViewportScissor( r, viewDef, w, h );

	RB_RHI_DrawFullscreen( r, prog, parms, srcImg );
	RB_RHI_ForgetTexBinds();
}

// Fog-aware GI (r_rtgiFogAttenuate): the strength + exp() coefficient the GI fade uses, from the fog volume the CAMERA
// stands in; both 0 when attenuation is off or the camera is in no fog. Shared by RB_RHI_RtgiApply (rtgi_apply.frag)
// and the ReSTIR DI combined gather (restir_di.frag, the bounce folded in while r_rtgi is on).
// The fade is one coefficient for the whole view (by view depth), so it may only come from fog that fills the space the
// camera looks through. Until 2026-11-01 it took the FIRST fog light in the view's light list: a fridge's small mist
// (mars_city1 Infirmary, fogs/basicfog, 20 x 40 units) coming into view applied its short fog distance to the whole
// room, and with the strength-3 power the room's bounce light vanished - the ceiling went black whenever that fridge
// entered the light list ("the light goes out when I step back").
static void RB_RHI_RtgiFogCoefs( const viewDef_t *viewDef, float &strength, float &coef ) {
	strength = 0.0f;
	coef = 0.0f;
	const float fogAtten = idMath::ClampFloat( 0.0f, 4.0f, r_rtgiFogAttenuate.GetFloat() );
	if ( fogAtten <= 0.0f ) {
		return;
	}
	const idVec3 &eye = viewDef->renderView.vieworg;
	for ( const viewLight_t *vL = viewDef->viewLights; vL; vL = vL->next ) {
		if ( !vL->lightShader->IsFogLight() || vL->lightDef == NULL ) {
			continue;
		}
		bool inside = true;													// the light volume's planes face OUT
		for ( int p = 0; p < 6 && inside; p++ ) {
			inside = vL->lightDef->frustum[p].Distance( eye ) <= 0.0f;
		}
		if ( !inside ) {
			continue;														// a fog volume seen from outside: not the view's atmosphere
		}
		const shaderStage_t *fs = vL->lightShader->GetStage( 0 );
		const float fogDensity = vL->shaderRegisters[fs->color.registers[3]];
		const float fogDist = ( fogDensity <= 1.0f ) ? DEFAULT_FOG_DISTANCE : fogDensity;
		// transmittance T = exp( dist * coef ); coef = 127.5 * ln(0.982) / fogDist reproduces the fog
		// image's ~90%-opaque-at-fogDist curve (0.982^(255 * 0.5*dist/fogDist)). The shader raises T to
		// the strength power, so strength > 1 overdrives the falloff (GI dies sooner than the fog is thick).
		strength = fogAtten;
		coef = -2.31587f / fogDist;
		break;		// the first fog volume holding the camera; layered fog is approximated by it
	}
}

/*
===================
RB_RHI_RtgiApply

H6c of RT GI (docs/rtx-rtgi.md): add one bounce of indirect diffuse into the lit HDR scene, scene-wide.
For each pixel indirect = receiver albedo (the RTGI prepass's 4th attachment, GetRenderTargetImage4) *
the gathered irradiance (rtgi_ray.frag: raw in H6a, NRD-denoised in H6b). Additive into the live rhiHdrRT,
after world lighting and before FSR2/tonemap, so DoF/FSR2/bloom pick it up. No-op unless r_rtgi is on and
both the gather and the albedo attachment were produced this view. VK + RT hardware only.
===================
*/
void RB_RHI_RtgiApply( rhi::RHI *r, const viewDef_t *viewDef ) {
	if ( !r_rtgi.GetBool() || r_rtgiDebug.GetInteger() > 0 || rhi::GetActiveBackendType() != rhi::BT_VULKAN ) {
		return;			// off, or the debug overlay owns the screen instead of the apply
	}
	if ( rhiRtgiAppliedThisView ) {
		return;			// already added this view (called before the FSR2 snapshot; the post-chain site is a no-op)
	}
	if ( !rhiRtgiRanThisView || rhiRtgiRayRT == 0 || !rhiNormalAlbedoThisView ) {
		return;			// no gather / no receiver-albedo attachment this view
	}
	// H6b: the DENOISED GI radiance (GetRtgiOutputImage) when the NRD pass ran this view; else the raw gather.
	const rhi::ImageHandle giImg = rhiRtgiDenoisedThisView ? r->GetRtgiOutputImage()
		: r->GetRenderTargetImage( rhiRtgiRayRT );
	const rhi::ImageHandle albedoImg = r->GetRenderTargetImage4( rhiNormalResultRT );
	if ( giImg == 0 || albedoImg == 0 ) {
		return;
	}
	rhi::ShaderHandle prog = r->LoadShader( "rtgi_apply" );
	if ( !prog ) {
		return;
	}
	const int w = viewDef->viewport.x2 - viewDef->viewport.x1 + 1;
	const int h = viewDef->viewport.y2 - viewDef->viewport.y1 + 1;
	const int uploadW = globalImages->currentDepthImage->uploadWidth;
	const int uploadH = globalImages->currentDepthImage->uploadHeight;

	rhi::RenderParams parms;
	memset( &parms, 0, sizeof( parms ) );
	RB_RHI_IdentityMvp( parms.mvpMatrix );
	parms.localParam0[0] = idMath::ClampFloat( 0.0f, 8.0f, r_rtgiIntensity.GetFloat() );
	// GI (reduced res) + albedo (full res) both sample at gl_FragCoord/(viewW,viewH): the GI buffer
	// upscales, albedo is 1:1. depth uses the POT _currentDepth tc for the sky skip.
	parms.screenCorrection[0] = 1.0f / w;
	parms.screenCorrection[1] = 1.0f / h;
	parms.depthTexRecip[0] = 1.0f / uploadW;
	parms.depthTexRecip[1] = 1.0f / uploadH;
	// Joint-bilateral upscale (r_rtgiBilateralUpscale): only when the GI is actually reduced-res; at full res a
	// bilinear 1:1 fetch is exact and the bilateral would just self-blur. Needs the GI buffer size + the normal.
	const bool bilat = r_rtgiBilateralUpscale.GetBool() && ( rhiRtgiW < w || rhiRtgiH < h ) && rhiNormalResultRT != 0;
	parms.localParam0[1] = bilat ? 1.0f : 0.0f;
	parms.localParam0[2] = ( rhiRtgiW > 0 ) ? 1.0f / rhiRtgiW : 1.0f / w;	// GI reduced-res texel (2x2 footprint)
	parms.localParam0[3] = ( rhiRtgiH > 0 ) ? 1.0f / rhiRtgiH : 1.0f / h;
	parms.localParam1[0] = 24.0f;							// depth sensitivity: ~4% relative depth diff halves the weight
	parms.localParam1[1] = 8.0f;							// normal power: sharply rejects across creases

	// Fog-aware GI (r_rtgiFogAttenuate): this apply is additive and runs BEFORE the fog blend, so a far
	// surface buried in fog keeps its full bounce and the distance fog washes out. Fade the GI with the same
	// ramp Doom 3's fog image uses (alpha = 1 - 0.982^(255*d), d = 0.5*dist/fogDist), driven by the view's
	// primary fog light, so where the fog goes opaque the bounce goes with it. localParam1.z = strength,
	// localParam1.w = the exp() coef; both 0 (no attenuation) when attenuation is off or the view has no fog.
	RB_RHI_RtgiFogCoefs( viewDef, parms.localParam1[2], parms.localParam1[3] );
	// r_rtFlashBounce (RT tier): the weapon lights' bounce, the GI's size, added beside it (u_color.x, unit 4)
	const rhi::ImageHandle flashImg = ( rhiRtgiFlashThisView && rhiFlashBounceRT != 0
		&& rhiFlashBounceW == rhiRtgiW && rhiFlashBounceH == rhiRtgiH ) ? r->GetRenderTargetImage( rhiFlashBounceRT ) : 0;
	parms.color[0] = ( flashImg != 0 ) ? 1.0f : 0.0f;

	// full-view scissor + viewport (same latent issue as RB_RHI_ReStirDIApply: the last surface draw's scissorRect
	// is still set here whenever the SSR pass before this site early-outs, clipping the fullscreen apply to it)
	RB_RHI_SetViewViewportScissor( r, viewDef, w, h );

	RB_RHI_BindRTImage( r, 1, albedoImg );					// unit 1 = receiver albedo (prepass att3)
	if ( flashImg != 0 ) { RB_RHI_BindRTImage( r, 4, flashImg ); } else { RB_RHI_BindUnit( 4, globalImages->whiteImage ); }
	RB_RHI_BindUnit( 2, globalImages->currentDepthImage );	// unit 2 = depth (sky skip + bilateral)
	// unit 3 = full-res view normal (bilateral weight). Bound even when bilat is off (the shader just doesn't
	// sample it then) so the descriptor set is always complete; falls back to depth if the normal RT is absent.
	RB_RHI_BindRTUnit( r, 3, rhiNormalResultRT != 0 ? rhiNormalResultRT : rhiRtgiRayRT );
	// unit 0 = GI radiance (rtInput0); additive (ONE/ONE) into the live HDR scene target
	RB_RHI_DrawFullscreen( r, prog, parms, giImg, GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE );
	RB_RHI_ForgetTexBinds();
	rhiRtgiAppliedThisView = true;			// once per view: the other call site now no-ops
}

/*
===================
RB_RHI_RtgiCacheBegin / RB_RHI_RtgiCachePack / RB_RHI_RtgiCacheResolve / RB_RHI_RtgiCacheDebugOverlay

RT irradiance cache (docs/rtx-irradiance-cache.md). Begin: per view, (re)allocate the two GPU-only buffers, detect a
level change / re-enable (-> clear), load the resolve program and fill the parms every consumer packs identically
(Pack: rtgi_cache.glsl's uniform layout; the slot address goes where the consumer has room). Resolve: after the
pass(es) that fed the accumulation buffer, one compute dispatch (preceded by the clear when pending) folds this
frame's sums into the cells - recorded mid-scene with the fragment->compute barrier (ComputeArgs). Overlay:
r_rtgiCacheDebug draws the cells / values / age / history of the visible surfaces over the finished view.
===================
*/
static bool RB_RHI_RtgiCacheBegin( rhi::RHI *r, const viewDef_t *viewDef, bool tail ) {
	rtgiCacheState_t &c = rhiRtgiCache;
	c.readyThisView = false;
	c.resolvedThisView = false;
	memset( &c.parms, 0, sizeof( c.parms ) );
	if ( !r_rtgiCache.GetBool() || rhi::GetActiveBackendType() != rhi::BT_VULKAN || !r->SupportsRayQuery() ) {
		c.wasEnabled = false;
		return false;
	}
	const int log2 = idMath::ClampInt( 19, 22, r_rtgiCacheSlotsLog2.GetInteger() );
	if ( c.slotBuf != 0 && c.slotsLog2 != log2 ) {
		// slot count changed (r_rtgiCacheSlotsLog2 is in the gfx-config signature, so the device idled at this frame's
		// start; DestroyBuffer defers the free behind the frames in flight regardless)
		r->DestroyBuffer( c.slotBuf );
		r->DestroyBuffer( c.accumBuf );
		c.slotBuf = c.accumBuf = 0;
		c.slotAddr = c.accumAddr = 0;
	}
	if ( c.slotBuf == 0 ) {
		// 16 B per cell for the slot / accumulation array + a 4 B variance sidecar appended to EACH (m2 in the slot buffer,
		// sumL2 in the accum buffer: docs/rtx-irradiance-cache.md C6 variance serve). 20 B total; the slot array stays
		// contiguous and byte-identical at the buffer start, the sidecar follows at slotCount * 16.
		const int bytes = ( 1 << log2 ) * 20;
		c.slotBuf  = RB_RHI_CreateDeviceBuffer( r, bytes, c.slotAddr );
		c.accumBuf = RB_RHI_CreateDeviceBuffer( r, bytes, c.accumAddr );
		if ( c.slotBuf == 0 || c.accumBuf == 0 ) {
			if ( c.slotBuf  != 0 ) { r->DestroyBuffer( c.slotBuf ); }
			if ( c.accumBuf != 0 ) { r->DestroyBuffer( c.accumBuf ); }
			c.slotBuf = c.accumBuf = 0;
			c.slotAddr = c.accumAddr = 0;
			static bool warned = false;
			if ( !warned ) { warned = true; common->Warning( "r_rtgiCache: the cache buffers (2 x %d MB) could not be created - cache off", bytes >> 20 ); }
			return false;
		}
		c.slotsLog2 = log2;
		c.clearPending = true;
		common->Printf( "r_rtgiCache: %d cells (2 x %d MB)\n", 1 << log2, bytes >> 20 );
	}
	// a new level: every learned cell is stale (world positions mean something else now). Same for a re-enable: what
	// was learned before the toggle may be minutes old.
	const char *map = ( viewDef->renderWorld != NULL ) ? viewDef->renderWorld->mapName.c_str() : "";
	if ( c.mapName.Icmp( map ) != 0 ) {
		c.mapName = map;
		c.clearPending = true;
	}
	if ( !c.wasEnabled ) {
		c.clearPending = true;
	}
	c.wasEnabled = true;
	// C6: the cells mean something different in tail vs indirect-only mode (L_out vs E_ind), so a flip must clear and
	// re-learn. tail is only ever true under DI-apply, where the standalone RTGI pass (which passes false) stands down,
	// so the two Begin callers never disagree within a frame and this never thrashes.
	if ( c.tailMode != tail ) {
		c.tailMode = tail;
		c.clearPending = true;
	}
	if ( c.resolveProg == 0 ) {
		c.resolveProg = r->LoadComputeShader( "rtgi_cache_resolve" );	// warns once when the .comp.spv is missing; the cache then stays off
		if ( c.resolveProg == 0 ) {
			return false;
		}
	}
	rtgiCacheParms_t &cp = c.parms;
	cp.slotAddr     = c.slotAddr;
	cp.accumAddr    = c.accumAddr;
	cp.slotMask     = (unsigned int)( ( 1 << log2 ) - 1 );
	cp.frame        = (unsigned int)tr.frameCount;
	cp.tanAlphaHalf = idMath::ClampFloat( 0.0005f, 0.05f, r_rtgiCacheCellAngle.GetFloat() );
	cp.scale        = idMath::ClampFloat( 0.0f, 4.0f, r_rtgiCacheScale.GetFloat() );
	// C3 responsiveness. Eviction: a cell not updated for 4 x Nmax frames (>= 64) may be taken over when its probe span
	// is full of newer cells - dead cells (a room left behind) stop pinning slots without the live ones churning.
	// Gradient reset: the DI gradient restarts a cell whose direct light changed by more than 35 % (above the DI dead
	// zone, r_rtReStirDIGradientDeadzone 0.25, so Doom's 5-15 % authored flicker never resets; a switch is 100 %).
	// the history in TIME (r_rtgiCacheHistoryMs, default 500 ms) converted to frames through the 0.2 s low-passed frame
	// rate, else the frame count (r_rtgiCacheHistory): the blend's time constant and the eviction age must not shrink at
	// 144 Hz. The slot keeps N in 8 bits (<= 255 frames) and the cooldown in 5 (<= 31 frames: ~215 ms at 144 Hz, the cap).
	const float frameMs = RB_RHI_SmoothedFrameMs();
	const float histMs  = r_rtgiCacheHistoryMs.GetFloat();
	const int nMax = ( histMs > 0.0f ) ? idMath::ClampInt( 1, 255, (int)( histMs / frameMs + 0.5f ) )
	                                   : idMath::ClampInt( 1, 255, r_rtgiCacheHistory.GetInteger() );
	c.nMaxFrames    = nMax;
	c.coolFrames    = idMath::ClampInt( 2, 31, (int)( RTGI_CACHE_COOL_MS / frameMs + 0.5f ) );
	cp.evictAge     = (unsigned int)idMath::ClampInt( 64, 4096, 4 * nMax );
	// flags: 1 = update at the primary point, 2 = lookup at the bounce hit (C2), 4 = gradient reset (C3), 16 = C6 TAIL mode
	// (the hit reads the stored L_out and the update stores L_out at P). On a frame whose clear is still pending the buffers
	// hold undefined memory until the resolve point zeroes them (the gathers run BEFORE it), so that frame neither reads nor
	// writes: a garbage lookup would flash one frame of random bounce light into the NRD history, and its updates would be
	// wiped by the clear anyway. The cache starts learning the frame after.
	// C6 variance serve (r_rtgiCacheServeError, 0..1): quantized to 8 bits and bit-stolen into the flags word's free high
	// bits (bits 8-15), so no spare uniform float is needed. 0 = serve by age (the shipped N >= SEED_N gate); the serve
	// reads it back in rtgiCacheServable. The low bits (1 update, 2 lookup, 4 reset, 16 tail) are unaffected.
	const unsigned int sErrBits = (unsigned int)( idMath::ClampFloat( 0.0f, 1.0f, r_rtgiCacheServeError.GetFloat() ) * 255.0f + 0.5f ) << 8;
	cp.flags        = c.clearPending ? 0u : ( 1u | 2u | ( r_rtgiCacheReset.GetBool() ? 4u : 0u ) | ( tail ? 16u : 0u ) | sErrBits );
	cp.resetThresh  = 0.35f;
	cp.resetBias    = 0.05f;		// 5x the DI confidence's darkness bias: only changes that can move the indirect term count
	cp.sampleClamp  = 64.0f;		// a 1-spp firefly (peak channel) must not own a cell for Nmax frames
	cp.albedoClamp  = 0.9f;			// keeps the bounce recursion strictly convergent on white materials
	c.readyThisView = true;
	return true;
}

// The uniform layout rtgi_cache.glsl's rtgiCacheParmsFromUniforms reads: u_channelMask = ( accum addr lo, hi, slot mask,
// tanAlphaHalf ), u_skinParms = ( scale, frame, flags, reset threshold ), u_contactParms = ( evict age, sample clamp,
// albedo clamp, - ). The SLOT address rides u_particleRadius.zw where .xy is the geo table (the DI gather + gradient)
// or u_alphaTest.xy where u_particleRadius is taken (rtgi_ray.frag's IGN rotation; the debug overlay). Addresses and
// integers are BIT-CAST into the floats (memcpy), never value-converted.
static void RB_RHI_RtgiCachePack( rhi::RenderParams &parms, const rtgiCacheParms_t &cp, bool slotInParticleRadius ) {
	const unsigned int sLo = (unsigned int)( cp.slotAddr & 0xFFFFFFFFull ),  sHi = (unsigned int)( cp.slotAddr >> 32 );
	const unsigned int aLo = (unsigned int)( cp.accumAddr & 0xFFFFFFFFull ), aHi = (unsigned int)( cp.accumAddr >> 32 );
	if ( slotInParticleRadius ) {
		memcpy( &parms.particleRadius[2], &sLo, sizeof( sLo ) );
		memcpy( &parms.particleRadius[3], &sHi, sizeof( sHi ) );
	} else {
		memcpy( &parms.alphaTest[0], &sLo, sizeof( sLo ) );
		memcpy( &parms.alphaTest[1], &sHi, sizeof( sHi ) );
	}
	memcpy( &parms.channelMask[0], &aLo, sizeof( aLo ) );
	memcpy( &parms.channelMask[1], &aHi, sizeof( aHi ) );
	memcpy( &parms.channelMask[2], &cp.slotMask, sizeof( cp.slotMask ) );
	parms.channelMask[3] = cp.tanAlphaHalf;
	parms.skinParms[0] = cp.scale;
	memcpy( &parms.skinParms[1], &cp.frame, sizeof( cp.frame ) );
	memcpy( &parms.skinParms[2], &cp.flags, sizeof( cp.flags ) );
	parms.skinParms[3] = cp.resetThresh;
	parms.contactParms[0] = (float)cp.evictAge;
	parms.contactParms[1] = cp.sampleClamp;
	parms.contactParms[2] = cp.albedoClamp;
	parms.contactParms[3] = cp.resetBias;
}

static void RB_RHI_RtgiCacheResolve( rhi::RHI *r ) {
	rtgiCacheState_t &c = rhiRtgiCache;
	if ( !c.readyThisView || c.resolvedThisView || c.resolveProg == 0 ) {
		return;
	}
	struct { unsigned int slotCount, mode, nMax, frame; float alphaMin; unsigned int coolFrames, slotLo, slotHi, accLo, accHi; } pc;		// rtgi_cache_resolve.comp PC
	pc.slotCount  = 1u << c.slotsLog2;
	pc.mode       = 0;
	pc.nMax       = (unsigned int)c.nMaxFrames;		// 8-bit N in the slot (Begin clamped it)
	pc.frame      = c.parms.frame;
	pc.alphaMin   = 0.02f;
	pc.coolFrames = (unsigned int)c.coolFrames;		// 5-bit cooldown in the slot (Begin clamped it)
	pc.slotLo     = (unsigned int)( c.slotAddr  & 0xFFFFFFFFull );	// C6 variance sidecars live at <addr> + slotCount * 16
	pc.slotHi     = (unsigned int)( c.slotAddr  >> 32 );
	pc.accLo      = (unsigned int)( c.accumAddr & 0xFFFFFFFFull );
	pc.accHi      = (unsigned int)( c.accumAddr >> 32 );
	rhi::ComputeArgs ca = rhi::ComputeArgs();
	ca.shader = c.resolveProg;
	ca.storage[0] = c.slotBuf;
	ca.storage[1] = c.accumBuf;
	ca.pushConstants = &pc;
	ca.pushConstantSize = (int)sizeof( pc );
	ca.groupsX = ( pc.slotCount + 255u ) / 256u;
	ca.groupsY = 1;
	ca.groupsZ = 1;
	ca.midScene = true;				// between the DI chain's target passes, inside the open scene
	ca.afterFragmentWrites = true;	// the gather's accumulation atomics precede this
	r->GpuScopeBegin( "rtgi.cache" );	// r_vkGpuTime 2: the per-frame resolve (+ the clear when pending)
	if ( c.clearPending ) {
		pc.mode = 1;
		r->Dispatch( ca );
		c.clearPending = false;
		pc.mode = 0;
	}
	r->Dispatch( ca );
	r->GpuScopeEnd();
	c.resolvedThisView = true;
}

void RB_RHI_RtgiCacheDebugOverlay( rhi::RHI *r, const viewDef_t *viewDef ) {
	const rtgiCacheState_t &c = rhiRtgiCache;
	if ( r_rtgiCacheDebug.GetInteger() <= 0 || !c.readyThisView || !rhiNormalReadyThisView || rhiNormalResultRT == 0
			|| globalImages->currentDepthImage->uploadWidth <= 0 ) {
		return;
	}
	rhi::ShaderHandle prog = r->LoadShader( "rtgi_cache_debug" );
	if ( !prog ) {
		return;
	}
	float invView[16];
	if ( !RB_RHI_InvertMatrix( viewDef->worldSpace.modelViewMatrix, invView ) ) {
		return;
	}
	const int w = viewDef->viewport.x2 - viewDef->viewport.x1 + 1;
	const int h = viewDef->viewport.y2 - viewDef->viewport.y1 + 1;
	const float *proj  = viewDef->projectionMatrix;
	const float invP00 = ( proj[0] != 0.0f ) ? 1.0f / proj[0] : 1.0f;
	const float invP11 = ( proj[5] != 0.0f ) ? 1.0f / proj[5] : 1.0f;

	rhi::RenderParams parms;
	memset( &parms, 0, sizeof( parms ) );
	RB_RHI_IdentityMvp( parms.mvpMatrix );
	memcpy( parms.modelViewMatrix, invView, sizeof( invView ) );		// u_modelViewMatrix = view->world
	parms.localParam0[0] = invP00;
	parms.localParam0[1] = invP11;
	parms.localParam0[2] = (float)c.nMaxFrames;								// the history cap this view (ms-based or frames)
	parms.localParam0[3] = (float)r_rtgiCacheDebug.GetInteger();
	// full-res gl_FragCoord -> uv / depth tc (the gather's mapping at scale 1; the primary view fills the window from the origin)
	parms.screenCorrection[0] = 1.0f / w;
	parms.screenCorrection[1] = 1.0f / h;
	parms.depthTexRecip[0] = 1.0f / globalImages->currentDepthImage->uploadWidth;
	parms.depthTexRecip[1] = 1.0f / globalImages->currentDepthImage->uploadHeight;
	rhi::FillDepthParms( parms, proj );
	parms.windowCoord[2] = -1.0f;										// VK-only: top-down view-Y sign
	RB_RHI_RtgiCachePack( parms, c.parms, false );						// slot address in u_alphaTest.xy

	RB_RHI_SetViewViewportScissor( r, viewDef, w, h );

	RB_RHI_BindUnit( 0, globalImages->currentDepthImage );
	RB_RHI_BindRTUnit( r, 1, rhiNormalResultRT );
	RB_RHI_DrawFullscreen( r, prog, parms, 0 );
	RB_RHI_ForgetTexBinds();
}

// ====================================================================================================================
// RT world-space light grid (docs/rtx-light-grid.md L0/L1): the grid buffer, the once-per-frame fill, the consume
// pack and the debug overlay. The grid is DENSE and rewritten whole each frame, so there is no clear / history (unlike
// the cache); a slot/res/cascade change (ComputeGfxCfgSignature) idles the device and re-allocates here.
// ====================================================================================================================
static bool RB_RHI_LightGridBegin( rhi::RHI *r, const viewDef_t *viewDef ) {
	rtLightGridState_t &g = rhiRtLightGrid;
	g.readyThisView = false;
	memset( &g.parms, 0, sizeof( g.parms ) );
	if ( !r_rtLightGrid.GetBool() || rhi::GetActiveBackendType() != rhi::BT_VULKAN || !r->SupportsRayQuery() ) {
		g.wasEnabled = false;
		return false;
	}
	// E2 v3: emissive mode needs more candidates per cell than the placed lights did (two rows per fixture, uncovered
	// emitters at the default reach): the larger of the two cvars; both are in ComputeGfxCfgSignature (a re-allocation)
	int slots = idMath::ClampInt( 1, 32, r_rtLightGridSlots.GetInteger() );
	if ( r_rtEmissiveLighting.GetBool() ) { slots = Max( slots, idMath::ClampInt( 1, 32, r_rtEmissiveGridSlots.GetInteger() ) ); }
	const int res      = idMath::ClampInt( 8, 64, r_rtLightGridRes.GetInteger() );
	const int cascades = idMath::ClampInt( 1, 4, r_rtLightGridCascades.GetInteger() );
	const int sizeKey  = slots | ( res << 8 ) | ( cascades << 16 );		// identity of the buffer size (all in the gfx-cfg signature)
	if ( g.gridBuf != 0 && g.sizeKey != sizeKey ) {
		// a size cvar changed: it is in ComputeGfxCfgSignature, so the device idled at this frame's start; DestroyBuffer
		// defers the free behind the frames in flight regardless
		r->DestroyBuffer( g.gridBuf );
		g.gridBuf = 0;
		g.gridAddr = 0;
	}
	if ( g.gridBuf == 0 ) {
		const long long cells       = (long long)cascades * res * res * res;
		const long long strideWords = 2 + 2 * (long long)slots;		// header (count, sumImp) + slots * (light, imp)
		const long long bytes       = cells * strideWords * 4;
		g.gridBuf = RB_RHI_CreateDeviceBuffer( r, (int)bytes, g.gridAddr );
		if ( g.gridBuf == 0 ) {
			static bool warned = false;
			if ( !warned ) { warned = true; common->Warning( "r_rtLightGrid: the grid buffer (%lld MB) could not be created - light grid off", bytes >> 20 ); }
			return false;
		}
		g.sizeKey = sizeKey;
		common->Printf( "r_rtLightGrid: %lld cells (%lld MB)\n", cells, bytes >> 20 );
	}
	if ( g.fillProg == 0 ) {
		g.fillProg = r->LoadComputeShader( "light_grid_fill" );			// warns once if the .comp.spv is missing; the grid then stays off
		if ( g.fillProg == 0 ) {
			return false;
		}
	}
	g.wasEnabled = true;
	rtLightGridParms_t &gp = g.parms;
	gp.gridAddr   = g.gridAddr;
	const idVec3 &eye = viewDef->renderView.vieworg;
	gp.camPos[0]  = eye.x;
	gp.camPos[1]  = eye.y;
	gp.camPos[2]  = eye.z;
	gp.cellBase   = idMath::ClampFloat( 8.0f, 512.0f, r_rtLightGridCellBase.GetFloat() );
	gp.res        = res;
	gp.cascades   = cascades;
	gp.slots      = slots;
	g.readyThisView = true;
	return true;
}

static void RB_RHI_LightGridFill( rhi::RHI *r, unsigned long long lightAddr, int numLights ) {
	rtLightGridState_t &g = rhiRtLightGrid;
	if ( !g.readyThisView || g.filledThisFrame || g.fillProg == 0 ) {
		return;		// filled once per frame; the first consumer that has the light buffer triggers it
	}
	if ( lightAddr == 0 || numLights <= 0 ) {
		return;		// no rows this view: the grid is not consumed (the DI pass returned before its gather)
	}
	struct { unsigned int gridLo, gridHi, lightLo, lightHi, nLights, cascades, res, slots; float cellBase; float camX, camY, camZ; float parallelFlux; unsigned int quotaB; unsigned int rankLinear; } pc;	// light_grid_fill.comp PC
	pc.gridLo      = (unsigned int)( g.gridAddr & 0xFFFFFFFFull );
	pc.gridHi      = (unsigned int)( g.gridAddr >> 32 );
	pc.lightLo     = (unsigned int)( lightAddr & 0xFFFFFFFFull );
	pc.lightHi     = (unsigned int)( lightAddr >> 32 );
	pc.nLights     = (unsigned int)numLights;
	pc.cascades    = (unsigned int)g.parms.cascades;
	pc.res         = (unsigned int)g.parms.res;
	pc.slots       = (unsigned int)g.parms.slots;
	pc.cellBase    = g.parms.cellBase;
	pc.camX        = g.parms.camPos[0];
	pc.camY        = g.parms.camPos[1];
	pc.camZ        = g.parms.camPos[2];
	// bounce-only emitter rows exist only in normal mode with r_rtEmissiveBounce: their 2-slot quota must not waste slots in emissive mode
	pc.quotaB      = ( !r_rtEmissiveLighting.GetBool() && r_rtEmissiveBounce.GetBool() ) ? 2u : 0u;
	// RULE (user, 2026-10-20): the linear rank is OFF while emissive mode is on - with the emitter rows in the buffer the
	// inverse-square proxy is what keeps a room's fixtures in their cells (the linear rank lost them); the checkbox is
	// greyed out in the menu for the same reason
	const bool rankLinear = r_rtLightGridRankLinear.GetBool() && !r_rtEmissiveLighting.GetBool();
	pc.rankLinear  = rankLinear ? 1u : 0u;
	pc.parallelFlux = rankLinear ? 1.0f : 4.0f;	// a sun's rank: lum x this (no distance term); 1 = a full-strength light everywhere under the linear rank
	rhi::ComputeArgs ca = rhi::ComputeArgs();
	ca.shader = g.fillProg;
	ca.pushConstants = &pc;
	ca.pushConstantSize = (int)sizeof( pc );
	// DUDE (2026-10-27): the BLOCK fill (light_grid_fill.comp lgFillBlock) - one workgroup per 4 x 4 x 4 block of cells, the
	// rows filtered per block into shared memory first; the same grid as the old per-cell sweep (user A/B: 0.95 -> 0.35 ms)
	const unsigned int bpa = ( (unsigned int)g.parms.res + 3u ) / 4u;
	ca.groupsX = (unsigned int)g.parms.cascades * bpa * bpa * bpa;
	ca.groupsY = 1;
	ca.groupsZ = 1;
	ca.midScene = true;				// inside the open scene, before the DI gather that reads the grid (L2)
	r->GpuScopeBegin( "lightgrid.fill" );	// r_vkGpuTime 2
	r->Dispatch( ca );
	r->GpuScopeEnd();
	g.filledThisFrame = true;
}

// The grid params for a consumer (DI gather L2, bounce L3, debug): gridAddr + cellBase + (res|cascades|slots) packed
// into ONE spare uniform vec4 (u_occlusionParms). The camera position is NOT packed - the consumer derives it from
// u_modelViewMatrix[3] (view->world), which every RT pass already has. rtgi_light_grid.glsl lgParmsFromVec4 unpacks it.
static void RB_RHI_LightGridPack( rhi::RenderParams &parms, const rtLightGridParms_t &gp ) {
	const unsigned int gridLo = (unsigned int)( gp.gridAddr & 0xFFFFFFFFull ), gridHi = (unsigned int)( gp.gridAddr >> 32 );
	const unsigned int packed = (unsigned int)gp.res | ( (unsigned int)gp.cascades << 8 ) | ( (unsigned int)gp.slots << 16 )
	                          | ( r_rtLightGridJitter.GetBool() ? ( 1u << 24 ) : 0u );	// bit 24 = per-pixel half-cell lookup jitter
	memcpy( &parms.occlusionParms[0], &gridLo, sizeof( gridLo ) );
	memcpy( &parms.occlusionParms[1], &gridHi, sizeof( gridHi ) );
	parms.occlusionParms[2] = gp.cellBase;
	memcpy( &parms.occlusionParms[3], &packed, sizeof( packed ) );
}

void RB_RHI_LightGridDebugOverlay( rhi::RHI *r, const viewDef_t *viewDef ) {
	const rtLightGridState_t &g = rhiRtLightGrid;
	if ( r_rtLightGridDebug.GetInteger() <= 0 || !g.readyThisView || !rhiNormalReadyThisView || rhiNormalResultRT == 0
			|| globalImages->currentDepthImage->uploadWidth <= 0 ) {
		return;
	}
	rhi::ShaderHandle prog = r->LoadShader( "light_grid_debug" );
	if ( !prog ) {
		return;
	}
	float invView[16];
	if ( !RB_RHI_InvertMatrix( viewDef->worldSpace.modelViewMatrix, invView ) ) {
		return;
	}
	const int w = viewDef->viewport.x2 - viewDef->viewport.x1 + 1;
	const int h = viewDef->viewport.y2 - viewDef->viewport.y1 + 1;
	const float *proj  = viewDef->projectionMatrix;
	const float invP00 = ( proj[0] != 0.0f ) ? 1.0f / proj[0] : 1.0f;
	const float invP11 = ( proj[5] != 0.0f ) ? 1.0f / proj[5] : 1.0f;

	rhi::RenderParams parms;
	memset( &parms, 0, sizeof( parms ) );
	RB_RHI_IdentityMvp( parms.mvpMatrix );
	memcpy( parms.modelViewMatrix, invView, sizeof( invView ) );		// u_modelViewMatrix = view->world (camPos = [3].xyz)
	parms.localParam0[0] = invP00;
	parms.localParam0[1] = invP11;
	parms.localParam0[3] = (float)r_rtLightGridDebug.GetInteger();
	parms.screenCorrection[0] = 1.0f / w;
	parms.screenCorrection[1] = 1.0f / h;
	parms.depthTexRecip[0] = 1.0f / globalImages->currentDepthImage->uploadWidth;
	parms.depthTexRecip[1] = 1.0f / globalImages->currentDepthImage->uploadHeight;
	rhi::FillDepthParms( parms, proj );
	parms.windowCoord[2] = -1.0f;										// VK-only: top-down view-Y sign
	RB_RHI_LightGridPack( parms, g.parms );								// grid vec4 in u_occlusionParms

	RB_RHI_SetViewViewportScissor( r, viewDef, w, h );

	RB_RHI_BindUnit( 0, globalImages->currentDepthImage );
	RB_RHI_BindRTUnit( r, 1, rhiNormalResultRT );
	RB_RHI_DrawFullscreen( r, prog, parms, 0 );
	RB_RHI_ForgetTexBinds();
}

// r_rtEmissiveTableDebug (docs/rtx-emissive-triangles.md E1d): draw the emissive table's triangles over the finished
// view as real world-space geometry (tr_main.cpp R_RtEmissiveDebugGeometry, built lazily from the table's CPU copy),
// depth-tested in the fragment stage against the sealed scene depth. Validates the gather (which surfaces are
// emitters, mode 1), the flux (mode 2) and the colour E2 would light with (mode 3) before anything consumes the table.
static void RB_RHI_EmAuthLookOverlay( rhi::RHI *r, const viewDef_t *viewDef );
static void RB_RHI_RtEmissiveTableDebugDraw( rhi::RHI *r, const viewDef_t *viewDef );

void RB_RHI_RtEmissiveDebugOverlay( rhi::RHI *r, const viewDef_t *viewDef ) {
	if ( rhi::GetActiveBackendType() != rhi::BT_VULKAN || globalImages->currentDepthImage->uploadWidth <= 0 ) {
		return;
	}
	if ( r_rtEmissiveTableDebug.GetInteger() > 0 ) {
		RB_RHI_RtEmissiveTableDebugDraw( r, viewDef );
	}
	RB_RHI_EmAuthLookOverlay( r, viewDef );			// L2 look mode (editLights), over the table overlay
}

static void RB_RHI_RtEmissiveTableDebugDraw( rhi::RHI *r, const viewDef_t *viewDef ) {
	int numTris = 0; float totalFlux = 0.0f, meanFlux = 0.0f;
	if ( R_RtEmissiveTableAddress( &numTris, &totalFlux, &meanFlux ) == 0 || numTris <= 0 ) {
		return;
	}
	rhi::BufferHandle vb = 0, ib = 0;
	int numIndexes = 0;
	if ( !R_RtEmissiveDebugGeometry( &vb, &ib, &numIndexes ) ) {
		return;
	}
	if ( numIndexes <= 0 ) {
		return;
	}
	rhi::ShaderHandle prog = r->LoadShader( "rt_emissive_debug" );
	if ( !prog ) {
		return;
	}
	const int w = viewDef->viewport.x2 - viewDef->viewport.x1 + 1;
	const int h = viewDef->viewport.y2 - viewDef->viewport.y1 + 1;

	rhi::RenderParams parms;
	memset( &parms, 0, sizeof( parms ) );
	RB_RHI_SpaceMvp( viewDef, &viewDef->worldSpace, parms.mvpMatrix );	// world -> clip, WITH the VK 0..1 depth remap (so gl_FragCoord.z compares with the scene depth)
	parms.localParam0[0] = (float)r_rtEmissiveTableDebug.GetInteger();
	parms.localParam0[1] = ( meanFlux > 0.0f ) ? 1.0f / meanFlux : 1.0f;
	parms.depthTexRecip[0] = 1.0f / globalImages->currentDepthImage->uploadWidth;
	parms.depthTexRecip[1] = 1.0f / globalImages->currentDepthImage->uploadHeight;
	parms.screenCorrection[0] = 1.0f / w;
	parms.screenCorrection[1] = 1.0f / h;
	rhi::FillDepthParms( parms, viewDef->projectionMatrix );

	RB_RHI_SetViewViewportScissor( r, viewDef, w, h );

	rhi::BufferHandle ub;
	const int uniOfs = r->AllocUniforms( &parms, sizeof( parms ), &ub );

	rhi::PipelineDesc pd;
	pd.stateBits = GLS_DEPTHFUNC_ALWAYS | GLS_DEPTHMASK;		// the fragment stage tests against the sealed depth itself
	pd.shader = prog;
	pd.vertexLayout = rhi::VL_DRAWVERT;
	pd.cullType = CT_TWO_SIDED;
	r->BindPipeline( pd );

	RB_RHI_BindUnit( 0, globalImages->currentDepthImage );
	rhi::DrawArgs da;
	memset( &da, 0, sizeof( da ) );
	da.vertexBuffer = vb;
	da.vertexOffset = 0;
	da.indexBuffer = ib;
	da.firstIndex = 0;
	da.indexCount = numIndexes;
	da.uniformBuffer = ub;
	da.uniformOffset = uniOfs;
	da.uniformSize = sizeof( parms );
	RB_RHI_VkTextures( da );
	r->GpuScopeBegin( "emissive.debug" );
	r->Draw( da );
	r->GpuScopeEnd();
	backEnd.pc.c_drawElements++;
	RB_RHI_ForgetTexBinds();
}

// L2 look mode (docs/rtx-light-editor.md, RtEmissiveAuthor.cpp R_EmAuthLookFrame built it this frame): the glowing
// surfaces tinted by their authored state (the table overlay's geometry, one draw per run of same-state rows, mode 7:
// hard depth test, the colour in u_localParam1), then the light spheres and the highlighted volume (streamed
// geometry, mode 6: x-ray - faint where the scene hides them). Alpha-blended over the pre-tonemap scene.
static void RB_RHI_EmAuthLookOverlay( rhi::RHI *r, const viewDef_t *viewDef ) {
	if ( !R_EmAuthLookMode() ) {
		return;
	}
	const rtEmAuthTint_t *tints = NULL;
	const int numTints = R_EmAuthLookTints( &tints );
	const idDrawVert *verts = NULL; const glIndex_t *indexes = NULL;
	int numVerts = 0, numIndexes = 0;
	const bool geo = R_EmAuthLookGeometry( &verts, &numVerts, &indexes, &numIndexes );
	rhi::BufferHandle tvb = 0, tib = 0;
	int tableIndexes = 0;
	const bool table = numTints > 0 && R_RtEmissiveDebugGeometry( &tvb, &tib, &tableIndexes ) && tableIndexes > 0;
	if ( !table && !geo ) {
		return;
	}
	rhi::ShaderHandle prog = r->LoadShader( "rt_emissive_debug" );
	if ( !prog ) {
		return;
	}
	const int w = viewDef->viewport.x2 - viewDef->viewport.x1 + 1;
	const int h = viewDef->viewport.y2 - viewDef->viewport.y1 + 1;
	rhi::RenderParams parms;
	memset( &parms, 0, sizeof( parms ) );
	RB_RHI_SpaceMvp( viewDef, &viewDef->worldSpace, parms.mvpMatrix );
	parms.depthTexRecip[0] = 1.0f / globalImages->currentDepthImage->uploadWidth;
	parms.depthTexRecip[1] = 1.0f / globalImages->currentDepthImage->uploadHeight;
	parms.screenCorrection[0] = 1.0f / w;
	parms.screenCorrection[1] = 1.0f / h;
	rhi::FillDepthParms( parms, viewDef->projectionMatrix );

	r->SetViewport( tr.viewportOffset[0] + viewDef->viewport.x1, tr.viewportOffset[1] + viewDef->viewport.y1, w, h );
	r->SetScissor( tr.viewportOffset[0] + viewDef->viewport.x1, tr.viewportOffset[1] + viewDef->viewport.y1, w, h );
	backEnd.currentScissor = viewDef->scissor;

	rhi::PipelineDesc pd;
	pd.stateBits = GLS_DEPTHFUNC_ALWAYS | GLS_DEPTHMASK | GLS_SRCBLEND_SRC_ALPHA | GLS_DSTBLEND_ONE_MINUS_SRC_ALPHA;
	pd.shader = prog;
	pd.vertexLayout = rhi::VL_DRAWVERT;
	pd.cullType = CT_TWO_SIDED;
	r->BindPipeline( pd );
	RB_RHI_BindUnit( 0, globalImages->currentDepthImage );
	r->GpuScopeBegin( "emissive.look" );

	rhi::DrawArgs da;
	memset( &da, 0, sizeof( da ) );
	da.uniformSize = sizeof( parms );
	if ( table ) {
		// one uniform slice per distinct colour (a handful), shared by every run of that colour
		struct slice_t { byte rgba[4]; rhi::BufferHandle ub; int ofs; };
		slice_t slices[16];
		int numSlices = 0;
		parms.localParam0[0] = 7.0f;
		da.vertexBuffer = tvb;
		da.indexBuffer = tib;
		for ( int i = 0; i < numTints; i++ ) {
			const rtEmAuthTint_t &t = tints[i];
			const int first = t.firstTri * 3, count = t.numTris * 3;
			if ( t.firstTri < 0 || count <= 0 || first + count > tableIndexes ) {
				continue;											// the table was rebuilt under the list: skip (next frame rebuilds it)
			}
			int sl = -1;
			for ( int k = 0; k < numSlices; k++ ) { if ( memcmp( slices[k].rgba, t.rgba, 4 ) == 0 ) { sl = k; break; } }
			if ( sl < 0 ) {
				if ( numSlices == 16 ) { continue; }
				sl = numSlices++;
				memcpy( slices[sl].rgba, t.rgba, 4 );
				for ( int k = 0; k < 4; k++ ) { parms.localParam1[k] = t.rgba[k] * ( 1.0f / 255.0f ); }
				slices[sl].ofs = r->AllocUniforms( &parms, sizeof( parms ), &slices[sl].ub );
			}
			da.uniformBuffer = slices[sl].ub;
			da.uniformOffset = slices[sl].ofs;
			da.firstIndex = first;
			da.indexCount = count;
			RB_RHI_VkTextures( da );
			r->Draw( da );
			backEnd.pc.c_drawElements++;
		}
	}
	if ( geo ) {
		parms.localParam0[0] = 6.0f;
		rhi::BufferHandle ub, vb, ib;
		da.uniformOffset = r->AllocUniforms( &parms, sizeof( parms ), &ub );
		da.uniformBuffer = ub;
		da.vertexOffset = r->AllocVertices( verts, numVerts * (int)sizeof( idDrawVert ), &vb );
		const int idxOfs = r->AllocIndices( indexes, numIndexes * (int)sizeof( glIndex_t ), &ib );
		da.vertexBuffer = vb;
		da.indexBuffer = ib;
		da.firstIndex = idxOfs / (int)sizeof( glIndex_t );
		da.indexCount = numIndexes;
		RB_RHI_VkTextures( da );
		r->Draw( da );
		backEnd.pc.c_drawElements++;
	}
	r->GpuScopeEnd();
	RB_RHI_ForgetTexBinds();
}

/*
===================
RB_RHI_RtgiDebugOverlay

r_rtgiDebug (H6a): blit the raw noisy radiance-gather buffer over the finished view so the GI gather can
be eyeballed before the NRD denoise (H6b) and the ambient apply (H6c) land. RGB radiance, so it uses
smaa_copy (a plain texture blit) rather than ssao_debug's scalar view; HDR values above 1 clip on the
LDR overlay, which is fine for a bring-up readout. No-op unless r_rtgi + the debug cvar are on and the
pass produced a buffer this view.
===================
*/
void RB_RHI_RtgiDebugOverlay( rhi::RHI *r, const viewDef_t *viewDef ) {
	if ( r_rtgiDebug.GetInteger() <= 0 || !rhiRtgiRanThisView || rhiRtgiRayRT == 0 ) {
		return;
	}
	// mode 1 = the raw noisy gather; mode 2 = the NRD-denoised output (falls back to raw when the denoise
	// didn't run). Both buffers are NRD-YCoCg-packed, so rtgi_debug decodes them to linear.
	rhi::ImageHandle srcImg = ( r_rtgiDebug.GetInteger() >= 2 && rhiRtgiDenoisedThisView && r->GetRtgiOutputImage() != 0 )
		? r->GetRtgiOutputImage()
		: r->GetRenderTargetImage( rhiRtgiRayRT );
	if ( srcImg == 0 ) {
		return;
	}
	rhi::ShaderHandle prog = r->LoadShader( "rtgi_debug" );
	if ( !prog ) {
		return;
	}
	const int w = viewDef->viewport.x2 - viewDef->viewport.x1 + 1;
	const int h = viewDef->viewport.y2 - viewDef->viewport.y1 + 1;

	rhi::RenderParams parms;
	memset( &parms, 0, sizeof( parms ) );
	RB_RHI_IdentityMvp( parms.mvpMatrix );
	parms.screenCorrection[0] = 1.0f;				// rtgi_debug samples at var_TexCoord (0..1); screenCorrection unused
	parms.screenCorrection[1] = 1.0f;

	RB_RHI_SetViewViewportScissor( r, viewDef, w, h );

	RB_RHI_DrawFullscreen( r, prog, parms, srcImg );
	RB_RHI_ForgetTexBinds();
}

/*
===================
RB_RHI_ReStirDIApply

ReSTIR DI Stage D (docs/rtx-restir-di.md, r_rtReStirDIApply): add the denoised DI into the lit HDR scene as the
direct lighting of every opaque world surface - the lights it covers had their forward interaction draws
skipped in RB_RHI_DrawWorld. Mirrors RB_RHI_RtgiApply: additive ONE|ONE into rhiHdrRT at the opaque/translucent
split, inside FSR2's opaque snapshot (added after it the de-ghosting squares it off), idempotent per view. The
DI buffer is the gather's DEMODULATED shade; restir_di_apply.frag remultiplies by the G-buffer material factor,
the forward light scale (backEnd.lightScale) and the AO-on-direct-light term, upscaling when reduced-res.
No-op unless the DI pass decided this view is DI-lit (rhiReStirDIApplyThisView).
===================
*/
void RB_RHI_ReStirDIApply( rhi::RHI *r, const viewDef_t *viewDef ) {
	if ( !rhiReStirDIApplyThisView || rhiReStirDIAppliedThisView || !rhiReStirDIRanThisView || rhiReStirDIRT == 0 ) {
		return;
	}
	const rhi::ImageHandle srcImg = ( rhiReStirDIDenoisedThisView && r->GetRtgiOutputImage() != 0 )
		? r->GetRtgiOutputImage() : r->GetRenderTargetImage( rhiReStirDIRT );
	// SH mode: the matching SH1 (denoised OUT_DIFF_SH1 when the denoise ran, else the raw gather's att3)
	const rhi::ImageHandle sh1Img = !rhiReStirDIShThisView ? 0
		: ( ( rhiReStirDIDenoisedThisView && r->GetRtgiOutputSh1Image() != 0 ) ? r->GetRtgiOutputSh1Image() : r->GetRenderTargetImage4( rhiReStirDIRT ) );
	const bool shResolve = rhiReStirDIShThisView && sh1Img != 0;
	const rhi::ImageHandle albedoImg = r->GetRenderTargetImage4( rhiNormalResultRT );
	// decals strip the reflection/metal of what they cover (decalmat.frag): the gather (RB_RHI_ReStirDIPass) already
	// decal-resolved the material into rhiDecalMatRT this view, so REUSE that here instead of re-running the resolve
	// pass -- this apply draws inside the OPEN HDR scene pass, where a BeginTargetPass would illegally nest. When no
	// decal drew (rhiDecalMaskImage 0), both the gather and this read the raw material, so they stay consistent.
	const rhi::ImageHandle rawMat    = r->GetRenderTargetImage2( rhiNormalResultRT );
	const rhi::ImageHandle matImg    = ( rhiDecalMaskImage != 0 && rhiDecalMatRT != 0 && r->GetRenderTargetImage( rhiDecalMatRT ) != 0 )
		? r->GetRenderTargetImage( rhiDecalMatRT ) : rawMat;
	if ( srcImg == 0 || albedoImg == 0 || matImg == 0 ) {
		return;
	}
	rhi::ShaderHandle prog = r->LoadShader( "restir_di_apply" );
	if ( !prog ) {
		return;
	}
	const int w = viewDef->viewport.x2 - viewDef->viewport.x1 + 1;
	const int h = viewDef->viewport.y2 - viewDef->viewport.y1 + 1;
	const int uploadW = globalImages->currentDepthImage->uploadWidth;
	const int uploadH = globalImages->currentDepthImage->uploadHeight;

	rhi::RenderParams parms;
	memset( &parms, 0, sizeof( parms ) );
	RB_RHI_IdentityMvp( parms.mvpMatrix );
	// upscale exactly as the debug overlay: bilateral only when actually reduced-res + enabled
	const bool diReduced = ( rhiReStirDIW < w || rhiReStirDIH < h );
	const bool diBilateral = diReduced && r_rtReStirDIBilateralUpscale.GetBool() && uploadW > 0;
	parms.localParam0[0] = diBilateral ? 1.0f : 0.0f;
	parms.localParam0[1] = 32.0f;									// depth sensitivity
	parms.localParam0[2] = 8.0f;									// normal power
	parms.localParam0[3] = 1.0f;									// the forward light scale is applied in the gather (u_shadowFalloffS.x), so the buffer is already at scene scale
	// AO on direct light, as RB_RHI_FillSsaoParms does for the forward interactions
	const float aoDirect = idMath::ClampFloat( 0.0f, 1.0f, r_ssaoDirectLight.GetFloat() );
	const bool  aoOn = rhiSsaoAppliedThisView && rhiSsaoResultRT != 0 && aoDirect > 0.0f;
	parms.localParam1[0] = aoOn ? 1.0f : 0.0f;
	parms.localParam1[1] = idMath::ClampFloat( 0.0f, 1.0f, r_ssaoFloor.GetFloat() );
	parms.localParam1[2] = aoDirect;
	// light-aware AO (r_aoLightAware): the share fades where the SH light direction runs down GTAO's open cone, weighted
	// by how concentrated that direction is (SH resolve only; restir_di_apply.frag)
	parms.aoParms[0] = idMath::ClampFloat( 0.0f, 1.0f, r_aoLightAware.GetFloat() );
	parms.aoParms[1] = r_aoMicroShadows.GetBool() ? 1.0f : 0.0f;
	// r_rtReStirDIGiSeparate: the bounce is not in the DI buffer this view - add it back (units 9 / 10) BEFORE the SH resolve and the
	// spec re-shade, so the sum is what the combined buffer carried: 1 = its ReLAX SH output (YCoCg SH0), 2 = the raw copy (linear)
	const rhi::ImageHandle giSrcImg = !( rhiReStirDIGiSepThisView && shResolve ) ? 0
		: ( rhiReStirDIGiDenoisedThisView && r->GetRtgiBounceImage() != 0 ) ? r->GetRtgiBounceImage() : r->GetRenderTargetImage( rhiReStirDIGiRT );
	const rhi::ImageHandle giSh1Img = ( giSrcImg == 0 ) ? 0
		: ( rhiReStirDIGiDenoisedThisView && r->GetRtgiBounceSh1Image() != 0 ) ? r->GetRtgiBounceSh1Image() : r->GetRenderTargetImage3( rhiReStirDIGiRT );
	const bool giAdd = giSrcImg != 0 && giSh1Img != 0;
	parms.aoParms[2] = !giAdd ? 0.0f : ( ( rhiReStirDIGiDenoisedThisView && r->GetRtgiBounceImage() != 0 ) ? 1.0f : 2.0f );
	// r_rtFlashBounce: the weapon lights' bounce (never denoised), added beside the GI the same way (units 13 / 14)
	const rhi::ImageHandle flashSrcImg = ( rhiFlashBounceThisView && shResolve && rhiFlashBounceRT != 0
		&& rhiFlashBounceW == rhiReStirDIW && rhiFlashBounceH == rhiReStirDIH ) ? r->GetRenderTargetImage( rhiFlashBounceRT ) : 0;
	const rhi::ImageHandle flashSh1Img = ( flashSrcImg != 0 ) ? r->GetRenderTargetImage3( rhiFlashBounceRT ) : 0;
	const bool flashAdd = flashSrcImg != 0 && flashSh1Img != 0;
	parms.aoParms[3] = flashAdd ? 1.0f : 0.0f;
	// SH resolve (u_sh1 on unit 6, inverse view below). 2 = + full-res specular re-shade (r_rtReStirDISpecReshade): the
	// buffer is diffuse-only, so the apply rebuilds a sharp GGX highlight from the SH direction + the full-res normal.
	const bool diSpecReshade = shResolve && r_rtReStirDISpecReshade.GetBool();
	parms.localParam1[3] = shResolve ? ( diSpecReshade ? 2.0f : 1.0f ) : 0.0f;
	// R2: ReLAX's non-SH output and the raw gather are LINEAR; ReLAX's SH0 is YCoCg
	parms.occlusionParms[3] = ( !rhiReStirDIDenoisedThisView || !shResolve ) ? 1.0f : 0.0f;
	if ( shResolve ) {
		float invView[16];
		if ( RB_RHI_InvertMatrix( viewDef->worldSpace.modelViewMatrix, invView ) ) {
			memcpy( parms.modelViewMatrix, invView, sizeof( invView ) );	// view-space normal -> world (the SH direction's space)
		} else {
			parms.localParam1[3] = 0.0f;
		}
	}
	parms.diffuseModifier[0] = 1.0f - r_pbrMetalDiffuse.GetFloat();	// diDemodFactor inputs: MUST match the gather's
	parms.diffuseModifier[1] = r_pbrSpecScale.GetFloat();
	// DUDE skin/flesh SSS (docs/skin-shading.md): the apply re-applies a warm wrapped cosine on skin/flesh pixels (the
	// G-buffer albedo-alpha flag, SH mode only). x = strength, y = scatter reach; the per-channel widths + the skin/flesh
	// split are derived in-shader from the flag (the forward path precomputes them per-draw in RB_RHI_FillSkinSSS).
	parms.skinParms[0] = idMath::ClampFloat( 0.0f, 1.0f, r_skinShading.GetFloat() );
	parms.skinParms[1] = r_skinScatter.GetFloat();
	// specReshade: the projection inverse (+ the gather's VK top-down view-Y sign) so the apply reconstructs the world
	// position -> view vector for the full-res GGX specular, exactly as the gather reconstructs its surface. The
	// specular firefly clamp (r_pbrFireflyClamp) rides diffuseModifier.z, the gather's lobe ceiling.
	if ( diSpecReshade ) {
		const float *projA = viewDef->projectionMatrix;
		parms.occlusionParms[0] = ( projA[0] != 0.0f ) ? 1.0f / projA[0] : 1.0f;
		parms.occlusionParms[1] = ( ( projA[5] != 0.0f ) ? 1.0f / projA[5] : 1.0f ) * -1.0f;
		parms.diffuseModifier[2] = r_pbrFireflyClamp.GetFloat();
	}
	// occlusion maps on direct light (material att1 .a), the forward's strength * r_occlusionMapDirect. The G-buffer
	// stored each surface's AO pre-scaled by its source's strength over the stronger one (texture AO
	// r_occlusionTextureScale, model baked AO r_occlusionMapScale), so this is that stronger strength * direct.
	parms.occlusionParms[2] = ( r_occlusionMaps.GetBool() && R_BackendSupportsEnhancements() )
		? Max( RB_RHI_OcclusionSourceScale( true ), RB_RHI_OcclusionSourceScale( false ) )
		  * idMath::ClampFloat( 0.0f, 1.0f, r_occlusionMapDirect.GetFloat() )
		: 0.0f;
	parms.screenCorrection[0] = ( rhiReStirDIW > 0 ) ? 1.0f / rhiReStirDIW : 1.0f;	// reduced-res DI texel (uv)
	parms.screenCorrection[1] = ( rhiReStirDIH > 0 ) ? 1.0f / rhiReStirDIH : 1.0f;
	if ( uploadW > 0 && uploadH > 0 ) {
		parms.depthTexRecip[0] = (float)w / uploadW;				// view uv -> depth tc (POT depth image)
		parms.depthTexRecip[1] = (float)h / uploadH;
	}
	rhi::FillDepthParms( parms, backEnd.viewDef ? backEnd.viewDef->projectionMatrix : NULL );

	// FULL-VIEW scissor + viewport: this runs mid-view, right after the last opaque surface draw, which left ITS
	// scissorRect set (per-surface scissoring, RB_RHI_SetSurfScissor) - a fullscreen quad drawn under that rect
	// lights only that patch of the screen, and since the covered lights' forward draws were skipped, everything
	// outside it shows nothing but its self-lit stages ("the map is scissored away"). The SSR pass used to reset
	// it before this site, but it early-outs with r_ssr / r_rtReflections off. Restoring currentScissor to the
	// view's rect makes the next surface draw re-apply its own.
	RB_RHI_SetViewViewportScissor( r, viewDef, w, h );

	RB_RHI_BindUnit( 1, globalImages->currentDepthImage );
	RB_RHI_BindRTUnit( r, 2, rhiNormalResultRT );					// full-res normal (a = weapon mask)
	RB_RHI_BindRTImage( r, 3, albedoImg );
	RB_RHI_BindRTImage( r, 4, matImg );
	if ( aoOn ) {
		RB_RHI_BindRTUnit( r, 5, rhiSsaoResultRT );
	} else {
		RB_RHI_BindUnit( 5, globalImages->whiteImage );				// bound so the descriptor set is complete
	}
	if ( shResolve ) {
		RB_RHI_BindRTImage( r, 6, sh1Img );							// SH1: direction * luminance
	} else {
		RB_RHI_BindUnit( 6, globalImages->blackImage );
	}
	// the separate bounce (units 9 / 10 - never 7 / 8 / 12, the interaction draws' depth-compare shadow samplers)
	if ( giAdd ) {
		RB_RHI_BindRTImage( r, 9, giSrcImg );
		RB_RHI_BindRTImage( r, 10, giSh1Img );
	} else {
		RB_RHI_BindUnit( 9, globalImages->blackImage );
		RB_RHI_BindUnit( 10, globalImages->blackImage );
	}
	RB_RHI_DrawFullscreen( r, prog, parms, srcImg, GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE,
		flashAdd ? flashSrcImg : 0, flashAdd ? flashSh1Img : 0 );
	RB_RHI_ForgetTexBinds();
	// r_rtReStirDIFlashDirect: the weapon lights' direct light, which the forward loop skipped for the opaque world this view
	if ( rhiFlashDirectLitThisView ) {
		RB_RHI_ReStirDIFlashDirectDraw( r, viewDef, true, albedoImg, matImg );
		RB_RHI_ForgetTexBinds();
	}
	rhiReStirDIAppliedThisView = true;
}

/*
===================
RB_RHI_ReStirDIDebugOverlay

r_rtReStirDIDebug: blit the Stage-1 unshadowed DI irradiance buffer over the finished view,
Reinhard-tonemapped (restir_di_debug.frag). Grainy by design - the 1-spp estimate before reuse +
NRD. Called at the end of the 3D view alongside the other RT debug overlays. No-op unless the DI
pass ran this view and the cvar is on.
===================
*/
void RB_RHI_ReStirDIDebugOverlay( rhi::RHI *r, const viewDef_t *viewDef ) {
	if ( !r_rtReStirDIDebug.GetBool() || !rhiReStirDIRanThisView || rhiReStirDIRT == 0 ) {
		return;
	}
	// r_rtReStirDIDebug 1 = the RAW 1-spp gather (att0; under checkerboard the traced half sits packed in the LEFT
	// half of the buffer, which is exactly what this view is for); 2 = the NRD-DENOISED DI when the denoise ran
	// this frame (GetRtgiOutputImage, shared GI slot), else raw. Both are NRD-YCoCg-packed, so restir_di_debug
	// decodes to linear. Mirrors r_rtgiDebug 1/2.
	// R0: 3 = NRD's validation overlay (OUT_VALIDATION, rendered this frame on request), 4 = the denoised output's .w =
	// accumulated history frames (ReBLUR returnHistoryLengthInsteadOfOcclusion). Both need the denoise to have run.
	const int  dbgMode  = r_rtReStirDIDebug.GetInteger();
	const bool denoised = rhiReStirDIDenoisedThisView && r->GetRtgiOutputImage() != 0;
	int viewMode = 0;												// restir_di_debug.frag u_localParam0.w
	rhi::ImageHandle srcImg = 0;
	if ( dbgMode == 3 ) {
		srcImg = denoised ? r->GetNrdValidationImage() : 0;
		viewMode = 1;
	} else if ( dbgMode == 4 ) {
		srcImg = denoised ? r->GetRtgiOutputImage() : 0;
		viewMode = 2;
	} else if ( dbgMode == 5 ) {									// R1: the gradient confidence fed to NRD (grey)
		srcImg = rhiReStirDIGradConfThisView;
		viewMode = 3;
	} else if ( dbgMode == 6 ) {									// R1: the filtered gradient (red = |change|, green = magnitude)
		srcImg = rhiReStirDIGradThisView;
		viewMode = 1;
	} else if ( dbgMode == 7 ) {									// R3a: which pixels the gather boosted this frame (white)
		srcImg = r->GetRenderTargetImage4( rhiReStirDIRT );
		viewMode = 4;
	} else if ( dbgMode == 8 ) {									// E2 v3: the chosen light ROW per pixel as a colour (black = none)
		srcImg = r->GetRenderTargetImage4( rhiReStirDIRT );
		viewMode = 5;
	} else {
		srcImg = ( dbgMode >= 2 && denoised ) ? r->GetRtgiOutputImage() : r->GetRenderTargetImage( rhiReStirDIRT );
	}
	if ( srcImg == 0 ) {
		return;
	}
	rhi::ShaderHandle prog = r->LoadShader( "restir_di_debug" );
	if ( !prog ) {
		return;
	}
	const int w = viewDef->viewport.x2 - viewDef->viewport.x1 + 1;
	const int h = viewDef->viewport.y2 - viewDef->viewport.y1 + 1;
	const int uploadW = globalImages->currentDepthImage->uploadWidth;
	const int uploadH = globalImages->currentDepthImage->uploadHeight;

	rhi::RenderParams parms;
	memset( &parms, 0, sizeof( parms ) );
	RB_RHI_IdentityMvp( parms.mvpMatrix );
	// Upscale the (possibly reduced-res) DI buffer to the full view. Bilateral only when actually upscaling +
	// enabled + the normal G-buffer is available for the weights; else plain bilinear (the sampler).
	const bool diReduced = ( rhiReStirDIW < w || rhiReStirDIH < h );
	const bool diBilateral = diReduced && r_rtReStirDIBilateralUpscale.GetBool()
		&& rhiNormalReadyThisView && rhiNormalResultRT != 0 && uploadW > 0;
	parms.localParam0[0] = ( diBilateral && viewMode == 0 ) ? 1.0f : 0.0f;	// the overlays are plain blits
	parms.localParam0[1] = 32.0f;									// depth sensitivity (bigger = sharper depth cut)
	parms.localParam0[2] = 8.0f;									// normal power
	parms.localParam0[3] = (float)viewMode;							// R0: 0 DI radiance / 1 validation passthrough / 2 history ramp
	parms.localParam1[0] = (float)Max( 1, rhiReStirDIHistFrames );	// history ramp denominator
	// R2: the source is linear when the gather is shown raw, or ReLAX's non-SH denoised output; YCoCg (SH0) otherwise
	parms.localParam1[1] = ( dbgMode < 2 || !rhiReStirDIShThisView ) ? 1.0f : 0.0f;
	parms.screenCorrection[0] = ( rhiReStirDIW > 0 ) ? 1.0f / rhiReStirDIW : 1.0f;	// 1/(rw,rh) = reduced-res DI texel (uv)
	parms.screenCorrection[1] = ( rhiReStirDIH > 0 ) ? 1.0f / rhiReStirDIH : 1.0f;
	if ( uploadW > 0 && uploadH > 0 ) {
		parms.depthTexRecip[0] = (float)w / uploadW;				// view uv -> depth tc (POT depth image)
		parms.depthTexRecip[1] = (float)h / uploadH;
	}
	rhi::FillDepthParms( parms, backEnd.viewDef ? backEnd.viewDef->projectionMatrix : NULL );

	RB_RHI_SetViewViewportScissor( r, viewDef, w, h );

	// depth (unit 1) + normal (unit 2) are needed on EVERY path (the shader's sky + weapon-mask early-outs),
	// not only for the bilateral weights. The DI pass gated on the depth + normal prepass, so both are valid here.
	RB_RHI_BindUnit( 1, globalImages->currentDepthImage );
	RB_RHI_BindRTUnit( r, 2, rhiNormalResultRT );					// full-res normal (a = weapon mask)
	// r_rtReStirDIGiSeparate: views 1 / 2 add the bounce (raw copy / its own denoise), so they still show direct + bounce
	rhi::ImageHandle giDbg = 0;
	if ( viewMode == 0 && rhiReStirDIGiSepThisView && rhiReStirDIGiRT != 0 ) {
		const bool giDen = dbgMode >= 2 && denoised && rhiReStirDIGiDenoisedThisView && r->GetRtgiBounceImage() != 0;
		giDbg = giDen ? r->GetRtgiBounceImage() : r->GetRenderTargetImage( rhiReStirDIGiRT );
		parms.localParam1[2] = ( giDbg == 0 ) ? 0.0f : ( giDen ? 1.0f : 2.0f );
	}
	if ( giDbg != 0 ) { RB_RHI_BindRTImage( r, 9, giDbg ); } else { RB_RHI_BindUnit( 9, globalImages->blackImage ); }
	RB_RHI_DrawFullscreen( r, prog, parms, srcImg );	// u_src = DI radiance (weapon reads as no-DI, like rtgi_debug)
	RB_RHI_ForgetTexBinds();
	// r_rtReStirDIFlashDirect: the weapon lights' direct term as irradiance (the overlay's units) over views 1 / 2, so the
	// flashlight shows in the DI views as it lights the scene under the apply
	if ( viewMode == 0 && rhiFlashDirectReadyThisView ) {
		RB_RHI_ReStirDIFlashDirectDraw( r, viewDef, false, 0, 0 );
		RB_RHI_ForgetTexBinds();
	}
}

/*
===================
RB_RHI_SSAODebugOverlay

r_ssaoDebug visualization: blit the finished AO buffer over the scene (1 = AO scalar,
2 = bent normal). Called at the end of the 3D view, after the scene is drawn, so it
isn't overwritten by the light passes. No-op unless SSAO and the debug cvar are on.
===================
*/
void RB_RHI_SSAODebugOverlay( rhi::RHI *r, const viewDef_t *viewDef ) {
	const int mode = r_ssaoDebug.GetInteger();
	if ( mode <= 0 || !r_ssao.GetBool() || !R_BackendSupportsEnhancements() ) {
		return;
	}
	// Modes 1/2 show the AO result; mode 3 the raw normal G-buffer. When no AO producer ran this
	// view, rhiSsaoResultRT still points at a buffer from an earlier frame (its handle is never
	// cleared), so blitting it shows a stale, frozen image. That happens whenever RTGI is on:
	// it supersedes screen-space AO, so RB_RHI_SSAOPass (GTAO) and RB_RHI_RtaoPass both stand down
	// and rhiSsaoAppliedThisView stays false. Gate modes 1/2 on that flag so the AO channel shows
	// nothing rather than a stale frame (use r_rtgiDebug to inspect the GI). Mode 3 is unaffected —
	// the normal prepass still runs under RTGI (it feeds the GI receiver albedo).
	if ( mode < 3 && !rhiSsaoAppliedThisView ) {
		return;
	}
	rhi::RenderTargetHandle srcRT = ( mode >= 3 ) ? rhiNormalResultRT : rhiSsaoResultRT;
	if ( !srcRT || r->GetRenderTargetImage( srcRT ) == 0 ) {
		return;
	}
	rhi::ShaderHandle prog = r->LoadShader( "ssao_debug" );
	if ( !prog ) {
		return;
	}

	const int w = viewDef->viewport.x2 - viewDef->viewport.x1 + 1;
	const int h = viewDef->viewport.y2 - viewDef->viewport.y1 + 1;

	rhi::RenderParams parms;
	memset( &parms, 0, sizeof( parms ) );
	RB_RHI_IdentityMvp( parms.mvpMatrix );
	parms.localParam0[0] = (float)mode;		// 1 = AO, 2 = bent normal, 3 = normal G-buffer

	RB_RHI_SetViewViewportScissor( r, viewDef, w, h );

	RB_RHI_DrawFullscreen( r, prog, parms, r->GetRenderTargetImage( srcRT ) );

	// direct bind above; forget the tmu cache so later 2D/GUI binds re-issue
	RB_RHI_ForgetTexBinds();
}

/*
===================
RB_RHI_PbrDebugOverlay

r_pbrDebugView: show the material attachment the normal prepass wrote (forced on while the view
is up) over the finished primary view: 1 = AO, 2 = roughness, 3 = metalness, 4 = all three as an
ORM texture. Sidecar values where a material has one (gbuffer.frag), the PBR table's elsewhere.
===================
*/
void RB_RHI_PbrDebugOverlay( rhi::RHI *r, const viewDef_t *viewDef ) {
	const int mode = idMath::ClampInt( 0, 4, r_pbrDebugView.GetInteger() );
	if ( mode == 0 || !R_BackendSupportsEnhancements() || viewDef->isSubview ) {
		return;
	}
	if ( !rhiNormalReadyThisView || !rhiNormalMrtThisView || rhiNormalResultRT == 0 ) {
		return;
	}
	const rhi::ImageHandle matImg = r->GetRenderTargetImage2( rhiNormalResultRT );
	rhi::ShaderHandle prog = r->LoadShader( "ssao_debug" );
	if ( !matImg || !prog ) {
		return;
	}
	const int w = viewDef->viewport.x2 - viewDef->viewport.x1 + 1;
	const int h = viewDef->viewport.y2 - viewDef->viewport.y1 + 1;

	rhi::RenderParams parms;
	memset( &parms, 0, sizeof( parms ) );
	RB_RHI_IdentityMvp( parms.mvpMatrix );
	parms.localParam0[0] = (float)( 5 + mode );	// ssao_debug.frag: 6 AO, 7 roughness, 8 metalness, 9 ORM

	RB_RHI_SetViewViewportScissor( r, viewDef, w, h );
	RB_RHI_DrawFullscreen( r, prog, parms, matImg );
	RB_RHI_ForgetTexBinds();
}

/*
===================
RB_RHI_DepthOfField

DUDE weapon-reload depth-of-field (r_dof). As the weapon reloads the game eases
r_weaponReloadFocus 0->1->0 (idPlayerView::RenderPlayerView); this pass keeps the
near, depth-hacked weapon sharp and blurs the world beyond it, scaled by that
envelope. A single-pass depth-gated disc blur (depthoffield.frag) over the
captured scene, drawn onto the live target at the end of the fullscreen 3D view
(weapon included) before the tonemap/HUD, so it works on both RHI backends and in
the HDR float path. Zero cost unless a reload is in progress (focus 0 early-outs).
===================
*/
void RB_RHI_DepthOfField( rhi::RHI *r, const viewDef_t *viewDef ) {
	if ( !r_dof.GetBool() || !R_BackendSupportsEnhancements() ) {
		return;
	}
	const float focus = idMath::ClampFloat( 0.0f, 1.0f, r_weaponReloadFocus.GetFloat() );
	if ( focus <= 0.0f ) {
		return;		// not reloading -> nothing to blur
	}
	const bool fullscreenView = viewDef->isWindowView;	// the primary scene view (set by RenderScene)
	if ( !viewDef->viewEntitys || viewDef->isSubview || !fullscreenView ) {
		return;		// primary world view only (not mirrors / GUI renderDefs)
	}

	rhi::ShaderHandle prog = r->LoadShader( "depthoffield" );
	if ( !prog ) {
		return;
	}

	const int w = viewDef->viewport.x2 - viewDef->viewport.x1 + 1;
	const int h = viewDef->viewport.y2 - viewDef->viewport.y1 + 1;

	// snapshot the finished scene colour and the sealed scene depth. The weapon
	// view model was drawn into both with the depth hack, so it sits in the near
	// depth band (reads as sharp) while the world beyond blurs.
	globalImages->currentRenderImage->CopyFramebuffer( viewDef->viewport.x1, viewDef->viewport.y1, w, h, true );
	globalImages->currentDepthImage->CopyDepthbuffer( viewDef->viewport.x1, viewDef->viewport.y1, w, h, true );

	const int colPotW = globalImages->currentRenderImage->uploadWidth  > 0 ? globalImages->currentRenderImage->uploadWidth  : w;
	const int colPotH = globalImages->currentRenderImage->uploadHeight > 0 ? globalImages->currentRenderImage->uploadHeight : h;
	const int depPotW = globalImages->currentDepthImage->uploadWidth   > 0 ? globalImages->currentDepthImage->uploadWidth   : w;
	const int depPotH = globalImages->currentDepthImage->uploadHeight  > 0 ? globalImages->currentDepthImage->uploadHeight  : h;

	rhi::RenderParams parms;
	memset( &parms, 0, sizeof( parms ) );
	RB_RHI_IdentityMvp( parms.mvpMatrix );
	parms.screenCorrection[0] = (float)w / colPotW;			// viewport uv -> _currentRender
	parms.screenCorrection[1] = (float)h / colPotH;
	parms.localParam0[0] = focus;
	parms.localParam0[1] = idMath::ClampFloat( 0.0f, 64.0f, r_dofBlurRadius.GetFloat() );
	parms.localParam0[2] = r_dofFocusStart.GetFloat();
	parms.localParam0[3] = r_dofFocusEnd.GetFloat();
	parms.localParam1[0] = (float)w / depPotW;				// viewport uv -> _currentDepth
	parms.localParam1[1] = (float)h / depPotH;
	parms.localParam1[2] = 1.0f / (float)w;					// pixel -> uv step for the blur disc
	parms.localParam1[3] = 1.0f / (float)h;
	// Vulkan stores the DEPTH capture top-down (native) while the colour capture reads
	// upright under the same fullscreen-quad uv, so with one uv the depth is V-flipped
	// relative to the colour (the weapon reads far, the far world reads near). Flip ONLY
	// the depth sample's V on Vulkan; GL shares the framebuffer orientation for both, so
	// 0 there. (The colour capture stays unflipped — it already displays upright.)
	parms.windowCoord[0] = ( rhi::GetActiveBackendType() == rhi::BT_VULKAN ) ? 1.0f : 0.0f;

	RB_RHI_SetViewViewportScissor( r, viewDef, w, h );

	RB_RHI_BindUnit( 0, globalImages->currentRenderImage );
	RB_RHI_BindUnit( 1, globalImages->currentDepthImage );
	RB_RHI_DrawFullscreen( r, prog, parms, globalImages->currentRenderImage->rhiHandle );

	// direct binds above; forget the tmu cache so later 2D/GUI binds re-issue
	RB_RHI_ForgetTexBinds();
}

/*
===================
RB_RHI_PreyGlowBegin / RB_RHI_PreyGlowEnd

DUDE: Prey's glow overlay, retail's RB_STD_GlowOverlay: the view's glowStage stages are drawn a
second time, alone, over black (the stages keep their place in the scene too), and that picture,
shrunk to 256x256 and blurred once per axis, is added to the scene at r_glowStrength - the yellow
halo of the rifle scope's glowing monsters, lights and wounds. Retail renders the glow view into a
256x256 corner of the back buffer; here it is drawn at the view's size, against the scene's own
depth (its stages test EQUAL, as retail's do after its depth fill), and box-filtered down.

Begin captures the finished scene (end of the forward stage: fog and the post-process surfaces are
in, the HUD is not) and fills the view with black; RB_RHI_PreyGlowOverlay (RhiBackend.cpp) then
draws the glow stages; End captures them, puts the scene back and adds the blurred glow. Both
backends; in an HDR frame the captures are float, and the glow itself is clamped to 1 at each step,
as retail's 8-bit buffers clamped it.
===================
*/

static bool RB_RHI_EnsurePreyGlowTargets( rhi::RHI *r ) {
	if ( rhiPreyGlowRT[0] && r->GetRenderTargetImage( rhiPreyGlowRT[0] ) == 0 ) {	// lost context (vid_restart)
		rhiPreyGlowRT[0] = rhiPreyGlowRT[1] = 0;
	}
	for ( int i = 0; i < 2; i++ ) {
		if ( rhiPreyGlowRT[i] == 0 ) {
			rhiPreyGlowRT[i] = r->CreateRenderTarget( rhi::IF_RGBA8, PREY_GLOW_SIZE, PREY_GLOW_SIZE );
		}
		if ( rhiPreyGlowRT[i] == 0 ) {
			return false;
		}
	}
	return true;
}

// the capture's NPOT correction (viewport uv -> the POT image), as RB_RHI_DepthOfField computes it
static void RB_RHI_PreyGlowCaptureCorrection( const idImage *img, int w, int h, rhi::RenderParams &parms ) {
	parms.screenCorrection[0] = (float)w / ( img->uploadWidth  > 0 ? img->uploadWidth  : w );
	parms.screenCorrection[1] = (float)h / ( img->uploadHeight > 0 ? img->uploadHeight : h );
}

bool RB_RHI_PreyGlowBegin( rhi::RHI *r, const viewDef_t *viewDef ) {
	if ( !RB_RHI_EnsurePreyGlowTargets( r ) ) {
		return false;
	}
	rhi::ShaderHandle prog = r->LoadShader( "preyglow" );
	if ( !prog ) {
		return false;
	}
	const int w = viewDef->viewport.x2 - viewDef->viewport.x1 + 1;
	const int h = viewDef->viewport.y2 - viewDef->viewport.y1 + 1;
	globalImages->preyGlowSceneImage->CopyFramebuffer( viewDef->viewport.x1, viewDef->viewport.y1, w, h, true );

	rhi::RenderParams parms;
	memset( &parms, 0, sizeof( parms ) );
	RB_RHI_IdentityMvp( parms.mvpMatrix );
	parms.localParam0[0] = 0.0f;			// fill
	RB_RHI_SetViewViewportScissor( r, viewDef, w, h );
	RB_RHI_BindUnit( 0, globalImages->preyGlowSceneImage );		// unused by the fill; keeps unit 0 valid
	RB_RHI_DrawFullscreen( r, prog, parms, globalImages->preyGlowSceneImage->rhiHandle );
	RB_RHI_ForgetTexBinds();
	return true;
}

void RB_RHI_PreyGlowEnd( rhi::RHI *r, const viewDef_t *viewDef ) {
	rhi::ShaderHandle prog = r->LoadShader( "preyglow" );
	if ( !prog ) {
		return;
	}
	const int w = viewDef->viewport.x2 - viewDef->viewport.x1 + 1;
	const int h = viewDef->viewport.y2 - viewDef->viewport.y1 + 1;
	idImage *sceneImg = globalImages->preyGlowSceneImage;
	idImage *glowImg = globalImages->preyGlowImage;

	// the glow-only view, then the scene back over it
	glowImg->CopyFramebuffer( viewDef->viewport.x1, viewDef->viewport.y1, w, h, true );

	rhi::RenderParams parms;
	memset( &parms, 0, sizeof( parms ) );
	RB_RHI_IdentityMvp( parms.mvpMatrix );
	parms.localParam0[0] = 1.0f;			// copy
	RB_RHI_PreyGlowCaptureCorrection( sceneImg, w, h, parms );
	RB_RHI_SetViewViewportScissor( r, viewDef, w, h );
	RB_RHI_BindUnit( 0, sceneImg );
	RB_RHI_DrawFullscreen( r, prog, parms, sceneImg->rhiHandle );
	RB_RHI_ForgetTexBinds();

	// reduce: the glow view -> 256x256
	memset( &parms, 0, sizeof( parms ) );
	RB_RHI_IdentityMvp( parms.mvpMatrix );
	parms.localParam0[0] = 2.0f;
	parms.localParam1[0] = (float)w / PREY_GLOW_SIZE;
	parms.localParam1[1] = (float)h / PREY_GLOW_SIZE;
	parms.windowCoord[0] = 1.0f / w;
	parms.windowCoord[1] = 1.0f / h;
	RB_RHI_PreyGlowCaptureCorrection( glowImg, w, h, parms );
	r->BeginTargetPass( rhiPreyGlowRT[0], NULL );
	RB_RHI_BindUnit( 0, glowImg );
	RB_RHI_DrawFullscreen( r, prog, parms, glowImg->rhiHandle );
	r->EndPass();
	RB_RHI_ForgetTexBinds();

	// blur: across [0] -> [1], then down [1] -> [0]
	const int steps = idMath::ClampInt( 0, 256, r_glowSteps.GetInteger() );
	for ( int pass = 0; pass < 2; pass++ ) {
		memset( &parms, 0, sizeof( parms ) );
		RB_RHI_IdentityMvp( parms.mvpMatrix );
		parms.localParam0[0] = 3.0f;
		parms.localParam0[1] = (float)steps;
		parms.localParam0[2] = idMath::ClampFloat( 0.0f, 4.0f, r_glowAlpha.GetFloat() );
		parms.localParam0[3] = idMath::ClampFloat( 0.0f, 4.0f, r_glowAlphaChange.GetFloat() );
		parms.localParam1[0] = pass == 0 ? 1.0f / PREY_GLOW_SIZE : 0.0f;
		parms.localParam1[1] = pass == 0 ? 0.0f : 1.0f / PREY_GLOW_SIZE;
		r->BeginTargetPass( rhiPreyGlowRT[1 - pass], NULL );
		RB_RHI_DrawFullscreen( r, prog, parms, r->GetRenderTargetImage( rhiPreyGlowRT[pass] ) );
		r->EndPass();
	}

	// add it to the scene
	memset( &parms, 0, sizeof( parms ) );
	RB_RHI_IdentityMvp( parms.mvpMatrix );
	parms.localParam0[0] = 4.0f;
	parms.localParam1[2] = idMath::ClampFloat( 0.0f, 4.0f, r_glowStrength.GetFloat() );
	RB_RHI_SetViewViewportScissor( r, viewDef, w, h );
	RB_RHI_DrawFullscreen( r, prog, parms, r->GetRenderTargetImage( rhiPreyGlowRT[0] ),
	                       GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE );
	RB_RHI_ForgetTexBinds();
}

/*
===================
RB_RHI_CaptureSceneForPost

The snapshot a scene-only post pass (chromatic aberration, motion blur) reads while it draws back
over the one live scene target: _currentRender at the view rect, or - sub-native FSR2, `composite`
- the passes' own exact-size capture of the display-size composite. The composite is display-size
while _currentRender was just captured at the (smaller) render size by DoF / haze / smoke this
same frame, so sharing it would reallocate the capture image on every frame; the upscaled passes
keep their own snapshot, forgotten with the world targets on vid_restart (the backend frees the
image). potW/potH = the capture's allocated size (the NPOT correction). The _currentRender handle
may be 0 on GL3 (the caller binds the idImage there); false = no composite capture.
===================
*/
static bool RB_RHI_CaptureSceneForPost( rhi::RHI *r, const idScreenRect &vp, bool composite,
                                        rhi::ImageHandle &srcImg, int &potW, int &potH ) {
	const int w = vp.x2 - vp.x1 + 1;
	const int h = vp.y2 - vp.y1 + 1;
	potW = w;
	potH = h;
	if ( composite ) {
		if ( rhiChromaCompositeCap != 0 && ( rhiChromaCapW != w || rhiChromaCapH != h ) ) {
			r->RetireImage( rhiChromaCompositeCap );
			rhiChromaCompositeCap = 0;
		}
		if ( rhiChromaCompositeCap == 0 ) {
			rhiChromaCompositeCap = r->CreateCaptureImage( w, h, false, true );
			rhiChromaCapW = w;
			rhiChromaCapH = h;
		}
		if ( rhiChromaCompositeCap == 0 ) {
			return false;
		}
		r->CopyFramebufferToImage( rhiChromaCompositeCap, 0, 0, vp.x1, vp.y1, w, h, false );
		srcImg = rhiChromaCompositeCap;
		return true;
	}
	globalImages->currentRenderImage->CopyFramebuffer( vp.x1, vp.y1, w, h, true );
	potW = globalImages->currentRenderImage->uploadWidth  > 0 ? globalImages->currentRenderImage->uploadWidth  : w;
	potH = globalImages->currentRenderImage->uploadHeight > 0 ? globalImages->currentRenderImage->uploadHeight : h;
	srcImg = globalImages->currentRenderImage->rhiHandle;
	return true;
}

/*
===================
RB_RHI_ChromaticAberration

DUDE chromatic aberration (r_postChromaticAberration) as a SCENE-ONLY pass at the
end of the fullscreen 3D view — the same spot, and the same copy-the-scene-then-
draw-it-back mechanic, as RB_RHI_DepthOfField above.

Split out of the swap-time resolve so the radial RGB fringe only touches the
rendered world. On Vulkan (always) and GL3 + r_hdr the scene lives in an offscreen
buffer and the HUD / console / FPS counter composite into it AFTER this point; the
resolve then tonemaps + grains scene and HUD together, so chroma folded into the
resolve was splitting the HUD text and the FPS counter too. Running it here, before
those 2D views land, keeps them clean. (Film grain stays full-frame in the resolve —
that's the conventional look and it doesn't fringe.)

Reuses postprocess.frag with grain forced to 0 (chroma-only); strength 0 collapses
the three taps to one fetch, so it's a passthrough. In an HDR frame the scene capture
is RGBA16F, so the split samples the un-banded float scene — the very reason chroma
was folded into the resolve originally. GL3 without r_hdr keeps using RB_RHI_PostProcess
(grain + chroma together), which already runs before the HUD; the caller gates this
pass to the resolve-folded frames so the two never double up.
===================
*/
// DUDE sub-native FSR2: `rectOverride` is the display-size composite's rect once the frame target
// has switched to it after the upscale -- the pass then covers the whole upscaled image instead
// of the view's (smaller, render-size) viewport. NULL = the viewport, as before.
void RB_RHI_ChromaticAberration( rhi::RHI *r, const viewDef_t *viewDef, const idScreenRect *rectOverride ) {
	const float chroma = r_postChromaticAberration.GetFloat();
	if ( chroma <= 0.0f || !R_BackendSupportsEnhancements() ) {
		return;
	}
	const bool fullscreenView = viewDef->isWindowView;	// the primary scene view (set by RenderScene)
	if ( !viewDef->viewEntitys || viewDef->isSubview || !fullscreenView ) {
		return;		// primary world view only (not mirrors / GUI renderDefs)
	}

	rhi::ShaderHandle prog = r->LoadShader( "postprocess" );
	if ( !prog ) {
		return;
	}

	const idScreenRect vp = rectOverride ? *rectOverride : viewDef->viewport;
	const int w = vp.x2 - vp.x1 + 1;
	const int h = vp.y2 - vp.y1 + 1;

	// snapshot the finished scene colour (world + weapon, after DoF / FSR / the bloom
	// measurement) so the pass reads-and-writes the one live scene target
	rhi::ImageHandle srcImg = 0;
	int potW = w, potH = h;
	if ( !RB_RHI_CaptureSceneForPost( r, vp, rectOverride != NULL, srcImg, potW, potH ) ) {
		return;
	}

	rhi::RenderParams parms;
	memset( &parms, 0, sizeof( parms ) );
	RB_RHI_IdentityMvp( parms.mvpMatrix );
	parms.screenCorrection[0] = (float)w / potW;		// viewport uv -> _currentRender (NPOT)
	parms.screenCorrection[1] = (float)h / potH;
	parms.windowCoord[2] = 0.5f;						// aberration center in uv
	parms.windowCoord[3] = 0.5f;
	parms.localParam0[0] = 0.0f;						// grain OFF here (the resolve grains the whole frame)
	parms.localParam0[2] = chroma;						// chromatic aberration strength

	r->SetViewport( tr.viewportOffset[0] + vp.x1,
	                tr.viewportOffset[1] + vp.y1, w, h );
	r->SetScissor( tr.viewportOffset[0] + vp.x1,
	               tr.viewportOffset[1] + vp.y1, w, h );
	backEnd.currentScissor = viewDef->scissor;

	if ( !rectOverride ) {
		RB_RHI_BindUnit( 0, globalImages->currentRenderImage );
	}
	RB_RHI_DrawFullscreen( r, prog, parms, srcImg );

	// direct binds above; forget the tmu cache so later 2D/GUI binds re-issue
	RB_RHI_ForgetTexBinds();
}

// ---- HDR eye adaptation / auto-exposure (Phase B1, docs/hdr-pipeline.md) ----
extern idCVar r_hdrEyeAdaptation;
extern idCVar r_hdrAdaptSpeed;
extern idCVar r_hdrExposure;
extern idCVar r_hdrAdaptBrighten;
extern idCVar r_hdrAdaptDarken;
extern idCVar r_hdrAdaptKey;
extern idCVar r_hdrAdaptCenter;
extern idCVar r_hdrTonemap;
extern idCVar r_hdrAdaptWhitePoint;
extern idCVar r_hdrDudeKnee;

// Single-level luma reduction targets (64 -> 8 -> 1), each 8x8-averaging into the next. Deliberately
// NOT a mip-render chain (BeginTargetMipPass): that path has no write->read barrier between levels and
// faulted the GPU (device-loss, black screen) when driven every frame. These go through the ordinary
// BeginTargetPass path the resolve / SSAO-temporal / DoF use, which is properly synchronized.
static rhi::RenderTargetHandle rhiLumaA = 0;				// 64x64 RGBA16F, .r = log-luma of the centre-cropped scene
static rhi::RenderTargetHandle rhiLumaB = 0;				// 8x8 RGBA16F, .r = 8x8 average of A
static rhi::RenderTargetHandle rhiLumaC = 0;				// 1x1 RGBA16F, .r = 8x8 average of B = geometric-mean log-luma
static rhi::RenderTargetHandle rhiExposureRT[2] = { 0, 0 };	// 1x1 RGBA16F adapted-exposure ping-pong (.r)
static bool rhiExposureValid = false;						// the read slot holds a usable previous exposure
static int rhiExposureIdx = 0;								// write slot
static int rhiExposureLastTick = -100000;					// Sys_Milliseconds() of the last update

// Ensure the luma reduction targets + the 1x1 exposure ping-pong exist; invalidate on lost context.
static bool RB_RHI_EnsureEyeAdaptTargets( rhi::RHI *r ) {
	if ( rhiLumaA && r->GetRenderTargetImage( rhiLumaA ) == 0 ) {
		rhiLumaA = rhiLumaB = rhiLumaC = 0;				// lost context (vid_restart)
	}
	if ( !rhiLumaA || !rhiLumaB || !rhiLumaC ) {
		if ( rhiLumaA ) { r->DestroyRenderTarget( rhiLumaA ); rhiLumaA = 0; }
		if ( rhiLumaB ) { r->DestroyRenderTarget( rhiLumaB ); rhiLumaB = 0; }
		if ( rhiLumaC ) { r->DestroyRenderTarget( rhiLumaC ); rhiLumaC = 0; }
		rhiLumaA = r->CreateRenderTarget( rhi::IF_RGBA16F, 64, 64 );
		rhiLumaB = r->CreateRenderTarget( rhi::IF_RGBA16F, 8, 8 );
		rhiLumaC = r->CreateRenderTarget( rhi::IF_RGBA16F, 1, 1 );
		if ( !rhiLumaA || !rhiLumaB || !rhiLumaC ) {
			if ( rhiLumaA ) { r->DestroyRenderTarget( rhiLumaA ); rhiLumaA = 0; }
			if ( rhiLumaB ) { r->DestroyRenderTarget( rhiLumaB ); rhiLumaB = 0; }
			if ( rhiLumaC ) { r->DestroyRenderTarget( rhiLumaC ); rhiLumaC = 0; }
			return false;
		}
	}
	if ( rhiExposureRT[0] && r->GetRenderTargetImage( rhiExposureRT[0] ) == 0 ) {
		rhiExposureRT[0] = rhiExposureRT[1] = 0;
		rhiExposureValid = false;
	}
	if ( !rhiExposureRT[0] || !rhiExposureRT[1] ) {
		for ( int i = 0; i < 2; ++i ) {
			if ( rhiExposureRT[i] ) { r->DestroyRenderTarget( rhiExposureRT[i] ); rhiExposureRT[i] = 0; }
		}
		// RGBA16F (not R16F): GL3 CreateRenderTarget has no single-channel colour target; 1x1 so size is trivial.
		rhiExposureRT[0] = r->CreateRenderTarget( rhi::IF_RGBA16F, 1, 1 );
		rhiExposureRT[1] = r->CreateRenderTarget( rhi::IF_RGBA16F, 1, 1 );
		rhiExposureValid = false;								// nothing to ease from until one frame lands
		if ( !rhiExposureRT[0] || !rhiExposureRT[1] ) {
			for ( int i = 0; i < 2; ++i ) {
				if ( rhiExposureRT[i] ) { r->DestroyRenderTarget( rhiExposureRT[i] ); rhiExposureRT[i] = 0; }
			}
			return false;
		}
		// clear both slots so the first prev-exposure read is defined on Vulkan (an unwritten
		// colour target's layout is UNDEFINED and would trip validation), like the berserk trail.
		rhi::ClearArgs clear;
		memset( &clear, 0, sizeof( clear ) );
		clear.color = true;
		r->BeginTargetPass( rhiExposureRT[0], &clear ); r->EndPass();
		r->BeginTargetPass( rhiExposureRT[1], &clear ); r->EndPass();
		rhiExposureIdx = 0;
		rhiExposureLastTick = -100000;
	}
	return true;
}

// DUDE: u_localParam1 of hdrluma / bloomthreshold - the part of the measured image the scene
// fills, offset.xy + scale.zw in texture space; the whole image unless the caller passes the rect
// of a world view rendered into a crop (RB_RHI_HdrMeterCropView)
static void RB_RHI_SetSceneUvRect( rhi::RenderParams &p, const float *uvRect ) {
	if ( uvRect != NULL ) {
		p.localParam1[0] = uvRect[0];
		p.localParam1[1] = uvRect[1];
		p.localParam1[2] = uvRect[2];
		p.localParam1[3] = uvRect[3];
	} else {
		p.localParam1[0] = p.localParam1[1] = 0.0f;
		p.localParam1[2] = p.localParam1[3] = 1.0f;
	}
}

/*
===================
RB_RHI_EyeAdaptExposure

HDR eye adaptation (Phase B1). Reduce the finished HDR scene to a 1x1 geometric-mean
luminance (log-luma mip chain), then ease a per-frame adapted exposure toward the
mid-gray target into a 1x1 ping-pong (the temporal lag is the eye-adapt feel), and
return that 1x1 exposure image for the resolve to sample. Returns 0 (static exposure)
when adaptation is off, no tonemap curve is active, or the targets can't be built.
Mirrors the FXAA pattern (BeginTargetPass reading rhiHdrRT), so it is safe at resolve
time; measured before the resolve's own SetFrameTarget(0).
===================
*/
rhi::ImageHandle RB_RHI_EyeAdaptExposure( rhi::RHI *r, rhi::ImageHandle sceneImg, const float *uvRect ) {
	if ( !R_HdrEyeAdaptationWanted() || r_hdrTonemap.GetInteger() < 1 || sceneImg == 0 ) {
		return 0;
	}
	// Cinematics never adapt: the director lit and graded each shot, and an auto-exposure that
	// re-meters on every camera cut pumps the brightness across the edit. The cvar is NOT touched -
	// the pass just stands down (static exposure, as if it were off) while a cinematic camera is
	// the main view, and picks up again by itself when gameplay returns; the adapted exposure it
	// had reached is still in its history, so it resumes from there.
	if ( RB_RHI_CinematicView() ) {
		return 0;
	}
	if ( !R_BackendSupportsEnhancements() || !RB_RHI_EnsureEyeAdaptTargets( r ) ) {
		return 0;
	}
	rhi::ShaderHandle lumaProg = r->LoadShader( "hdrluma" );
	rhi::ShaderHandle downProg = r->LoadShader( "hdrlumadown" );
	rhi::ShaderHandle expProg  = r->LoadShader( "hdrexpose" );
	if ( !lumaProg || !downProg || !expProg ) {
		return 0;
	}
	// 1. luminance reduction: scene -> A (64x64 log-luma, centre-cropped) -> B (8x8) -> C (1x1),
	// each an 8x8 box-average, through the ordinary BeginTargetPass path — target->target reads are
	// properly synchronized there, unlike the barrier-less mip-render chain (which faulted the GPU
	// when driven every frame). C.r ends as the geometric-mean log-luma.
	rhi::RenderParams p;
	memset( &p, 0, sizeof( p ) );
	RB_RHI_IdentityMvp( p.mvpMatrix );
	p.localParam0[0] = idMath::ClampFloat( 0.05f, 1.0f, r_hdrAdaptCenter.GetFloat() );	// central metering crop (hdrluma)
	RB_RHI_SetSceneUvRect( p, uvRect );									// the image part the scene fills (hdrluma)

	r->BeginTargetPass( rhiLumaA, NULL );					// scene -> 64x64 log-luma
	RB_RHI_DrawFullscreen( r, lumaProg, p, sceneImg );
	r->EndPass();

	r->BeginTargetPass( rhiLumaB, NULL );					// 64 -> 8 (each texel = 8x8 average)
	RB_RHI_DrawFullscreen( r, downProg, p, r->GetRenderTargetImage( rhiLumaA ) );
	r->EndPass();

	r->BeginTargetPass( rhiLumaC, NULL );					// 8 -> 1 (8x8 average = geometric mean)
	RB_RHI_DrawFullscreen( r, downProg, p, r->GetRenderTargetImage( rhiLumaB ) );
	r->EndPass();

	// 2. temporal adaptation into the 1x1 exposure ping-pong
	int timeMs = Sys_Milliseconds();
	int dt = timeMs - rhiExposureLastTick;
	if ( dt > 1000 || dt < 0 ) { rhiExposureValid = false; dt = 16; }	// paused / first frame -> snap
	if ( dt < 1 ) { dt = 1; }
	rhiExposureLastTick = timeMs;
	float speed = r_hdrAdaptSpeed.GetFloat();
	if ( speed < 0.01f ) { speed = 0.01f; }
	const float tau = 1.0f / speed;										// time constant, seconds
	const float dtSec = (float)dt * 0.001f;
	const float alpha = 1.0f - idMath::Pow( 2.71828183f, -dtSec / tau );

	const int writeIdx = rhiExposureIdx;
	const int readIdx  = 1 - writeIdx;

	rhi::RenderParams ep;
	memset( &ep, 0, sizeof( ep ) );
	RB_RHI_IdentityMvp( ep.mvpMatrix );
	ep.localParam0[0] = r_hdrExposure.GetFloat();						// neutral "mid" exposure
	ep.localParam0[1] = r_hdrAdaptBrighten.GetFloat();					// added as the scene darkens
	ep.localParam0[2] = r_hdrAdaptDarken.GetFloat();					// removed as the scene brightens
	ep.localParam0[3] = alpha;
	ep.localParam1[0] = rhiExposureValid ? 1.0f : 0.0f;					// ease from prev, else snap
	ep.localParam1[1] = 0.0f;											// luma source is a single-level 1x1 target (lod 0)
	ep.localParam1[2] = r_hdrAdaptKey.GetFloat();						// key: scene luminance mapping to r_hdrExposure
	ep.localParam1[3] = r_hdrAdaptWhitePoint.GetFloat();				// DUDE adaptive white-point strength (0 = off)
	ep.color[0]       = r_hdrDudeKnee.GetFloat();						// knee, for the static-equivalent white point W0

	rhi::ImageHandle lumaAvg = r->GetRenderTargetImage( rhiLumaC );		// the 1x1 average

	r->BeginTargetPass( rhiExposureRT[writeIdx], NULL );
	RB_RHI_BindRTUnit( r, 1, rhiExposureRT[readIdx] );					// previous exposure on unit 1
	RB_RHI_DrawFullscreen( r, expProg, ep, lumaAvg );					// luma 1x1 on unit 0
	r->EndPass();

	rhiExposureIdx  = readIdx;											// next frame writes the other slot
	rhiExposureValid = true;
	RB_RHI_ForgetTexBinds();

	return r->GetRenderTargetImage( rhiExposureRT[writeIdx] );			// fresh exposure for the resolve
}

/*
===================
RB_RHI_EyeAdaptHeld

DUDE: a frame whose world view went into a crop that could not be metered keeps the exposure the
eye had reached (no re-metering, no snap to the static r_hdrExposure); the clock moves on, so the
next measurement eases from it instead of snapping as after a pause. 0 when adaptation would not
run for this frame either, or nothing was measured yet.
===================
*/
rhi::ImageHandle RB_RHI_EyeAdaptHeld( rhi::RHI *r ) {
	if ( !R_HdrEyeAdaptationWanted() || r_hdrTonemap.GetInteger() < 1 || RB_RHI_CinematicView()
		|| !R_BackendSupportsEnhancements() || !RB_RHI_EnsureEyeAdaptTargets( r ) || !rhiExposureValid ) {
		return 0;		// (EnsureEyeAdaptTargets clears rhiExposureValid when it re-creates them)
	}
	rhiExposureLastTick = Sys_Milliseconds();
	return r->GetRenderTargetImage( rhiExposureRT[1 - rhiExposureIdx] );	// the slot written last
}

// ---- HDR bloom (Phase C, docs/hdr-pipeline.md) ----
extern idCVar r_hdrBloom;
extern idCVar r_hdrBloomThreshold;

#define RHI_BLOOM_MAX 6
static rhi::RenderTargetHandle rhiBloomD[RHI_BLOOM_MAX] = { 0 };	// downsample chain (threshold -> smaller)
static rhi::RenderTargetHandle rhiBloomU[RHI_BLOOM_MAX] = { 0 };	// upsample-combine chain (result in [0])
static int rhiBloomW[RHI_BLOOM_MAX] = { 0 };
static int rhiBloomH[RHI_BLOOM_MAX] = { 0 };
static int rhiBloomLevels = 0;
static int rhiBloomBaseW = 0, rhiBloomBaseH = 0;					// vid size the chain was built for

static void RB_RHI_DestroyBloom( rhi::RHI *r ) {
	for ( int i = 0; i < RHI_BLOOM_MAX; i++ ) {
		if ( rhiBloomD[i] ) { r->DestroyRenderTarget( rhiBloomD[i] ); rhiBloomD[i] = 0; }
		if ( rhiBloomU[i] ) { r->DestroyRenderTarget( rhiBloomU[i] ); rhiBloomU[i] = 0; }
	}
	rhiBloomLevels = 0; rhiBloomBaseW = rhiBloomBaseH = 0;
}

// Ensure the down+up bloom chains exist at the current resolution; rebuild on resize / lost context.
static bool RB_RHI_EnsureBloom( rhi::RHI *r ) {
	const int vw = glConfig.vidWidth, vh = glConfig.vidHeight;
	if ( rhiBloomD[0] && r->GetRenderTargetImage( rhiBloomD[0] ) == 0 ) {	// lost context (vid_restart)
		for ( int i = 0; i < RHI_BLOOM_MAX; i++ ) { rhiBloomD[i] = rhiBloomU[i] = 0; }
		rhiBloomLevels = 0; rhiBloomBaseW = rhiBloomBaseH = 0;
	}
	if ( rhiBloomLevels >= 2 && rhiBloomBaseW == vw && rhiBloomBaseH == vh ) {
		return true;
	}
	RB_RHI_DestroyBloom( r );
	int w = vw / 2, h = vh / 2, n = 0;
	for ( ; n < RHI_BLOOM_MAX && w >= 8 && h >= 8; n++ ) {
		rhiBloomD[n] = r->CreateRenderTarget( rhi::IF_RGBA16F, w, h );
		rhiBloomU[n] = r->CreateRenderTarget( rhi::IF_RGBA16F, w, h );
		if ( !rhiBloomD[n] || !rhiBloomU[n] ) { break; }
		rhiBloomW[n] = w; rhiBloomH[n] = h;
		w /= 2; h /= 2;
	}
	rhiBloomLevels = n;
	if ( rhiBloomLevels < 2 ) { RB_RHI_DestroyBloom( r ); return false; }	// need at least down + up
	rhiBloomBaseW = vw; rhiBloomBaseH = vh;
	return true;
}

/*
===================
RB_RHI_Bloom

HDR bloom (Phase C). Threshold the bright HDR scene at half res, downsample it through a chain
of ever-smaller targets (the downsample IS the blur), then tent-upsample back up, adding each
level's downsample content in-shader (VK BeginTargetPass always clears, so the up-chain writes a
separate set of targets rather than accumulating in place). Returns the half-res glow
(rhiBloomU[0]) for the resolve to bilinear-upsample and add before the tonemap; 0 when bloom is
off. Runs at the end of the primary 3D view (scene-only), like eye adaptation.
===================
*/
rhi::ImageHandle RB_RHI_Bloom( rhi::RHI *r, rhi::ImageHandle sceneImg, const float *uvRect ) {
	if ( r_hdrBloom.GetFloat() <= 0.0f || sceneImg == 0 ) {
		return 0;
	}
	if ( !R_BackendSupportsEnhancements() || !RB_RHI_EnsureBloom( r ) ) {
		return 0;
	}
	rhi::ShaderHandle threshProg = r->LoadShader( "bloomthreshold" );
	rhi::ShaderHandle downProg   = r->LoadShader( "bloomdown" );
	rhi::ShaderHandle upProg     = r->LoadShader( "bloomup" );
	if ( !threshProg || !downProg || !upProg ) {
		return 0;
	}
	const int N = rhiBloomLevels;

	// threshold: scene -> D[0] (half res, bright pixels only)
	rhi::RenderParams p;
	memset( &p, 0, sizeof( p ) );
	RB_RHI_IdentityMvp( p.mvpMatrix );
	p.localParam0[0] = r_hdrBloomThreshold.GetFloat();
	RB_RHI_SetSceneUvRect( p, uvRect );						// the image part the scene fills
	r->BeginTargetPass( rhiBloomD[0], NULL );
	RB_RHI_DrawFullscreen( r, threshProg, p, sceneImg );
	r->EndPass();

	// downsample chain: D[i-1] -> D[i]
	for ( int i = 1; i < N; i++ ) {
		rhi::RenderParams dp;
		memset( &dp, 0, sizeof( dp ) );
		RB_RHI_IdentityMvp( dp.mvpMatrix );
		dp.localParam0[0] = 1.0f / (float)rhiBloomW[i-1];		// source texel size
		dp.localParam0[1] = 1.0f / (float)rhiBloomH[i-1];
		r->BeginTargetPass( rhiBloomD[i], NULL );
		RB_RHI_DrawFullscreen( r, downProg, dp, r->GetRenderTargetImage( rhiBloomD[i-1] ) );
		r->EndPass();
	}

	// upsample-combine chain: U[i] = tent_up( src ) + D[i]; src = D[N-1] to start, then U[i+1]
	for ( int i = N - 2; i >= 0; i-- ) {
		rhi::RenderParams up;
		memset( &up, 0, sizeof( up ) );
		RB_RHI_IdentityMvp( up.mvpMatrix );
		up.localParam0[0] = 1.0f / (float)rhiBloomW[i+1];		// smaller-level texel size (tent offsets)
		up.localParam0[1] = 1.0f / (float)rhiBloomH[i+1];
		rhi::RenderTargetHandle srcRT = ( i == N - 2 ) ? rhiBloomD[N-1] : rhiBloomU[i+1];
		r->BeginTargetPass( rhiBloomU[i], NULL );
		RB_RHI_BindRTUnit( r, 1, rhiBloomD[i] );				// this level's downsample content -> unit 1 (u_add)
		RB_RHI_DrawFullscreen( r, upProg, up, r->GetRenderTargetImage( srcRT ) );	// upsample source -> unit 0
		r->EndPass();
	}

	RB_RHI_ForgetTexBinds();
	return r->GetRenderTargetImage( rhiBloomU[0] );				// half-res glow (RB_RHI_BloomComposite adds it)
}

/*
===================
RB_RHI_BloomComposite

Adds the bloom glow into the live linear scene target at the end of the 3D view it was measured
from, BEFORE the 2D draws (HUD, the game's screen fades, letterbox bars, menus, console) land on
the scene buffer. The resolve used to add it at swap, on top of them: a fade to black, or a black
letterbox bar, still showed the glow of every bright light behind it. Same sum for the scene's own
pixels (the resolve added it to the linear scene before exposure/tonemap, as this does); only what
the 2D draws cover changes. ONE/ONE blending, alpha 0 (scene alpha untouched).
===================
*/
void RB_RHI_BloomComposite( rhi::RHI *r, rhi::ImageHandle bloomImg, int x, int y, int w, int h ) {
	const float strength = r_hdrBloom.GetFloat();
	if ( bloomImg == 0 || strength <= 0.0f || w <= 0 || h <= 0 ) {
		return;
	}
	rhi::ShaderHandle prog = r->LoadShader( "bloomadd" );
	if ( !prog ) {
		return;
	}
	rhi::RenderParams p;
	memset( &p, 0, sizeof( p ) );
	RB_RHI_IdentityMvp( p.mvpMatrix );
	p.localParam0[0] = strength;
	r->SetViewport( x, y, w, h );
	r->SetScissor( x, y, w, h );
	RB_RHI_DrawFullscreen( r, prog, p, bloomImg, GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE );
	RB_RHI_ForgetTexBinds();
}

/*
===================
RB_RHI_MotionBlurPrepare / RB_RHI_MotionBlur

DUDE motion blur (r_motionBlur, docs/motion-blur.md): every pixel streaks along its own screen
motion, read from the per-object velocity buffer (R1/A2). The motion is split into the camera's
share and the object's own, each exposed for a 180-degree shutter at its own frame rate
(r_motionBlurCameraFps / r_motionBlurObjectFps): a fixed exposure TIME, so a streak keeps its
length on screen at any game frame rate. Vulkan only, as the velocity MRT is. A reconstruction
filter after McGuire et al. 2012 (motionblur.frag), split in two around FSR2:

  Prepare - before FSR2, at the render size, while the scene depth is still the frame's: the
  per-pixel blur vector (motionblur_prep: camera + object shares through their shutters, the sky's
  camera-rotation motion, the weapon mask, linear depth), then the longest vector per tile (a row pass and a column pass)
  and per 3x3 tile neighbourhood (motionblur_tile). The tile edge is the r_motionBlurMaxRadius
  CEILING, fixed, so the grid only changes with the view size: the sliders never reallocate.
  Gather - after FSR2, on the display image: motionblur.frag over a scene snapshot, drawn back into
  the live target before eye adaptation and bloom measure the scene and before the HUD lands.

Primary view only (a portal-sky map's sky view is composited into the main view and blurred with
it there). Skipped on a camera cut or teleport, and on a turn so fast the screen centre left the
previous view (a cinematic shot change keeps the origin, so the teleport test misses it):
blurring along that "motion" would smear the new shot's first frame.
===================
*/
static const float	MB_TILE_FRAC = 0.05f;		// tile edge as a share of the view height = r_motionBlurMaxRadius' ceiling
static int			rhiMbPreparedFrame = -1;	// tr.frameCount of the last prepare: the gather runs only on that frame
static float		rhiMbTileU = 0.0f, rhiMbTileV = 0.0f, rhiMbAspect = 1.0f;

// a turn that carried the screen centre out of the previous frame's view: view-space forward
// (0,0,-1,0) through the reprojection (GL column-major) lands at clip = -column 2
static bool RB_RHI_MotionBlurCameraJumped( const float reproj[16] ) {
	const float cw = -reproj[11];
	if ( cw <= 1e-6f ) {
		return true;
	}
	return idMath::Fabs( -reproj[8] / cw ) > 1.0f || idMath::Fabs( -reproj[9] / cw ) > 1.0f;
}

void RB_RHI_MotionBlurPrepare( rhi::RHI *r, const viewDef_t *viewDef ) {
	if ( !r_motionBlur.GetBool() || ( r_motionBlurCameraFps.GetFloat() <= 0.0f && r_motionBlurObjectFps.GetFloat() <= 0.0f )
	     || !R_BackendSupportsEnhancements()
	     || rhi::GetActiveBackendType() != rhi::BT_VULKAN ) {
		return;
	}
	if ( viewDef != tr.primaryView || !viewDef->viewEntitys || viewDef->isSubview || !viewDef->isWindowView ) {
		return;
	}
	if ( !rhiNormalReadyThisView || !rhiNormalVelThisView || !rhiNormalResultRT ) {
		return;		// no velocity this view
	}
	const rhi::ImageHandle velImg = r->GetRenderTargetImage3( rhiNormalResultRT );
	const rhi::ImageHandle nrmImg = r->GetRenderTargetImage( rhiNormalResultRT );
	if ( !velImg || !nrmImg ) {
		return;
	}
	const float p00 = viewDef->unjitteredProjectionMatrix[0];
	const float p11 = viewDef->unjitteredProjectionMatrix[5];
	if ( idMath::Fabs( p00 ) < 1e-6f || idMath::Fabs( p11 ) < 1e-6f ) {
		return;
	}

	// the shared camera reprojection (current view space -> previous clip) for the sky, and the cut
	// verdict. Stage this frame as well, so "previous" keeps advancing with no other temporal consumer.
	float reproj[16];
	bool prevUsable = false;
	const bool haveInv = RB_RHI_TemporalReproj( viewDef, reproj, &prevUsable );
	RB_RHI_TemporalStageCur( viewDef );
	// "previous" is only last frame's if this ran last frame too: after frames without it (a menu, a
	// worldless or crop-view frame) with no other temporal consumer staging, the camera history is that old
	// and its one-frame "motion" a smear (FSR2 guards its own history the same way)
	static int mbPrevFrame = -100;
	const bool consecutive = ( mbPrevFrame == tr.frameCount - 1 );
	mbPrevFrame = tr.frameCount;
	// the frame interval the velocities span, to turn a fixed exposure into a share of this frame's motion.
	// Low-passed (~10 frames) over consecutive frames only, so a menu or loading gap never reads as one long frame
	// and the millisecond clock's rounding averages out.
	static int   mbPrevMs = 0;
	static float mbFrameMs = 1000.0f / 60.0f;
	const int nowMs = Sys_Milliseconds();
	if ( consecutive ) {
		const float dt = idMath::ClampFloat( 1.0f, 100.0f, (float)( nowMs - mbPrevMs ) );
		mbFrameMs += ( dt - mbFrameMs ) * 0.1f;
	}
	mbPrevMs = nowMs;
	if ( !consecutive || !haveInv || !prevUsable || RB_RHI_MotionBlurCameraJumped( reproj ) ) {
		return;
	}
	// half the streak per unit of this frame's motion, per share: a 180-degree shutter at F fps is open
	// 1 / (2F) s, which covers ( 1 / (2F) ) / frameTime of the frame's motion; halved, as the streak is
	// centred on the pixel. 0 fps = that share off. 90 fps camera at a 90 fps game = 0.25 (half the frame).
	const float camFps = r_motionBlurCameraFps.GetFloat();
	const float objFps = r_motionBlurObjectFps.GetFloat();
	const float frameS = mbFrameMs * 0.001f;
	const float halfCam = ( camFps > 0.0f ) ? idMath::ClampFloat( 0.0f, 8.0f, 0.25f / ( camFps * frameS ) ) : 0.0f;
	const float halfObj = ( objFps > 0.0f ) ? idMath::ClampFloat( 0.0f, 8.0f, 0.25f / ( objFps * frameS ) ) : 0.0f;

	const rhi::ShaderHandle prepProg = r->LoadShader( "motionblur_prep" );
	const rhi::ShaderHandle tileProg = r->LoadShader( "motionblur_tile" );
	if ( !prepProg || !tileProg ) {
		return;
	}

	const int w = viewDef->viewport.x2 - viewDef->viewport.x1 + 1;
	const int h = viewDef->viewport.y2 - viewDef->viewport.y1 + 1;
	if ( w < 1 || h < 1 ) {
		return;
	}
	const float aspect = (float)w / (float)h;
	const int tilesX = Max( 1, (int)ceilf( aspect / MB_TILE_FRAC - 0.001f ) );
	const int tilesY = Max( 1, (int)ceilf( 1.0f / MB_TILE_FRAC - 0.001f ) );
	if ( !RB_RHI_EnsureRT( r, rhiMbPrepRT, rhiMbPrepW, rhiMbPrepH, rhi::IF_RGBA16F, w, h )
	     || !RB_RHI_EnsureRT( r, rhiMbRowRT, rhiMbRowW, rhiMbRowH, rhi::IF_RGBA16F, tilesX, h )
	     || !RB_RHI_EnsureRT( r, rhiMbTileRT, rhiMbTileW, rhiMbTileH, rhi::IF_RGBA16F, tilesX, tilesY )
	     || !RB_RHI_EnsureRT( r, rhiMbNeighbourRT, rhiMbNbW, rhiMbNbH, rhi::IF_RGBA16F, tilesX, tilesY ) ) {
		return;
	}

	r->GpuScopeBegin( "mblur.tiles" );

	// the sealed scene depth (weapon included): sky / far plane and the linear depth the gather compares
	globalImages->currentDepthImage->CopyDepthbuffer( viewDef->viewport.x1, viewDef->viewport.y1, w, h, true );
	const int depPotW = globalImages->currentDepthImage->uploadWidth  > 0 ? globalImages->currentDepthImage->uploadWidth  : w;
	const int depPotH = globalImages->currentDepthImage->uploadHeight > 0 ? globalImages->currentDepthImage->uploadHeight : h;

	RB_RHI_ForgetTexBinds();

	// 1: the per-pixel half-streak vectors
	rhi::RenderParams parms;
	memset( &parms, 0, sizeof( parms ) );
	RB_RHI_IdentityMvp( parms.mvpMatrix );
	rhi::FillDepthParms( parms, viewDef->projectionMatrix );
	parms.depthTexRecip[0] = 1.0f / (float)depPotW;			// gl_FragCoord -> _currentDepth
	parms.depthTexRecip[1] = 1.0f / (float)depPotH;
	parms.localParam0[0] = halfCam;
	parms.localParam0[1] = halfObj;
	parms.localParam0[2] = idMath::ClampFloat( 0.005f, MB_TILE_FRAC, r_motionBlurMaxRadius.GetFloat() );
	parms.localParam0[3] = aspect;
	parms.localParam1[0] = 1.0f / p00;
	parms.localParam1[1] = 1.0f / p11;
	parms.localParam1[2] = viewDef->jitter[0] / (float)w;	// this frame's projection jitter, GL +Y-up uv (the velocity
	parms.localParam1[3] = viewDef->jitter[1] / (float)h;	// write's cancellation convention); 0 without r_fsr
	parms.windowCoord[0] = -1.0f;			// Vulkan (the pass is VK-only): the quad's v runs down the screen
	parms.windowCoord[1] = (float)h;
	memcpy( parms.prevMvpMatrix, reproj, sizeof( reproj ) );
	r->BeginTargetPass( rhiMbPrepRT, NULL );
	RB_RHI_BindRTImage( r, 1, nrmImg );
	RB_RHI_BindUnit( 2, globalImages->currentDepthImage );
	RB_RHI_DrawFullscreen( r, prepProg, parms, velImg );
	r->EndPass();

	// 2-4: the longest vector per tile row span, per tile, per 3x3 tiles. One tile spans the same
	// number of texels on both axes (tileU * w == tileV * h == MB_TILE_FRAC * h).
	const float span = MB_TILE_FRAC * (float)h;
	memset( &parms, 0, sizeof( parms ) );
	RB_RHI_IdentityMvp( parms.mvpMatrix );
	parms.localParam0[1] = span;

	parms.localParam0[0] = 0.0f;
	parms.localParam1[0] = (float)tilesX;
	parms.localParam1[1] = (float)h;
	r->BeginTargetPass( rhiMbRowRT, NULL );
	RB_RHI_DrawFullscreen( r, tileProg, parms, r->GetRenderTargetImage( rhiMbPrepRT ) );
	r->EndPass();

	parms.localParam0[0] = 1.0f;
	parms.localParam1[1] = (float)tilesY;
	r->BeginTargetPass( rhiMbTileRT, NULL );
	RB_RHI_DrawFullscreen( r, tileProg, parms, r->GetRenderTargetImage( rhiMbRowRT ) );
	r->EndPass();

	parms.localParam0[0] = 2.0f;
	r->BeginTargetPass( rhiMbNeighbourRT, NULL );
	RB_RHI_DrawFullscreen( r, tileProg, parms, r->GetRenderTargetImage( rhiMbTileRT ) );
	r->EndPass();

	r->GpuScopeEnd();

	// direct binds above; EndPass restored the frame target's pass, put its viewport + scissor back
	RB_RHI_ForgetTexBinds();
	RB_RHI_SetViewViewportScissor( r, viewDef, w, h );

	rhiMbPreparedFrame = tr.frameCount;
	rhiMbTileU  = MB_TILE_FRAC / aspect;
	rhiMbTileV  = MB_TILE_FRAC;
	rhiMbAspect = aspect;
}

// `rectOverride`: the display-size composite's rect once sub-native FSR2 switched the frame target
// to it (as RB_RHI_ChromaticAberration takes it); NULL = the view's viewport
void RB_RHI_MotionBlur( rhi::RHI *r, const viewDef_t *viewDef, const idScreenRect *rectOverride ) {
	if ( rhiMbPreparedFrame != tr.frameCount || viewDef != tr.primaryView ) {
		return;		// no prepare this frame (off, no velocity, a cut, ...)
	}
	rhiMbPreparedFrame = -1;			// one gather per prepare
	const rhi::ShaderHandle prog = r->LoadShader( "motionblur" );
	const rhi::ImageHandle prepImg = r->GetRenderTargetImage( rhiMbPrepRT );
	const rhi::ImageHandle nbImg   = r->GetRenderTargetImage( rhiMbNeighbourRT );
	if ( !prog || !prepImg || !nbImg ) {
		return;
	}

	const idScreenRect vp = rectOverride ? *rectOverride : viewDef->viewport;
	const int w = vp.x2 - vp.x1 + 1;
	const int h = vp.y2 - vp.y1 + 1;
	if ( w < 1 || h < 1 ) {
		return;
	}

	r->GpuScopeBegin( "mblur" );

	rhi::ImageHandle srcImg = 0;
	int potW = w, potH = h;
	if ( !RB_RHI_CaptureSceneForPost( r, vp, rectOverride != NULL, srcImg, potW, potH ) ) {
		r->GpuScopeEnd();
		return;
	}

	rhi::RenderParams parms;
	memset( &parms, 0, sizeof( parms ) );
	RB_RHI_IdentityMvp( parms.mvpMatrix );
	parms.screenCorrection[0] = (float)w / potW;		// viewport uv -> the capture (NPOT)
	parms.screenCorrection[1] = (float)h / potH;
	parms.localParam0[0] = rhiMbTileU;
	parms.localParam0[1] = rhiMbTileV;
	parms.localParam0[2] = rhiMbAspect;
	parms.localParam0[3] = (float)h;					// target pixels per view-height unit
	parms.localParam1[0] = (float)idMath::ClampInt( 4, 32, r_motionBlurSamples.GetInteger() );
	parms.localParam1[1] = 1.0f / (float)w;
	parms.localParam1[2] = 1.0f / (float)h;

	r->SetViewport( tr.viewportOffset[0] + vp.x1, tr.viewportOffset[1] + vp.y1, w, h );
	r->SetScissor( tr.viewportOffset[0] + vp.x1, tr.viewportOffset[1] + vp.y1, w, h );
	backEnd.currentScissor = viewDef->scissor;

	RB_RHI_ForgetTexBinds();
	if ( !rectOverride ) {
		RB_RHI_BindUnit( 0, globalImages->currentRenderImage );
	}
	RB_RHI_BindRTImage( r, 1, prepImg );
	RB_RHI_BindRTImage( r, 2, nbImg );
	RB_RHI_DrawFullscreen( r, prog, parms, srcImg );

	// direct binds above; forget the tmu cache so later 2D/GUI binds re-issue
	RB_RHI_ForgetTexBinds();
	r->GpuScopeEnd();
}

/*
===================
RB_RHI_MotionVectorDebugOverlay

r_mvDebug visualization (docs/fsr-temporal-pipeline.md R1/A2): blit the velocity MRT over the
finished 3D view so the motion-vector convention can be checked — the #1 FSR2 integration bug.
The velocity stored is currUV - prevUV, so a static world under a RIGHTWARD camera pan moved
LEFT on screen (negative x): mode 1 tints it toward green (−x → below-0.5 red, so green
dominates). A violent full-screen smear that follows the pan the WRONG way means the sign is
inverted. No-op unless r_motionVectors + r_mvDebug are on and the standalone velocity target
exists (VK only).
===================
*/
// R1/C2: the target whose RG16F attachment holds this view's per-object velocity - the merged
// prepass's pseudo-handle by default, else the standalone 3-MRT target (attachment 2) - or 0
// when it wasn't produced (MV off, GL3, subview).
// The FSR2 dispatch reads it; same existence conditions the r_mvDebug overlay uses.
rhi::RenderTargetHandle RB_RHI_VelocityTargetThisView( void ) {
	return ( rhiNormalReadyThisView && rhiNormalVelThisView ) ? rhiNormalResultRT : 0;
}

void RB_RHI_MotionVectorDebugOverlay( rhi::RHI *r, const viewDef_t *viewDef ) {
	const int mode = r_mvDebug.GetInteger();
	if ( mode <= 0 || !( r_motionVectors.GetBool() || R_TemporalUpscaler() != TU_NONE || r_motionBlur.GetBool() ) || !R_BackendSupportsEnhancements() ) {
		return;		// velocity is produced by r_motionVectors OR implied by r_fsr (C2) / r_motionBlur
	}
	if ( rhi::GetActiveBackendType() != rhi::BT_VULKAN
	     || !rhiNormalReadyThisView || !rhiNormalVelThisView || !rhiNormalResultRT ) {
		return;					// velocity MRT is VK-only and only exists when it was produced this view
	}
	rhi::ImageHandle velImg = r->GetRenderTargetImage3( rhiNormalResultRT );
	if ( !velImg ) {
		return;
	}
	rhi::ShaderHandle prog = r->LoadShader( "ssao_debug" );
	if ( !prog ) {
		return;
	}

	const int w = viewDef->viewport.x2 - viewDef->viewport.x1 + 1;
	const int h = viewDef->viewport.y2 - viewDef->viewport.y1 + 1;

	rhi::RenderParams parms;
	memset( &parms, 0, sizeof( parms ) );
	RB_RHI_IdentityMvp( parms.mvpMatrix );
	parms.localParam0[0] = ( mode >= 2 ) ? 5.0f : 4.0f;		// ssao_debug: 4 = direction, 5 = magnitude
	// per-frame UV velocity is tiny, so amplify for visibility; the magnitude view reads darker
	// than the centred direction view, so it gets a larger base gain. r_mvDebugScale multiplies
	// both so slow motion can be cranked up live (magnitude stays black where there is NO motion).
	parms.localParam0[1] = ( ( mode >= 2 ) ? 40.0f : 12.0f ) * r_mvDebugScale.GetFloat();

	RB_RHI_SetViewViewportScissor( r, viewDef, w, h );

	RB_RHI_DrawFullscreen( r, prog, parms, velImg );

	RB_RHI_ForgetTexBinds();
}

/*
===================
RB_RHI_DecalMaskPass

DUDE decal metal mask (r_decalMetalMask, docs/readme-changes.md 1.6). Dirt on metal is not
metal: before the light loop, every overlay decal's coverage is drawn into a screen-space
"metal retention" buffer (1 = untouched, multiply-blended so overlaps compound), and the PBR
interaction scales its metalness by it (unit 14, gated by u_pbrParms.z). A forward renderer
lights the wall long before the decal blends over it, so this is the only point where the
decal can change how the wall underneath responds to light.

Coverage comes from the decal's own unlit blend stages - whatever that blend would hide of the
surface (alpha / darken / filter; see decalmask.frag). Additive stages (glows, scorch embers)
hide nothing and are skipped, as are lit stages: a translucent lit decal adds light on top of
the wall rather than covering it, and its diffuse alpha is rarely authored.

Primary fullscreen view only, like the other screen-space buffers. The target has no depth,
so decalmask.frag tests against _currentDepth - the pass stands down without that capture.
===================
*/
static rhi::RenderTargetHandle rhiDecalMaskRT = 0;
static int  rhiDecalMaskW = 0, rhiDecalMaskH = 0;

/*
===================
RB_RHI_BloodRelief

The wet blood film's relief: a normal map of the blood's own height. A material that authors
a bump stage (the texture packs' heightmap( splat )) keeps it; everything else - all of stock,
and every splat the game spawns - gets one generated from its cover image with the engine's own
image programs. Brighter = thicker for the darken blend, darker = thicker for a filter blend;
smoothnormals() takes the JPEG / mottling noise out so the film ripples instead of sparkling.
The bake is moderate on purpose: r_decalWetBloodRelief scales the slope in the shader, live.
Resolved once per material stage; idImage and idMaterial pointers live as long as the renderer.
===================
*/
struct rhiReliefEntry_t {
	const idMaterial *	material;
	int					stageNum;
	idImage *			image;
};
static idList<rhiReliefEntry_t> rhiReliefCache;

static idImage *RB_RHI_BloodRelief( const idMaterial *shader, int stageNum, const shaderStage_t *cover, float mode ) {
	for ( int i = 0; i < rhiReliefCache.Num(); i++ ) {
		if ( rhiReliefCache[i].material == shader && rhiReliefCache[i].stageNum == stageNum ) {
			return rhiReliefCache[i].image;
		}
	}
	idImage *image = NULL;
	const shaderStage_t *bumpStage = shader->GetBumpStage();
	if ( bumpStage && bumpStage->texture.image ) {
		image = bumpStage->texture.image;
	} else if ( cover->texture.image && cover->texture.image->imgName.Length() > 0 ) {
		idStr source = cover->texture.image->imgName;
		if ( mode > 1.5f ) {
			source = idStr( "invertColor(" ) + source + ")";
		}
		const idStr program = idStr( "smoothnormals(heightmap(" ) + source + ", 4))";
		image = globalImages->ImageFromFile( program.c_str(), TF_DEFAULT, true, cover->texture.image->repeat, TD_BUMP );
	}
	rhiReliefEntry_t e;
	e.material = shader;
	e.stageNum = stageNum;
	e.image = image;
	rhiReliefCache.Append( e );
	return image;
}

static bool RB_RHI_DecalMaskStageMode( const shaderStage_t *pStage, float &mode ) {
	const int src = pStage->drawStateBits & GLS_SRCBLEND_BITS;
	const int dst = pStage->drawStateBits & GLS_DSTBLEND_BITS;
	if ( src == GLS_SRCBLEND_SRC_ALPHA && dst == GLS_DSTBLEND_ONE_MINUS_SRC_ALPHA ) {
		mode = 0.0f;
		return true;
	}
	if ( src == GLS_SRCBLEND_ZERO && dst == GLS_DSTBLEND_ONE_MINUS_SRC_COLOR ) {
		mode = 1.0f;
		return true;
	}
	if ( ( src == GLS_SRCBLEND_DST_COLOR && dst == GLS_DSTBLEND_ZERO )
		|| ( src == GLS_SRCBLEND_ZERO && dst == GLS_DSTBLEND_SRC_COLOR ) ) {
		mode = 2.0f;
		return true;
	}
	return false;
}

static void RB_RHI_DecalMaskPass( rhi::RHI *r, const viewDef_t *viewDef ) {
	rhiDecalMaskImage = 0;
	rhiFilmSurfs.SetNum( 0, false );
	const float strength = idMath::ClampFloat( 0.0f, 1.0f, r_decalMetalMask.GetFloat() );
	const float roughen = idMath::ClampFloat( 0.0f, 1.0f, r_decalRoughen.GetFloat() );
	const float wetBlood = r_decalWetBlood.GetFloat();
	// metalness / roughness only exist on the PBR path
	if ( ( strength <= 0.0f && roughen <= 0.0f && wetBlood <= 0.0f ) || !r_pbr.GetBool() || !R_BackendSupportsEnhancements() ) {
		if ( rhiDecalMaskRT ) { r->DestroyRenderTarget( rhiDecalMaskRT ); rhiDecalMaskRT = 0; rhiDecalMaskW = rhiDecalMaskH = 0; }
		return;
	}
	const bool fullscreenView = viewDef->isWindowView;	// the primary scene view (set by RenderScene)
	if ( !viewDef->viewEntitys || viewDef->isSubview || !fullscreenView || viewDef->renderView.viewID < 0 ) {
		return;
	}
	const bool vkMode = rhi::GetActiveBackendType() == rhi::BT_VULKAN;
	idImage *depthImg = globalImages->currentDepthImage;
	const bool depthCaptured = vkMode ? ( depthImg->rhiCaptured && depthImg->rhiHandle != 0 )
	                                  : ( depthImg->uploadWidth > 0 && depthImg->texnum != idImage::TEXTURE_NOT_LOADED );
	if ( !depthCaptured ) {
		return;
	}

	// anything to draw? most views have no qualifying decal - skip the target pass entirely
	drawSurf_t **drawSurfs = (drawSurf_t **)&viewDef->drawSurfs[0];
	int first = -1;
	for ( int i = 0; i < viewDef->numDrawSurfs; i++ ) {
		const idMaterial *shader = drawSurfs[i]->material;
		if ( shader->Coverage() == MC_TRANSLUCENT && shader->IsDrawn() && !shader->HasGui()
			&& ( shader->GetSort() == SS_DECAL || shader->TestMaterialFlag( MF_POLYGONOFFSET ) ) ) {
			first = i;
			break;
		}
	}
	if ( first < 0 ) {
		return;
	}

	rhi::ShaderHandle prog = r->LoadShader( "decalmask" );
	if ( !prog ) {
		return;
	}
	const int w = viewDef->viewport.x2 - viewDef->viewport.x1 + 1;
	const int h = viewDef->viewport.y2 - viewDef->viewport.y1 + 1;
	if ( !RB_RHI_EnsureRT( r, rhiDecalMaskRT, rhiDecalMaskW, rhiDecalMaskH, rhi::IF_RGBA8, w, h ) ) {
		return;
	}

	rhi::ClearArgs clear;
	memset( &clear, 0, sizeof( clear ) );
	clear.color = true;
	clear.rgba[0] = clear.rgba[1] = clear.rgba[2] = clear.rgba[3] = 1.0f;	// full retention
	r->BeginTargetPass( rhiDecalMaskRT, &clear );
	r->SetViewport( 0, 0, w, h );
	r->SetScissor( 0, 0, w, h );

	const viewEntity_t *currentSpace = NULL;
	float mvp[16];
	for ( int i = first; i < viewDef->numDrawSurfs; i++ ) {
		const drawSurf_t *surf = drawSurfs[i];
		const srfTriangles_t *tri = surf->geo;
		const idMaterial *shader = surf->material;
		if ( shader->Coverage() != MC_TRANSLUCENT || !shader->IsDrawn() || shader->HasGui()
			|| !( shader->GetSort() == SS_DECAL || shader->TestMaterialFlag( MF_POLYGONOFFSET ) ) ) {
			continue;
		}
		// the view weapon's depth-hacked depth would never match the capture
		if ( surf->space->weaponDepthHack || surf->space->modelDepthHack != 0.0f ) {
			continue;
		}
		if ( !tri->numIndexes || !tri->ambientCache ) {
			continue;
		}
		const float *regs = surf->shaderRegisters;

		bool streamed = false;
		bool filmed = false;
		rhi::BufferHandle vb = 0, ib = 0;
		int vertOfs = 0, idxOfs = 0;

		for ( int stage = 0; stage < shader->GetNumStages(); stage++ ) {
			const shaderStage_t *pStage = shader->GetStage( stage );
			float mode;
			if ( pStage->lighting != SL_AMBIENT || regs[pStage->conditionRegister] == 0
				|| pStage->newStage != NULL || pStage->texture.image == NULL
				|| pStage->texture.cinematic != NULL || pStage->texture.texgen != TG_EXPLICIT
				|| !RB_RHI_DecalMaskStageMode( pStage, mode ) ) {
				continue;
			}

			// r_decalWetBlood: hand this blood decal to the light loop as a film of its own
			// (RB_RHI_DrawFilmInteractions). Darken / filter blends only - alpha-blended "glow
			// splats" are not blood - and only geometry that carries a tangent space: world and
			// model surfaces, and projected decals since R_DecalWindingFrame (overlays do not).
			// A decal whose blend pass tessellates rides a displaced mesh the flat film would miss.
			if ( wetBlood > 0.0f && !filmed && mode >= 1.0f && tri->tangentsCalculated && tri->verts
				&& rhiFilmSurfs.Num() < 96 && R_DecalIsBlood( shader ) && !RB_RHI_TessellateSurf( surf, true ) ) {
				idImage *relief = RB_RHI_BloodRelief( shader, stage, pStage, mode );
				if ( relief ) {
					rhiFilmSurf_t film;
					film.surf = surf;
					film.cover = pStage;
					film.reliefStage = shader->GetBumpStage();
					film.relief = relief;
					film.mode = mode;
					// a projected decal never computes its bounds (nothing culls one); a model
					// surface - dmap merges an area's same-material decals into one - has them
					if ( tri->numVerts <= 64 ) {
						film.bounds.Clear();
						for ( int v = 0; v < tri->numVerts; v++ ) {
							film.bounds.AddPoint( tri->verts[v].xyz );
						}
					} else {
						film.bounds = tri->bounds;
					}
					rhiFilmSurfs.Append( film );
					filmed = true;
				}
			}

			if ( surf->space != currentSpace ) {
				currentSpace = surf->space;
				RB_RHI_SpaceMvp( viewDef, surf->space, mvp );
			}
			if ( !streamed ) {
				RB_RHI_StreamAmbient( r, tri, vb, vertOfs, ib, idxOfs );
				streamed = true;
			}

			rhi::RenderParams parms;
			memset( &parms, 0, sizeof( parms ) );
			memcpy( parms.mvpMatrix, mvp, sizeof( parms.mvpMatrix ) );
			if ( pStage->texture.hasMatrix ) {
				parms.diffuseMatrixS[0] = regs[pStage->texture.matrix[0][0]];
				parms.diffuseMatrixS[1] = regs[pStage->texture.matrix[0][1]];
				parms.diffuseMatrixS[3] = regs[pStage->texture.matrix[0][2]];
				parms.diffuseMatrixT[0] = regs[pStage->texture.matrix[1][0]];
				parms.diffuseMatrixT[1] = regs[pStage->texture.matrix[1][1]];
				parms.diffuseMatrixT[3] = regs[pStage->texture.matrix[1][2]];
				if ( parms.diffuseMatrixS[3] < -40.0f || parms.diffuseMatrixS[3] > 40.0f ) parms.diffuseMatrixS[3] -= (int)parms.diffuseMatrixS[3];
				if ( parms.diffuseMatrixT[3] < -40.0f || parms.diffuseMatrixT[3] > 40.0f ) parms.diffuseMatrixT[3] -= (int)parms.diffuseMatrixT[3];
			} else {
				parms.diffuseMatrixS[0] = 1.0f;
				parms.diffuseMatrixT[1] = 1.0f;
			}
			// stage + vertex colour exactly as the decal itself draws: game decals fade out
			// through them, and the metal comes back as they do
			parms.color[0] = regs[pStage->color.registers[0]];
			parms.color[1] = regs[pStage->color.registers[1]];
			parms.color[2] = regs[pStage->color.registers[2]];
			parms.color[3] = regs[pStage->color.registers[3]];
			switch ( pStage->vertexColor ) {
			case SVC_IGNORE:
				parms.vertexColorAdd[0] = parms.vertexColorAdd[1] = parms.vertexColorAdd[2] = parms.vertexColorAdd[3] = 1.0f;
				break;
			case SVC_MODULATE:
				parms.vertexColorModulate[0] = parms.vertexColorModulate[1] = parms.vertexColorModulate[2] = parms.vertexColorModulate[3] = 1.0f;
				break;
			case SVC_INVERSE_MODULATE:
				parms.vertexColorModulate[0] = parms.vertexColorModulate[1] = parms.vertexColorModulate[2] = parms.vertexColorModulate[3] = -1.0f;
				parms.vertexColorAdd[0] = parms.vertexColorAdd[1] = parms.vertexColorAdd[2] = parms.vertexColorAdd[3] = 1.0f;
				break;
			}
			parms.localParam0[0] = mode;
			parms.localParam0[1] = strength;		// r: metalness
			parms.localParam0[2] = roughen;			// g: smoothness
			parms.depthTexRecip[0] = 1.0f / depthImg->uploadWidth;
			parms.depthTexRecip[1] = 1.0f / depthImg->uploadHeight;
			rhi::FillDepthParms( parms, viewDef->projectionMatrix );

			rhi::PipelineDesc pd;
			// retention multiplies into the buffer; no depth attachment to test or write
			pd.stateBits = GLS_SRCBLEND_DST_COLOR | GLS_DSTBLEND_ZERO | GLS_DEPTHFUNC_ALWAYS | GLS_DEPTHMASK;
			pd.shader = prog;
			pd.vertexLayout = rhi::VL_DRAWVERT;
			pd.cullType = RB_RHI_CullFor( viewDef, shader->GetCullType() );
			r->BindPipeline( pd );

			RB_RHI_BindUnit( 0, pStage->texture.image );
			RB_RHI_BindUnit( 1, depthImg );

			rhi::BufferHandle ub;
			int uniOfs = r->AllocUniforms( &parms, sizeof( parms ), &ub );
			rhi::DrawArgs da;
			memset( &da, 0, sizeof( da ) );
			da.vertexBuffer = vb;
			da.vertexOffset = vertOfs;
			da.indexBuffer = ib;
			da.firstIndex = idxOfs / (int)sizeof( glIndex_t );
			da.indexCount = tri->numIndexes;
			da.uniformBuffer = ub;
			da.uniformOffset = uniOfs;
			da.uniformSize = sizeof( parms );
			RB_RHI_VkTextures( da );
			r->Draw( da );
			backEnd.pc.c_drawElements++;
		}
	}

	r->EndPass();
	RB_RHI_ForgetTexBinds();
	rhiDecalMaskImage = r->GetRenderTargetImage( rhiDecalMaskRT );
}


/*
===================
DLSS Ray Reconstruction guides (docs/dlss-ray-reconstruction.md RR1)

RR denoises the noisy lit frame with guide images at the render resolution: diffuse albedo, specular albedo, world
normal + roughness (and depth / motion, which it reads from the existing buffers). RB_RHI_DlssRRGuides builds them
from this view's G-buffer in one ray-free fullscreen pass (dlss_rr_guides.frag) into a 4-attachment MRT:
att0 diffuse albedo, att1 linear view depth, att2 world normal + roughness, att3 specular albedo.
It runs while the debug view (r_dlssRRDebug) is on or Ray Reconstruction denoises this view (r_dlssRR, RR2, which reads
them at the DLSS resolve through RB_RHI_DlssRRGuidesFor); otherwise nothing is created or drawn and the frame is unchanged.
===================
*/
idCVar r_dlssRRDebug( "r_dlssRRDebug", "0", CVAR_RENDERER | CVAR_INTEGER,
	"DLSS Ray Reconstruction guide debug view (Vulkan, Path Tracing tier): 0 off, 1 diffuse albedo, 2 specular albedo, "
	"3 world normal, 4 roughness, 5 linear depth", 0, 5 );

static rhi::RenderTargetHandle rhiDlssRRGuideRT = 0;
static int  rhiDlssRRGuideW = 0, rhiDlssRRGuideH = 0;
static bool rhiDlssRRGuidesThisView = false;		// the guide MRT holds this view's guides (the overlay keys off it)
static int  rhiDlssRRGuidesFrame = -1;				// RR2: the frame + view the guides were built for (the resolve's key)
static const viewDef_t *rhiDlssRRGuidesView = NULL;

void RB_RHI_DlssRRResetTargets( void ) {			// the handle died with the context (RB_RHI_ResetWorldTargets)
	rhiDlssRRGuideRT = 0;	rhiDlssRRGuideW = rhiDlssRRGuideH = 0;	rhiDlssRRGuidesThisView = false;
	rhiDlssRRGuidesFrame = -1;	rhiDlssRRGuidesView = NULL;
}

// RR2: the guide MRT for the DLSS resolve of this view - 0 unless the guides were built for it this frame AND its DI pass
// kept the signal raw for RR (RB_RHI_DlssRRWanted), so Ray Reconstruction never denoises an NRD-denoised frame
rhi::RenderTargetHandle RB_RHI_DlssRRGuidesFor( const viewDef_t *viewDef ) {
	if ( rhiDlssRRGuideRT == 0 || rhiDlssRRGuidesFrame != tr.frameCount || rhiDlssRRGuidesView != viewDef || !rhiDlssRRNoisyThisView ) {
		return 0;
	}
	return rhiDlssRRGuideRT;
}

// outside any open pass, after the decal mask exists (RB_RHI_PrepareViewLighting); the G-buffer + its albedo must be ready
static void RB_RHI_DlssRRGuides( rhi::RHI *r, const viewDef_t *viewDef ) {
	rhiDlssRRGuidesThisView = false;
	if ( ( r_dlssRRDebug.GetInteger() <= 0 && !rhiDlssRRNoisyThisView ) || rhi::GetActiveBackendType() != rhi::BT_VULKAN || !viewDef->isWindowView
		|| !rhiNormalReadyThisView || !rhiNormalAlbedoThisView || rhiNormalResultRT == 0 ) {
		return;
	}
	const rhi::ImageHandle albedoImg = r->GetRenderTargetImage4( rhiNormalResultRT );
	const rhi::ImageHandle rawMat    = r->GetRenderTargetImage2( rhiNormalResultRT );
	const int w = viewDef->viewport.x2 - viewDef->viewport.x1 + 1;
	const int h = viewDef->viewport.y2 - viewDef->viewport.y1 + 1;
	const int uploadW = globalImages->currentDepthImage->uploadWidth;
	const int uploadH = globalImages->currentDepthImage->uploadHeight;
	if ( albedoImg == 0 || rawMat == 0 || w <= 0 || h <= 0 || uploadW <= 0 || uploadH <= 0 ) {
		return;
	}
	rhi::ShaderHandle prog = r->LoadShader( "dlss_rr_guides" );
	float invView[16];
	if ( !prog || !RB_RHI_InvertMatrix( viewDef->worldSpace.modelViewMatrix, invView ) ) {
		return;
	}
	// decals dull the material they cover: the same decal-resolved material the DI apply shades with (a no-op without decals;
	// RR1 re-runs the resolve rather than depend on which path ran it this view)
	const rhi::ImageHandle matImg = RB_RHI_DecalResolveMaterial( r, rawMat, w, h );
	if ( !RB_RHI_EnsureRTWith( r, rhiDlssRRGuideRT, rhiDlssRRGuideW, rhiDlssRRGuideH, w, h, false,
			[&]() { return r->CreateRenderTargetRtgiShMrt( w, h ); } ) ) {
		return;
	}
	// the COMPLETE scene depth (_currentDepth, view weapon included): by now the deferred weapon is in the normal / albedo /
	// material buffers too, and RR's depth input is the full depth buffer. (RR1 read the DI chain's world-only depth here,
	// pairing the weapon's material with the depth behind it - wrong specular albedo, zero guides over the sky.)
	idImage *depthImg = globalImages->currentDepthImage;

	rhi::RenderParams gp;
	memset( &gp, 0, sizeof( gp ) );
	RB_RHI_IdentityMvp( gp.mvpMatrix );
	memcpy( gp.modelViewMatrix, invView, sizeof( invView ) );			// view -> world
	gp.screenCorrection[0] = 1.0f / w;									// gl_FragCoord -> G-buffer uv (dlss_rr_guides.frag)
	gp.screenCorrection[1] = 1.0f / h;
	gp.depthTexRecip[0] = (float)w / uploadW;							// G-buffer uv -> depth tc (POT depth image)
	gp.depthTexRecip[1] = (float)h / uploadH;
	rhi::FillDepthParms( gp, viewDef->projectionMatrix );
	const float *projA = viewDef->projectionMatrix;						// view-ray reconstruction, as restir_di_apply
	gp.occlusionParms[0] = ( projA[0] != 0.0f ) ? 1.0f / projA[0] : 1.0f;
	gp.occlusionParms[1] = ( ( projA[5] != 0.0f ) ? 1.0f / projA[5] : 1.0f ) * -1.0f;
	gp.diffuseModifier[0] = 1.0f - r_pbrMetalDiffuse.GetFloat();		// diDemodFactor inputs, as the DI gather / apply
	gp.diffuseModifier[1] = r_pbrSpecScale.GetFloat();

	r->GpuScopeBegin( "dlss.rr.guides" );
	r->BeginTargetPass( rhiDlssRRGuideRT, NULL );
	r->SetViewport( 0, 0, w, h );
	r->SetScissor( 0, 0, w, h );
	RB_RHI_BindUnit( 0, depthImg );
	RB_RHI_BindRTUnit( r, 1, rhiNormalResultRT );
	RB_RHI_BindRTImage( r, 2, albedoImg );
	RB_RHI_BindRTImage( r, 3, matImg );
	RB_RHI_DrawFullscreen( r, prog, gp, 0 );
	r->EndPass();
	r->GpuScopeEnd();
	RB_RHI_ForgetTexBinds();
	rhiDlssRRGuidesThisView = true;
	rhiDlssRRGuidesFrame = tr.frameCount;
	rhiDlssRRGuidesView = viewDef;
}

/*
===================
RB_RHI_DlssRRDebugOverlay

r_dlssRRDebug: blit one RR guide over the finished view (dlss_rr_debug.frag), next to the other RT debug overlays.
It writes the pre-tonemap scene, so the tonemap and auto-exposure still apply: compare surfaces against each other,
not against absolute white. No-op unless this view built the guides.
===================
*/
void RB_RHI_DlssRRDebugOverlay( rhi::RHI *r, const viewDef_t *viewDef ) {
	const bool ran = rhiDlssRRGuidesThisView;
	rhiDlssRRGuidesThisView = false;			// one view only: a later subview never shows the primary view's guides
	const int mode = r_dlssRRDebug.GetInteger();
	if ( mode <= 0 || !ran || rhiDlssRRGuideRT == 0 || !viewDef->isWindowView ) {
		return;
	}
	rhi::ImageHandle srcImg;
	switch ( mode ) {
		case 1:  srcImg = r->GetRenderTargetImage( rhiDlssRRGuideRT );	break;	// diffuse albedo
		case 2:  srcImg = r->GetRenderTargetImage4( rhiDlssRRGuideRT );	break;	// specular albedo
		case 5:  srcImg = r->GetRenderTargetImage2( rhiDlssRRGuideRT );	break;	// linear depth
		default: srcImg = r->GetRenderTargetImage3( rhiDlssRRGuideRT );	break;	// 3 normal, 4 roughness (.w)
	}
	rhi::ShaderHandle prog = r->LoadShader( "dlss_rr_debug" );
	if ( srcImg == 0 || !prog ) {
		return;
	}
	const int w = viewDef->viewport.x2 - viewDef->viewport.x1 + 1;
	const int h = viewDef->viewport.y2 - viewDef->viewport.y1 + 1;
	rhi::RenderParams parms;
	memset( &parms, 0, sizeof( parms ) );
	RB_RHI_IdentityMvp( parms.mvpMatrix );
	parms.localParam0[0] = (float)mode;
	RB_RHI_SetViewViewportScissor( r, viewDef, w, h );
	RB_RHI_DrawFullscreen( r, prog, parms, srcImg );
	RB_RHI_ForgetTexBinds();
}


/*
===================
RB_RHI_PrepareViewLighting

Builds this view's lighting inputs before the per-light loop and binds the
ones the loop samples on fixed units: the depth+normal G-buffer (or the
standalone zfill), RTAO/GTAO, RT GI, the RT-shadow-blur targets, and the
decal metal mask. Sets the per-view rhiNormal* / rhiSsaoAppliedThisView
flags the loop reads. Lifted verbatim from RB_RHI_DrawWorld.
===================
*/
static void RB_RHI_PrepareViewLighting( rhi::RHI *r, const viewDef_t *viewDef, bool vkMode ) {
	// normal G-buffer (Option B): bump-mapped view normals for SSAO to sample instead of
	// reconstructing from depth. docs/ssao-normal-merge.md: with r_ssaoMergeNormal the
	// gbuffer pass ALSO seals the scene depth, folding the standalone zfill prepass away
	// (~0.65 ms / ~69% of SSAO's cost). So run it first: if it merged, it replaces zfill
	// and we capture _currentDepth from its sealed depth; otherwise zfill seals depth as
	// before. The return value is the single source of truth — no duplicate gate to drift,
	// and a BeginNormalPrepass fallback (returns 0) cleanly leaves zfill to seal depth.
	// per-view state only - the target CACHE keys (rhiNormalMrt/Vel) stay untouched, or the
	// standalone velocity target would key-mismatch and recreate every frame (the DIAG spam)
	rhiNormalReadyThisView = false;	rhiNormalMrtThisView = false;	rhiNormalVelThisView = false;	rhiNormalAlbedoThisView = false;
	rhiPrepassWeaponDeferred = false;	rhiWorldDepthThisView = false;
	rhiRtgiCache.readyThisView = false;	// RT irradiance cache: set by RB_RHI_RtgiCacheBegin when a GI gather runs with it this view
	rhiRtLightGrid.readyThisView = rhiRtLightGrid.filledThisFrame = false;	// RT light grid: Begin + the once-per-frame fill re-arm per view (only the primary view consumes it)
	// ReSTIR DI lighting the scene (docs/rtx-restir-di.md): run the prepasses WORLD-first, the DI chain on that
	// world-only G-buffer, then draw the deferred view weapon into the same targets. The weapon's silhouette then
	// never uncovers history-less pixels in the denoiser (the fried halo); every other consumer (AO, SSR, FSR2,
	// the forward draws' mask) still sees the complete buffers afterwards. Primary window view only, VK + RT.
	const bool diWorldOnly = vkMode && r_rtReStirDI.GetBool() && r_rtReStirDIApply.GetBool()
		&& !r_rtReStirDIDebug.GetBool() && r->SupportsRayQuery()
		&& viewDef->viewEntitys && !viewDef->isSubview && viewDef->isWindowView;
	r->GpuScopeBegin( "prepass (depth+gbuffer)" );
	const bool mergedDepth = RB_RHI_NormalPrepass( r, viewDef, diWorldOnly ? 0 : -1 );
	if ( mergedDepth ) {
		RB_RHI_CaptureCurrentDepth( viewDef );
	} else {
		RB_RHI_FillDepthBuffer( r, viewDef, diWorldOnly ? 0 : -1 );
	}
	r->GpuScopeEnd();
	if ( diWorldOnly ) {
		// the DI pass now runs BEFORE the RTGI / RTAO passes (which stand down under DI and reset these at their
		// start): clear them here so the shared-NRD check in the DI pass never reads a stale frame's value
		rhiRtgiDenoisedThisView = false;	rhiRtaoDenoisedThisView = false;
		RB_RHI_ReStirDIPass( r, viewDef );			// on the world-only depth / normals / albedo / velocity
		r->GpuScopeBegin( "prepass (weapon)" );
		RB_RHI_ApplyViewScissor( r, viewDef );		// the DI chain restored the last world zfill surface's scissor (see the helper)
		if ( !mergedDepth ) {
			if ( rhiPrepassWeaponDeferred ) {
				RB_RHI_NormalPrepass( r, viewDef, 1 );
			}
			RB_RHI_FillDepthBuffer( r, viewDef, 1 );	// + the complete _currentDepth capture
		}
		r->GpuScopeEnd();
	}

	// SSAO (GTAO) builds the AO buffer from the just-captured scene depth, before
	// the ambient/interaction passes that consume it (docs/ssao-gtao.md). Each view
	// starts with no AO; the pass sets rhiSsaoAppliedThisView when it produces one.
	rhiSsaoAppliedThisView = false;
	// RTAO first (docs/rtx-rtao.md H4d): when it rays+denoises+composites this view's AO,
	// the GTAO pass sees the flag and skips its whole chain; any RTAO failure falls
	// through to GTAO unchanged.
	r->GpuScopeBegin( "ao (rtao/gtao)" );
	RB_RHI_RtaoPass( r, viewDef );
	RB_RHI_SSAOPass( r, viewDef );
	r->GpuScopeEnd();
	// H6a RT GI (docs/rtx-rtgi.md): the radiance-gather pass (behind r_rtgi, default off). Runs after the
	// AO passes since it reuses the same sealed depth + normal G-buffer. The pass opens its OWN sub-scopes
	// (rtgi.ray / rtgi.guides / rtgi.conf / rtgi.denoise) for r_vkGpuTime 2, so the ray trace and the NRD
	// denoise are timed separately — scopes do not nest, so there is no outer "rtgi" scope here.
	RB_RHI_RtgiPass( r, viewDef );
	RB_RHI_FlashBounceWarnInactive( r, viewDef, vkMode );
	// H7 ReSTIR DI (docs/rtx-restir-di.md): fresh 1-spp direct-lighting gather of the scene lights, then the
	// shared NRD REBLUR_DIFFUSE denoise (+ history-confidence), RTGI-style. Behind r_rtReStirDI (default off).
	// Reuses the same sealed depth + normal G-buffer; nothing consumes its output in the lit scene yet
	// (r_rtReStirDIDebug shows it). Opens its OWN sub-scopes (restir.di.gather / .conf / .denoise) for
	// r_vkGpuTime 2 — scopes do not nest, so there is no outer "restir.di" scope here.
	if ( !diWorldOnly ) {
		RB_RHI_ReStirDIPass( r, viewDef );		// (debug-only DI, or no apply: the usual place, after AO / GI)
	}
	// r_rtShadowBlur: validate the view + size the shared targets; the light loop builds each
	// ray-served light's mask on demand (RB_RHI_RtShadowBlurLight)
	RB_RHI_RtShadowBlurBegin( r, viewDef );
	// r_decalMetalMask: decal coverage -> metal retention, consumed by the PBR interactions below
	RB_RHI_DecalMaskPass( r, viewDef );
	// ReSTIR DI: resolve the material through the decal mask NOW that the mask exists (the DI gather ran earlier,
	// before this pass), so RB_RHI_ReStirDIApply remodulates its specular with the dulled stain -- a dirt/stain
	// stops mirroring lights under DI exactly as it does without it. Populates rhiDecalMatRT (idempotent with the
	// SSR resolve); the apply reads it. No-op when no decal drew the view. Not inside an open pass here.
	if ( diWorldOnly && rhiDecalMaskImage != 0 && rhiNormalAlbedoThisView ) {
		const int dmW = viewDef->viewport.x2 - viewDef->viewport.x1 + 1;
		const int dmH = viewDef->viewport.y2 - viewDef->viewport.y1 + 1;
		RB_RHI_DecalResolveMaterial( r, r->GetRenderTargetImage2( rhiNormalResultRT ), dmW, dmH );
	}
	RB_RHI_DlssRRGuides( r, viewDef );		// DLSS RR guide images (RR1: only for r_dlssRRDebug; off = no-op)
	if ( rhiDecalMaskImage && !vkMode ) {
		// GL3: raw-bind on unit 14 for the whole light loop (nothing in it touches that unit);
		// VK carries it per draw as DrawArgs::decalMask
		rhi::gl3ActiveTexture( GL_TEXTURE0 + 14 );
		qglBindTexture( GL_TEXTURE_2D, (GLuint)rhiDecalMaskImage );
		rhi::gl3ActiveTexture( GL_TEXTURE0 );
		backEnd.glState.currenttmu = 0;
		backEnd.glState.tmu[14].current2DMap = -1;		// the direct bind bypassed the tmu cache
	}

	// Bind the AO buffer on unit 9 for the whole per-light loop: both the ambient and
	// interaction shaders sample u_ssao there, and nothing in the loop touches unit 9
	// (Draw binds 0-8). Bound once here rather than per draw; the enable flag in
	// localParam0.x (set per surface) decides whether a shader actually reads it.
	if ( rhiSsaoAppliedThisView ) {
		// GL: raw-bind on unit 9. VK: record into rhiVkUnits[9] so every interaction/
		// ambient draw's RB_RHI_VkTextures carries it as DrawArgs::ssao for the loop.
		RB_RHI_BindRTUnit( r, 9, rhiSsaoResultRT );
	}

	// DUDE screen-space contact shadows (docs/contact-shadows.md): bind the captured scene depth
	// (_currentDepth, already sampleable - SSAO consumed it earlier this frame) on unit 16 for the
	// whole light loop. GL3 raw-binds it (nothing in the loop touches unit 16); VK carries it per
	// draw as DrawArgs::contactDepth. interaction.frag's contactShadowTerm only samples it when
	// r_contactShadows filled contactParms this surface, so the bind is harmless when the feature is off.
	if ( r_contactShadows.GetBool() && !r_rtAllLights.GetBool() && !vkMode && R_BackendSupportsEnhancements()
	     && globalImages->currentDepthImage->uploadWidth > 0 ) {
		rhi::gl3ActiveTexture( GL_TEXTURE0 + 16 );
		qglBindTexture( GL_TEXTURE_2D, globalImages->currentDepthImage->texnum );
		rhi::gl3ActiveTexture( GL_TEXTURE0 );
		backEnd.glState.currenttmu = 0;
	}
}

/*
===================
RB_RHI_ResetShadowTallies

Zeroes this view's shadow-map / cube-cache performance counters, advances the
cube-cache frame number, freezes the light-budget hysteresis for a stable
ranking, and frees the whole cache when r_shadowMapCache is off. Lifted
verbatim from RB_RHI_DrawWorld.
===================
*/
static void RB_RHI_ResetShadowTallies( rhi::RHI *r ) {
	rhiShadowPerfCasters = 0;
	rhiShadowCubeLights = 0;
	rhiShadowCubeCasters = 0;
	rhiShadowCubeFaces = 0;
	rhiShadowCubeFacesCulled = 0;
	rhiCubeCacheHits = 0;
	rhiCubeCacheMiss = 0;
	rhiCubeCacheDynamic = 0;
	rhiCubeCacheScratch = 0;
	rhiCubeUpdatesSpent = 0;
	rhiCubeCacheDeferred = 0;
	rhiCubeMissCold = 0;
	rhiCubeMissWarmCaster = 0;
	rhiCubeMissWarmLight = 0;
	rhiCubeEvictions = 0;
	rhiCubeSlotEvictions = 0;
	rhiCubeCacheSplit = 0;
	rhiCubeCacheRtMoving = 0;
	rhiCubeDownscaled = 0;
	rhiMapCacheHits = 0;
	rhiMapCacheRendered = 0;
	rhiCubeCacheFrameNo++;			// bump before the light loop so lastFrame == "this view"
	RB_RHI_SnapshotLightBudgetHyst();	// freeze incumbency for this view (order-stable ranking)
	// Free the whole cache when it can't be used, so its VRAM doesn't linger - and so the
	// cache budget stops applying the moment it's redundant:
	//   - r_shadowMapCache off (explicit), or
	//   - r_rtAllLights with a live TLAS: every shadow-casting light takes the inline RT ray and
	//     NO shadow maps are rendered at all, so any cached cubes/2D maps are dead weight. Hand
	//     that VRAM straight back to the RT scene instead of holding a whole budget's worth of
	//     shadows nothing will ever sample. (Without a TLAS - RT off/unsupported - lights fall
	//     back to maps, so the normal cache + budget still apply.)
	const bool rtAllLightsServes = r_rtAllLights.GetBool() && r != NULL && r->GetTlasAddress() != 0;
	if ( !r_shadowMapCache.GetBool() || rtAllLightsServes ) {
		if ( rhiCubeCacheBytes > 0 ) {
			RB_RHI_ResetCubeCache( r );
		}
		RB_RHI_Reset2DCache( r );		// 2D maps are tiny; a no-op once already empty
	}
}

/*
===================
RB_RHI_LogShadowMapSummary

r_shadowMapDebug: one line summarizing how this view's lights were classified
and how the cube cache performed. Lifted verbatim from RB_RHI_DrawWorld.
===================
*/
static void RB_RHI_LogShadowMapSummary( int dbgLit, int dbgProjected, int dbgShadowMapped,
                                        int dbgNoShadow, int dbgPoint, int dbgParallel,
                                        int dbgNoLightDef, int dbgStencilBig ) {
	if ( r_shadowMapDebug.GetBool() ) {
		common->Printf( "shadowMap: %d lit | projected %d (2D-mapped %d [%d hit/%d rendered], no-shadow %d) | point %d (cube-mapped %d, cube-casters %d, faces %d drawn/%d culled) | cache %d hit/%d rendered/%d scratch, %d dynamic, %d deferred (%zu MB) | stencil-big %d | parallel %d | no-lightDef %d | perforated-casters %d | r_shadowMapping %d\n",
		                dbgLit, dbgProjected, dbgShadowMapped, rhiMapCacheHits, rhiMapCacheRendered, dbgNoShadow,
		                dbgPoint, rhiShadowCubeLights, rhiShadowCubeCasters,
		                rhiShadowCubeFaces, rhiShadowCubeFacesCulled,
		                rhiCubeCacheHits, rhiCubeCacheMiss, rhiCubeCacheScratch, rhiCubeCacheDynamic, rhiCubeCacheDeferred,
		                rhiCubeCacheBytes / ( 1024 * 1024 ),
		                dbgStencilBig, dbgParallel, dbgNoLightDef,
		                rhiShadowPerfCasters, r_shadowMapping.GetInteger() );
	}
}

/*
===================
RB_RHI_VramWatch

Always-on, normally silent dudelog line for slowdowns that build up over a session (GitHub #4: the
frame rate collapses after 10-20 minutes with the GPU idle, often only while the flashlight is out,
and a reload cures it; #30: VRAM keeps growing). The baseline is the best 10-second average frame
time of the primary view since the map loaded; drops are judged over 2-second windows, so a drop
that lasts only while the flashlight is out is not averaged away (the 10-second windows of 0.9.10
missed it: StonkD0's log had no line). Only frame-to-frame gaps under 250 ms with the window
focused count, with no DUDE Settings window open: menus, the console, loads, preset switches and
alt-tab stop the world view or stall it, and would otherwise read as a slowdown.

A window is a problem when device-local VRAM is above 80% of the budget, or its frame time has
more than doubled against the baseline (and grown by 4 ms or more). The first problem switches on
the GPU frame timer (two timestamps a frame, off in a healthy session) and the line is printed at
the end of the next window, so it carries the GPU time too: where the frame went (CPU front end,
CPU back end, GPU), how busy the view was (lights, draw calls, shadow-map renders), VRAM against the
budget, both shadow caches and their churn since the previous line, and how long into the map it
happened. While the condition persists the repeats back off (1, 2, 4, 8, then every 16 minutes);
a healthy window resets that. Nothing prints in a healthy session.
===================
*/
static void RB_RHI_VramWatch( rhi::RHI *r, const viewDef_t *viewDef ) {
	static int accShadowRenders = 0;			// 2D map renders + cube re-renders, every view of the frame
	accShadowRenders += rhiMapCacheRendered + rhiCubeCacheMiss;
	static int accCubeMiss = 0;
	accCubeMiss += rhiCubeCacheMiss;			// cube re-renders since the previous line
	if ( r == NULL || viewDef == NULL || !viewDef->isWindowView || viewDef->isSubview ) {
		return;									// frame timing on the primary view only
	}
	static int lastFrame = -1, seenGen = -1, prevMs = 0, mapStartMs = 0, nextLogMs = 0, repeatMs = 0;
	static int baseMs = 0, baseFrames = 0;		// the 10-second baseline accumulator
	static float bestAvgMs = 0.0f;
	static int winMs = 0, winFrames = 0, winGpuSamples = 0, lastGpuSerial = 0;
	static double winFrontMs = 0.0, winBackMs = 0.0, winGpuMs = 0.0, winLights = 0.0, winDraws = 0.0, winShadows = 0.0;
	static bool gpuTimerOn = false, pendingLine = false;
	static const char *pendingWhy = "";
	static int lastCubeEvictions = 0, lastMapEvictions = 0;
	if ( tr.frameCount == lastFrame ) {
		return;
	}
	lastFrame = tr.frameCount;
	const int now = Sys_Milliseconds();
	const int delta = now - prevMs;
	prevMs = now;
	const int frameShadows = accShadowRenders;
	accShadowRenders = 0;
	if ( seenGen != rhiVramWatchGen ) {			// new map (or first frame): restart the baseline
		seenGen = rhiVramWatchGen;
		mapStartMs = now;
		bestAvgMs = 0.0f;
		baseMs = baseFrames = 0;
		winMs = winFrames = winGpuSamples = 0;
		winFrontMs = winBackMs = winGpuMs = winLights = winDraws = winShadows = 0.0;
		pendingLine = false;
		return;
	}
	if ( delta <= 0 || delta >= 250 || !Sys_HasInputFocus() || D3::ImGuiHooks::GetOpenWindowsMask() != 0 ) {
		return;									// not playing: menu, console, settings, load, preset switch, alt-tab
	}

	// the 10-second baseline: the best average since the map loaded
	baseMs += delta;
	baseFrames++;
	if ( baseMs >= 10000 ) {
		const float avg = (float)baseMs / (float)baseFrames;
		if ( bestAvgMs <= 0.0f || avg < bestAvgMs ) {
			bestAvgMs = avg;
		}
		baseMs = baseFrames = 0;
	}

	// the 2-second window: frame time, where it went, how busy the view was
	const renderFrameStats_t &fs = tr.lastFrameStats;
	winMs += delta;
	winFrames++;
	winFrontMs += fs.frontEndMs;
	winBackMs += fs.backEndMs;
	winLights += fs.viewLights;
	winDraws += fs.drawCalls;
	winShadows += frameShadows;
	if ( fs.gpuValid && fs.gpuSerial != lastGpuSerial ) {
		lastGpuSerial = fs.gpuSerial;
		if ( gpuTimerOn ) {
			winGpuMs += fs.gpuMs;
			winGpuSamples++;
		}
	}
	if ( winMs < 2000 ) {
		return;
	}
	const float n = (float)winFrames;
	const float avgMs = (float)winMs / n;
	const float frontMs = (float)( winFrontMs / n ), backMs = (float)( winBackMs / n );
	const float gpuMs = winGpuSamples > 0 ? (float)( winGpuMs / winGpuSamples ) : -1.0f;
	const float lights = (float)( winLights / n ), draws = (float)( winDraws / n ), shadows = (float)( winShadows / n );
	winMs = winFrames = winGpuSamples = 0;
	winFrontMs = winBackMs = winGpuMs = winLights = winDraws = winShadows = 0.0;

	uint64_t usage = 0, budget = 0;
	const bool haveMem = r->GetDeviceLocalMemory( usage, budget ) && budget > 0;
	const bool vramHigh = haveMem && usage * 5 > budget * 4;
	const bool slow = bestAvgMs > 0.0f && avgMs > 2.0f * bestAvgMs && avgMs - bestAvgMs >= 4.0f;

	if ( !pendingLine ) {
		if ( !vramHigh && !slow ) {
			repeatMs = 0;						// healthy again: the next problem prints at once
			return;
		}
		if ( repeatMs != 0 && now < nextLogMs ) {
			return;
		}
		pendingWhy = ( vramHigh && slow ) ? "VRAM above 80%, frame time doubled" : vramHigh ? "VRAM above 80%" : "frame time doubled";
		if ( !gpuTimerOn ) {
			// time the GPU from now on (two timestamps a frame) and print after the next window, with its GPU time
			r->SetGpuTimerRequested( true );
			gpuTimerOn = true;
			pendingLine = true;
			return;
		}
	}
	// a line held back for the GPU timer describes the window after the problem: say when that one was healthy
	const char *why = ( pendingLine && !vramHigh && !slow ) ? va( "%s, over 2 s later", pendingWhy ) : pendingWhy;
	pendingLine = false;
	repeatMs = ( repeatMs == 0 ) ? 60000 : Min( repeatMs * 2, 16 * 60000 );
	nextLogMs = now + repeatMs;

	int cubes = 0, maps = 0;
	for ( int i = 0; i < MAX_SHADOW_CUBE_CACHE; i++ ) {
		if ( rhiCubeCache[i].rt ) {
			cubes++;
		}
	}
	for ( int i = 0; i < MAX_SHADOW_2D_CACHE; i++ ) {
		if ( rhiMapCache[i].rt ) {
			maps++;
		}
	}
	const size_t shadowBudget = RB_RHI_CacheBudgetBytes();
	const unsigned long long MB = 1024ULL * 1024ULL;
	common->Printf( "VRAM watch (%s): %.1f ms a frame over 2 s (map best %.1f ms), %.1f min into the map | "
		"CPU front end %.1f ms, back end %.1f ms, GPU %s ms | %.0f lights, %.0f draws, %.1f shadow-map renders a frame | "
		"device-local %llu / %llu MB (%d%%) | shadow cache %llu MB of %s: %d cubes %llu MB, %d 2D maps %llu MB | "
		"since last: %d cube + %d 2D evictions, %d cube renders\n",
		why, avgMs, bestAvgMs, (float)( now - mapStartMs ) / 60000.0f,
		frontMs, backMs, gpuMs >= 0.0f ? va( "%.1f", gpuMs ) : "-",
		lights, draws, shadows,
		(unsigned long long)( usage / MB ), (unsigned long long)( budget / MB ),
		haveMem ? (int)( usage * 100 / budget ) : 0,
		(unsigned long long)( RB_RHI_ShadowCacheBytes() / MB ),
		shadowBudget == (size_t)-1 ? "unlimited" : va( "%llu MB budget", (unsigned long long)( shadowBudget / MB ) ),
		cubes, (unsigned long long)( rhiCubeCacheBytes / MB ), maps, (unsigned long long)( rhiMapCacheBytes / MB ),
		rhiCubeEvictionsTotal - lastCubeEvictions, rhiMapEvictions - lastMapEvictions, accCubeMiss );
	lastCubeEvictions = rhiCubeEvictionsTotal;
	lastMapEvictions = rhiMapEvictions;
	accCubeMiss = 0;
}

/*
===================
RB_RHI_LogShadowCacheSummary

r_shadowMapCacheDebug: accumulates the per-view cube-cache tallies over ~1s
and prints a single sustained line. Lifted verbatim from RB_RHI_DrawWorld.
===================
*/
static void RB_RHI_LogShadowCacheSummary() {
	// r_shadowMapCacheDebug: accumulate the per-view cube-cache tallies over ~1 second and
	// print a single sustained line, so the dominant re-render cause is legible instead of
	// per-frame spam. Hit% is over cached lookups (excludes scratch/dynamic lights, which
	// never enter the cache). This is what says which caching lever is worth building.
	if ( r_shadowMapCacheDebug.GetBool() ) {
		static int accHits, accCold, accWarmCaster, accWarmLight, accScratch, accDynamic, accDeferred, accEvict, accSlotEvict, accFaces, accSplit, accRtMoving, accDownscaled, accFrames, accStartMs;
		const int nowMs = Sys_Milliseconds();
		if ( accStartMs == 0 ) { accStartMs = nowMs; }
		accHits       += rhiCubeCacheHits;
		accCold       += rhiCubeMissCold;
		accWarmCaster += rhiCubeMissWarmCaster;
		accWarmLight  += rhiCubeMissWarmLight;
		accScratch    += rhiCubeCacheScratch;
		accDynamic    += rhiCubeCacheDynamic;
		accDeferred   += rhiCubeCacheDeferred;
		accEvict      += rhiCubeEvictions;
		accSlotEvict  += rhiCubeSlotEvictions;
		accFaces      += rhiShadowCubeFaces;		// actual cube FACES rasterized -> the GPU cost per-face invalidation cuts
		accSplit      += rhiCubeCacheSplit;			// moving-caster lights kept cached via the static/dynamic split
		accRtMoving   += rhiCubeCacheRtMoving;		// moving lights served by a ray, no cube at all (r_rtMovingLights)
		accDownscaled += rhiCubeDownscaled;			// cube lights at a budget-downscaled size (r_shadowMapBudgetDownscale)
		accFrames++;
		if ( nowMs - accStartMs >= 1000 ) {
			const int rendered = accCold + accWarmCaster + accWarmLight;
			const int lookups  = accHits + rendered;
			const int hitPct   = lookups > 0 ? ( 100 * accHits ) / lookups : 0;
			// "downscaled N" only while r_shadowMapBudgetDownscale is on (the line is unchanged otherwise)
			common->Printf( "cubeCache/s: %d hit (%d%%) | rendered %d = cold %d + warm[caster %d, light %d] | faces %d | split %d, rtMoving %d, scratch %d%s, dynamic %d, deferred %d, evict %d+%d slot | %d frames\n",
			                accHits, hitPct, rendered, accCold, accWarmCaster, accWarmLight, accFaces,
			                accSplit, accRtMoving, accScratch,
			                r_shadowMapBudgetDownscale.GetBool() ? va( ", downscaled %d", accDownscaled ) : "",
			                accDynamic, accDeferred, accEvict, accSlotEvict, accFrames );
			accHits = accCold = accWarmCaster = accWarmLight = accScratch = accDynamic = accDeferred = accEvict = accSlotEvict = accFaces = accSplit = accRtMoving = accDownscaled = accFrames = 0;
			accStartMs = nowMs;
		}
	}
}

/*
===================
lightShadowClass_t

Per-light shadow classification: cheap read-only queries of the viewLight,
computed once per light in RB_RHI_DrawWorld and shared by the technique
selection, the per-light debug readout, and the stencil-vs-map draw decision.
===================
*/
struct lightShadowClass_t {
	bool	castsShadows;		// stencil shadow volumes present (global||local shadows)
	bool	hasInteractions;	// local||global interaction geometry to light
	bool	lightMayShadow;		// light-level flags permit shadow casting
	bool	isPoint;
	bool	isParallel;
	bool	smEnabled;			// r_shadowMapping
	bool	oversize;			// giant "sun replacement" omni routed away from a single map
	bool	rtServesAll;		// r_rtAllLights serves this light with an inline ray
};

/*
===================
RB_RHI_ClassifyLightShadow

Sets ictx.lightIsFlashlight and returns this light's shadow classification:
pure read-only frontend queries (lightDef->parms, light shader) plus the
r_rtAllLights / r_shadowMapStencilRadius policy gates. Lifted verbatim from
RB_RHI_DrawWorld.
===================
*/
static lightShadowClass_t RB_RHI_ClassifyLightShadow( rhi::RHI *r, viewLight_t *vLight ) {
	// Flag the player flashlight so its interactions get the dedicated small
	// shadow bias (see r_shadowMapFlashlightBias). Keyed on the light shader
	// name: base Doom 3 uses "lights/flashlight5"; a substring match also
	// covers D3XP/mod flashlight variants without hardcoding one path.
	ictx.lightIsFlashlight = vLight->lightShader
	    && idStr::FindText( vLight->lightShader->GetName(), "flashlight", false ) != -1;

	// stencil shadow volumes present for this light (built only for opaque,
	// non-noShadows casters)
	const bool castsShadows = ( vLight->globalShadows || vLight->localShadows );

	// Perforated grates/fences are flagged noShadows, so they build NO stencil
	// shadow volumes — gating the shadow-map pass on castsShadows would skip a
	// light that only illuminates a grate, defeating the whole perforated
	// feature. Instead run the map whenever the light is permitted to cast
	// shadows (light-level flags) and has interaction geometry to render into
	// it; the per-surface caster rules still apply inside the pass.
	const bool hasInteractions = ( vLight->localInteractions || vLight->globalInteractions );
	const bool lightMayShadow = vLight->lightDef && !vLight->lightDef->parms.noShadows
	    && vLight->lightShader->LightCastsShadows();
	const bool isPoint = vLight->lightDef && vLight->lightDef->parms.pointLight;
	const bool isParallel = vLight->lightDef && vLight->lightDef->parms.parallel;
	// M7: shadow maps run on Vulkan now (the RHI depth render-target family
	// is live) — projected/spot lights get a 2D depth map, budgeted point
	// lights a cube depth map, everything else still falls back to stencil.
	const bool smEnabled = r_shadowMapping.GetBool();

	// DUDE Phase 3.5: giant "sun replacement" lights (Phobos fakes its sky
	// with omni lights up to radius 5000) look poor as a single shadow map —
	// one cube can't resolve a shadow thrown thousands of units, so its edges
	// pixelate, and the map wastes VRAM. Above r_shadowMapStencilRadius (largest
	// light_radius axis, world units) we skip the map and let Carmack's stencil
	// volumes handle it: pixel-exact and distance-independent. 0 disables.
	const float smStencilRadius = r_shadowMapStencilRadius.GetFloat();
	float lightMaxAxis = 0.0f;
	if ( vLight->lightDef ) {
		const idVec3 &lr = vLight->lightDef->parms.lightRadius;
		lightMaxAxis = Max( lr.x, Max( lr.y, lr.z ) );
	}
	// The player flashlight is a narrow projected spot with flashRadius 400
	// (weapon_flashlight.def), which trips the 255 default cutoff even though a
	// single 2D map resolves a bounded cone perfectly — a false positive of a rule
	// meant for giant omni suns. Exempt it so it takes the (tessellatable) 2D-map
	// path like every other projected light instead of a low-poly stencil shadow.
	const bool oversize = smEnabled && smStencilRadius > 0.0f
	    && lightMaxAxis > smStencilRadius && !ictx.lightIsFlashlight;

	// r_rtAllLights: EVERY shadow-casting light takes the ray route - checked ahead of all
	// the map routes and independent of r_shadowMapping. Mode 4 traces one ray from the lit
	// fragment toward u_localLightOrigin, which is right for every species: a point light's
	// position, a projected light's apex, and for a parallel light the far-away parallel
	// point (the normalized difference IS its direction) - the same code the sun and
	// moving-light routes already run. No map of any kind is rendered, and no stencil
	// volumes are drawn. Without the RT variant / a live TLAS the light falls through to
	// its usual route.
	const bool rtServesAll = r_rtAllLights.GetBool() && lightMayShadow && hasInteractions
		&& ictx.interactionRtProg != 0 && r->GetTlasAddress() != 0;
	lightShadowClass_t cls;
	cls.castsShadows    = castsShadows;
	cls.hasInteractions = hasInteractions;
	cls.lightMayShadow  = lightMayShadow;
	cls.isPoint         = isPoint;
	cls.isParallel      = isParallel;
	cls.smEnabled       = smEnabled;
	cls.oversize        = oversize;
	cls.rtServesAll     = rtServesAll;
	return cls;
}

/*
===================
RB_RHI_PlanCubeDownscale

r_shadowMapBudgetDownscale (opt-in): once per primary view, right after the cube-cache frame
bump and before the light loop. Collects the point lights that will render a cube this view
(mirroring the loop's routing: lit, not DI-covered, shadow maps on, not ray-served, the sun fit
declined an oversize one, not an RT moving light, inside r_shadowMapPointLimit, holding a cache
slot), and if their cubes overflow the cache budget halves the farthest ones until they fit.
See the notes at rhiCubeDownscale for the hysteresis.
===================
*/
#define MAX_CUBE_PLAN 512
struct cubePlanLight_t {
	int		lightIndex;
	int		tierSize;			// full (tier) face size
	int		maxShift;			// halvings the floor allows
	int		prevShift;			// shift held going into this view
	int		lastChangeFrame;	// of the held shift (grow-back hold)
	float	key;				// farthest-first order: distance, ranked farther while already down
	int		fitShift;			// shift to fit the budget
	int		marginShift;		// shift to fit the budget minus the grow-back margin
};
static cubePlanLight_t	rhiCubePlan[MAX_CUBE_PLAN];
static const viewLight_t *rhiCubePlanElig[MAX_CUBE_PLAN];		// RB_RHI_PointLightInBudget's ranking population
static double			rhiCubePlanScore[MAX_CUBE_PLAN];

// Greedy farthest-first fit over rhiCubePlan[0..n) (sorted farthest first): starting from every
// light at full size, halve the farthest light down to its floor, then the next, until the set
// fits `budget`. Writes each light's halvings to fitShift, or to marginShift.
static void RB_RHI_CubePlanFit( int n, size_t budget, bool margin ) {
	size_t total = 0;
	for ( int i = 0; i < n; i++ ) {
		total += RB_RHI_CubeBytes( rhiCubePlan[i].tierSize );
		( margin ? rhiCubePlan[i].marginShift : rhiCubePlan[i].fitShift ) = 0;
	}
	for ( int i = 0; i < n && total > budget; i++ ) {
		cubePlanLight_t &p = rhiCubePlan[i];
		int s = 0;
		while ( total > budget && s < p.maxShift ) {
			total -= RB_RHI_CubeBytes( p.tierSize >> s ) - RB_RHI_CubeBytes( p.tierSize >> ( s + 1 ) );
			s++;
		}
		( margin ? p.marginShift : p.fitShift ) = s;
	}
}

static void RB_RHI_PlanCubeDownscale( rhi::RHI *r, const viewDef_t *viewDef ) {
	if ( !r_shadowMapBudgetDownscale.GetBool() ) {
		if ( rhiCubeDownscaleActive ) {
			RB_RHI_FreeCubeDownscale( r );		// switched off: every light back to full size
		}
		return;
	}
	rhiCubeDownscaleActive = true;
	// primary view only (subviews apply its plan); nothing to plan without a light loop
	if ( !viewDef->viewEntitys || viewDef->isSubview || !viewDef->isWindowView || r_skipInteractions.GetBool() ) {
		return;
	}
	// nothing to fit when there's no cache (every cube is scratch), no shadow maps, or no cap:
	// every light back to full size
	if ( !r_shadowMapCache.GetBool() || !r_shadowMapping.GetBool() ) {
		memset( rhiCubeDownscale, 0, sizeof( rhiCubeDownscale ) );
		rhiCubeDownscaleBudgetNum = 0;
		return;
	}
	size_t budget = RB_RHI_CacheBudgetBytes();
	if ( budget != (size_t)-1 ) {
		budget -= Min( budget, rhiMapCacheBytes );	// the 2D maps share the budget: the cubes get the rest
	}
	if ( budget == (size_t)-1 ) {
		memset( rhiCubeDownscale, 0, sizeof( rhiCubeDownscale ) );
		rhiCubeDownscaleBudgetNum = 0;
		return;
	}
	// The auto budget is measured VRAM, and Vulkan frees a destroyed cube only once the frame's
	// fence passes: for a few frames after the plan drops big cubes, VMA still counts them while
	// rhiCubeCacheBytes doesn't, so the budget dips by what was just freed. Shrinking against that
	// dip would over-shrink (then grow back = more churn), so shrink against the highest budget of
	// the last few views and grow back only against the lowest -- a real budget change still lands,
	// a few views later.
	memmove( rhiCubeDownscaleBudget + 1, rhiCubeDownscaleBudget, ( CUBE_DOWNSCALE_BUDGET_VIEWS - 1 ) * sizeof( size_t ) );
	rhiCubeDownscaleBudget[0] = budget;
	if ( rhiCubeDownscaleBudgetNum < CUBE_DOWNSCALE_BUDGET_VIEWS ) {
		rhiCubeDownscaleBudgetNum++;
	}
	size_t budgetHi = budget, budgetLo = budget;
	for ( int i = 1; i < rhiCubeDownscaleBudgetNum; i++ ) {
		budgetHi = Max( budgetHi, rhiCubeDownscaleBudget[i] );
		budgetLo = Min( budgetLo, rhiCubeDownscaleBudget[i] );
	}

	const int cubeHi = idMath::ClampInt( 128, 4096, glConfig.maxCubeMapSize );		// as RB_RHI_ShadowMapPassCube
	const int base = idMath::ClampInt( 128, cubeHi, r_shadowMapPointSize.GetInteger() );
	const bool split = r_shadowMapCacheSplit.GetBool();
	const bool rtLive = ictx.interactionRtProg != 0 && r->GetTlasAddress() != 0;
	const int limit = r_shadowMapPointLimit.GetInteger();
	const idVec3 &viewOrg = viewDef->renderView.vieworg;

	// RB_RHI_PointLightInBudget ranks each light against every eligible point light; score them
	// once (the scores read the incumbency snapshot, so they hold for the whole view)
	int numElig = 0;
	if ( limit > 0 ) {
		for ( const viewLight_t *vl = viewDef->viewLights; vl; vl = vl->next ) {
			if ( !RB_RHI_PointLightShadowEligible( vl ) ) {
				continue;
			}
			if ( numElig == MAX_CUBE_PLAN ) {
				return;				// implausibly many point lights: keep the standing plan
			}
			rhiCubePlanElig[numElig] = vl;
			rhiCubePlanScore[numElig] = RB_RHI_LightEffectiveScore( vl );
			numElig++;
		}
	}

	const bool savedFlashlight = ictx.lightIsFlashlight;	// RB_RHI_ClassifyLightShadow sets it per light
	int n = 0;
	for ( viewLight_t *vl = viewDef->viewLights; vl && n < MAX_CUBE_PLAN; vl = vl->next ) {
		// the light loop's skips (fog/blend, nothing lit, no lightDef, DI-covered)
		if ( vl->lightShader->IsFogLight() || vl->lightShader->IsBlendLight() ) {
			continue;
		}
		if ( !vl->localInteractions && !vl->globalInteractions && !vl->translucentInteractions ) {
			continue;
		}
		if ( vl->lightDef == NULL ) {
			continue;
		}
		if ( RB_RHI_LightDeferred( viewDef, vl ) ) {
			continue;
		}
		// RB_RHI_SelectLightShadowTechnique's routing up to the cube pass
		const lightShadowClass_t cls = RB_RHI_ClassifyLightShadow( r, vl );
		if ( cls.rtServesAll || !cls.smEnabled || !cls.lightMayShadow || !cls.hasInteractions
		     || !cls.isPoint || cls.isParallel ) {
			continue;
		}
		if ( cls.oversize ) {
			if ( !r_shadowMapSun.GetBool()						// stencil
			     || ( r_rtSunShadows.GetBool() && rtLive )			// the RT sun ray
			     || !RB_RHI_SunFitDeclines( viewDef, vl ) ) {		// a fitted sun map
				continue;
			}
		}
		if ( r_rtMovingLights.GetBool() && rtLive && RB_RHI_LightIsMovingPeek( vl ) ) {
			continue;			// ray-served moving light, no cube
		}
		if ( limit > 0 ) {
			const double myScore = RB_RHI_LightEffectiveScore( vl );
			int better = 0;
			for ( int j = 0; j < numElig; j++ ) {
				const viewLight_t *other = rhiCubePlanElig[j];
				if ( other != vl && ( rhiCubePlanScore[j] > myScore
				                      || ( rhiCubePlanScore[j] == myScore && other < vl ) ) ) {
					better++;
				}
			}
			if ( better >= limit ) {
				continue;		// outside the point-light budget: unshadowed
			}
		}
		if ( !split ) {
			// split off: a moving-caster light renders whole-cube scratch and never holds a slot
			bool dynamicCaster = false;
			for ( const drawSurf_t *surf = vl->shadowMapCasters; surf && !dynamicCaster; surf = surf->nextOnLight ) {
				dynamicCaster = RB_RHI_CasterIsDynamic( surf );
			}
			if ( dynamicCaster ) {
				continue;
			}
		}

		cubePlanLight_t &p = rhiCubePlan[n++];
		p.lightIndex = vl->lightDef->index;
		p.tierSize = RB_RHI_TierSize( base, RB_RHI_ShadowTier( vl->lightDef->parms.lightRadius.Length() ), 128, cubeHi );
		p.maxShift = 0;
		while ( p.maxShift < CUBE_DOWNSCALE_MAX_SHIFT && ( p.tierSize >> ( p.maxShift + 1 ) ) >= CUBE_DOWNSCALE_MIN_SIZE ) {
			p.maxShift++;
		}
		const cubeDownscale_t *e = RB_RHI_FindCubeDownscale( p.lightIndex );
		p.prevShift = e ? Min( e->shift, p.maxShift ) : 0;
		p.lastChangeFrame = e ? e->lastChangeFrame : 0;
		p.key = ( vl->globalLightOrigin - viewOrg ).Length() * ( 1.0f + CUBE_DOWNSCALE_KEY_HYST * (float)p.prevShift );
		p.fitShift = p.marginShift = 0;
	}
	ictx.lightIsFlashlight = savedFlashlight;
	if ( n == 0 ) {
		return;
	}

	// farthest first (ties by light index, so the order is stable)
	std::sort( rhiCubePlan, rhiCubePlan + n, []( const cubePlanLight_t &a, const cubePlanLight_t &b ) {
		return a.key > b.key || ( a.key == b.key && a.lightIndex < b.lightIndex );
	} );
	RB_RHI_CubePlanFit( n, budgetHi, false );
	RB_RHI_CubePlanFit( n, budgetLo - budgetLo / 100 * CUBE_DOWNSCALE_MARGIN_PCT, true );	// marginShift >= fitShift

	// Hysteresis: shrink at once to what fits; otherwise keep the held size, except that ONE
	// light per view -- the nearest whose hold has passed -- grows back as far as the margin plan
	// allows, so grow-backs (each a cold render at the bigger size) spread over frames. Every
	// shift stays >= its fitShift, so the set never needs more than the fit plan's bytes.
	int growIdx = -1;
	for ( int i = n - 1; i >= 0; i-- ) {
		const cubePlanLight_t &p = rhiCubePlan[i];
		if ( p.prevShift > p.marginShift && tr.frameCount - p.lastChangeFrame >= CUBE_DOWNSCALE_HOLD_FRAMES ) {
			growIdx = i;
			break;
		}
	}
	for ( int i = 0; i < n; i++ ) {
		const cubePlanLight_t &p = rhiCubePlan[i];
		int shift = p.prevShift;
		if ( shift < p.fitShift ) {
			shift = p.fitShift;
		} else if ( i == growIdx ) {
			shift = p.marginShift;
		}
		if ( !RB_RHI_SetCubeDownscale( p.lightIndex, shift, shift != p.prevShift ) ) {
			shift = 0;		// downscale table full of this view's lights: stays at full size
		}
		if ( shift != p.prevShift ) {
			RB_RHI_DropResizedCube( r, p.lightIndex, RB_RHI_CubeDownscaleSize( p.tierSize, shift ) );
		}
	}
}

/*
===================
RB_RHI_SelectLightShadowTechnique

Runs the shadow-technique ladder for one light and fills ictx: the
r_rtAllLights inline ray, then (shadow mapping on) the sun/2D/cube routes with
their r_rtSunShadows / r_rtMovingLights ray shortcuts, then the r_rtShadowBlur
screen-space mask. Bumps dbgShadowMapped and the global cube tallies. Lifted
verbatim from RB_RHI_DrawWorld.
===================
*/
// the per-light shadow state the interaction draws read, cleared before a light picks its technique
static void RB_RHI_ResetLightShadowState( void ) {
	ictx.lightShadowMapped = false;
	ictx.lightSunShadow = false;
	ictx.lightRtOnly = false;
	ictx.lightRtPoint = false;
	ictx.lightRtBlur = false;
	ictx.shadowMaskImage = 0;
	ictx.shadowMaskStale = false;
	ictx.shadowImage = 0;
	ictx.lightShadowCube = false;
	ictx.shadowCubeImage = 0;
	ictx.lightHasDynamicLayer = false;
	ictx.shadowCubeDynImage = 0;
	ictx.shadowCubeDynScale = 1.0f;
}

static void RB_RHI_SelectLightShadowTechnique( rhi::RHI *r, const viewDef_t *viewDef,
        viewLight_t *vLight, const lightShadowClass_t &cls, rhi::ShaderHandle shadowMapProg,
        rhi::ShaderHandle shadowCubeProg, int &dbgShadowMapped ) {
	const bool hasInteractions = cls.hasInteractions;
	const bool lightMayShadow  = cls.lightMayShadow;
	const bool isPoint         = cls.isPoint;
	const bool isParallel      = cls.isParallel;
	const bool smEnabled       = cls.smEnabled;
	const bool oversize        = cls.oversize;
	const bool rtServesAll     = cls.rtServesAll;

	RB_RHI_ResetLightShadowState();

	if ( rtServesAll ) {
		ictx.lightRtPoint = true;
		ictx.lightRange = isPoint ? RB_RHI_PointLightRange( vLight ) : 0.0f;
		dbgShadowMapped++;
	}

	if ( !rtServesAll && smEnabled && lightMayShadow && hasInteractions ) {
		if ( ( oversize || isParallel ) && r_shadowMapSun.GetBool() ) {
			// DUDE sun shadow maps (docs/shadow-research.md item 1): oversize
			// "sun replacement" omnis and parallel lights render a per-view
			// fitted virtual 2D map instead of the stencil fallback. The fit
			// requires the light to sit OUTSIDE the fitted view sphere (a
			// projection from the light toward the view) — a distant sky sun
			// qualifies; a big omni you stand next to does not, and declines.
			//
			// RT sun shadows (R3): when the ray path is live it serves ANY sun
			// with a single ray toward the light origin — no fitted map needed —
			// so SKIP the sun-map render entirely (checked first). That map would
			// only ever be sampled by the non-RT fallback. This is the perf win
			// for fit-PASSING suns (parallel skies, mars_city1) that used to
			// render a full 2048² depth pass and then ignore it in favour of rays;
			// fit-DECLINED low omnis (commoutside) already took this route on
			// decline. lightRtOnly marks "sun route, no map rendered": mode 4
			// samples no map (unit 7 is a 0 handle, identical to unshadowed
			// lights), and the receiver fill downgrades to unshadowed if the TLAS
			// dies mid-frame. rhiSunPlanes stay stale-but-unread under mode 4.
			const bool rtServesSun = r_rtSunShadows.GetBool()
				&& ictx.interactionRtProg != 0 && r->GetTlasAddress() != 0;
			if ( rtServesSun ) {
				ictx.lightShadowMapped = true;
				ictx.lightSunShadow = true;
				ictx.lightRtOnly = true;
				ictx.shadowImage = r->GetRenderTargetImage( rhiShadowMap );	// 0 when no map rendered; unread by mode 4
				dbgShadowMapped++;
			} else if ( RB_RHI_ShadowMapPassSun( r, vLight, shadowMapProg ) ) {
				ictx.lightShadowMapped = true;
				ictx.lightSunShadow = true;
				ictx.shadowImage = r->GetRenderTargetImage( rhiShadowMap );
				dbgShadowMapped++;
			}
		}
		if ( !ictx.lightShadowMapped && !oversize && !isPoint && !isParallel ) {
			// projected / spot light: single 2D depth map
			if ( RB_RHI_ShadowMapPass( r, vLight, shadowMapProg ) ) {
				ictx.lightShadowMapped = true;
				ictx.shadowImage = r->GetRenderTargetImage( rhiShadowMap );
				dbgShadowMapped++;
			}
		} else if ( !ictx.lightShadowMapped && isPoint && !isParallel
		            // an oversize point light reaches the cube path only when the sun
		            // fit declined it (light inside the fitted region = a big indoor
		            // omni, not a distant sun): the adaptive tiers give it a usable
		            // cube, and stencil stays the last resort. With r_shadowMapSun
		            // off, oversize keeps the old direct-to-stencil routing for A/B.
		            && ( !oversize || r_shadowMapSun.GetBool() ) ) {
			// RT moving lights (Option A, docs/shadow-research.md 2026-08): a point
			// light whose pose changed recently can never cache-hit — the map path
			// re-renders its whole cube every frame — so serve it with one ray
			// toward the light instead (mode 4, no cube at all). Checked BEFORE the
			// budget so ray-served lights don't consume cube slots. Costs nothing
			// when still: the tracker's hysteresis re-caches paused lights.
			const bool rtServesMoving = r_rtMovingLights.GetBool()
				&& ictx.interactionRtProg != 0 && r->GetTlasAddress() != 0
				&& RB_RHI_LightIsMoving( vLight );
			if ( rtServesMoving ) {
				ictx.lightRtPoint = true;
				ictx.lightRange = RB_RHI_PointLightRange( vLight );
				rhiCubeCacheRtMoving++;
				dbgShadowMapped++;
			} else if ( RB_RHI_PointLightInBudget( viewDef, vLight ) ) {
				// point / omni light: 6-face cube map, budgeted by on-screen
				// importance (r_shadowMapPointLimit) so a busy room stays bounded
				const float range = RB_RHI_PointLightRange( vLight );
				if ( RB_RHI_ShadowMapPassCube( r, vLight, shadowCubeProg, range ) ) {
					ictx.lightShadowCube = true;
					ictx.shadowCubeImage = r->GetRenderTargetImage( rhiShadowCube );
					// static/dynamic split: a second (movers) cube to min() with the static one
					if ( rhiShadowCubeDyn != 0 ) {
						ictx.lightHasDynamicLayer = true;
						ictx.shadowCubeDynImage = r->GetRenderTargetImage( rhiShadowCubeDyn );
						ictx.shadowCubeDynScale = rhiShadowCubeDynScale;
					}
					ictx.lightRange = range;
					rhiShadowCubeLights++;
				}
			}
		}
	}

	// either shadow-map technique (or the ray route) replaces the stencil test
	// r_rtShadowBlur: a light one of the ray routes above just claimed gets its hard ray
	// traced per screen pixel + blurred NOW (the scene pass is suspended exactly as for a
	// shadow-map render); its interactions then look the mask up instead of tracing inline.
	// Any failure leaves the light on its inline hard ray, unchanged.
	if ( rhiRtBlurThisView && ( ictx.lightRtOnly || ictx.lightRtPoint ) ) {
		ictx.shadowMaskImage = RB_RHI_RtShadowBlurLight( r, viewDef, vLight );
		ictx.lightRtBlur = ictx.shadowMaskImage != 0;
		ictx.shadowMaskStale = ictx.lightRtBlur && rhiRtBlurLastStale;
		if ( ictx.shadowMaskStale ) {
			memcpy( ictx.shadowMaskViewProj, rhiRtBlurLastViewProj, sizeof( ictx.shadowMaskViewProj ) );
		}
	}
}

/*
===================
RB_RHI_LogLightShadowClass

r_shadowMapDebug 2: per-light readout (species, chosen technique, adaptive
resolution, receiver/caster counts, distance/radius/range). Lifted verbatim
from RB_RHI_DrawWorld.
===================
*/
static void RB_RHI_LogLightShadowClass( const viewDef_t *viewDef, viewLight_t *vLight, const lightShadowClass_t &cls ) {
	const bool isPoint        = cls.isPoint;
	const bool isParallel     = cls.isParallel;
	const bool lightMayShadow = cls.lightMayShadow;
	const bool oversize       = cls.oversize;
	const bool rtServesAll    = cls.rtServesAll;
	// r_shadowMapDebug 2: per-light readout so we can see, when a shadow blinks
	// out, exactly what changed — is the light even here, did it get a map, and
	// how many occluders reached it (interactions + off-screen casters)?
	if ( r_shadowMapDebug.GetInteger() >= 2 && vLight->lightDef ) {
		const idVec3 lorg = vLight->globalLightOrigin;
		const idVec3 dv = lorg - viewDef->renderView.vieworg;
		const float dist = dv.Length();
		const float radius = vLight->lightDef->parms.lightRadius.Length();
		// litG/litL = lit (receiver) surface counts; casters = occluders drawn
		// into the shadow map. range = cube depth normalizer / far plane.
		const float effRange = isPoint ? RB_RHI_PointLightRange( vLight ) : 0.0f;
		// adaptive resolution this light would/did use, so the tier picks show up
		const int dbgLo = isPoint ? 128 : 256;
		const int dbgHi = isPoint ? idMath::ClampInt( 128, 4096, glConfig.maxCubeMapSize )
		                          : idMath::ClampInt( 256, 4096, glConfig.maxTextureSize );
		const int dbgBase = idMath::ClampInt( dbgLo, dbgHi,
		    isPoint ? r_shadowMapPointSize.GetInteger() : r_shadowMapSize.GetInteger() );
		int dbgRes = RB_RHI_TierSize( dbgBase, RB_RHI_ShadowTier( radius ), dbgLo, dbgHi );
		if ( isPoint ) {
			dbgRes = RB_RHI_PlannedCubeSize( vLight->lightDef->index, dbgRes );	// r_shadowMapBudgetDownscale (identity when off)
		}
		common->Printf( "  light %d: %s%s map=%s res=%d litG=%d litL=%d casters=%d dist=%.0f radius=%.0f range=%.0f\n",
		                vLight->lightDef->index,
		                isPoint ? "point" : ( isParallel ? "parallel" : "projected" ),
		                lightMayShadow ? "" : " (noShadow)",
		                ictx.lightRtPoint ? ( rtServesAll ? "rtAll" : "rtMove" ) : ( ictx.lightShadowCube ? "cube" : ( ictx.lightSunShadow ? "sun" : ( ictx.lightShadowMapped ? "2D" : ( oversize ? "stencil" : "none" ) ) ) ),
		                dbgRes,
		                RB_RHI_CountLightChain( vLight->globalInteractions ),
		                RB_RHI_CountLightChain( vLight->localInteractions ),
		                RB_RHI_CountLightChain( vLight->shadowMapCasters ),
		                dist, radius, effRange );
	}
}

/*
===================
RB_RHI_DrawWorld

Depth prepass + stencil shadows + per-light interactions, following the
RB_STD_DrawView / RB_ARB2_DrawInteractions pass order.
===================
*/
void RB_RHI_DrawWorld( rhi::RHI *r, viewDef_s *viewDef ) {
	rhi::ShaderHandle shadowProg = r->LoadShader( "shadow" );
	rhi::ShaderHandle shadowMapProg = r->LoadShader( "shadow_sm" );
	rhi::ShaderHandle shadowCubeProg = r->LoadShader( "shadow_sm_cube" );

	ictx.r = r;
	ictx.viewDef = viewDef;
	ictx.interactionProg = r->LoadShader( "interaction" );
	// RT sun shadows (R3, docs/rtx-shadow-roadmap.md): the ray-query variant's SPIR-V
	// capability only pipeline-creates on RT hardware, so it loads gated; 0 elsewhere
	// and the mode-4 override in RB_RHI_DrawInteraction stays off.
	ictx.interactionRtProg = r->SupportsRayQuery() ? r->LoadShader( "interaction_rt" ) : 0;
	ictx.ambientProg = r->LoadShader( "ambientlight" );
	ictx.stencilState = rhi::SS_ALWAYS;
	ictx.lightDiCovered = false;

	// sets backEnd.lightScale/overBright, read by the reused
	// RB_CreateSingleDrawInteractions
	RB_DetermineLightScale();

	// depth prepass with stencil test enabled for invariance with the
	// shadowed passes (matches RB_STD_FillDepthBuffer)
	if ( qglEnable != NULL ) {
		qglEnable( GL_STENCIL_TEST );
	}
	// cache AND hardware: whatever drew last (a previous view, a 2D pass) left its own rect on
	// the GPU, and a cache-only reset would let the first prepass surface whose rect equals the
	// view skip SetScissor and draw clipped to it
	RB_RHI_ApplyViewScissor( r, viewDef );

	// Phase 4 M4 (docs/vulkan-backend.md): the light loop now runs under
	// Vulkan — stencil shadow volumes + interactions. The render-target
	// enhancement passes (normal prepass, SSAO, SSR, shadow maps) need the
	// VK render-target family and arrive together at M7.
	const bool vkMode = rhi::GetActiveBackendType() == rhi::BT_VULKAN;
	if ( vkMode ) {
		RB_RHI_LogOnce( "VK: world = depth + stencil + shadow maps + interactions + HDR + SSAO (SSR composites later, in the view pass)" );
	}

	// Build + bind this view's lighting inputs (G-buffer/depth, AO, GI, decal mask)
	// for the per-light loop.
	RB_RHI_PrepareViewLighting( r, viewDef, vkMode );

	// per-light shadowing and adding (matches RB_ARB2_DrawInteractions)
	// r_shadowMapDebug counts how each lit light was classified this view
	int dbgLit = 0, dbgProjected = 0, dbgShadowMapped = 0, dbgPoint = 0,
	    dbgParallel = 0, dbgNoShadow = 0, dbgNoLightDef = 0, dbgStencilBig = 0, dbgDiCovered = 0;
	// R1b diagnostics: WHY a lit light is not DI-covered (r_shadowMapDebug 1 breakdown)
	int dbgUncAmbient = 0, dbgUncFog = 0, dbgUncBlend = 0, dbgUncNoDef = 0, dbgUncWeapon = 0, dbgUncNotInBuffer = 0;
	RB_RHI_ResetShadowTallies( r );
	RB_RHI_PlanCubeDownscale( r, viewDef );	// r_shadowMapBudgetDownscale: fit this view's cubes to the cache budget
	if ( !r_skipInteractions.GetBool() ) {
		for ( viewLight_t *vLight = viewDef->viewLights; vLight; vLight = vLight->next ) {
			backEnd.vLight = vLight;

			// fogging / blend lights happen after shader passes (Chunk F)
			if ( vLight->lightShader->IsFogLight() || vLight->lightShader->IsBlendLight() ) {
				continue;
			}
			if ( !vLight->localInteractions && !vLight->globalInteractions && !vLight->translucentInteractions ) {
				continue;
			}
			dbgLit++;
			if ( !vLight->lightDef ) {
				dbgNoLightDef++;
			} else if ( vLight->lightDef->parms.parallel ) {
				dbgParallel++;
			} else if ( vLight->lightDef->parms.pointLight ) {
				dbgPoint++;
			} else {
				dbgProjected++;
				if ( !( vLight->globalShadows || vLight->localShadows ) ) {
					dbgNoShadow++;
				}
			}

			// DUDE Phase 3.5: choose the shadow technique for this light. Shadow maps
			// handle projected/spot lights (2D) and the budgeted top point lights
			// (cube); everything else — parallel lights, out-of-budget point lights —
			// falls back to stencil. That mix is exactly the free per-light selection.
			// Reading lightDef->parms here is a read-only frontend query.
			const lightShadowClass_t cls = RB_RHI_ClassifyLightShadow( r, vLight );
			// ReSTIR DI Stage D (r_rtReStirDIApply): when DI lights this view, a light the scene-light buffer covers
			// (the SAME membership the DI gather sampled - RB_RHI_SceneLightCovered) has its opaque world draws
			// done by the deferred apply. Skip ALL its shadow work (maps / cubes / stencil volumes / the blurred
			// ray mask) - only the view weapon + translucents still draw forward for it, and those take the
			// inline ray (mode 4) when the RT scene is live, else unshadowed. Lights outside the buffer (ambient,
			// no lightDef, beyond its capacity) take the normal path, so nothing is lit twice or by nobody.
			// r_rtReStirDIFlashDirect: the weapon lights too, when restir_di_flashdirect.frag shades them this view
			// an xray subview (RoE's x-ray screen, #45) shadows its lights the way the classic path does: only the
			// stencil volumes of the view's own interactions (the x-ray entities). Shadow maps, RT rays and the DI
			// apply see every caster of the light - the hidden bodies around the skeletons included - so the bones
			// came out shaded although texture/smf/skeleton is noShadows + noSelfShadow.
			const bool xrayView = viewDef->isXraySubview;
			const bool diCovered = !xrayView && RB_RHI_LightDeferred( viewDef, vLight );
			ictx.lightDiCovered = diCovered;	// purely DI: skip all forward work (no handover crossfade since R6)
			if ( ictx.lightDiCovered ) {
				RB_RHI_ResetLightShadowState();
				// the weapon's inline ray ONLY for a light that may shadow at all (noShadows parm / a shader that casts
				// none): the gather skips the ray for DUDE_LIGHT_NOSHADOWS lights and the normal path never shadows them,
				// but this branch traced for every covered light - a noShadows room light then blacked the weapon
				// wherever a wall or the player's own body sat between the gun and the light (2026-10-12)
				ictx.lightRtPoint = ( cls.lightMayShadow && ictx.interactionRtProg != 0 && r->GetTlasAddress() != 0 );
				ictx.lightRange = cls.isPoint ? RB_RHI_PointLightRange( vLight ) : 0.0f;
				dbgDiCovered++;
			} else if ( xrayView ) {
				RB_RHI_ResetLightShadowState();		// stencil volumes only (useStencil below)
			} else {
				if ( rhiReStirDIApplyThisView ) {		// R1b diagnostics: why is this lit light still forward?
					if ( vLight->lightDef == NULL )								{ dbgUncNoDef++; }
					else if ( vLight->lightShader->IsAmbientLight() )				{ dbgUncAmbient++; }
					else if ( vLight->lightShader->IsFogLight() )					{ dbgUncFog++; }
					else if ( vLight->lightShader->IsBlendLight() )					{ dbgUncBlend++; }
					else if ( vLight->lightDef->parms.allowLightInViewID != 0 )		{ dbgUncWeapon++; }	// R6: weapon lights stay forward
					else { dbgUncNotInBuffer++; }	// never reached the buffer: dark this frame, suppressed in this view, beyond reach / capacity
				}
				// r_vkGpuTime 2 / crash checkpoints: the per-light shadow work (map / cube / sun renders, the
				// blurred ray mask) - a device-loss dump names it instead of the gap between two lights
				r->GpuScopeBegin( "light.shadow" );
				RB_RHI_SelectLightShadowTechnique( r, viewDef, vLight, cls, shadowMapProg,
				                                   shadowCubeProg, dbgShadowMapped );
				r->GpuScopeEnd();
			}

			const bool shadowMapped = ictx.lightShadowMapped || ictx.lightShadowCube || ictx.lightRtPoint;

			RB_RHI_LogLightShadowClass( viewDef, vLight, cls );

			// castsShadows / smEnabled / oversize drive the stencil-vs-map draw decision below
			const bool castsShadows = cls.castsShadows;
			const bool smEnabled    = cls.smEnabled;
			const bool oversize     = cls.oversize;

			// A light draws stencil shadow volumes when shadow mapping is fully off
			// (the vanilla path), OR when shadow mapping is on but this particular
			// light is an oversize "sun" routed to stencil (r_shadowMapStencilRadius).
			// That per-light mix is the free selection the interaction loop allows.
			// Everything else with a map draws unshadowed off the map; a light with
			// neither (out-of-budget point, parallel) still renders unshadowed.
			const bool useStencil = castsShadows && !shadowMapped && ( xrayView || !smEnabled || oversize ) && !ictx.lightDiCovered;
			if ( oversize && useStencil ) {
				dbgStencilBig++;
			}

			// the light's scissor, for EVERY light (cache + hardware). The classic loop set it only for
			// shadowed lights and left the rest to the per-surface compare in RB_CreateSingleDrawInteractions;
			// that compare trusts backEnd.currentScissor, which a target pass (shadow maps restore the
			// pre-pass rect on EndPass) or any cache-only reset can leave out of step with the GPU. An
			// unshadowed light whose first surface rect "equals" the stale cache then drew clipped to an
			// unrelated rect: straight-edged dark cuts in its light (issue #24 class).
			backEnd.currentScissor = vLight->scissorRect;
			if ( r_useScissor.GetBool() ) {
				r->SetScissor( viewDef->viewport.x1 + backEnd.currentScissor.x1,
				               viewDef->viewport.y1 + backEnd.currentScissor.y1,
				               backEnd.currentScissor.x2 + 1 - backEnd.currentScissor.x1,
				               backEnd.currentScissor.y2 + 1 - backEnd.currentScissor.y1 );
			}
			// stencil-clear setup: clear stencil only for the stencil path — the shadow-map
			// path never tests stencil.
			if ( castsShadows || shadowMapped || smEnabled ) {
				if ( useStencil ) {
					if ( qglClear != NULL ) {
						qglClear( GL_STENCIL_BUFFER_BIT );
					} else {
						// mid-pass, scissored stencil clear to the unshadowed value
						r->ClearStencilBuffer( 1 << ( glConfig.stencilBits - 1 ) );
					}
				}
			}
			if ( !useStencil && qglStencilFunc != NULL ) {
				// stencil always passes; visibility comes from the map (if any)
				qglStencilFunc( GL_ALWAYS, 128, 255 );
			}

			ictx.depthFuncBits = GLS_DEPTHFUNC_EQUAL;
			r->GpuScopeBegin( "light.interact" );		// opaque interactions (+ stencil volumes): named for r_vkGpuTime 2 / crash checkpoints
			if ( !useStencil ) {
				// shadow-mapped, or shadow mapping on but this light isn't mapped
				// (out-of-budget point, parallel, failed pass): draw unshadowed
				ictx.stencilState = rhi::SS_ALWAYS;
				RB_RHI_CreateDrawInteractions( vLight->localInteractions );
				RB_RHI_CreateDrawInteractions( vLight->globalInteractions );
			} else {
				// interactions depth-test EQUAL and stencil-test GEQUAL 128
				// against the volumes (StencilShadowPass sets the GL state)
				ictx.stencilState = rhi::SS_SHADOW_TEST;
				RB_RHI_StencilShadowPass( r, viewDef, vLight->globalShadows, shadowProg );
				RB_RHI_CreateDrawInteractions( vLight->localInteractions );
				RB_RHI_StencilShadowPass( r, viewDef, vLight->localShadows, shadowProg );
				RB_RHI_CreateDrawInteractions( vLight->globalInteractions );
			}
			r->GpuScopeEnd();

			// translucent surfaces never get stencil shadowed
			if ( r_skipTranslucent.GetBool() ) {
				continue;
			}
			if ( qglStencilFunc != NULL ) {
				qglStencilFunc( GL_ALWAYS, 128, 255 );
			}
			ictx.stencilState = rhi::SS_ALWAYS;
			ictx.depthFuncBits = GLS_DEPTHFUNC_LESS;
			r->GpuScopeBegin( "light.translucent" );	// translucent interactions + blood films
			RB_RHI_CreateDrawInteractions( vLight->translucentInteractions );
			// r_decalWetBlood: blood decals glint off this light as surfaces of their own
			RB_RHI_DrawFilmInteractions( r, viewDef, vLight );
			r->GpuScopeEnd();
		}
	}
	backEnd.vLight = NULL;
	ictx.lightDiCovered = false;
	if ( r_shadowMapDebug.GetInteger() > 0 && dbgDiCovered > 0 ) {
		common->Printf( "ReSTIR DI: %d of %d lit lights DI-covered this view (forward opaque draws + shadow work skipped)"
			" | still forward: ambient %d, fog %d, blend %d, no-lightDef %d, weapon %d, not-in-buffer %d"
			" (in-view lights the gather skipped: dark %d, suppressed %d, capacity %d, no-shader %d, fog/blend/ambient %d)\n",
			dbgDiCovered, dbgLit, dbgUncAmbient, dbgUncFog, dbgUncBlend, dbgUncNoDef, dbgUncWeapon, dbgUncNotInBuffer,
			s_diSkipDark, s_diSkipSuppressed, s_diSkipCapacity, s_diSkipNoShader, s_diSkipFogBlendAmb );
	}

	RB_RHI_LogShadowMapSummary( dbgLit, dbgProjected, dbgShadowMapped, dbgNoShadow,
	                            dbgPoint, dbgParallel, dbgNoLightDef, dbgStencilBig );
	RB_RHI_LogShadowCacheSummary();
	RB_RHI_VramWatch( r, viewDef );		// GitHub #4 / #30: one dudelog line when VRAM or the frame time runs away

	// shader passes run with stencil satisfied everywhere
	if ( qglStencilFunc != NULL ) {
		qglStencilFunc( GL_ALWAYS, 128, 255 );
	}
}

/*
=============================================================================

FOG AND BLEND LIGHTS

Fog and blend lights were the last fixed-function passes in the classic
renderer. They dual-texture straight to the framebuffer (projection/falloff
or fog ramp/enter) instead of interacting with the surface material, driven
by the fog/blendlight GLSL programs. This mirrors RB_STD_FogAllLights /
RB_FogPass / RB_BlendLight state bit for state bit; the texgen planes the old
path fed glTexGen now travel through RenderParams::texGen*.

=============================================================================
*/

/*
===================
RB_RHI_SetSurfScissor
===================
*/
static void RB_RHI_SetSurfScissor( rhi::RHI *r, const viewDef_t *viewDef, const drawSurf_t *surf ) {
	if ( r_useScissor.GetBool() && !backEnd.currentScissor.Equals( surf->scissorRect ) ) {
		backEnd.currentScissor = surf->scissorRect;
		r->SetScissor( viewDef->viewport.x1 + backEnd.currentScissor.x1,
		               viewDef->viewport.y1 + backEnd.currentScissor.y1,
		               backEnd.currentScissor.x2 + 1 - backEnd.currentScissor.x1,
		               backEnd.currentScissor.y2 + 1 - backEnd.currentScissor.y1 );
	}
}

/*
===================
RB_RHI_BlendLightChain

One surface chain for a blend-light stage. Mirrors RB_T_BlendLight: the
light's projection planes go to unit 0 (S/T/Q), the falloff plane to unit 1
(S; T is the constant 0.5 baked into blendlight.vert). backEnd.vLight must be
the current light.
===================
*/
static void RB_RHI_BlendLightChain( rhi::RHI *r, const viewDef_t *viewDef, const drawSurf_t *surf,
                                    rhi::ShaderHandle prog, int stateBits, const float color[4],
                                    idImage *projectionImage, idImage *falloffImage ) {
	for ( ; surf; surf = surf->nextOnLight ) {
		const srfTriangles_t *tri = surf->geo;
		if ( !tri->ambientCache && !tri->gpuSkinVB ) {
			continue;
		}

		float mvp[16];
		RB_RHI_SpaceMvp( viewDef, surf->space, mvp );

		// project the light frustum planes into this surface's local space
		idPlane lightProject[4];
		for ( int i = 0; i < 4; i++ ) {
			R_GlobalPlaneToLocal( surf->space->modelMatrix, backEnd.vLight->lightProject[i], lightProject[i] );
		}

		rhi::RenderParams parms;
		memset( &parms, 0, sizeof( parms ) );
		memcpy( parms.mvpMatrix, mvp, sizeof( parms.mvpMatrix ) );
		memcpy( parms.color, color, sizeof( parms.color ) );
		memcpy( parms.texGen0S, lightProject[0].ToFloatPtr(), 16 );
		memcpy( parms.texGen0T, lightProject[1].ToFloatPtr(), 16 );
		memcpy( parms.texGen0Q, lightProject[2].ToFloatPtr(), 16 );
		memcpy( parms.texGen1S, lightProject[3].ToFloatPtr(), 16 );

		RB_RHI_SetSurfScissor( r, viewDef, surf );

		rhi::BufferHandle ub;
		int uniOfs = r->AllocUniforms( &parms, sizeof( parms ), &ub );

		rhi::BufferHandle vb, ib;
		int vertOfs, idxOfs;
		RB_RHI_StreamAmbient( r, tri, vb, vertOfs, ib, idxOfs );
		// Roadmap B: a deformed surface draws its expanded buffer here too -- blend lights don't
		// fixed-function tessellate, but must modulate the same deformed geometry / sealed depth.
		bool useDeform = false;
		RB_RHI_TessOrDeform( surf, tri, useDeform );

		RB_RHI_BindUnit( 0, projectionImage );
		RB_RHI_BindUnit( 1, falloffImage );

		rhi::PipelineDesc pd;
		pd.stateBits = stateBits;
		pd.shader = prog;
		pd.vertexLayout = rhi::VL_DRAWVERT;
		pd.cullType = RB_RHI_CullFor( viewDef, CT_FRONT_SIDED );
		r->BindPipeline( pd );

		rhi::DrawArgs da;
		memset( &da, 0, sizeof( da ) );
		da.vertexBuffer = useDeform ? tri->tessDeformVB : vb;
		da.vertexOffset = useDeform ? 0 : vertOfs;
		da.indexBuffer = useDeform ? tri->tessDeformIB : ib;
		da.firstIndex = useDeform ? 0 : ( idxOfs / (int)sizeof( glIndex_t ) );
		da.indexCount = useDeform ? tri->tessDeformIndexes : tri->numIndexes;
		da.uniformBuffer = ub;
		da.uniformOffset = uniOfs;
		da.uniformSize = sizeof( parms );
		RB_RHI_VkTextures( da );		// VK: units 0/1 recorded by the binds above
		r->Draw( da );

		backEnd.pc.c_drawElements++;
		backEnd.pc.c_drawIndexes += tri->numIndexes;
	}
}

/*
===================
RB_RHI_BlendLight

Mirrors RB_BlendLight: for each live stage, dual-texture the projection and
falloff to the framebuffer over the light's interaction surfaces.
===================
*/
static void RB_RHI_BlendLight( rhi::RHI *r, const viewDef_t *viewDef, viewLight_t *vLight ) {
	if ( r_skipBlendLights.GetBool() || ( !vLight->globalInteractions && !vLight->localInteractions ) ) {
		return;
	}

	rhi::ShaderHandle prog = r->LoadShader( "blendlight" );
	const idMaterial *lightShader = vLight->lightShader;
	const float *regs = vLight->shaderRegisters;

	for ( int i = 0; i < lightShader->GetNumStages(); i++ ) {
		const shaderStage_t *stage = lightShader->GetStage( i );

		if ( !regs[stage->conditionRegister] ) {
			continue;
		}

		// texture-matrix (scrolling) blend-light projections are essentially
		// unused by stock content; drawn without the matrix until folded into
		// the projection planes (would need RB_BakeTextureMatrixIntoTexgen)
		if ( stage->texture.hasMatrix ) {
			RB_RHI_LogOnce( "blend light texture matrix" );
		}

		int stateBits = GLS_DEPTHMASK | stage->drawStateBits | GLS_DEPTHFUNC_EQUAL;

		// get the modulate values from the light, including alpha (unlike normal lights)
		float color[4];
		color[0] = regs[stage->color.registers[0]];
		color[1] = regs[stage->color.registers[1]];
		color[2] = regs[stage->color.registers[2]];
		color[3] = regs[stage->color.registers[3]];

		RB_RHI_BlendLightChain( r, viewDef, vLight->globalInteractions, prog, stateBits, color,
		                        stage->texture.image, vLight->falloffImage );
		RB_RHI_BlendLightChain( r, viewDef, vLight->localInteractions, prog, stateBits, color,
		                        stage->texture.image, vLight->falloffImage );
	}
}

/*
===================
RB_RHI_FogChain

One surface chain for a fog light. Mirrors RB_T_BasicFog: unit 0 is the fog
distance ramp (S = per-surface plane, T = constant 0.5), unit 1 the enter
fade (S = constant per viewer, T = per-surface top plane).
===================
*/
static void RB_RHI_FogChain( rhi::RHI *r, const viewDef_t *viewDef, const drawSurf_t *surf,
                             rhi::ShaderHandle prog, int stateBits, int cull, const float color[4],
                             const idPlane &fogPlane0, const idPlane &fogPlane2, float enterS,
                             bool allowTess ) {
	for ( ; surf; surf = surf->nextOnLight ) {
		const srfTriangles_t *tri = surf->geo;
		if ( !tri->ambientCache && !tri->gpuSkinVB ) {
			continue;
		}

		float mvp[16];
		RB_RHI_SpaceMvp( viewDef, surf->space, mvp );

		rhi::RenderParams parms;
		memset( &parms, 0, sizeof( parms ) );
		memcpy( parms.mvpMatrix, mvp, sizeof( parms.mvpMatrix ) );
		memcpy( parms.color, color, sizeof( parms.color ) );

		idPlane local;
		// unit 0 S: fog distance ramp (+0.5 to center the 128px ramp texture)
		R_GlobalPlaneToLocal( surf->space->modelMatrix, fogPlane0, local );
		local[3] += 0.5f;
		memcpy( parms.texGen0S, local.ToFloatPtr(), 16 );
		// unit 0 T: constant 0.5
		parms.texGen0T[3] = 0.5f;
		// unit 1 T: enter fade, per-surface top plane (+FOG_ENTER)
		R_GlobalPlaneToLocal( surf->space->modelMatrix, fogPlane2, local );
		local[3] += FOG_ENTER;
		memcpy( parms.texGen1T, local.ToFloatPtr(), 16 );
		// unit 1 S: enter fade, constant per viewer
		parms.texGen1S[3] = enterS;

		// DUDE tessellation: a character/monster surface was PN-tessellated (and
		// normal-displaced) in the depth prepass, so its z-buffer depth is the
		// tessellated depth. This fog interaction pass runs at DEPTHFUNC_EQUAL, so
		// it MUST tessellate the same way (fog.tesc/.tese mirror zfill) or every fog
		// fragment fails the equal test and the model renders un-fogged — a dark
		// silhouette in the fog. Never on the frustum-volume fill (allowTess false).
		idImage *bumpImg = NULL;
		bool useDeform = false;
		const bool tess = allowTess && RB_RHI_TessOrDeform( surf, tri, useDeform );
		if ( tess ) {
			RB_RHI_SetTessParms( parms );
			bumpImg = RB_RHI_TessBumpForZfill( surf, parms );	// sets bumpMatrix; fog.tese displaces
		}

		RB_RHI_SetSurfScissor( r, viewDef, surf );

		rhi::BufferHandle ub;
		int uniOfs = r->AllocUniforms( &parms, sizeof( parms ), &ub );

		rhi::BufferHandle vb, ib;
		int vertOfs, idxOfs;
		RB_RHI_StreamAmbient( r, tri, vb, vertOfs, ib, idxOfs );

		RB_RHI_BindUnit( 0, globalImages->fogImage );
		RB_RHI_BindUnit( 1, globalImages->fogEnterImage );
		if ( tess ) {
			RB_RHI_BindUnit( 2, bumpImg );	// fog.tese displacement source (unit 2; 0/1 are fog textures)
		}

		rhi::PipelineDesc pd;
		pd.stateBits = stateBits;
		pd.shader = prog;
		pd.vertexLayout = rhi::VL_DRAWVERT;
		pd.cullType = RB_RHI_CullFor( viewDef, cull );
		pd.tessellate = tess;
		RB_RHI_BindTessHeight( surf, tess );	// DUDE: unit 15 signed height (docs/tessellation.md)
		r->BindPipeline( pd );

		rhi::DrawArgs da;
		memset( &da, 0, sizeof( da ) );
		da.vertexBuffer = useDeform ? tri->tessDeformVB : vb;
		da.vertexOffset = useDeform ? 0 : vertOfs;
		da.indexBuffer = useDeform ? tri->tessDeformIB : ib;
		da.firstIndex = useDeform ? 0 : ( idxOfs / (int)sizeof( glIndex_t ) );
		da.indexCount = useDeform ? tri->tessDeformIndexes : tri->numIndexes;
		da.uniformBuffer = ub;
		da.uniformOffset = uniOfs;
		da.uniformSize = sizeof( parms );
		RB_RHI_VkTextures( da );		// VK: units 0/1 (+2 bump when tessellating) recorded by the binds above
		r->Draw( da );

		backEnd.pc.c_drawElements++;
		backEnd.pc.c_drawIndexes += tri->numIndexes;
	}
}

/*
===================
RB_RHI_FogLight

Mirrors RB_FogPass: dual-texture the fog ramp (unit 0) and enter fade
(unit 1) over the light's interaction surfaces, then the light frustum with
DEPTHFUNC_LESS so the far side of the fog volume is filled.
===================
*/
static void RB_RHI_FogLight( rhi::RHI *r, viewDef_t *viewDef, viewLight_t *vLight ) {
	const srfTriangles_t *frustumTris = vLight->frustumTris;
	// if we ran out of vertex cache memory, skip it
	if ( !frustumTris->ambientCache ) {
		return;
	}

	const idMaterial *lightShader = vLight->lightShader;
	const float *regs = vLight->shaderRegisters;
	// assume fog shaders have only a single stage
	const shaderStage_t *stage = lightShader->GetStage( 0 );

	float lightColor[4];
	lightColor[0] = regs[stage->color.registers[0]];
	lightColor[1] = regs[stage->color.registers[1]];
	lightColor[2] = regs[stage->color.registers[2]];
	lightColor[3] = regs[stage->color.registers[3]];

	// fog.frag builds alpha from the two ramps and multiplies rgb by u_color;
	// the old path set qglColor3fv so alpha stays 1 (density lives in
	// lightColor[3], and drives the ramp slope below — not u_color.a)
	float color[4] = { lightColor[0], lightColor[1], lightColor[2], 1.0f };

	// calculate the falloff planes
	float a;
	// if they left the default value on, set a fog distance of 500
	if ( lightColor[3] <= 1.0f ) {
		a = -0.5f / DEFAULT_FOG_DISTANCE;
	} else {
		// otherwise, distance = alpha color
		a = -0.5f / lightColor[3];
	}

	// unit-0 distance plane from the eye-space Z row of the world modelview
	const float *mv = viewDef->worldSpace.modelViewMatrix;
	idPlane fogPlane0( a * mv[2], a * mv[6], a * mv[10], a * mv[14] );

	// unit-1 enter fade: the "top" fade plane, and the eye's distance to it
	idPlane fogPlane2( 0.001f * vLight->fogPlane[0], 0.001f * vLight->fogPlane[1],
	                   0.001f * vLight->fogPlane[2], 0.001f * vLight->fogPlane[3] );
	float s = viewDef->renderView.vieworg * fogPlane2.Normal() + fogPlane2[3];
	float enterS = FOG_ENTER + s;

	rhi::ShaderHandle prog = r->LoadShader( "fog" );

	int stateEqual = GLS_DEPTHMASK | GLS_SRCBLEND_SRC_ALPHA | GLS_DSTBLEND_ONE_MINUS_SRC_ALPHA | GLS_DEPTHFUNC_EQUAL;
	// interaction chains run at DEPTHFUNC_EQUAL over real geometry -> allow tessellation
	// so PN-tessellated models fog against their own (tessellated) depth.
	RB_RHI_FogChain( r, viewDef, vLight->globalInteractions, prog, stateEqual, CT_FRONT_SIDED, color, fogPlane0, fogPlane2, enterS, true );
	RB_RHI_FogChain( r, viewDef, vLight->localInteractions, prog, stateEqual, CT_FRONT_SIDED, color, fogPlane0, fogPlane2, enterS, true );

	// the light frustum bounding planes aren't in the depth buffer, so use
	// DEPTHFUNC_LESS instead of EQUAL and draw the volume's far (back) side
	drawSurf_t ds;
	memset( &ds, 0, sizeof( ds ) );
	ds.space = &viewDef->worldSpace;
	ds.geo = frustumTris;
	ds.scissorRect = viewDef->scissor;
	int stateLess = GLS_DEPTHMASK | GLS_SRCBLEND_SRC_ALPHA | GLS_DSTBLEND_ONE_MINUS_SRC_ALPHA | GLS_DEPTHFUNC_LESS;
	// the frustum-volume fill is a synthetic worldspace hull, never a tessellated model
	RB_RHI_FogChain( r, viewDef, &ds, prog, stateLess, CT_BACK_SIDED, color, fogPlane0, fogPlane2, enterS, false );
}

/*
===================
RB_RHI_FogAllLights

Mirrors RB_STD_FogAllLights: after the interaction and ambient passes, add
every fog and blend light. Runs with the stencil test disabled (the classic
path guarantees no double-fogging by scissor alone).
===================
*/
void RB_RHI_FogAllLights( rhi::RHI *r, viewDef_t *viewDef ) {
	// note: r_skipFogLights skips the whole function (blend lights too) exactly
	// as legacy RB_STD_FogAllLights; r_skipBlendLights is checked per blend light
	if ( r_skipFogLights.GetBool() || r_showOverDraw.GetInteger() != 0 || viewDef->isXraySubview ) {
		return;
	}

	// GL: raw stencil-test disable around the pass; Vulkan pipelines carry
	// SS_DISABLED in their PipelineDesc already (the default)
	if ( qglDisable != NULL ) {
		qglDisable( GL_STENCIL_TEST );
	}

	for ( viewLight_t *vLight = viewDef->viewLights; vLight; vLight = vLight->next ) {
		backEnd.vLight = vLight;

		if ( vLight->lightShader->IsFogLight() ) {
			RB_RHI_FogLight( r, viewDef, vLight );
		} else if ( vLight->lightShader->IsBlendLight() ) {
			RB_RHI_BlendLight( r, viewDef, vLight );
		}
	}
	backEnd.vLight = NULL;

	if ( qglEnable != NULL ) {
		qglEnable( GL_STENCIL_TEST );
	}
}
