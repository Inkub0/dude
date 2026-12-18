/*
===========================================================================
Doom 3 GPL Source Code (see ArbProgram.cpp for license header)
===========================================================================
*/

// DUDE RHI command executor — Phase 3 Chunks C–F.
//
// Translates the idTech4 backend command list into RHI calls; this layer is
// what the Vulkan backend will reuse unchanged. Current coverage:
//   - 2D views (menu/console/HUD/loading): full old-style shader stage
//     rendering through the generic program
//   - 3D views: depth prepass + stencil shadows + interactions (RhiWorld.cpp),
//     ambient shader passes, fog + blend lights, then _currentRender
//     post-process surfaces (heat haze / RoE grabber warp) and the optional
//     DUDE film-grain / chromatic-aberration fullscreen pass
//   - RC_COPY_RENDER: explicit framebuffer-to-image copies
//
// Two acknowledged impurities, both bridged until Phase 4:
//   - engine textures bind via idImage::Bind() (core-safe since the
//     Image_load.cpp guards), not through DrawArgs::textures
//   - polygon offset / framebuffer copies are direct GL calls (need RHI
//     dynamic state / CopyFramebufferToImage in the Vulkan backend)

#include "sys/platform.h"
#include "idlib/geometry/JointTransform.h"
#include "framework/FileSystem.h"
#include "framework/CmdSystem.h"
#include "renderer/RenderWorld_local.h"
#include "renderer/tr_local.h"
#include "renderer/VertexCache.h"
#include "renderer/Cinematic.h"
#include "renderer/rhi/RHI.h"
#include "renderer/rhi/GL3Local.h"
#include "renderer/rhi/RenderParams.h"
#include "renderer/rhi/RhiTess.h"
#include "renderer/rhi/ArbParamsBlock.h"
#include "renderer/rhi/MaterialIR.h"

#include "sys/sys_imgui.h"

// ---------------------------------------------------------------------------
// Active-backend selection (Phase 4 M0, docs/vulkan-backend.md). R_InitOpenGL
// records which RHI backend it brought up; the executor and every helper ask
// GetRHI() instead of naming one. Defaults to GL3 so tool code that runs before
// selection (and is already gated on glConfig.rhiBackend) can't dereference NULL.
// ---------------------------------------------------------------------------
namespace rhi {

static BackendType rhiActiveBackend = BT_GL3;

void SetActiveBackend( BackendType type ) {
	rhiActiveBackend = type;
}

BackendType GetActiveBackendType() {
	return rhiActiveBackend;
}

RHI *GetRHI() {
#ifdef DHEWM3_VULKAN
	if ( rhiActiveBackend == BT_VULKAN ) {
		RHI *vk = GetVulkanRHI();
		if ( vk ) {
			return vk;
		}
		// M0: the Vulkan backend doesn't exist yet; R_InitOpenGL never selects
		// BT_VULKAN, so this is a defensive fallback, not a live path.
	}
#endif
	return GetGL3RHI();
}

} // namespace rhi

// DUDE post-process toggles (defined in RenderSystem_init.cpp), improvements
// menu, default off — the fullscreen film-grain / chromatic-aberration pass
extern idCVar r_postFilmGrain;
extern idCVar r_postFilmGrainSize;
extern idCVar r_postChromaticAberration;
// DUDE CRT monitor post (r_postCrt): folded into the resolve on VK, a standalone swap pass on GL
extern idCVar r_postCrt;
extern idCVar r_postCrtScanline;
extern idCVar r_postCrtMask;
extern idCVar r_postCrtScanlinePixels;
extern idCVar r_postCrtCurvature;
extern idCVar r_postCrtVignette;
extern idCVar r_postCrtBrightness;
extern idCVar r_postCrtMaskSharp;
extern idCVar r_postCrtGlow;
extern idCVar r_postCrtGlowWidth;
// DUDE VHS tape post (r_postVhs): a swap-time pass before the CRT on GL; on VK the resolve writes
// rhiVhsRT and the VHS pass (with the CRT on top) writes the backbuffer
extern idCVar r_postVhsLines;
extern idCVar r_postVhsBleed;
extern idCVar r_postVhsSharpen;
extern idCVar r_postVhsSaturation;
extern idCVar r_postVhsNoise;
extern idCVar r_postVhsTracking;
extern idCVar r_postVhsDropouts;
extern idCVar r_rhiAA;
extern idCVar r_fxaaStrength;
extern idCVar r_hdrTonemap;
extern idCVar r_hdrExposure;
extern idCVar r_hdrGamma;
extern idCVar r_hdrDudeKnee;
extern idCVar r_hdrDudeDesat;
extern idCVar r_hdrDudeTint;
extern idCVar r_hdrOverbright;
extern idCVar r_hdrOverbrightSat;
extern idCVar r_hdrEyeAdaptation;
extern idCVar r_hdrEyeAdaptDebug;
extern idCVar r_hdrAdaptGrain;
extern idCVar r_hdrAdaptDesat;
extern idCVar r_hdrBloom;

// DUDE gamma/brightness in shader (RenderSystem_init.cpp). On the core context
// there is no fixed-function/ARB gamma and SDL3 has no hardware gamma ramp, so
// r_gammaInShader is applied as a final fullscreen pass (RB_RHI_GammaBrightness).
extern idCVar r_gammaInShader;
extern idCVar r_gamma;
extern idCVar r_brightness;

// DUDE berserk vision (RHI backends): a faithful port of the stock ARB material
// textures/decals/berserk (materials/decals.mtr). That material recursively re-samples the
// previous frame magnified ~3% about the centre (centerscale), gated by the berserk2
// texture's radial alpha (sharp centre, feedback edges) — the "streak zoom". Its recursive
// _scratch capture doesn't accumulate on the RHI path, so the exact same operations run
// every frame into a ping-pong render target instead (berserk_accum), and the display blit
// shows the accumulated buffer (the `berserk` builtin). Legacy keeps its original path.
// The look constants (0.95 centerscale per 60fps-frame, full mask feedback, full-res trail)
// are baked into the RB_RHI_BerserkAccum call below — tuned and locked, no user knobs.
// game-driven strength: 1 while berserk is active, ramps 1->0 over the 2s wind-down after it
// ends (PlayerView.cpp writes it, this backend reads it as both the intercept trigger and the
// wind-down fade). Not a user knob — the game<->renderer bridge that drives the effect.
idCVar r_berserkFade( "r_berserkFade", "0", CVAR_RENDERER | CVAR_FLOAT | CVAR_NOCHEAT,	// NOCHEAT: game-written; MP refuses cheat cvars
	"berserk vision effect strength (set by the game: 1 active, fading to 0 as berserk ends)" );

// DUDE: brightness scale for cube-map ("sheen") reflections on glass etc.
// (r_gl3ReflectionScale, defined in RenderSystem_init.cpp) — the enhancement
// backends light the scene brighter than the original renderer, so the
// environment-map reflection reads too strong; 0.7 (-30%) matches the legacy
// look, 1.0 leaves the cube untouched. Applied in RB_RHI_RenderTexgenStage.

static unsigned char *rbCaptureDest = NULL;

void RB_RHI_CaptureNextSwap( unsigned char *dest ) {
	rbCaptureDest = dest;
}

/*
=============
RB_RHI_CopyCurrentRender

Snapshot the framebuffer viewport into the oversized POT _currentRender
texture. Direct-GL idImage copy, core-safe like the depth capture in
RhiWorld (TODO(RHI): becomes CopyFramebufferToImage in the Vulkan backend).
=============
*/
static void RB_RHI_CopyCurrentRender( const viewDef_t *viewDef ) {
	globalImages->currentRenderImage->CopyFramebuffer( viewDef->viewport.x1, viewDef->viewport.y1,
		viewDef->viewport.x2 - viewDef->viewport.x1 + 1,
		viewDef->viewport.y2 - viewDef->viewport.y1 + 1, true );
}

// ---------------------------------------------------------------------------
// DUDE SMAA 1x (r_rhiAA 2, docs/antialiasing.md). Vendored reference
// implementation (neo/shaders/smaa.glsl); the two constant lookup textures
// ship as byte arrays and upload once as idImages.
// ---------------------------------------------------------------------------
#include "renderer/rhi/smaa/AreaTex.h"
#include "renderer/rhi/smaa/SearchTex.h"

static rhi::RenderTargetHandle	rhiSmaaEdgesRT = 0;		// RG edge mask (RGBA8)
static rhi::RenderTargetHandle	rhiSmaaWeightsRT = 0;	// blending weights (RGBA8)
static rhi::RenderTargetHandle	rhiSmaaSceneRT = 0;		// de-POT'd LDR scene copy (RGBA8)
static int rhiSmaaW = 0, rhiSmaaH = 0;
// The LUTs are NOT idImages: AreaTex is 160x560 and idImage::GenerateImage
// hard-errors on non-power-of-2 dimensions (vanilla mipmap/scaling assumptions).
// On GL3 they upload as raw NPOT GL textures (core GL 3.0+); on Vulkan they go
// through the RHI CreateTexture2D image path (qgl is NULL there, and VK has no
// power-of-2 restriction). Either way the handle rides DrawArgs::textures like the
// render-target images do — a raw GL name on GL3, an RHI ImageHandle on VK.
static rhi::ImageHandle rhiSmaaAreaTex = 0;
static rhi::ImageHandle rhiSmaaSearchTex = 0;

// target creation and the raw target-image binds in the SMAA draws bypass the
// idImage bind cache in backEnd.glState.tmu; invalidate it so the engine
// re-issues its binds (same fix as RB_RHI_ForgetTexBinds in RhiWorld.cpp)
static void RB_RHI_AAForgetTexBinds() {
	for ( int i = 0; i < MAX_MULTITEXTURE_UNITS; i++ ) {
		backEnd.glState.tmu[i].current2DMap = -1;
		backEnd.glState.tmu[i].current3DMap = -1;
		backEnd.glState.tmu[i].currentCubeMap = -1;
	}
}

// uploads one LUT as an uncompressed, unmipped RGBA8 GL texture. Binds on the
// current active unit, so callers must RB_RHI_AAForgetTexBinds() afterwards.
static GLuint RB_RHI_SmaaUploadLut( const byte *src, int srcChannels, int w, int h, GLint filter ) {
	byte *pic = (byte *)R_StaticAlloc( w * h * 4 );
	for ( int i = 0; i < w * h; i++ ) {
		pic[i*4+0] = src[i*srcChannels+0];
		pic[i*4+1] = srcChannels > 1 ? src[i*srcChannels+1] : 0;
		pic[i*4+2] = 0;
		pic[i*4+3] = 255;
	}
	GLuint tex = 0;
	qglGenTextures( 1, &tex );
	qglBindTexture( GL_TEXTURE_2D, tex );
	qglTexImage2D( GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, pic );
	qglTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter );
	qglTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter );
	qglTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE );
	qglTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE );
	qglBindTexture( GL_TEXTURE_2D, 0 );
	R_StaticFree( pic );
	return tex;
}

// Vulkan LUT upload: the same RG/R -> RGBA8 expansion as the GL path above, but
// through the RHI CreateTexture2D image path (qgl is NULL under VK). NPOT is fine
// (the p-o-2 restriction was idImage-only), and CreateTexture2D's blocking upload
// runs on its own uploadCb + fence, independent of the still-recording frame command
// buffer, so a first-use mid-frame upload is safe. Returns an RHI ImageHandle that
// rides DrawArgs::textures like the render-target images do.
static rhi::ImageHandle RB_RHI_SmaaUploadLutVk( rhi::RHI *r, const byte *src, int srcChannels, int w, int h, int filter ) {
	byte *pic = (byte *)R_StaticAlloc( w * h * 4 );
	for ( int i = 0; i < w * h; i++ ) {
		pic[i*4+0] = src[i*srcChannels+0];
		pic[i*4+1] = srcChannels > 1 ? src[i*srcChannels+1] : 0;
		pic[i*4+2] = 0;
		pic[i*4+3] = 255;
	}
	rhi::ImageHandle img = r->CreateTexture2D( w, h, pic, filter, TR_CLAMP, false );
	R_StaticFree( pic );
	return img;
}

// edges + weights targets (and the LDR scene copy when asked for), sized to the
// view; self-heals after a lost context the same way the SSR target does
static bool RB_RHI_EnsureSmaaTargets( rhi::RHI *r, int w, int h, bool needScene ) {
	const bool vkMode = ( rhi::GetActiveBackendType() == rhi::BT_VULKAN );
	if ( rhiSmaaEdgesRT && r->GetRenderTargetImage( rhiSmaaEdgesRT ) == 0 ) {
		rhiSmaaEdgesRT = rhiSmaaWeightsRT = rhiSmaaSceneRT = 0;	// lost context (vid_restart)
		rhiSmaaW = rhiSmaaH = 0;
		rhiSmaaAreaTex = rhiSmaaSearchTex = 0;	// the raw LUT names died with the context
	}
	if ( !rhiSmaaEdgesRT || rhiSmaaW != w || rhiSmaaH != h ) {
		if ( rhiSmaaEdgesRT )   { r->DestroyRenderTarget( rhiSmaaEdgesRT );   rhiSmaaEdgesRT = 0; }
		if ( rhiSmaaWeightsRT ) { r->DestroyRenderTarget( rhiSmaaWeightsRT ); rhiSmaaWeightsRT = 0; }
		if ( rhiSmaaSceneRT )   { r->DestroyRenderTarget( rhiSmaaSceneRT );   rhiSmaaSceneRT = 0; }
		rhiSmaaEdgesRT = r->CreateRenderTarget( rhi::IF_RGBA8, w, h );
		rhiSmaaWeightsRT = r->CreateRenderTarget( rhi::IF_RGBA8, w, h );
		RB_RHI_AAForgetTexBinds();		// create() disturbed unit 0's cached bind
		if ( !rhiSmaaEdgesRT || !rhiSmaaWeightsRT ) {
			rhiSmaaW = rhiSmaaH = 0;
			return false;
		}
		rhiSmaaW = w;
		rhiSmaaH = h;
	}
	if ( needScene && !rhiSmaaSceneRT ) {
		rhiSmaaSceneRT = r->CreateRenderTarget( rhi::IF_RGBA8, w, h );
		RB_RHI_AAForgetTexBinds();
		if ( !rhiSmaaSceneRT ) {
			return false;
		}
	}
	if ( !rhiSmaaAreaTex ) {
		// AreaTex is RG (two packed coverage areas), bilinear — SMAA
		// interpolates between sub-areas; SearchTex must be point-sampled
		if ( vkMode ) {
			rhiSmaaAreaTex = RB_RHI_SmaaUploadLutVk( r, areaTexBytes, 2, AREATEX_WIDTH, AREATEX_HEIGHT, TF_LINEAR );
			rhiSmaaSearchTex = RB_RHI_SmaaUploadLutVk( r, searchTexBytes, 1, SEARCHTEX_WIDTH, SEARCHTEX_HEIGHT, TF_NEAREST );
		} else {
			rhiSmaaAreaTex = RB_RHI_SmaaUploadLut( areaTexBytes, 2, AREATEX_WIDTH, AREATEX_HEIGHT, GL_LINEAR );
			rhiSmaaSearchTex = RB_RHI_SmaaUploadLut( searchTexBytes, 1, SEARCHTEX_WIDTH, SEARCHTEX_HEIGHT, GL_NEAREST );
			RB_RHI_AAForgetTexBinds();		// the uploads disturbed the active unit's cached bind
		}
	}
	return rhiSmaaAreaTex != 0 && rhiSmaaSearchTex != 0;
}

// The fullscreen NDC quad (two triangles, st 0..1, GL bottom-left origin, identity mvp)
// that every post pass draws. Streams it through the per-frame vertex/index ring and hands
// back the buffer handles + offsets; each caller supplies its own program, parms, scissor
// and texture binds.
static void RB_RHI_AllocFullscreenQuad( rhi::RHI *r, rhi::BufferHandle *vb, int *vertOfs,
                                        rhi::BufferHandle *ib, int *idxOfs ) {
	idDrawVert quad[4];
	memset( quad, 0, sizeof( quad ) );
	quad[0].xyz.Set( -1.0f, -1.0f, 0.0f ); quad[0].st[0] = 0.0f; quad[0].st[1] = 0.0f;
	quad[1].xyz.Set(  1.0f, -1.0f, 0.0f ); quad[1].st[0] = 1.0f; quad[1].st[1] = 0.0f;
	quad[2].xyz.Set(  1.0f,  1.0f, 0.0f ); quad[2].st[0] = 1.0f; quad[2].st[1] = 1.0f;
	quad[3].xyz.Set( -1.0f,  1.0f, 0.0f ); quad[3].st[0] = 0.0f; quad[3].st[1] = 1.0f;
	glIndex_t idx[6] = { 0, 1, 2, 0, 2, 3 };
	*vertOfs = r->AllocVertices( quad, sizeof( quad ), vb );
	*idxOfs = r->AllocIndices( idx, sizeof( idx ), ib );
}

// one fullscreen NDC quad through a SMAA program; tex0..tex2 are GL texture
// names — render-target images or the raw LUTs (0 = leave the unit alone)
static void RB_RHI_SmaaDraw( rhi::RHI *r, rhi::ShaderHandle prog, const rhi::RenderParams &parms,
                             rhi::ImageHandle tex0, rhi::ImageHandle tex1, rhi::ImageHandle tex2 = 0 ) {
	rhi::BufferHandle vb, ib, ub;
	int vertOfs, idxOfs;
	RB_RHI_AllocFullscreenQuad( r, &vb, &vertOfs, &ib, &idxOfs );
	int uniOfs = r->AllocUniforms( &parms, sizeof( parms ), &ub );

	rhi::PipelineDesc pd;
	pd.stateBits = GLS_DEPTHFUNC_ALWAYS | GLS_DEPTHMASK;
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
	da.textures[0] = tex0;
	da.textures[1] = tex1;
	da.textures[2] = tex2;
	r->Draw( da );

	backEnd.pc.c_drawElements++;
}

/*
=============
RB_RHI_SmaaEndUnitState

After a multi-unit SMAA draw the GL active unit is left on 1/2, and idImage::Bind
binds on the *active* unit while recording under currenttmu — the next
CopyFramebuffer (film grain's snapshot) would land its bind on the wrong unit and
then skip the "already bound" rebind on unit 0, sampling a stale SMAA target instead
of _currentRender. Leave the chain on unit 0 with the bind cache invalidated so every
following bind re-issues cleanly. VK has no active-unit state (each Draw fully
specifies its texture set) and gl3ActiveTexture is a NULL qgl pointer there, so skip it.
=============
*/
static void RB_RHI_SmaaEndUnitState( rhi::RHI *r ) {
	if ( rhi::GetActiveBackendType() != rhi::BT_VULKAN ) {
		RB_RHI_AAForgetTexBinds();
		rhi::gl3ActiveTexture( GL_TEXTURE0 );
		backEnd.glState.currenttmu = 0;
	}
}

/*
=============
RB_RHI_SmaaEdgesWeights

The first two SMAA 1x passes over an exact-size scene image: luma edge detection ->
blending weights (AreaTex/SearchTex LUTs on units 1/2), leaving the weights in
rhiSmaaWeightsRT for a following neighborhood-blend pass (either RB_RHI_SmaaChain's
blend, or the fused hdrresolve_smaa resolve). Both edge/weight targets discard on
non-edge pixels, so both are cleared. The caller must have run RB_RHI_EnsureSmaaTargets.
Does NOT restore unit state — the caller's blend pass is also multi-unit, so the shared
RB_RHI_SmaaEndUnitState runs once after it. Returns false if a shader/image is missing.
=============
*/
static bool RB_RHI_SmaaEdgesWeights( rhi::RHI *r, rhi::ImageHandle sceneImg, int w, int h ) {
	rhi::ShaderHandle edgesProg = r->LoadShader( "smaa_edges" );
	rhi::ShaderHandle weightsProg = r->LoadShader( "smaa_weights" );
	if ( !edgesProg || !weightsProg || !sceneImg ) {
		return false;
	}

	rhi::RenderParams parms;
	memset( &parms, 0, sizeof( parms ) );
	RB_RHI_IdentityMvp( parms.mvpMatrix );
	// SMAA_RT_METRICS
	parms.localParam0[0] = 1.0f / w;
	parms.localParam0[1] = 1.0f / h;
	parms.localParam0[2] = (float)w;
	parms.localParam0[3] = (float)h;

	rhi::ClearArgs clear;
	memset( &clear, 0, sizeof( clear ) );
	clear.color = true;

	// pass 1: luma edge detection
	r->BeginTargetPass( rhiSmaaEdgesRT, &clear );
	RB_RHI_SmaaDraw( r, edgesProg, parms, sceneImg, 0 );
	r->EndPass();

	// pass 2: blending weights (edge mask on 0, the two LUTs on 1/2)
	r->BeginTargetPass( rhiSmaaWeightsRT, &clear );
	RB_RHI_SmaaDraw( r, weightsProg, parms, r->GetRenderTargetImage( rhiSmaaEdgesRT ),
	                 rhiSmaaAreaTex, rhiSmaaSearchTex );
	r->EndPass();
	return true;
}

/*
=============
RB_RHI_SmaaChain

The three SMAA 1x passes over an exact-size scene image: edges+weights (above) then
neighborhood blend. outputRT 0 writes the resolved image to the backbuffer (LDR path;
the caller already set viewport/scissor); otherwise into the given float target (HDR).
Returns false (leaving the frame untouched) if anything is missing. The fused HDR path
(RB_RHI_HdrResolveSmaaFused) reuses RB_RHI_SmaaEdgesWeights and does the blend itself.
=============
*/
static bool RB_RHI_SmaaChain( rhi::RHI *r, rhi::ImageHandle sceneImg, rhi::RenderTargetHandle outputRT, int w, int h ) {
	rhi::ShaderHandle blendProg = r->LoadShader( "smaa_blend" );
	if ( !blendProg || !sceneImg ) {
		return false;
	}
	if ( !RB_RHI_SmaaEdgesWeights( r, sceneImg, w, h ) ) {
		return false;
	}

	rhi::RenderParams parms;
	memset( &parms, 0, sizeof( parms ) );
	RB_RHI_IdentityMvp( parms.mvpMatrix );
	// SMAA_RT_METRICS (the blend samples the weights + scene at texel offsets)
	parms.localParam0[0] = 1.0f / w;
	parms.localParam0[1] = 1.0f / h;
	parms.localParam0[2] = (float)w;
	parms.localParam0[3] = (float)h;

	// pass 3: neighborhood blend -> backbuffer or the HDR AA target
	if ( outputRT ) {
		r->BeginTargetPass( outputRT, NULL );
		RB_RHI_SmaaDraw( r, blendProg, parms, sceneImg, r->GetRenderTargetImage( rhiSmaaWeightsRT ) );
		r->EndPass();
	} else {
		RB_RHI_SmaaDraw( r, blendProg, parms, sceneImg, r->GetRenderTargetImage( rhiSmaaWeightsRT ) );
	}

	RB_RHI_SmaaEndUnitState( r );
	return true;
}

/*
=============
RB_RHI_SmaaPassLDR

SMAA over the finished LDR view: snapshot the backbuffer (POT _currentRender),
de-POT it into an exact-size scene target so the SMAA texel math is clean,
then run the chain back onto the backbuffer. Same viewport/scissor handling
as the FXAA path below.
=============
*/
static bool RB_RHI_SmaaPassLDR( rhi::RHI *r, const viewDef_t *viewDef ) {
	rhi::ShaderHandle copyProg = r->LoadShader( "smaa_copy" );
	if ( !copyProg ) {
		return false;
	}

	int w = viewDef->viewport.x2 - viewDef->viewport.x1 + 1;
	int h = viewDef->viewport.y2 - viewDef->viewport.y1 + 1;
	if ( !RB_RHI_EnsureSmaaTargets( r, w, h, true ) ) {
		return false;
	}

	RB_RHI_CopyCurrentRender( viewDef );

	int potW = globalImages->currentRenderImage->uploadWidth;
	int potH = globalImages->currentRenderImage->uploadHeight;

	rhi::RenderParams parms;
	memset( &parms, 0, sizeof( parms ) );
	RB_RHI_IdentityMvp( parms.mvpMatrix );
	parms.screenCorrection[0] = potW > 0 ? (float)w / potW : 1.0f;
	parms.screenCorrection[1] = potH > 0 ? (float)h / potH : 1.0f;

	rhi::gl3ActiveTexture( GL_TEXTURE0 );
	backEnd.glState.currenttmu = 0;
	globalImages->currentRenderImage->Bind();

	r->BeginTargetPass( rhiSmaaSceneRT, NULL );
	RB_RHI_SmaaDraw( r, copyProg, parms, 0, 0 );
	r->EndPass();

	// the last surface may have left a cropped scissor; cover the whole view
	r->SetScissor( tr.viewportOffset[0] + viewDef->viewport.x1,
	               tr.viewportOffset[1] + viewDef->viewport.y1, w, h );
	backEnd.currentScissor = viewDef->scissor;

	return RB_RHI_SmaaChain( r, r->GetRenderTargetImage( rhiSmaaSceneRT ), 0, w, h );
}

/*
=============
RB_RHI_AAPass

DUDE post-resolve antialiasing (FXAA) over the finished 3D view, run before any
2D/GUI so the HUD/menus stay crisp (shaders/fxaa.*). Opt-in via r_rhiAA; separate
from the hardware MSAA in r_multiSamples (which only covers backbuffer geometry
edges) — FXAA also smooths the specular/normal-map shimmer, at a slight softening.
Runs before RB_RHI_PostProcess so grain/chroma sit on top of the resolved image.
Same _currentRender snapshot + fullscreen-quad path as RB_RHI_PostProcess.
=============
*/
static void RB_RHI_AAPass( rhi::RHI *r, const viewDef_t *viewDef ) {
	if ( r_rhiAA.GetInteger() <= 0 ) {
		return;		// off → exact passthrough, skip the copy+draw entirely
	}

	// SMAA 1x; if its shaders/targets are unavailable fall through to FXAA
	if ( r_rhiAA.GetInteger() == 2 && RB_RHI_SmaaPassLDR( r, viewDef ) ) {
		return;
	}

	rhi::ShaderHandle prog = r->LoadShader( "fxaa" );
	if ( !prog ) {
		return;
	}

	// snapshot the finished 3D view (after fog and post-process surfaces)
	RB_RHI_CopyCurrentRender( viewDef );

	int w = viewDef->viewport.x2 - viewDef->viewport.x1 + 1;
	int h = viewDef->viewport.y2 - viewDef->viewport.y1 + 1;
	int potW = globalImages->currentRenderImage->uploadWidth;
	int potH = globalImages->currentRenderImage->uploadHeight;

	rhi::RenderParams parms;
	memset( &parms, 0, sizeof( parms ) );
	RB_RHI_IdentityMvp( parms.mvpMatrix );
	// content extent in the oversized POT texture; fxaa.frag samples st * screenCorrection
	parms.screenCorrection[0] = potW > 0 ? (float)w / potW : 1.0f;
	parms.screenCorrection[1] = potH > 0 ? (float)h / potH : 1.0f;
	// one screen texel in that same uv space, for the neighbour taps
	parms.localParam1[0] = potW > 0 ? 1.0f / potW : 0.0f;
	parms.localParam1[1] = potH > 0 ? 1.0f / potH : 0.0f;
	// subpixel smoothing amount (r_fxaaStrength); 0 = edge-only FXAA
	parms.localParam0[0] = r_fxaaStrength.GetFloat();

	// fullscreen NDC quad (identity mvp), st 0..1 with GL bottom-left origin
	// matching the framebuffer copy
	rhi::BufferHandle vb, ib, ub;
	int vertOfs, idxOfs;
	RB_RHI_AllocFullscreenQuad( r, &vb, &vertOfs, &ib, &idxOfs );
	int uniOfs = r->AllocUniforms( &parms, sizeof( parms ), &ub );

	// the last surface may have left a cropped scissor; cover the whole view
	r->SetScissor( tr.viewportOffset[0] + viewDef->viewport.x1,
	               tr.viewportOffset[1] + viewDef->viewport.y1, w, h );
	backEnd.currentScissor = viewDef->scissor;

	rhi::gl3ActiveTexture( GL_TEXTURE0 );
	backEnd.glState.currenttmu = 0;
	globalImages->currentRenderImage->Bind();

	rhi::PipelineDesc pd;
	pd.stateBits = GLS_DEPTHFUNC_ALWAYS | GLS_DEPTHMASK;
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
	r->Draw( da );

	backEnd.pc.c_drawElements++;
}

/*
=============
RB_RHI_PostProcess

DUDE film grain + chromatic aberration in one fullscreen pass over
_currentRender, run at the end of the 3D view before any 2D/GUI so the HUD is
never touched (shaders/postprocess.*). Both effects default off; strength 0
is an exact passthrough, so this is skipped unless a toggle is on.
=============
*/
static void RB_RHI_PostProcess( rhi::RHI *r, const viewDef_t *viewDef ) {
	float grain = r_postFilmGrain.GetFloat();
	float chroma = r_postChromaticAberration.GetFloat();
	if ( grain <= 0.0f && chroma <= 0.0f ) {
		return;
	}

	rhi::ShaderHandle prog = r->LoadShader( "postprocess" );
	if ( !prog ) {
		return;
	}

	// snapshot the finished 3D view (after fog and post-process surfaces)
	RB_RHI_CopyCurrentRender( viewDef );

	int w = viewDef->viewport.x2 - viewDef->viewport.x1 + 1;
	int h = viewDef->viewport.y2 - viewDef->viewport.y1 + 1;
	int potW = globalImages->currentRenderImage->uploadWidth;
	int potH = globalImages->currentRenderImage->uploadHeight;

	rhi::RenderParams parms;
	memset( &parms, 0, sizeof( parms ) );
	RB_RHI_IdentityMvp( parms.mvpMatrix );
	parms.screenCorrection[0] = potW > 0 ? (float)w / potW : 1.0f;
	parms.screenCorrection[1] = potH > 0 ? (float)h / potH : 1.0f;
	parms.windowCoord[2] = 0.5f;		// aberration center in uv
	parms.windowCoord[3] = 0.5f;
	parms.localParam0[0] = grain;
	parms.localParam0[1] = viewDef->floatTime;	// animated grain seed
	parms.localParam0[2] = chroma;
	parms.localParam1[0] = r_postFilmGrainSize.GetFloat();

	// fullscreen NDC quad (identity mvp), st 0..1 with GL bottom-left origin
	// matching the framebuffer copy
	rhi::BufferHandle vb, ib, ub;
	int vertOfs, idxOfs;
	RB_RHI_AllocFullscreenQuad( r, &vb, &vertOfs, &ib, &idxOfs );
	int uniOfs = r->AllocUniforms( &parms, sizeof( parms ), &ub );

	// the last surface may have left a cropped scissor; cover the whole view
	r->SetScissor( tr.viewportOffset[0] + viewDef->viewport.x1,
	               tr.viewportOffset[1] + viewDef->viewport.y1, w, h );
	backEnd.currentScissor = viewDef->scissor;

	rhi::gl3ActiveTexture( GL_TEXTURE0 );
	backEnd.glState.currenttmu = 0;
	globalImages->currentRenderImage->Bind();

	rhi::PipelineDesc pd;
	pd.stateBits = GLS_DEPTHFUNC_ALWAYS | GLS_DEPTHMASK;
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
	r->Draw( da );

	backEnd.pc.c_drawElements++;
}

/*
=============
RB_RHI_GammaBrightness

Apply r_gamma / r_brightness to the finished frame as one fullscreen pass over
the whole default framebuffer, right before the buffers are swapped. This is the
core-context equivalent of the legacy r_gammaInShader path: the fixed-function/
ARB fragment programs (draw_common.cpp) are never run here, and SDL3 offers no
hardware gamma ramp, so without this the gamma/brightness settings would do
nothing on the opengl3 renderer.

Runs after 3D + 2D/GUI/console (so the HUD and menus are corrected too, matching
hardware gamma) but before the ImGui settings overlay, so the F10 menu itself
stays at a stable, readable brightness while you drag the sliders. Skipped when
r_gammaInShader is off (hardware path) or when both values are identity, which
makes it a zero-cost no-op at the default settings.
=============
*/
// r_pbrDebugView shows stored material values (0..1) as greys: while it is up, the resolve and the
// gamma pass leave the frame untouched (no exposure, eye adaptation, bloom, grain, tonemap or gamma),
// so the grey on screen IS the value. The HUD is drawn without them too for that time.
static bool RB_RHI_DisplayTransformBypassed() {
	return r_pbrDebugView.GetInteger() > 0 && R_BackendSupportsEnhancements();
}

/*
=============
RB_RHI_FillCrtParms

Fill a RenderParams' crtParms/crtParms2 from the r_postCrt* cvars. Shared by the
Vulkan resolve fold (RB_RHI_HdrResolve) and the GL standalone pass (RB_RHI_CrtPass).
Returns false (leaving the slots untouched) when CRT is off, so the effect off is
bit-identical. See crt.glsl for what each slot means.
=============
*/
static bool RB_RHI_FillCrtParms( rhi::RenderParams &parms ) {
	const int mode = r_postCrt.GetInteger();
	if ( mode <= 0 ) {
		return false;
	}
	parms.crtParms[0] = (float)mode;
	parms.crtParms[1] = r_postCrtScanline.GetFloat();
	parms.crtParms[2] = r_postCrtMask.GetFloat();
	// scanline spacing in PHYSICAL display pixels, snapped to a whole pixel so the beam
	// period lands exactly on the panel grid — no beating / bleeding (gl_FragCoord is
	// display pixels at the resolve/swap). < 1 would disable scanlines in the shader.
	float scanlinePx = (float)idMath::Ftoi( r_postCrtScanlinePixels.GetFloat() + 0.5f );
	parms.crtParms[3] = scanlinePx < 1.0f ? 1.0f : scanlinePx;
	parms.crtParms2[0] = r_postCrtCurvature.GetFloat();
	parms.crtParms2[1] = r_postCrtVignette.GetFloat();
	parms.crtParms2[2] = r_postCrtBrightness.GetFloat();
	parms.crtParms2[3] = r_postCrtMaskSharp.GetFloat();
	parms.crtParms3[0] = r_postCrtGlow.GetFloat();
	parms.crtParms3[1] = r_postCrtGlowWidth.GetFloat();
	return true;
}

/*
=============
RB_RHI_VhsWanted / RB_RHI_FillVhsParms

DUDE VHS tape post (r_postVhs, docs/vhs-post.md). The pass is its own draw with its own shader
(vhs.frag), so its knobs ride the general slots instead of growing RenderParams:
  localParam0 = ( on, vertical lines, snow, tracking )
  localParam1 = ( dropouts, colour bleed, edge sharpening, saturation )
  windowCoord = ( time in seconds, 1 if the quad's uv.y 0 is the screen's TOP, -, - )
topDown: Vulkan post passes sampling a colour target cancel the scene flip, so their quad's
uv.y = 0 is the top of the screen; on GL it is the bottom. The head-switching tear must sit at
the bottom of the picture, so the shader needs to know.
=============
*/
static bool RB_RHI_VhsWanted() {
	return r_postVhs.GetInteger() > 0 && R_BackendSupportsEnhancements();
}

static void RB_RHI_FillVhsParms( rhi::RenderParams &parms, bool topDown ) {
	parms.localParam0[0] = 1.0f;
	parms.localParam0[1] = r_postVhsLines.GetFloat();
	parms.localParam0[2] = r_postVhsNoise.GetFloat();
	parms.localParam0[3] = r_postVhsTracking.GetFloat();
	parms.localParam1[0] = r_postVhsDropouts.GetFloat();
	parms.localParam1[1] = r_postVhsBleed.GetFloat();
	parms.localParam1[2] = r_postVhsSharpen.GetFloat();
	parms.localParam1[3] = r_postVhsSaturation.GetFloat();
	// the tape's clock: wraps every 10 minutes, which keeps float precision fine for the field hash
	parms.windowCoord[0] = (float)( Sys_Milliseconds() % 600000 ) * 0.001f;
	parms.windowCoord[1] = topDown ? 1.0f : 0.0f;
}

static void RB_RHI_GammaBrightness( rhi::RHI *r ) {
	if ( !r_gammaInShader.GetBool() ) {
		return;		// hardware-gamma path (GLimp_SetGamma) handles it
	}
	if ( RB_RHI_DisplayTransformBypassed() ) {
		return;
	}
	// An HDR tonemap curve is this frame's display transform; applying the user's
	// r_gamma/r_brightness on top of the tonemapped image skews it (same reason the VK
	// resolve skips its gamma fold while tonemapping), so skip this pass then.
	// (rbHdrFrameActive is declared below this function; use its header accessor.)
	if ( RB_RHI_HdrFrameActive() && r_hdrTonemap.GetInteger() >= 1 ) {
		return;
	}

	float gamma = r_gamma.GetFloat();
	float brightness = r_brightness.GetFloat();
	if ( gamma == 1.0f && brightness == 1.0f ) {
		return;		// identity → exact passthrough, skip the copy+draw entirely
	}

	rhi::ShaderHandle prog = r->LoadShader( "gammabrightness" );
	if ( !prog ) {
		return;
	}

	int w = glConfig.vidWidth;
	int h = glConfig.vidHeight;

	// snapshot the finished frame (3D + 2D/GUI/console) into the oversized POT
	// _currentRender texture, then correct it back onto the framebuffer
	globalImages->currentRenderImage->CopyFramebuffer( 0, 0, w, h, true );

	int potW = globalImages->currentRenderImage->uploadWidth;
	int potH = globalImages->currentRenderImage->uploadHeight;

	rhi::RenderParams parms;
	memset( &parms, 0, sizeof( parms ) );
	RB_RHI_IdentityMvp( parms.mvpMatrix );
	parms.screenCorrection[0] = potW > 0 ? (float)w / potW : 1.0f;
	parms.screenCorrection[1] = potH > 0 ? (float)h / potH : 1.0f;
	// mirror R_SetColorMappings: multiply by brightness (clamped), then pow(1/gamma)
	parms.localParam0[0] = brightness;
	parms.localParam0[1] = 1.0f / gamma;

	// fullscreen NDC quad (identity mvp), st 0..1 with GL bottom-left origin
	// matching the framebuffer copy
	rhi::BufferHandle vb, ib, ub;
	int vertOfs, idxOfs;
	RB_RHI_AllocFullscreenQuad( r, &vb, &vertOfs, &ib, &idxOfs );
	int uniOfs = r->AllocUniforms( &parms, sizeof( parms ), &ub );

	// the last view left its own viewport/scissor; cover the whole framebuffer
	r->SetViewport( 0, 0, w, h );
	r->SetScissor( 0, 0, w, h );
	backEnd.currentScissor.x1 = 0;
	backEnd.currentScissor.y1 = 0;
	backEnd.currentScissor.x2 = w - 1;
	backEnd.currentScissor.y2 = h - 1;

	rhi::gl3ActiveTexture( GL_TEXTURE0 );
	backEnd.glState.currenttmu = 0;
	globalImages->currentRenderImage->Bind();

	rhi::PipelineDesc pd;
	pd.stateBits = GLS_DEPTHFUNC_ALWAYS | GLS_DEPTHMASK;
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
	r->Draw( da );

	backEnd.pc.c_drawElements++;
}

/*
=============
RB_RHI_SwapPostPass

GL only: snapshot the finished frame (3D + 2D/GUI/console) into the oversized POT
_currentRender texture and redraw it onto the framebuffer through prog, with parms (the
caller's effect knobs; the screen-correction into the POT copy is filled here). Shared by the
swap-time VHS and CRT passes, modelled on RB_RHI_GammaBrightness. On Vulkan the scene image
isn't sampleable in place, so those effects run at the resolve instead.
=============
*/
static void RB_RHI_SwapPostPass( rhi::RHI *r, rhi::ShaderHandle prog, rhi::RenderParams &parms ) {
	int w = glConfig.vidWidth;
	int h = glConfig.vidHeight;

	// snapshot the finished frame (3D + 2D/GUI/console) into the oversized POT
	// _currentRender texture, then re-post it onto the framebuffer through the effect
	globalImages->currentRenderImage->CopyFramebuffer( 0, 0, w, h, true );

	int potW = globalImages->currentRenderImage->uploadWidth;
	int potH = globalImages->currentRenderImage->uploadHeight;

	RB_RHI_IdentityMvp( parms.mvpMatrix );
	parms.screenCorrection[0] = potW > 0 ? (float)w / potW : 1.0f;
	parms.screenCorrection[1] = potH > 0 ? (float)h / potH : 1.0f;

	// fullscreen NDC quad (identity mvp), st 0..1 with GL bottom-left origin
	rhi::BufferHandle vb, ib, ub;
	int vertOfs, idxOfs;
	RB_RHI_AllocFullscreenQuad( r, &vb, &vertOfs, &ib, &idxOfs );
	int uniOfs = r->AllocUniforms( &parms, sizeof( parms ), &ub );

	// the last view left its own viewport/scissor; cover the whole framebuffer
	r->SetViewport( 0, 0, w, h );
	r->SetScissor( 0, 0, w, h );
	backEnd.currentScissor.x1 = 0;
	backEnd.currentScissor.y1 = 0;
	backEnd.currentScissor.x2 = w - 1;
	backEnd.currentScissor.y2 = h - 1;

	rhi::gl3ActiveTexture( GL_TEXTURE0 );
	backEnd.glState.currenttmu = 0;
	globalImages->currentRenderImage->Bind();

	rhi::PipelineDesc pd;
	pd.stateBits = GLS_DEPTHFUNC_ALWAYS | GLS_DEPTHMASK;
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
	r->Draw( da );

	backEnd.pc.c_drawElements++;
}

/*
=============
RB_RHI_VhsPass

DUDE VHS tape post (r_postVhs), GL: the finished frame (scene + HUD) as a worn VHS recording
(shaders/vhs.*). Runs at swap BEFORE RB_RHI_CrtPass, so the CRT shows the tape. On Vulkan the
resolve feeds the same shader instead (RB_RHI_HdrResolve). Off = skipped entirely.
=============
*/
static void RB_RHI_VhsPass( rhi::RHI *r ) {
	if ( !RB_RHI_VhsWanted() || rhi::GetActiveBackendType() == rhi::BT_VULKAN ) {
		return;
	}
	rhi::ShaderHandle prog = r->LoadShader( "vhs" );
	if ( !prog ) {
		return;
	}
	rhi::RenderParams parms;
	memset( &parms, 0, sizeof( parms ) );
	RB_RHI_FillVhsParms( parms, false );		// GL: the quad's uv.y 0 is the bottom; crtParms stay 0 (CRT is its own pass)
	RB_RHI_SwapPostPass( r, prog, parms );
}

/*
=============
RB_RHI_CrtPass

DUDE CRT monitor post (r_postCrt): the outermost display transform over the finished
frame (3D + 2D/GUI/console), a clean-room aperture-grille / shadow-mask / slot-mask +
scanline simulation (shaders/crt.*). GL ONLY — like RB_RHI_GammaBrightness it snapshots
the backbuffer and redraws it, which the GL backend can do in place. On Vulkan the scene
image isn't sampleable in place, so the same effect is folded into RB_RHI_HdrResolve's
tail instead. Runs at swap, after gamma and the VHS pass, before the capture (so screenshots
match). mode 0 = exact passthrough: skipped entirely, so off is bit-identical.
=============
*/
static void RB_RHI_CrtPass( rhi::RHI *r ) {
	if ( r_postCrt.GetInteger() <= 0 ) {
		return;		// off → exact passthrough, skip the copy+draw entirely
	}
	// Vulkan folds CRT into the resolve (RB_RHI_HdrResolve); this standalone pass is GL-only.
	if ( rhi::GetActiveBackendType() == rhi::BT_VULKAN ) {
		return;
	}

	rhi::ShaderHandle prog = r->LoadShader( "crt" );
	if ( !prog ) {
		return;
	}
	rhi::RenderParams parms;
	memset( &parms, 0, sizeof( parms ) );
	RB_RHI_FillCrtParms( parms );
	RB_RHI_SwapPostPass( r, prog, parms );
}

/*
=============
RB_RHI_HdrBeginFrame / RB_RHI_HdrResolve

HDR render pipeline (r_hdr, docs/hdr-pipeline.md). When enabled, the whole frame
accumulates into a screen-sized RGBA16F scene buffer (with a depth-stencil attachment
for stencil shadows) instead of the 8-bit backbuffer, removing fog/gradient banding.
HdrBeginFrame routes rendering there right after BeginFrame; HdrResolve copies it back
onto the backbuffer at swap time, just before the gamma pass. Phase A is a straight
passthrough resolve (shaders/hdrresolve.*); Phase B folds exposure + tonemap into it.
=============
*/
static rhi::RenderTargetHandle	rhiHdrRT = 0;		// scene buffer (RGBA16F HDR, or RGBA8 for the VK off-HDR post pass) + depth-stencil
static rhi::RenderTargetHandle	rhiHdrAaRT = 0;		// FXAA/SMAA output ping (RGBA16F in HDR, RGBA8 for the VK off-HDR post pass; color only)
static int						rhiHdrW = 0, rhiHdrH = 0;	// the scene buffer's size = the WORLD render size (R_FsrWorldSize)
// DUDE FSR2 sub-native (r_renderScale, docs/fsr-temporal-pipeline.md): the display-size RGBA16F
// composite FSR2's output lands in and the HUD / 2D views then draw into (the scene/HUD reorder
// the copy-back stood in for at Native-AA); the resolve reads it. Only exists on FSR2 frames.
static rhi::RenderTargetHandle	rhiHdrCompositeRT = 0;
static int						rhiHdrCompW = 0, rhiHdrCompH = 0;
static bool						rbHdrCompositeActive = false;	// FSR2 ran: the frame target is the composite from here on
static bool						rbHdrCropFrame = false;			// the frame's world view went into a crop (RB_RHI_FrameHasWorldScene)
static bool						rbHdrCropMetered = false;		// that crop view's eye adaptation / bloom are measured
static bool						rbHdrRtFloat = false;			// rhiHdrRT is RGBA16F (HDR) vs RGBA8 (off-HDR post) — recreate on change
static bool						rbHdrAaFloat = false;			// rhiHdrAaRT is RGBA16F vs RGBA8 — must track rhiHdrRT's format
// DUDE VHS tape post (r_postVhs), Vulkan: the display-size target the resolve writes its finished,
// display-referred frame into, which the VHS pass then reads (a tape needs its neighbours along the
// line, and the backbuffer can't be sampled). RGBA16F so the resolve's dither survives. Exists only
// while r_postVhs is on.
static rhi::RenderTargetHandle	rhiVhsRT = 0;
static int						rhiVhsW = 0, rhiVhsH = 0;
static rhi::ImageHandle			rbEyeExposureImg = 0;			// B1 eye-adapt: 1x1 adapted exposure, measured at end of the primary 3D view, sampled by the resolve
static bool						rbHdrActiveThisFrame = false;	// scene post-target bound *right now* (view pass)
static bool						rbFsrRanThisFrame = false;		// FSR2 resolved this frame's scene (R1/C2): RCAS replaces FXAA/SMAA at the resolve
static bool						rbHdrFrameActive = false;		// this whole frame is a true float-HDR frame
static bool						rbBerserkFrame = false;			// berserk material seen this frame → radial-blur the _scratch blit
static bool						rbHelltimeFrame = false;		// bloodorbN hell-time material seen this frame
static int						rbHelltimeLevel = 0;			// 0/1/2 = HELLTIME/BERSERK/INVULNERABILITY (from the bloodorbN name)

/*
=============
RB_RHI_HdrCaptureActive / RB_RHI_HdrFrameActive

Two separate signals the shared idImage::CopyFramebuffer needs to snapshot
_currentRender correctly in HDR mode — kept apart so the capture format never flips
mid-frame (a format flip forces a full-screen texture realloc; flipping it every
frame between the view's float capture and the post-resolve gamma pass' 8-bit capture
was a ~18ms/frame stall):

  HdrCaptureActive - the float scene FBO is the bound *read source* right now (view
    pass, between HdrBeginFrame and HdrResolve). Selects the read buffer:
    GL_COLOR_ATTACHMENT0 while true, GL_BACK once the backbuffer is rebound. Cleared
    at resolve. False on the legacy backend / when target creation failed, where the
    backbuffer is bound and GL_COLOR_ATTACHMENT0 would be invalid.

  HdrFrameActive - this is an HDR frame, true for its *entire* duration including the
    post-resolve gamma/screenshot passes. Selects the capture *format* (RGBA16F), so
    _currentRender stays one format all frame and doesn't thrash-realloc. The gamma
    pass captures the 8-bit backbuffer into that RGBA16F texture (a harmless upconvert)
    rather than forcing it back to RGBA8.
=============
*/
bool RB_RHI_HdrCaptureActive( void ) {
	return rbHdrActiveThisFrame;
}

bool RB_RHI_HdrFrameActive( void ) {
	return rbHdrFrameActive;
}

/*
=============
RB_RHI_FrameHasWorldScene

True if this frame renders a real fullscreen 3D world view (gameplay, or a level
frozen behind the in-game menu). HDR exists to de-band that scene's lighting/fog
gradients; a worldless frame — the main menu, the load/save GUI, cinematics — has
none of that, and its only 3D content (the cropped menu-planet renderDef) is a
subview and not fullscreen. Routing such a frame through the float buffer + dither
resolve lifts near-black detail (the menu planet's dark limb) into visibility
through the translucent menu buttons, so we keep those frames on the vanilla 8-bit
path. Same fullscreen-and-not-subview test RB_RHI_DrawView uses for the post chain.

DUDE: WORLD_SCENE_CROP - no full-window view, but the game rendered its world view into a crop
(viewDef_t::isCropView: Quake 4's double vision, RoE / Lost Mission's g_lowresFullscreenFX) and
stretches it over the screen in 2D. Such a frame is gameplay too: without HDR the blur's seconds
lost the tone map and r_hdrExposure (bright fire looked hotter). Only a list that is presented
counts: CaptureRenderToFile issues swap-less lists (savegame previews, PDA objective shots) that
read the backbuffer straight back, so they stay on it.
=============
*/
enum { WORLD_SCENE_NONE, WORLD_SCENE_WINDOW, WORLD_SCENE_CROP };
static int RB_RHI_FrameHasWorldScene( const emptyCommand_t *cmds ) {
	bool crop = false;
	bool presented = false;
	for ( ; cmds; cmds = (const emptyCommand_t *)cmds->next ) {
		if ( cmds->commandId == RC_SWAP_BUFFERS ) {
			presented = true;
		}
		if ( cmds->commandId != RC_DRAW_VIEW ) {
			continue;
		}
		const viewDef_t *vd = ( (const drawSurfsCommand_t *)cmds )->viewDef;
		if ( !vd || !vd->viewEntitys || vd->isSubview ) {
			continue;
		}
		if ( vd->isWindowView ) {	// the primary scene view (set by RenderScene)
			return WORLD_SCENE_WINDOW;
		}
		if ( vd->isCropView ) {
			crop = true;
		}
	}
	return ( crop && presented ) ? WORLD_SCENE_CROP : WORLD_SCENE_NONE;
}

static void RB_RHI_HdrBeginFrame( rhi::RHI *r, const emptyCommand_t *cmds ) {
	rbHdrActiveThisFrame = false;
	rbFsrRanThisFrame = false;
	rbHdrFrameActive = false;
	rbHdrCompositeActive = false;
	rbHdrCropFrame = false;
	rbHdrCropMetered = false;

	// Tonemap follows the HDR toggle (the curve is meaningless — and unreachable in the greyed-out
	// combo — with r_hdr off). On the off edge clear it to faithful; on the on edge default it to
	// DUDE (our signature curve). Both act whatever flipped r_hdr (menu, console, preset). A
	// manual curve choice while HDR stays on persists; only an actual toggle re-defaults it. Init
	// prev=true so a config loaded with r_hdr 0 + a stale curve self-corrects and a saved r_hdr-on
	// curve is left alone (no false edge).
	static bool rbPrevHdr = true;
	const bool rbHdrNow = r_hdr.GetBool();
	if ( rbPrevHdr && !rbHdrNow && r_hdrTonemap.GetInteger() != 0 ) {
		r_hdrTonemap.SetInteger( 0 );			// HDR off -> faithful
	} else if ( !rbPrevHdr && rbHdrNow && r_hdrTonemap.GetInteger() == 0 ) {
		r_hdrTonemap.SetInteger( 5 );			// HDR on -> DUDE (our signature curve)
	}
	rbPrevHdr = rbHdrNow;

	// Baking a glass reflection probe (bakeGlassProbe, tr.takingEnvProbe): the six
	// 90-degree faces must be the clean scene, so they stay on the straight-to-
	// sceneColor path with no offscreen post target. Two reasons this matters:
	//   1. Fidelity — film grain / chromatic aberration / tonemapping belong on the
	//      final frame, not baked into a texture the live frame then samples *and*
	//      re-posts; the probe would double up (the buggy captures literally showed
	//      the HUD + aberration fringe of the frame behind the bake).
	//   2. Correctness — the probe renders at the tile size (r_ssrGlassProbeSize,
	//      e.g. 256) while the Vulkan scene image stays the swapchain size, so the
	//      offscreen target is sized to the tile but every GL->VK y-flip still uses
	//      sceneExtent (the window height). The scene then resolves/reads back out of
	//      register (the validation copy/blit/clear-attachment errors) and the probe
	//      face captured stale full-window content instead. The no-target path keeps
	//      all coordinates on one height (sceneExtent == sceneColor), like GL.
	if ( tr.takingEnvProbe ) {
		return;
	}

	// r_fsr (R1/C1, Vulkan only) forces the offscreen RGBA16F scene buffer on even with r_hdr off:
	// FSR2 (C2) wants an HDR scene, so r_fsr rides the same route-scene-into-rhiHdrRT path r_hdr uses
	// (which already de-bands and gates worldless frames out). At C1 this is the whole effect —
	// bit-identical to r_hdr on; the scene/HUD reorder + the FSR2 dispatch come in C2.
	const bool wantHdr = ( r_hdr.GetBool()
	                       || ( R_TemporalUpscaler() != TU_NONE && rhi::GetActiveBackendType() == rhi::BT_VULKAN ) )
	                     && R_BackendSupportsEnhancements();

	// Off-HDR post (Vulkan only): the GL backend runs film grain / chromatic
	// aberration per 3D view and gamma as a swap-time pass over the backbuffer, but
	// on Vulkan the scene lives in an offscreen image that isn't sampleable in place,
	// so those effects need the same route-the-scene-into-a-target-then-resolve flow
	// the HDR path uses — just at RGBA8 instead of RGBA16F. FXAA/SMAA ride the same
	// RGBA8 ping in this mode (see the AA scratch below). Engage it when any of grain /
	// chroma / in-shader gamma / AA is active so the resolve has somewhere to apply them.
	// When HDR is on, the float path already covers all of these.
	const bool vkMode = ( rhi::GetActiveBackendType() == rhi::BT_VULKAN );
	const bool gammaWanted = r_gammaInShader.GetBool()
		&& ( r_gamma.GetFloat() != 1.0f || r_brightness.GetFloat() != 1.0f );
	const bool ldrPostWanted = vkMode && !wantHdr
		&& ( r_postFilmGrain.GetFloat() > 0.0f || r_postChromaticAberration.GetFloat() > 0.0f
		     || gammaWanted || r_rhiAA.GetInteger() > 0 || r_postCrt.GetInteger() > 0
		     || r_postVhs.GetInteger() > 0 );

	if ( !wantHdr && !ldrPostWanted ) {
		return;		// off → the frame stays on the backbuffer exactly as before
	}

	// worldless frames (main menu, GUIs, cinematics) stay on the 8-bit path so the
	// float+dither resolve can't reveal near-black scene detail through translucent
	// 2D — e.g. the menu planet's dark limb showing through the LOAD GAME button
	const int worldScene = RB_RHI_FrameHasWorldScene( cmds );
	if ( worldScene == WORLD_SCENE_NONE ) {
		return;
	}

	// DUDE FSR2 sub-native (r_renderScale): the scene buffer is the WORLD render size -- the display
	// size unless the primary view was scaled (R_FsrWorldSize latches it per frame, the same
	// value RenderScene sized the viewport with). On an FSR2 frame the display-size composite
	// below receives FSR2's output and the HUD; at scale 1.0 both are the display size and the
	// frame is pixel-identical to the copy-back path this replaces.
	int w, h;
	R_FsrWorldSize( w, h );
	const bool wantFsr = wantHdr && R_TemporalUpscaler() != TU_NONE && vkMode;

	// (re)create on resolution change, a format change (HDR toggled on/off — the
	// off-HDR post target is RGBA8, the HDR one RGBA16F), or a lost context (vid_restart
	// wipes the backend's targets, so a stale handle reports a null image) — same idiom
	// as the SSAO targets in RhiWorld
	if ( rhiHdrRT && ( rhiHdrW != w || rhiHdrH != h || rbHdrRtFloat != wantHdr
	                   || r->GetRenderTargetImage( rhiHdrRT ) == 0 ) ) {
		r->DestroyRenderTarget( rhiHdrRT );
		rhiHdrRT = 0;
	}
	if ( !rhiHdrRT ) {
		rhiHdrRT = r->CreateRenderTargetColorDepthStencil( wantHdr ? rhi::IF_RGBA16F : rhi::IF_RGBA8, w, h );
		rhiHdrW = w;
		rhiHdrH = h;
		rbHdrRtFloat = wantHdr;
	}
	if ( !rhiHdrRT ) {
		return;		// creation failed (no RGBA16F support?) → fall back to the backbuffer
	}

	// the display-size HDR composite: FSR2's output + everything drawn after it (HUD, console,
	// menus over the game, in HDR as before). Freed when FSR2 is off, on resize, on context loss.
	const int dw = glConfig.vidWidth, dh = glConfig.vidHeight;
	if ( rhiHdrCompositeRT && ( !wantFsr || rhiHdrCompW != dw || rhiHdrCompH != dh
	                            || r->GetRenderTargetImage( rhiHdrCompositeRT ) == 0 ) ) {
		r->DestroyRenderTarget( rhiHdrCompositeRT );
		rhiHdrCompositeRT = 0;
	}
	if ( wantFsr && !rhiHdrCompositeRT ) {
		rhiHdrCompositeRT = r->CreateRenderTargetColorDepthStencil( rhi::IF_RGBA16F, dw, dh );
		rhiHdrCompW = dw;
		rhiHdrCompH = dh;
	}

	// AA scratch: a ping buffer so FXAA/SMAA (r_rhiAA) run scene->scene before the
	// resolve, keeping the anti-aliased image in the scene buffer's own format instead
	// of round-tripping the 8-bit _currentRender. It matches rhiHdrRT's format — RGBA16F
	// in HDR, RGBA8 in the VK off-HDR post pass — so it's recreated when that format flips.
	// Freed when AA turns off, on resize, on a format switch, or on context loss.
	const bool wantAa = ( wantHdr || ldrPostWanted ) && ( r_rhiAA.GetInteger() > 0 );
	if ( rhiHdrAaRT && ( !wantAa || rhiHdrW != w || rhiHdrH != h || rbHdrAaFloat != wantHdr
	                     || r->GetRenderTargetImage( rhiHdrAaRT ) == 0 ) ) {
		r->DestroyRenderTarget( rhiHdrAaRT );
		rhiHdrAaRT = 0;
	}
	if ( wantAa && !rhiHdrAaRT ) {
		rhiHdrAaRT = r->CreateRenderTarget( wantHdr ? rhi::IF_RGBA16F : rhi::IF_RGBA8, w, h );
		rbHdrAaFloat = wantHdr;
	}

	// DUDE VHS (r_postVhs), Vulkan: the display-size target the resolve writes for the VHS pass.
	// Freed when VHS turns off, on resize, on context loss. Creation failing just leaves VHS off.
	const bool wantVhs = vkMode && RB_RHI_VhsWanted();
	if ( rhiVhsRT && ( !wantVhs || rhiVhsW != dw || rhiVhsH != dh || r->GetRenderTargetImage( rhiVhsRT ) == 0 ) ) {
		r->DestroyRenderTarget( rhiVhsRT );
		rhiVhsRT = 0;
	}
	if ( wantVhs && !rhiVhsRT ) {
		rhiVhsRT = r->CreateRenderTarget( rhi::IF_RGBA16F, dw, dh );
		rhiVhsW = dw;
		rhiVhsH = dh;
	}

	// DUDE: a crop-view frame (Quake 4's double vision; WORLD_SCENE_CROP) never runs FSR2 - that
	// is built for one full-window view - but its 2D composite and HUD are drawn at the display
	// size. Under sub-native FSR2 the scene buffer is the smaller render size, so such a frame
	// draws into the display-size composite from the start (the crop fits: CropRenderSize limits it
	// to the render size); without the composite it stays on the 8-bit path, as before.
	if ( worldScene == WORLD_SCENE_CROP && wantFsr && ( w != dw || h != dh ) ) {
		if ( !rhiHdrCompositeRT ) {
			return;
		}
		r->SetFrameTarget( rhiHdrCompositeRT );
		rbHdrCompositeActive = true;
	} else {
		r->SetFrameTarget( rhiHdrRT );
	}
	rbHdrCropFrame = ( worldScene == WORLD_SCENE_CROP );
	rbHdrActiveThisFrame = true;
	rbEyeExposureImg = 0;		// B1: recomputed at the end of the primary 3D view (0 = use static exposure)
	// only a true float-HDR frame forces _currentRender to RGBA16F; the off-HDR post
	// target is RGBA8, so captures (glass refraction) keep the default 8-bit format
	rbHdrFrameActive = wantHdr;	// stays true past HdrResolve so _currentRender keeps one format all frame
}

// FXAA as a float->float pass (rhiHdrRT color -> rhiHdrAaRT), so the anti-aliased image
// stays in HDR and the resolve's chroma re-samples the AA'd result. Reuses fxaa.frag as-is:
// it samples whatever is bound to unit 0, with screenCorrection/texel set for an exact-size
// (non-POT) source. No-op unless FXAA is on and its scratch buffer exists.
static void RB_RHI_HdrFxaa( rhi::RHI *r ) {
	rhi::ShaderHandle prog = r->LoadShader( "fxaa" );
	if ( !prog || !rhiHdrRT || !rhiHdrAaRT ) {
		return;
	}
	int w = glConfig.vidWidth;
	int h = glConfig.vidHeight;

	rhi::RenderParams parms;
	memset( &parms, 0, sizeof( parms ) );
	RB_RHI_IdentityMvp( parms.mvpMatrix );
	// exact-size float source: content fills the whole [0,1], one texel = 1/dim
	parms.screenCorrection[0] = 1.0f;
	parms.screenCorrection[1] = 1.0f;
	parms.localParam1[0] = 1.0f / w;
	parms.localParam1[1] = 1.0f / h;
	parms.localParam0[0] = r_fxaaStrength.GetFloat();

	rhi::BufferHandle vb, ib, ub;
	int vertOfs, idxOfs;
	RB_RHI_AllocFullscreenQuad( r, &vb, &vertOfs, &ib, &idxOfs );
	int uniOfs = r->AllocUniforms( &parms, sizeof( parms ), &ub );

	r->BeginTargetPass( rhiHdrAaRT, NULL );		// bind the float ping, viewport = its size

	rhi::PipelineDesc pd;
	pd.stateBits = GLS_DEPTHFUNC_ALWAYS | GLS_DEPTHMASK;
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
	da.textures[0] = r->GetRenderTargetImage( rhiHdrRT );
	r->Draw( da );

	r->EndPass();		// back to the frame target (rhiHdrRT)
	backEnd.pc.c_drawElements++;
}

// SMAA as a float->float chain (rhiHdrRT color -> rhiHdrAaRT), the r_rhiAA 2
// counterpart of RB_RHI_HdrFxaa above. The float scene buffer is exact-size,
// so the chain samples it directly — no de-POT copy needed. Edge detection
// reads unclamped HDR luma, which merely over-detects on >1 highlights.
static bool RB_RHI_HdrSmaa( rhi::RHI *r ) {
	if ( !rhiHdrRT || !rhiHdrAaRT ) {
		return false;
	}
	int w = glConfig.vidWidth;
	int h = glConfig.vidHeight;
	if ( !RB_RHI_EnsureSmaaTargets( r, w, h, false ) ) {
		return false;
	}
	return RB_RHI_SmaaChain( r, r->GetRenderTargetImage( rhiHdrRT ), rhiHdrAaRT, w, h );
}

/*
=============
RB_RHI_HdrResolveSmaaFused

Fuses SMAA 1x's final neighborhood-blend pass INTO the HDR resolve: run edges+weights, then a
single hdrresolve_smaa pass reads the float scene + the weights, does the blend, and applies the
resolve's grain/gamma tail straight to the backbuffer. That drops the separate rhiHdrAaRT
round-trip the classic path needs (blend -> rhiHdrAaRT, then hdrresolve reads it back).

Eligible only when SMAA is the active AA (r_rhiAA 2). Returns false to fall through to the classic
path when ineligible or when a shader/target is unavailable; true when it has fully resolved the frame.

Chromatic aberration used to disqualify this path — it samples the resolved image at radial offsets,
which a single fused pass can't provide (it only has the AA'd colour at the current fragment). Chroma
now runs as a scene-only pass before the HUD (RB_RHI_ChromaticAberration), independent of the resolve,
so the fused path is eligible regardless of it. For zero-weight pixels the neighborhood blend is a
pass-through, so the fused output is bit-identical to the classic AA-pass + hdrresolve it replaces.
=============
*/
static bool RB_RHI_HdrResolveSmaaFused( rhi::RHI *r, int w, int h ) {
	if ( r_rhiAA.GetInteger() != 2 || !rhiHdrRT ) {
		return false;
	}
	// Eye adaptation (B1) and bloom (Phase C) are wired into the plain resolve only; fall through to
	// it so their samplers are bound. SMAA still applies there (unfused, via RB_RHI_HdrSmaa).
	if ( R_HdrEyeAdaptationWanted() || r_hdrBloom.GetFloat() > 0.0f ) {
		return false;
	}
	rhi::ShaderHandle prog = r->LoadShader( "hdrresolve_smaa" );
	if ( !prog ) {
		return false;
	}
	if ( !RB_RHI_EnsureSmaaTargets( r, w, h, false ) ) {
		return false;
	}
	if ( !RB_RHI_SmaaEdgesWeights( r, r->GetRenderTargetImage( rhiHdrRT ), w, h ) ) {
		return false;
	}

	// final fused pass: neighborhood blend + grain + gamma, scene(unit 0) + weights(unit 1) -> backbuffer
	r->SetFrameTarget( 0 );
	r->SetViewport( 0, 0, w, h );
	r->SetScissor( 0, 0, w, h );
	backEnd.currentScissor.x1 = 0;
	backEnd.currentScissor.y1 = 0;
	backEnd.currentScissor.x2 = w - 1;
	backEnd.currentScissor.y2 = h - 1;

	rhi::RenderParams parms;
	memset( &parms, 0, sizeof( parms ) );
	RB_RHI_IdentityMvp( parms.mvpMatrix );
	// SMAA_RT_METRICS (localParam0) — shared by the vertex offset and the blend
	parms.localParam0[0] = 1.0f / w;
	parms.localParam0[1] = 1.0f / h;
	parms.localParam0[2] = (float)w;
	parms.localParam0[3] = (float)h;
	// grain intensity + seed live in windowCoord.xy here (localParam0 is RT_METRICS, chroma is off);
	// grain size + gamma/brightness mirror RB_RHI_HdrResolve exactly (identity on GL, real on VK)
	parms.windowCoord[0] = r_postFilmGrain.GetFloat();
	parms.windowCoord[1] = (float)( Sys_Milliseconds() & 0xffff ) * 0.001f;
	parms.windowCoord[2] = r_hdrExposure.GetFloat();		// exposure (localParam0 is RT_METRICS)
	parms.localParam1[0] = r_postFilmGrainSize.GetFloat();
	parms.localParam1[1] = 1.0f;	// brightness (identity)
	parms.localParam1[2] = 1.0f;	// 1/gamma (identity)
	parms.localParam1[3] = (float)r_hdrTonemap.GetInteger();	// tonemap curve select
	parms.color[0] = r_hdrDudeKnee.GetFloat();		// DUDE tonemap knee (u_color is free in this pass)
	parms.color[1] = r_hdrDudeDesat.GetFloat();		// DUDE tonemap highlight desaturation
	parms.color[2] = r_hdrDudeTint.GetFloat();		// DUDE tonemap white-hot tint
	// Same gamma handling as RB_RHI_HdrResolve: while a tonemap curve is active the normal r_gamma
	// path is bypassed, so r_hdrGamma is the HDR display gamma on top of the curve here too.
	const bool rbFusedTonemapping = rbHdrFrameActive && r_hdrTonemap.GetInteger() >= 1;
	if ( rbFusedTonemapping ) {
		const float hg = r_hdrGamma.GetFloat();
		if ( hg > 0.0f && hg != 1.0f ) {
			parms.localParam1[2] = 1.0f / hg;
		}
	} else if ( rhi::GetActiveBackendType() == rhi::BT_VULKAN && r_gammaInShader.GetBool() ) {
		parms.localParam1[1] = r_brightness.GetFloat();
		parms.localParam1[2] = ( r_gamma.GetFloat() > 0.0f ) ? 1.0f / r_gamma.GetFloat() : 1.0f;
	}
	if ( RB_RHI_DisplayTransformBypassed() ) {		// r_pbrDebugView: show the stored values as they are
		parms.windowCoord[0] = 0.0f;	// grain
		parms.windowCoord[2] = 1.0f;	// exposure
		parms.localParam1[1] = 1.0f;	// brightness
		parms.localParam1[2] = 1.0f;	// 1/gamma
		parms.localParam1[3] = 0.0f;	// tonemap off
	}

	rhi::BufferHandle vb, ib, ub;
	int vertOfs, idxOfs;
	RB_RHI_AllocFullscreenQuad( r, &vb, &vertOfs, &ib, &idxOfs );
	int uniOfs = r->AllocUniforms( &parms, sizeof( parms ), &ub );

	rhi::PipelineDesc pd;
	pd.stateBits = GLS_DEPTHFUNC_ALWAYS | GLS_DEPTHMASK;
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
	da.textures[0] = r->GetRenderTargetImage( rhiHdrRT );
	da.textures[1] = r->GetRenderTargetImage( rhiSmaaWeightsRT );
	r->Draw( da );
	backEnd.pc.c_drawElements++;

	RB_RHI_SmaaEndUnitState( r );		// the scene+weights draw left GL on unit 1
	return true;
}

/*
=============
RB_RHI_HdrVhs

DUDE VHS tape post (r_postVhs), Vulkan: the last draw of the frame. The resolve has written the
finished, display-referred frame (scene + HUD, tonemapped, gamma'd, grained) into rhiVhsRT; this
reads it through the tape model (vhs.frag) onto the backbuffer and applies the CRT monitor on top
in the same pass when r_postCrt is on - tape first, then the tube, as on GL. Called by
RB_RHI_HdrResolve with the backbuffer bound again.
=============
*/
static void RB_RHI_HdrVhs( rhi::RHI *r, int w, int h ) {
	rhi::ShaderHandle prog = r->LoadShader( "vhs" );		// cached; the resolve already checked it loads
	if ( !prog ) {
		return;
	}
	r->SetViewport( 0, 0, w, h );
	r->SetScissor( 0, 0, w, h );
	backEnd.currentScissor.x1 = 0;
	backEnd.currentScissor.y1 = 0;
	backEnd.currentScissor.x2 = w - 1;
	backEnd.currentScissor.y2 = h - 1;

	rhi::RenderParams parms;
	memset( &parms, 0, sizeof( parms ) );
	RB_RHI_IdentityMvp( parms.mvpMatrix );
	parms.screenCorrection[0] = 1.0f;		// exact-size source
	parms.screenCorrection[1] = 1.0f;
	RB_RHI_FillVhsParms( parms, true );		// a VK post pass sampling a colour target: uv.y 0 = the top
	RB_RHI_FillCrtParms( parms );			// the CRT shows the tape (0 = off)

	rhi::BufferHandle vb, ib, ub;
	int vertOfs, idxOfs;
	RB_RHI_AllocFullscreenQuad( r, &vb, &vertOfs, &ib, &idxOfs );
	int uniOfs = r->AllocUniforms( &parms, sizeof( parms ), &ub );

	rhi::PipelineDesc pd;
	pd.stateBits = GLS_DEPTHFUNC_ALWAYS | GLS_DEPTHMASK;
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
	da.textures[0] = r->GetRenderTargetImage( rhiVhsRT );
	r->Draw( da );
	backEnd.pc.c_drawElements++;
}

static void RB_RHI_HdrResolve( rhi::RHI *r ) {
	if ( !rbHdrActiveThisFrame ) {
		return;
	}
	rbHdrActiveThisFrame = false;

	if ( !rhiHdrRT ) {
		r->SetFrameTarget( 0 );		// give up on HDR this frame, back to the backbuffer
		return;
	}

	int w = glConfig.vidWidth;
	int h = glConfig.vidHeight;

	// Eye adaptation (Phase B1): the adapted exposure was computed at the end of the primary 3D
	// view (scene-only, before the HUD/console). The resolve just samples that 1x1 here; 0 when
	// adaptation is off, so the static r_hdrExposure is used.
	rhi::ImageHandle eyeExposureImg = rbEyeExposureImg;
	// DUDE: a crop-view frame whose crop could not be metered holds the adapted exposure
	if ( eyeExposureImg == 0 && rbHdrCropFrame ) {
		eyeExposureImg = RB_RHI_EyeAdaptHeld( r );
	}

	// Fused SMAA resolve (chroma off): the neighborhood blend + grain/gamma tail in one pass,
	// dropping the rhiHdrAaRT round-trip. Falls through to the classic path when ineligible.
	// When FSR2 resolved this frame (R1/C2) its RCAS replaces FXAA/SMAA entirely — stacking
	// a second AA over the temporally-resolved image only softens it.
	// (the AA passes read the scene buffer: not on a frame that ended in the composite - FSR2 ran,
	// or a crop-view frame under sub-native FSR2 drew there from the start)
	// CRT post (r_postCrt) folds into the main resolve body below, not the fused SMAA
	// resolve — skip the fused fast path when CRT is on so the fold runs. Opt-in, so this
	// only diverges when CRT is active; off = the fused path is taken exactly as before.
	// DUDE VHS (r_postVhs), Vulkan: the resolve draws into rhiVhsRT and the VHS pass (with the CRT on
	// top) writes the backbuffer - so, like CRT, it needs the main resolve body, not the fused one.
	// Not under r_pbrDebugView, which shows the stored values untouched.
	const bool vhsVk = rhi::GetActiveBackendType() == rhi::BT_VULKAN && RB_RHI_VhsWanted() && rhiVhsRT != 0
		&& r->GetRenderTargetImage( rhiVhsRT ) != 0 && !RB_RHI_DisplayTransformBypassed()
		&& r->LoadShader( "vhs" ) != 0;		// checked up front: once the resolve writes rhiVhsRT, the pass must run
	if ( !rbFsrRanThisFrame && !rbHdrCompositeActive && r_postCrt.GetInteger() <= 0 && !vhsVk
	     && RB_RHI_HdrResolveSmaaFused( r, w, h ) ) {
		return;
	}

	rhi::ShaderHandle prog = r->LoadShader( "hdrresolve" );
	if ( !prog ) {
		r->SetFrameTarget( 0 );		// give up on HDR this frame, back to the backbuffer
		return;
	}

	// AA first (scene->scene into rhiHdrAaRT, in the scene buffer's own format — RGBA16F
	// in HDR, RGBA8 in the off-HDR post pass), so chroma below re-samples the anti-aliased
	// image; the resolve then reads the AA buffer instead of the raw scene buffer. Off → the
	// scratch buffer doesn't exist and we read the scene buffer directly. Mode 2 = SMAA,
	// falling back to FXAA if its shaders/targets are unavailable.
	// sub-native FSR2: the frame ended in the display-size composite, resolve THAT (film grain,
	// gamma, tonemap all run here at display pixels, after and outside the upscale)
	rhi::RenderTargetHandle sourceRT = rbHdrCompositeActive ? rhiHdrCompositeRT : rhiHdrRT;
	if ( !rbFsrRanThisFrame && !rbHdrCompositeActive && r_rhiAA.GetInteger() > 0 && rhiHdrAaRT ) {
		if ( r_rhiAA.GetInteger() != 2 || !RB_RHI_HdrSmaa( r ) ) {
			RB_RHI_HdrFxaa( r );
		}
		sourceRT = rhiHdrAaRT;
	}

	// back to the backbuffer, then blit the float scene buffer onto it
	r->SetFrameTarget( 0 );
	r->SetViewport( 0, 0, w, h );
	r->SetScissor( 0, 0, w, h );
	backEnd.currentScissor.x1 = 0;
	backEnd.currentScissor.y1 = 0;
	backEnd.currentScissor.x2 = w - 1;
	backEnd.currentScissor.y2 = h - 1;

	rhi::RenderParams parms;
	memset( &parms, 0, sizeof( parms ) );
	RB_RHI_IdentityMvp( parms.mvpMatrix );
	// film grain is folded into the resolve here (RB_RHI_PostProcess is skipped in HDR mode) so
	// it samples the smooth float buffer instead of the 8-bit _currentRender round-trip that was
	// re-banding the image. Chromatic aberration is NOT folded here anymore: it runs as a
	// scene-only pass at the end of the 3D view (RB_RHI_ChromaticAberration), before the HUD
	// composites into this buffer, so the RGB split no longer fringes the HUD / FPS counter.
	parms.localParam0[0] = r_hdrExposure.GetFloat();		// exposure, applied before the tonemap curve
	parms.localParam0[1] = r_postFilmGrain.GetFloat();
	parms.localParam0[2] = (float)( Sys_Milliseconds() & 0xffff ) * 0.001f;	// animated grain seed
	parms.localParam0[3] = r_hdrDudeTint.GetFloat();	// DUDE white-hot tint (chroma runs pre-HUD now, slot is free)
	parms.localParam1[0] = r_postFilmGrainSize.GetFloat();
	parms.localParam1[3] = (float)r_hdrTonemap.GetInteger();	// tonemap curve select
	parms.windowCoord[0] = ( eyeExposureImg != 0 ) ? 1.0f : 0.0f;	// eye-adapt flag: sample the 1x1 adapted exposure
	parms.windowCoord[1] = ( eyeExposureImg != 0 && r_hdrEyeAdaptDebug.GetBool() ) ? 1.0f : 0.0f;	// eye-adapt debug: overlay exposure/luma boxes
	parms.color[0] = ( h > 0 ) ? (float)w / (float)h : 1.777f;	// aspect for square debug boxes (u_color.x)
	parms.color[1] = r_hdrAdaptGrain.GetFloat();				// low-light grain boost at full brighten (u_color.y)
	parms.color[2] = r_hdrAdaptDesat.GetFloat();				// low-light desaturation at full brighten (u_color.z)
	// u_color.w: free. Bloom is no longer added here: RB_RHI_BloomComposite adds it into the scene
	// at the end of the 3D view, before the HUD / fades / letterbox bars cover it.
	parms.windowCoord[2] = r_hdrDudeKnee.GetFloat();	// DUDE tonemap knee (chroma runs pre-HUD, this slot is free)
	parms.windowCoord[3] = r_hdrDudeDesat.GetFloat();	// DUDE tonemap highlight desaturation
	// gamma / brightness: folded into the resolve on Vulkan (the backend has no separate
	// LDR gamma tail — RB_RHI_GammaBrightness only runs on GL). GL passes identity here so
	// its standalone gammabrightness pass at swap stays the single point of correction.
	parms.localParam1[1] = 1.0f;	// brightness (identity)
	parms.localParam1[2] = 1.0f;	// 1/gamma (identity)
	const bool rbTonemapping = rbHdrFrameActive && r_hdrTonemap.GetInteger() >= 1;
	if ( rbTonemapping ) {
		// The tonemap curve IS this frame's display transform, so the normal r_gamma path is
		// bypassed (GL standalone pass early-outs; VK fold skipped) to avoid skewing the calibrated
		// curve. Expose r_hdrGamma HERE instead — a display gamma on top of the curve, so HDR still
		// has a contrast/softness lever: >1 lifts shadows/midtones (softer, less punchy) and barely
		// moves the near-white highlights; 1 = off. Both backends; brightness stays the exposure knob.
		const float hg = r_hdrGamma.GetFloat();
		if ( hg > 0.0f && hg != 1.0f ) {
			parms.localParam1[2] = 1.0f / hg;
		}
	} else if ( rhi::GetActiveBackendType() == rhi::BT_VULKAN && r_gammaInShader.GetBool() ) {
		parms.localParam1[1] = r_brightness.GetFloat();
		parms.localParam1[2] = ( r_gamma.GetFloat() > 0.0f ) ? 1.0f / r_gamma.GetFloat() : 1.0f;
	}
	if ( RB_RHI_DisplayTransformBypassed() ) {		// r_pbrDebugView: show the stored values as they are
		parms.localParam0[0] = 1.0f;	// exposure
		parms.localParam0[1] = 0.0f;	// grain
		parms.localParam1[1] = 1.0f;	// brightness
		parms.localParam1[2] = 1.0f;	// 1/gamma
		parms.localParam1[3] = 0.0f;	// tonemap off
		parms.windowCoord[0] = 0.0f;	// no eye adaptation (and none of its low-light grain / desaturation)
		parms.windowCoord[1] = 0.0f;
		parms.color[3] = 0.0f;			// no bloom
	}

	// DUDE CRT monitor post (r_postCrt), Vulkan: folded in here — the scene image can't be
	// sampled in place for a standalone pass, and the HUD has already composited into the
	// source buffer, so this is the one full-frame (scene + HUD) point on VK. GL leaves these
	// zero (RB_RHI_CrtPass runs at swap instead); off = the crtParms stay the memset zero above.
	// Under VHS the CRT moves to the VHS pass below, after the tape.
	if ( rhi::GetActiveBackendType() == rhi::BT_VULKAN && !RB_RHI_DisplayTransformBypassed() && !vhsVk ) {
		RB_RHI_FillCrtParms( parms );
	}

	// fullscreen NDC quad, st 0..1 (the HDR target is exact screen size, so no NPOT correction)
	rhi::BufferHandle vb, ib, ub;
	int vertOfs, idxOfs;
	RB_RHI_AllocFullscreenQuad( r, &vb, &vertOfs, &ib, &idxOfs );
	int uniOfs = r->AllocUniforms( &parms, sizeof( parms ), &ub );

	// VHS: the finished frame goes to the tape's source target instead of the backbuffer
	if ( vhsVk ) {
		r->BeginTargetPass( rhiVhsRT, NULL );
	}

	rhi::PipelineDesc pd;
	pd.stateBits = GLS_DEPTHFUNC_ALWAYS | GLS_DEPTHMASK;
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
	da.textures[0] = r->GetRenderTargetImage( sourceRT );
	// unit 1 = the 1x1 adapted exposure (Phase B1); a valid dummy (the scene) when adaptation is
	// off, since the shader only samples it when the eye-adapt flag is set (windowCoord.x).
	da.textures[1] = ( eyeExposureImg != 0 ) ? eyeExposureImg : da.textures[0];
	r->Draw( da );

	backEnd.pc.c_drawElements++;

	if ( vhsVk ) {
		r->EndPass();		// back to the frame target (the backbuffer)
		RB_RHI_HdrVhs( r, w, h );
	}
}

/*
========================
RB_RHI_Shutdown

Strong teardown of the GL 3.3 core backend, called from the renderer while the GL
context is still current (vid_restart, before GLimp_Shutdown; and full renderer
shutdown). Switching backends via the Video-Options selector runs a vid_restart, and
without this the GL3 backend left residue: GL3Backend::Shutdown() was never called, so
its render-target table kept dead FBO/texture names from the destroyed context while the
cached client handles (HDR scene buffer, SSAO, SSR, shadow maps) still pointed at them.
A same-resolution switch then reused a dead framebuffer and the frame came up white or
garbled — intermittent because a differing resolution happened to force recreation.

Order matters: free the shadow caches and forget all client-side handles first (plain
CPU-side resets, no GL), then GL3Backend::Shutdown() deletes every GPU object in one
sweep over its table and marks itself uninitialised. Safe to call when the GL3 backend
was never brought up (legacy session): the cache free and GL3Backend::Shutdown() both
self-guard, and zeroing already-zero handles is a no-op.
========================
*/
void RB_RHI_Shutdown( void ) {
	RB_RHI_FreeShadowCubeCache();		// cube + 2D shadow caches, budget hysteresis (self-guards on context)
	RB_RHI_ResetWorldTargets();			// shadow map/pool + SSAO + SSR + normal handles

	// HDR scene buffer + FXAA float ping (this file's statics)
	rhiHdrRT = 0;
	rhiHdrAaRT = 0;
	rhiHdrW = rhiHdrH = 0;
	rhiHdrCompositeRT = 0;
	rhiHdrCompW = rhiHdrCompH = 0;
	rbHdrCompositeActive = false;
	rhiVhsRT = 0;
	rhiVhsW = rhiVhsH = 0;

	// SMAA edge/weight/scene targets + LUTs (this file's statics). On GL3 the LUTs
	// are raw GL names GL3Backend::Shutdown() doesn't track, so delete them here
	// (context still current); on VK they're RHI images the backend's own table sweep
	// below frees, so just forget the handles. They re-upload lazily next context.
	rhiSmaaEdgesRT = rhiSmaaWeightsRT = rhiSmaaSceneRT = 0;
	rhiSmaaW = rhiSmaaH = 0;
	if ( rhi::GetActiveBackendType() != rhi::BT_VULKAN ) {
		if ( rhiSmaaAreaTex )   { qglDeleteTextures( 1, &rhiSmaaAreaTex ); }
		if ( rhiSmaaSearchTex ) { qglDeleteTextures( 1, &rhiSmaaSearchTex ); }
	}
	rhiSmaaAreaTex = rhiSmaaSearchTex = 0;

	// deletes rings, VAOs, shader cache and every render target, then clears the
	// backend's table so any stale handle now resolves to a null image
	rhi::GetRHI()->Shutdown();
}

void RB_RHI_LogOnce( const char *what ) {
	static idStr logged;
	if ( logged.Find( what ) < 0 ) {
		logged += what;
		logged += ";";
		common->Printf( "RHI backend: %s (not rendered yet)\n", what );
	}
}

/*
=============
RB_RHI_SpaceMvp

MVP for a model space. The weapon/model depth hacks tweak the projection
matrix; the depth range half of those hacks stays in RB_Enter/LeaveDepthHack
(core-safe — they only call glDepthRange there).
=============
*/
void RB_RHI_SpaceMvp( const viewDef_s *viewDef, const viewEntity_t *space, float mvp[16] ) {
	if ( space->weaponDepthHack || space->modelDepthHack != 0.0f ) {
		float proj[16];
		memcpy( proj, viewDef->projectionMatrix, sizeof( proj ) );
		if ( space->weaponDepthHack ) {
			proj[14] *= 0.25f;
		} else {
			proj[14] -= space->modelDepthHack;
		}
		myGlMultMatrix( space->modelViewMatrix, proj, mvp );
	} else {
		myGlMultMatrix( space->modelViewMatrix, viewDef->projectionMatrix, mvp );
	}

	// Vulkan clip conventions (docs/vulkan-backend.md, decided 2026-08-02):
	// depth range remap z' = 0.5*(z + w) turns GL's -1..1 clip z into Vulkan's
	// 0..1 at the single point every RHI MVP flows through; the Y flip is the
	// backend's negative-height viewport, so the matrices stay comparable
	// with GL3 captures. Column-major GL layout: row 2 = m[2,6,10,14],
	// row 3 = m[3,7,11,15].
	if ( rhi::GetActiveBackendType() == rhi::BT_VULKAN ) {
		for ( int c = 0; c < 4; c++ ) {
			mvp[c * 4 + 2] = 0.5f * ( mvp[c * 4 + 2] + mvp[c * 4 + 3] );
		}
	}
}

/*
=============
RB_RHI_CullFor
=============
*/
int RB_RHI_CullFor( const viewDef_s *viewDef, int cullType ) {
	if ( viewDef->isMirror ) {
		if ( cullType == CT_FRONT_SIDED ) {
			return CT_BACK_SIDED;
		}
		if ( cullType == CT_BACK_SIDED ) {
			return CT_FRONT_SIDED;
		}
	}
	return cullType;
}

/*
=============
per-frame surface streaming with dedup

A surface referenced by several passes (depth fill, per-light interactions,
shader passes) is streamed into the rings once per frame. Entries are keyed
by the vertex-cache block and invalidated whenever a ring orphans its
storage (StreamGeneration) — offsets into orphaned storage must not be
reused for new draws.
=============
*/
struct streamedGeo_t {
	const void *		vertKey;	// vertex cache block
	const void *		idxKey;		// index array — NOT redundant: per-light
									// turbo shadow volumes share one doubled
									// vertex cache but have their own indexes
	rhi::BufferHandle	vb, ib;
	int					vertOfs, idxOfs;
};

static idList<streamedGeo_t>	rbStreamed;
static idHashIndex				rbStreamedHash;
static int						rbStreamedGen = -1;

static bool RB_RHI_StreamLookup( rhi::RHI *r, const void *vertKey, const void *idxKey, rhi::BufferHandle &vb, int &vertOfs, rhi::BufferHandle &ib, int &idxOfs ) {
	if ( r->StreamGeneration() != rbStreamedGen ) {
		rbStreamedGen = r->StreamGeneration();
		rbStreamed.Clear();
		rbStreamedHash.Free();
	}
	int hashKey = (int)( ( ( (uintptr_t)vertKey ^ (uintptr_t)idxKey ) >> 4 ) & 0x7fffffff );
	for ( int i = rbStreamedHash.First( hashKey ); i != -1; i = rbStreamedHash.Next( i ) ) {
		if ( rbStreamed[i].vertKey == vertKey && rbStreamed[i].idxKey == idxKey ) {
			vb = rbStreamed[i].vb;
			vertOfs = rbStreamed[i].vertOfs;
			ib = rbStreamed[i].ib;
			idxOfs = rbStreamed[i].idxOfs;
			return true;
		}
	}
	return false;
}

static void RB_RHI_StreamStore( rhi::RHI *r, const void *vertKey, const void *idxKey, rhi::BufferHandle vb, int vertOfs, rhi::BufferHandle ib, int idxOfs ) {
	// only cache if no ring wrapped during the writes — otherwise earlier
	// offsets may point into orphaned storage
	if ( r->StreamGeneration() != rbStreamedGen ) {
		return;
	}
	streamedGeo_t e;
	e.vertKey = vertKey;
	e.idxKey = idxKey;
	e.vb = vb;
	e.vertOfs = vertOfs;
	e.ib = ib;
	e.idxOfs = idxOfs;
	int index = rbStreamed.Append( e );
	rbStreamedHash.Add( (int)( ( ( (uintptr_t)vertKey ^ (uintptr_t)idxKey ) >> 4 ) & 0x7fffffff ), index );
}

// ---- Phase 2 GPU MD5 skinning (docs/gpu-offload-plan.md) ------------------------------------
// The front end (idMD5Mesh::UpdateSurface) records one job per visible skinned surface; the
// backend flushes them as compute dispatches in the pre-scene window, before the first pass
// opens (so the compute-write -> vertex-read barrier lands before any draw reads the buffer).
struct rbSkinJob_t {
	rhi::ShaderHandle	shader;
	rhi::BufferHandle	outVB, weights, wdesc, wstart, localTbn;
	rhi::BufferHandle	prevPos;			// skinned motion vectors: receives last frame's positions (0 = plain kernel)
	bool				prevPoseInVB;		// outVB still holds last frame's pose (skinned in consecutive frames)
	const void *		jointData;			// R_FrameAlloc snapshot, valid this frame
	int					numJoints;
	int					numOutVerts;
	float				skinScale;
	rhi::ShaderHandle	deriveShader;		// re-derive + weld second pass (r_gpuSkinDerive); 0 = keep the LBS bind TBN
	rhi::BufferHandle	domIdx, domScale, weldInfo, weldMembers;
};
static idList<rbSkinJob_t>	rbSkinJobs;

void RB_RHI_AddSkinJob( unsigned int shader, unsigned int outVB, int numOutVerts,
                        unsigned int weightsBuf, unsigned int wdescBuf, unsigned int wstartBuf, unsigned int localTbnBuf,
                        const void *jointData, int numJoints, float skinScale,
                        unsigned int prevPosBuf, bool prevPoseInVB,
                        unsigned int deriveShader, unsigned int domIdxBuf, unsigned int domScaleBuf,
                        unsigned int weldInfoBuf, unsigned int weldMembersBuf ) {
	rbSkinJob_t j;
	j.prevPos = prevPosBuf; j.prevPoseInVB = prevPoseInVB;
	j.shader = shader; j.outVB = outVB; j.numOutVerts = numOutVerts;
	j.weights = weightsBuf; j.wdesc = wdescBuf; j.wstart = wstartBuf; j.localTbn = localTbnBuf;
	j.jointData = jointData; j.numJoints = numJoints; j.skinScale = skinScale;
	j.deriveShader = deriveShader; j.domIdx = domIdxBuf; j.domScale = domScaleBuf;
	j.weldInfo = weldInfoBuf; j.weldMembers = weldMembersBuf;
	rbSkinJobs.Append( j );
}

// A compute input that lives for this frame's dispatches: a slice of the frame's storage ring (AllocStorage), or on a
// backend without the ring a BU_STORAGE buffer of its own, destroyed (fence-retired) once its dispatches are recorded.
// bytes is the range to bind either way: an owned buffer is exactly that long.
struct rbTransientStorage_t {
	rhi::BufferHandle	buf;
	int					ofs;
	int					bytes;
	bool				owned;
};

static bool RB_RHI_AcquireStorage( rhi::RHI *r, const void *data, int bytes, rbTransientStorage_t &s ) {
	s.bytes = bytes;
	s.ofs = r->AllocStorage( data, bytes, &s.buf );
	s.owned = false;
	if ( s.buf == 0 ) {
		s.buf = r->CreateBuffer( rhi::BU_STORAGE, bytes, data );
		s.ofs = 0;
		s.owned = true;
	}
	return s.buf != 0;
}

static void RB_RHI_ReleaseStorage( rhi::RHI *r, rbTransientStorage_t &s ) {
	if ( s.owned && s.buf ) {
		r->DestroyBuffer( s.buf );		// deferred / fence-retired: safe once its dispatches are recorded
	}
	s.buf = 0;	s.ofs = 0;	s.bytes = 0;	s.owned = false;
}

void RB_RHI_FlushSkinJobs( void ) {
	if ( rbSkinJobs.Num() == 0 ) {
		return;
	}
	rhi::RHI *r = rhi::GetRHI();
	if ( r ) {
		// The joint palette is per-ENTITY: UpdateSurface hands every sub-mesh job of an entity the SAME
		// snapshot pointer (jobs added contiguously), so upload it ONCE and reuse that buffer for the run
		// of jobs sharing it, instead of a create+upload+destroy per surface. Each Dispatch resolves the
		// buffer handle at record time and DestroyBuffer is fence-retired, so destroying the previous
		// run's buffer once its jobs are recorded is safe. A non-shared pointer simply starts a new run —
		// worst case this is the old per-job behaviour, never wrong. INPUT palette only; the per-surface
		// gpuSkinVB output each job writes is untouched (BDA/RTX-facing geometry stays per surface).
		// DUDE: the palette is a slice of this frame's storage ring (AllocStorage) - a CreateBuffer + DestroyBuffer
		// per animated entity per frame was ~330 buffers a second in a Quake 4 fight. A backend without the ring
		// (handle 0) keeps the buffer of its own.
		const void *curJointData = NULL;
		int curNumJoints = 0;
		rbTransientStorage_t joints = {};		// the palette of the current run of jobs
		for ( int i = 0; i < rbSkinJobs.Num(); i++ ) {
			const rbSkinJob_t &j = rbSkinJobs[i];
			if ( joints.buf == 0 || j.jointData != curJointData || j.numJoints != curNumJoints ) {
				RB_RHI_ReleaseStorage( r, joints );		// the prior run is fully recorded
				RB_RHI_AcquireStorage( r, j.jointData, j.numJoints * (int)sizeof( idJointMat ), joints );
				curJointData = j.jointData;
				curNumJoints = j.numJoints;
			}
			if ( !joints.buf ) {
				curJointData = NULL;			// creation failed; force a retry on the next job
				continue;
			}
			struct { unsigned int numVerts; float skinScale; unsigned int prevValid; } pc = { (unsigned int)j.numOutVerts, j.skinScale, j.prevPoseInVB ? 1u : 0u };
			rhi::ComputeArgs ca = {};
			ca.shader = j.shader;
			ca.storage[0] = joints.buf;
			ca.storageOffset[0] = joints.ofs;
			ca.storageRange[0] = joints.bytes;
			ca.storage[1] = j.weights;
			ca.storage[2] = j.wdesc;
			ca.storage[3] = j.wstart;
			ca.storage[4] = j.outVB;
			ca.storage[5] = j.localTbn;
			ca.storage[6] = j.prevPos;			// 0 with the plain kernel (binding 6 not declared there)
			ca.pushConstants = &pc;
			ca.pushConstantSize = (int)sizeof( pc );
			ca.groupsX = ( j.numOutVerts + 63 ) / 64; ca.groupsY = 1; ca.groupsZ = 1;
			ca.deferBarrier = true;				// one barrier for the whole batch, below
			r->Dispatch( ca );					// records on the frame cb, no trailing barrier; buffer reused across the entity's jobs
		}
		RB_RHI_ReleaseStorage( r, joints );			// the last run's palette
		// Barrier after the position pass. With no derive jobs this is the final compute->vertex/compute
		// barrier (the disjoint gpuSkinVB writes need no ordering between each other, only visibility
		// before the draws / RB_RHI_FlushTessJobs read them). With derive jobs it instead makes the posed
		// positions visible to the derive pass's compute READS below.
		r->PostComputeBarrier();

		// Second pass (r_gpuSkinDerive): re-derive N/T from the posed positions the pass above wrote and
		// weld the normal across each vertex's coincident group, overwriting the LBS bind TBN. Each job
		// reads/writes only its own gpuSkinVB (disjoint), reading neighbour verts within the same surface,
		// so they defer their barriers and share ONE trailing barrier making the derived TBN visible to the
		// draws (and to RB_RHI_FlushTessJobs' deform, which then subdivides on the pose-exact normals).
		// Weld the derived seam normals only when the user opts in (r_gpuSkinWeld, default OFF) AND PN
		// tessellation is active (the only place the weld helps). OFF: the bare per-vertex derive is
		// bit-identical to the CPU skinner at every tier, so the no-angle-gate weld's hard-edge rounding
		// (the shading "cut") never happens -- at the cost of tessellated seams being free to tear again.
		const unsigned int deriveWeld = ( r_gpuSkinWeld.GetBool() && ( r_tessellation.GetBool() || r_tessDeform.GetBool() ) ) ? 1u : 0u;
		bool anyDerive = false;
		for ( int i = 0; i < rbSkinJobs.Num(); i++ ) {
			const rbSkinJob_t &j = rbSkinJobs[i];
			if ( !j.deriveShader || !j.domIdx || !j.domScale || !j.weldInfo || !j.weldMembers ) {
				continue;
			}
			struct { unsigned int numVerts; unsigned int doWeld; } dpc = { (unsigned int)j.numOutVerts, deriveWeld };
			rhi::ComputeArgs da = {};
			da.shader = j.deriveShader;
			da.storage[0] = j.outVB;
			da.storage[1] = j.domIdx;
			da.storage[2] = j.domScale;
			da.storage[3] = j.weldInfo;
			da.storage[4] = j.weldMembers;
			da.pushConstants = &dpc;
			da.pushConstantSize = (int)sizeof( dpc );
			da.groupsX = ( j.numOutVerts + 63 ) / 64; da.groupsY = 1; da.groupsZ = 1;
			da.deferBarrier = true;				// one barrier for the whole derive batch, below
			r->Dispatch( da );
			anyDerive = true;
		}
		if ( anyDerive ) {
			r->PostComputeBarrier();			// derived TBN -> draws / tess-deform reads
		}
	}
	rbSkinJobs.SetNum( 0 );
}

// Roadmap B: compute deform-once tessellation jobs (docs/tessellation.md). Same record-in-front-end /
// dispatch-in-backend pattern as the skin jobs, flushed immediately AFTER them so the skin-write ->
// deform-read dependency is covered by the skin dispatch's trailing COMPUTE->COMPUTE barrier.
struct rbTessJob_t {
	rhi::ShaderHandle	shader;
	rhi::BufferHandle	srcVB;			// GPU source (gpuSkinVB); 0 => upload srcCpu instead
	const void *		srcCpu;			// R_FrameAlloc'd source verts (used when srcVB == 0)
	int					numSrcVerts;
	rhi::BufferHandle	outVB, barySeam, srcTri, height;
	int					numOutVerts;
	float				dispStrength;
	rhi::BufferHandle	prevPos;		// deform-once motion vectors: receives last frame's positions (0 = plain kernel)
	bool				prevPoseInVB;	// outVB still holds last frame's deformed pose
};
static idList<rbTessJob_t>	rbTessJobs;

void RB_RHI_AddTessJob( unsigned int shader, unsigned int srcVB, const void *srcCpu, int numSrcVerts,
                        unsigned int outVB, unsigned int barySeam, unsigned int srcTri, unsigned int height,
                        int numOutVerts, float dispStrength,
                        unsigned int prevPosBuf, bool prevPoseInVB ) {
	rbTessJob_t j;
	j.prevPos = prevPosBuf; j.prevPoseInVB = prevPoseInVB;
	j.shader = shader; j.srcVB = srcVB; j.srcCpu = srcCpu; j.numSrcVerts = numSrcVerts;
	j.outVB = outVB; j.barySeam = barySeam; j.srcTri = srcTri; j.height = height;
	j.numOutVerts = numOutVerts; j.dispStrength = dispStrength;
	rbTessJobs.Append( j );
}

// DUDE: GPU bake jobs (md5tessbake.comp) - one per mesh, the first time it is deformed (idMD5Mesh::BakeTessOnGpu)
struct rbTessBakeJob_t {
	rhi::ShaderHandle	shader;
	const void *		stSeam;			// Mem_Alloc16'd vec4 per output vertex, the job's to free (RB_RHI_FreeTessBakeJobs)
	int					numOutVerts;
	const void *		indexes;		// the mesh's triangle list (glIndex_t = int)
	int					numIndexes;
	rhi::BufferHandle	outBarySeam, outSrcTri, outHeight;
	rhi::ImageHandle	heightImage;	// 0 = no relief
	int					numTessVerts;
	int					level;
};
static idList<rbTessBakeJob_t>	rbTessBakeJobs;

void RB_RHI_AddTessBakeJob( unsigned int shader, const void *stSeam, int numOutVerts, const void *indexes, int numIndexes,
                            unsigned int outBarySeam, unsigned int outSrcTri, unsigned int outHeight, unsigned int heightImage,
                            int numTessVerts, int level ) {
	rbTessBakeJob_t j;
	j.shader = shader; j.stSeam = stSeam; j.numOutVerts = numOutVerts; j.indexes = indexes; j.numIndexes = numIndexes;
	j.outBarySeam = outBarySeam; j.outSrcTri = outSrcTri; j.outHeight = outHeight; j.heightImage = heightImage;
	j.numTessVerts = numTessVerts; j.level = level;
	rbTessBakeJobs.Append( j );
}

// the jobs' stSeam arrays, uploaded or not, then the list
static void RB_RHI_FreeTessBakeJobs( void ) {
	for ( int i = 0; i < rbTessBakeJobs.Num(); i++ ) {
		if ( rbTessBakeJobs[i].stSeam ) {
			Mem_Free16( (void *)rbTessBakeJobs[i].stSeam );
			rbTessBakeJobs[i].stSeam = NULL;
		}
	}
	rbTessBakeJobs.SetNum( 0 );
}

// the bakes, before the deforms that read their output
static void RB_RHI_FlushTessBakeJobs( rhi::RHI *r ) {
	if ( rbTessBakeJobs.Num() == 0 ) {
		return;
	}
	for ( int i = 0; i < rbTessBakeJobs.Num(); i++ ) {
		const rbTessBakeJob_t &j = rbTessBakeJobs[i];
		// the inputs: slices of this frame's storage ring (a buffer of their own where the backend has none)
		rbTransientStorage_t st, idx;
		const bool haveSt = RB_RHI_AcquireStorage( r, j.stSeam, j.numOutVerts * 16, st );
		const bool haveIdx = RB_RHI_AcquireStorage( r, j.indexes, j.numIndexes * (int)sizeof( int ), idx );
		if ( haveSt && haveIdx ) {
			struct { unsigned int numVerts; unsigned int level; unsigned int hasHeight; } pc =
				{ (unsigned int)j.numTessVerts, (unsigned int)j.level, j.heightImage != 0 ? 1u : 0u };
			rhi::ComputeArgs ca = {};
			ca.shader = j.shader;
			ca.storage[0] = st.buf;
			ca.storageOffset[0] = st.ofs;
			ca.storageRange[0] = st.bytes;
			ca.storage[1] = idx.buf;
			ca.storageOffset[1] = idx.ofs;
			ca.storageRange[1] = idx.bytes;
			ca.storage[2] = j.outBarySeam;
			ca.storage[3] = j.outSrcTri;
			ca.storage[4] = j.outHeight;
			// binding 8: no relief still needs a valid descriptor (the "never updated" validation error on
			// Quake 4's bump-less meshes): the flat height, what the draws bind for that case; the kernel's
			// hasHeight stays 0 so it is never sampled
			rhi::ImageHandle heightImg = j.heightImage;
			if ( heightImg == 0 ) {
				const idImage *flat = R_TessFlatHeightImage();
				heightImg = ( flat != NULL && flat->rhiHandle != 0 ) ? flat->rhiHandle : globalImages->whiteImage->rhiHandle;
			}
			ca.images[0] = heightImg;
			ca.pushConstants = &pc;
			ca.pushConstantSize = (int)sizeof( pc );
			ca.groupsX = ( j.numTessVerts + 63 ) / 64; ca.groupsY = 1; ca.groupsZ = 1;
			ca.deferBarrier = true;				// one barrier for all the bakes, below
			r->Dispatch( ca );
		}
		RB_RHI_ReleaseStorage( r, st );
		RB_RHI_ReleaseStorage( r, idx );
	}
	RB_RHI_FreeTessBakeJobs();
	r->PostComputeBarrier();					// the baked buffers -> the deform jobs' reads
}

void RB_RHI_FlushTessJobs( void ) {
	rhi::RHI *r = rhi::GetRHI();
	if ( r ) {
		RB_RHI_FlushTessBakeJobs( r );			// DUDE: first-use GPU bakes, ahead of the deforms reading them
	} else {
		RB_RHI_FreeTessBakeJobs();
	}
	if ( rbTessJobs.Num() == 0 ) {
		return;
	}
	if ( r ) {
		for ( int i = 0; i < rbTessJobs.Num(); i++ ) {
			const rbTessJob_t &j = rbTessJobs[i];
			rhi::BufferHandle srcBuf = j.srcVB;
			int srcOfs = 0, srcBytes = 0;		// 0 / 0 (whole buffer) for the gpuSkinVB source
			rbTransientStorage_t src = {};
			if ( srcBuf == 0 && j.srcCpu ) {
				// CPU source (gpuSkinning off): this frame's deformed verts, a slice of the frame's storage ring
				// (DUDE; a buffer of its own where the backend has no ring)
				RB_RHI_AcquireStorage( r, j.srcCpu, j.numSrcVerts * (int)sizeof( idDrawVert ), src );
				srcBuf = src.buf;	srcOfs = src.ofs;	srcBytes = src.bytes;
			}
			if ( srcBuf == 0 ) {
				continue;
			}
			struct { unsigned int numVerts; float dispStrength; unsigned int prevValid; } pc = { (unsigned int)j.numOutVerts, j.dispStrength, j.prevPoseInVB ? 1u : 0u };
			rhi::ComputeArgs ca = {};
			ca.shader = j.shader;
			ca.storage[0] = srcBuf;
			ca.storageOffset[0] = srcOfs;
			ca.storageRange[0] = srcBytes;
			ca.storage[1] = j.barySeam;
			ca.storage[2] = j.srcTri;
			ca.storage[3] = j.height;
			ca.storage[4] = j.outVB;
			ca.storage[5] = j.prevPos;			// 0 with the plain kernel (binding 5 not declared there)
			ca.pushConstants = &pc;
			ca.pushConstantSize = (int)sizeof( pc );
			ca.groupsX = ( j.numOutVerts + 63 ) / 64; ca.groupsY = 1; ca.groupsZ = 1;
			ca.deferBarrier = true;				// one barrier for the whole batch, below (each job writes its own outVB)
			r->Dispatch( ca );					// records on the frame cb, no trailing barrier
			RB_RHI_ReleaseStorage( r, src );
		}
		// single barrier making every deformed outVB visible to the draws that bind it
		r->PostComputeBarrier();
	}
	rbTessJobs.SetNum( 0 );
}

// Roadmap B: if this surface was deformed once this frame (Roadmap B) AND it is a classifier-approved
// tess candidate (the caller passes `tess`, from RB_RHI_TessellateSurf), rebind the draw to the
// pre-deformed expanded buffer + its expanded index count and disable fixed-function tess. Surfaces the
// tessellation list leaves flat (eyes, teeth, headgear, guns...) keep `tess` false here, so they NEVER draw the deformed
// buffer even though it may have been dispatched -- they render their base geometry, exactly as today.
void RB_RHI_ApplyDeform( const srfTriangles_s *tri, rhi::BufferHandle &vb, int &vertOfs,
                         rhi::BufferHandle &ib, int &idxOfs, int &idxCount, bool &tess ) {
	if ( tess && tri->tessDeformVB && tri->tessDeformIB ) {
		vb = tri->tessDeformVB; vertOfs = 0;
		ib = tri->tessDeformIB; idxOfs = 0;
		idxCount = tri->tessDeformIndexes;
		tess = false;						// deform-once supersedes the per-pass fixed-function tess
	}
}

/*
=============
RB_RHI_DeformSubStage

The custom-ARB / builtin-ARB / texgen sub-stage helpers below draw a single
material stage with no tesc/tese pipeline, so they cannot fixed-function
tessellate. But a mod's emissive stage (self-illum add, reflective cube, etc.)
on a deform-once BODY still has to track the SAME displaced silhouette the zfill
prepass + interactions drew from, or a DEPTHFUNC_EQUAL emissive fails EQUAL
against the deformed depth and drops out (and a cube/skybox texgen samples the
wrong surface). So redirect these draws to tri->tessDeformVB exactly like the
generic stage path and every other RHI pass. GPU skinning (gpuSkinVB) is already
handled upstream by RB_RHI_StreamAmbient, so this only adds the tess-deform case.
Returns the index count to draw (tessDeformIndexes when redirected, else numIndexes).
=============
*/
static int RB_RHI_DeformSubStage( const drawSurf_t *surf, rhi::BufferHandle &vb, int &vertOfs,
                                  rhi::BufferHandle &ib, int &idxOfs ) {
	const srfTriangles_t *tri = surf->geo;
	int idxCount = tri->numIndexes;
	bool tess = RB_RHI_TessellateSurf( surf, false );	// deform-once uses the non-blend classify
	RB_RHI_ApplyDeform( tri, vb, vertOfs, ib, idxOfs, idxCount, tess );
	return idxCount;
}

// Resolve this surface's indexes to a GPU buffer + byte offset. When the front
// end has a resident index VBO (tri->indexCache, populated only when
// r_useIndexBuffers is set — which the core profile forces on) draw it in
// place; otherwise stream the CPU index array into the ring for this frame.
static void RB_RHI_ResolveIndices( rhi::RHI *r, const srfTriangles_s *tri, rhi::BufferHandle &ib, int &idxOfs ) {
	if ( tri->indexCache && tri->indexCache->vbo ) {
		ib = tri->indexCache->vbo;
		idxOfs = (int)tri->indexCache->offset;
	} else {
		ib = 0;
		idxOfs = r->AllocIndices( tri->indexes, tri->numIndexes * (int)sizeof( glIndex_t ), &ib );
	}
}

void RB_RHI_StreamAmbient( rhi::RHI *r, const srfTriangles_s *tri, rhi::BufferHandle &vb, int &vertOfs, rhi::BufferHandle &ib, int &idxOfs ) {
	// Phase 2 GPU skinning: this surface (or the interaction copy that inherited it) was skinned
	// by the compute lane into a persistent vertex buffer — bind it directly. Indexes are static,
	// so they resolve the normal way. Preferred over ambientCache so every pass draws the GPU pose.
	if ( tri->gpuSkinVB ) {
		vb = tri->gpuSkinVB;
		vertOfs = 0;
		RB_RHI_ResolveIndices( r, tri, ib, idxOfs );
		return;
	}
	// static VBO fast path: the cache block already lives on the GPU (uploaded
	// once at level load, or by AllocFrameTemp for dynamic surfaces), so hand
	// back its handle and offset directly — no per-frame copy.
	if ( tri->ambientCache->vbo ) {
		vb = tri->ambientCache->vbo;
		vertOfs = (int)tri->ambientCache->offset;
		RB_RHI_ResolveIndices( r, tri, ib, idxOfs );
		return;
	}
	// system-memory fallback (ARB_vertex_buffer_object unavailable, or
	// r_useVertexBuffers 0): stream into the ring, deduped per frame
	if ( RB_RHI_StreamLookup( r, tri->ambientCache, tri->indexes, vb, vertOfs, ib, idxOfs ) ) {
		return;
	}
	// stream the whole cache block: several shadow/geometry paths put more
	// data in the cache than tri->numVerts suggests (e.g. the shared shadow
	// caches hold near+far vertex pairs), and the indexes address it
	const idDrawVert *ac = (idDrawVert *)vertexCache.Position( tri->ambientCache );
	vertOfs = r->AllocVertices( ac, tri->ambientCache->size, &vb );
	idxOfs = r->AllocIndices( tri->indexes, tri->numIndexes * (int)sizeof( glIndex_t ), &ib );
	RB_RHI_StreamStore( r, tri->ambientCache, tri->indexes, vb, vertOfs, ib, idxOfs );
}

void RB_RHI_StreamShadow( rhi::RHI *r, const srfTriangles_s *tri, rhi::BufferHandle &vb, int &vertOfs, rhi::BufferHandle &ib, int &idxOfs ) {
	// static VBO fast path (see RB_RHI_StreamAmbient)
	if ( tri->shadowCache->vbo ) {
		vb = tri->shadowCache->vbo;
		vertOfs = (int)tri->shadowCache->offset;
		RB_RHI_ResolveIndices( r, tri, ib, idxOfs );
		return;
	}
	if ( RB_RHI_StreamLookup( r, tri->shadowCache, tri->indexes, vb, vertOfs, ib, idxOfs ) ) {
		return;
	}
	const shadowCache_t *sc = (shadowCache_t *)vertexCache.Position( tri->shadowCache );
	vertOfs = r->AllocVertices( sc, tri->shadowCache->size, &vb );
	idxOfs = r->AllocIndices( tri->indexes, tri->numIndexes * (int)sizeof( glIndex_t ), &ib );
	RB_RHI_StreamStore( r, tri->shadowCache, tri->indexes, vb, vertOfs, ib, idxOfs );
}

/*
=============
RB_RHI_BindStageImage

Binds the stage image (or current cinematic frame) on texture unit 0.
=============
*/
// sentinel from RB_RHI_BindStageImage's Vulkan branch: this stage samples an
// engine capture image (_currentRender/_scratch/...) that has never been
// captured this session — the caller must skip the draw (a dummy bind would
// render the double-vision/berserk overlays as solid white/checker)
static const rhi::ImageHandle RHI_SKIP_STAGE_IMAGE = (rhi::ImageHandle)0xffffffffu;

static rhi::ImageHandle RB_RHI_BindStageImage( const shaderStage_t *pStage, const viewDef_t *viewDef ) {
	const textureStage_t *texture = &pStage->texture;

	// Vulkan backend (Phase 4 M2): no GL binds — demand-load through Bind()
	// (a no-op upload-trigger there) and hand the RHI image handle back for
	// DrawArgs::textures[0].
	if ( rhi::GetActiveBackendType() == rhi::BT_VULKAN ) {
		if ( texture->cinematic ) {
			// M5: per-frame video upload through the RHI staging path
			if ( r_skipDynamicTextures.GetBool() ) {
				return globalImages->defaultImage->rhiHandle;
			}
			cinData_t cin = texture->cinematic->ImageForTime( (int)( 1000 * ( viewDef->floatTime + viewDef->renderView.shaderParms[11] ) ) );
			if ( cin.image ) {
				globalImages->cinematicImage->UploadScratch( cin.image, cin.imageWidth, cin.imageHeight );
				if ( globalImages->cinematicImage->rhiHandle ) {
					return globalImages->cinematicImage->rhiHandle;
				}
			}
			globalImages->blackImage->Bind();
			return globalImages->blackImage->rhiHandle;
		}
		if ( texture->image == globalImages->currentRenderImage
		     || texture->image == globalImages->portalSkyImage
		     || texture->image == globalImages->currentDepthImage
		     || texture->image == globalImages->scratchImage
		     || texture->image == globalImages->scratchImage2
		     || texture->image == globalImages->accumImage ) {
			// capture images (M5): valid only once something captured into them
			if ( texture->image->rhiCaptured && texture->image->rhiHandle ) {
				return texture->image->rhiHandle;
			}
			return RHI_SKIP_STAGE_IMAGE;
		}
		if ( texture->image ) {
			texture->image->Bind();
			if ( texture->image->rhiHandle ) {
				return texture->image->rhiHandle;
			}
			globalImages->defaultImage->Bind();
			return globalImages->defaultImage->rhiHandle;
		}
		return 0;
	}

	rhi::gl3ActiveTexture( GL_TEXTURE0 );
	backEnd.glState.currenttmu = 0;		// keep idImage::Bind's per-tmu cache honest

	if ( texture->cinematic ) {
		if ( r_skipDynamicTextures.GetBool() ) {
			globalImages->defaultImage->Bind();
			return 0;
		}
		cinData_t cin = texture->cinematic->ImageForTime( (int)( 1000 * ( viewDef->floatTime + viewDef->renderView.shaderParms[11] ) ) );
		if ( cin.image ) {
			globalImages->cinematicImage->UploadScratch( cin.image, cin.imageWidth, cin.imageHeight );
		} else {
			globalImages->blackImage->Bind();
		}
	} else if ( texture->image ) {
		texture->image->Bind();
	}
	return 0;
}

/*
=============
RB_RHI_RenderCustomStage

newStage (custom ARB) drawn with its transpiled program pair. The ArbParams
fill mirrors RB_SetProgramEnvironment/Space and the legacy newStage path
(vertexParms -> program.local, fragmentProgramImages -> units).
=============
*/
static void RB_RHI_RenderCustomStage( rhi::RHI *r, const viewDef_t *viewDef, const drawSurf_t *surf,
                                      const shaderStage_t *pStage, rhi::ShaderHandle program, const float mvp[16],
                                      rhi::BufferHandle vb, int vertOfs, rhi::BufferHandle ib, int idxOfs ) {
	const srfTriangles_t *tri = surf->geo;
	const newShaderStage_t *ns = pStage->newStage;
	const float *regs = surf->shaderRegisters;

	rhi::ArbParams ap;
	memset( &ap, 0, sizeof( ap ) );
	memcpy( ap.mvpMatrix, mvp, sizeof( ap.mvpMatrix ) );
	memcpy( ap.modelViewMatrix, surf->space->modelViewMatrix, sizeof( ap.modelViewMatrix ) );
	memcpy( ap.projectionMatrix, viewDef->projectionMatrix, sizeof( ap.projectionMatrix ) );
	ap.textureMatrix[0] = ap.textureMatrix[5] = ap.textureMatrix[10] = ap.textureMatrix[15] = 1.0f;

	// RB_SetProgramEnvironment: env[0] = screen POT correction (both stages),
	// fragment env[1] = window coord scale, fragment env[22] = depth recips;
	// vertex env[1] = global view origin. _currentRender isn't captured yet
	// (Chunk F), so fall back to viewport size while uploadWidth is 0.
	int w = viewDef->viewport.x2 - viewDef->viewport.x1 + 1;
	int h = viewDef->viewport.y2 - viewDef->viewport.y1 + 1;
	int potW = globalImages->currentRenderImage->uploadWidth > 0 ? globalImages->currentRenderImage->uploadWidth : w;
	int potH = globalImages->currentRenderImage->uploadHeight > 0 ? globalImages->currentRenderImage->uploadHeight : h;
	ap.venv[0][0] = ap.fenv[0][0] = (float)w / potW;
	ap.venv[0][1] = ap.fenv[0][1] = (float)h / potH;
	ap.venv[0][3] = ap.fenv[0][3] = 1.0f;
	ap.fenv[1][0] = 1.0f / w;
	ap.fenv[1][1] = 1.0f / h;
	ap.fenv[1][3] = 1.0f;
	// DUDE env[31].y (Vulkan, prelude.vk.glsl RB_WPOS): the height of the target this view draws
	// into, so fragment.position.y = height - gl_FragCoord.y is GL's bottom-up window row. A view
	// the game renders into a crop (double vision, berserk vision) is flipped against the whole
	// target and lands on its bottom rows; height - fragY then runs 0..h as on GL, where the old
	// 1/env[1].y (the view's own h) went negative and the heat haze read one row of _currentRender.
	// 0 elsewhere: RB_WPOS keeps the view height, unchanged for full views.
	if ( rhi::GetActiveBackendType() == rhi::BT_VULKAN && viewDef->isCropView && r->SceneImageHeight() > 0 ) {
		ap.fenv[31][1] = (float)r->SceneImageHeight();
	}
	if ( globalImages->currentDepthImage->uploadWidth > 0 ) {
		ap.fenv[22][0] = 1.0f / globalImages->currentDepthImage->uploadWidth;
		ap.fenv[22][1] = 1.0f / globalImages->currentDepthImage->uploadHeight;
		ap.fenv[22][2] = (float)potW / globalImages->currentDepthImage->uploadWidth;
		ap.fenv[22][3] = (float)potH / globalImages->currentDepthImage->uploadHeight;
	}
	ap.venv[1][0] = viewDef->renderView.vieworg[0];
	ap.venv[1][1] = viewDef->renderView.vieworg[1];
	ap.venv[1][2] = viewDef->renderView.vieworg[2];
	ap.venv[1][3] = 1.0f;

	// RB_SetProgramEnvironmentSpace: vertex env[5] = view origin in local
	// space, env[6-8] = model matrix rows
	idVec3 localView;
	R_GlobalPointToLocal( surf->space->modelMatrix, viewDef->renderView.vieworg, localView );
	ap.venv[5][0] = localView[0];
	ap.venv[5][1] = localView[1];
	ap.venv[5][2] = localView[2];
	ap.venv[5][3] = 1.0f;
	const float *mm = surf->space->modelMatrix;
	for ( int row = 0; row < 3; row++ ) {
		ap.venv[6 + row][0] = mm[row];
		ap.venv[6 + row][1] = mm[row + 4];
		ap.venv[6 + row][2] = mm[row + 8];
		ap.venv[6 + row][3] = mm[row + 12];
	}

	// vertexParms -> vertex program.local
	for ( int i = 0; i < ns->numVertexParms; i++ ) {
		ap.vlocal[i][0] = regs[ns->vertexParms[i][0]];
		ap.vlocal[i][1] = regs[ns->vertexParms[i][1]];
		ap.vlocal[i][2] = regs[ns->vertexParms[i][2]];
		ap.vlocal[i][3] = regs[ns->vertexParms[i][3]];
	}

	// fragment program images by unit. On Vulkan the qgl* active-unit binds are
	// NULL no-ops, so the images must reach the shader through DrawArgs.textures
	// (with the same _currentRender capture guard the builtin-ARB path uses); on
	// GL3 they still bind through idImage's active-unit path as before.
	rhi::DrawArgs da;
	memset( &da, 0, sizeof( da ) );
	const bool vk = rhi::GetActiveBackendType() == rhi::BT_VULKAN;
	for ( int i = 0; i < ns->numFragmentProgramImages && i < 8; i++ ) {
		idImage *img = ns->fragmentProgramImages[i];
		if ( !img ) {
			continue;
		}
		if ( vk ) {
			if ( img == globalImages->currentRenderImage || img == globalImages->currentDepthImage
			     || img == globalImages->scratchImage || img == globalImages->scratchImage2
			     || img == globalImages->accumImage ) {
				if ( !img->rhiCaptured || !img->rhiHandle ) {
					RB_RHI_LogOnce( "VK: custom-ARB stage sampling a never-captured image skipped" );
					return;
				}
				da.textures[i] = img->rhiHandle;
			} else {
				img->Bind();	// upload trigger only under Vulkan
				da.textures[i] = img->rhiHandle;
			}
		} else {
			rhi::gl3ActiveTexture( GL_TEXTURE0 + i );
			backEnd.glState.currenttmu = i;
			img->Bind();
		}
	}

	rhi::BufferHandle ub;
	int uniOfs = r->AllocUniforms( &ap, sizeof( ap ), &ub );

	rhi::PipelineDesc pd;
	pd.stateBits = ( pStage->drawStateBits & ~GLS_ATEST_BITS );
	if ( !viewDef->viewEntitys ) {
		pd.stateBits |= GLS_DEPTHFUNC_ALWAYS | GLS_DEPTHMASK;
	}
	pd.shader = program;
	pd.vertexLayout = rhi::VL_DRAWVERT;
	pd.cullType = RB_RHI_CullFor( viewDef, surf->material->GetCullType() );
	r->BindPipeline( pd );

	int idxCount = RB_RHI_DeformSubStage( surf, vb, vertOfs, ib, idxOfs );
	da.vertexBuffer = vb;
	da.vertexOffset = vertOfs;
	da.indexBuffer = ib;
	da.firstIndex = idxOfs / (int)sizeof( glIndex_t );
	da.indexCount = idxCount;
	da.uniformBuffer = ub;
	da.uniformOffset = uniOfs;
	da.uniformSize = sizeof( ap );
	r->Draw( da );

	backEnd.pc.c_drawElements++;
	backEnd.pc.c_drawIndexes += tri->numIndexes;
	backEnd.pc.c_drawVertexes += tri->numVerts;
}

/*
=============
RB_RHI_VkScreenRowOffset

DUDE: u_windowCoord.w of the screen-position stages on Vulkan (heat haze, portal sky, the portal
sky composite): screenTc.y = ( fragY * -1/h + w ) * screenCorrection.y, with Vulkan's top-down
gl_FragCoord.y. 1.0 maps a view that starts at the image's top row: a full view. A view the game
renders into a crop (double vision, berserk vision) does not - Vulkan flips its GL bottom-left
viewport against the whole target (VulkanBackend::ApplyDynState: y = targetH - vpY), so it lands
on the target's bottom rows - and takes ( imageH - y ) / h like a probe face (2026-10-26: Quake 4's
double vision drew its heat haze from one row of _currentRender). A glass probe face is different: it renders at
the tile size straight into the window-sized scene image (RB_RHI_HdrBeginFrame routes no frame
target while baking), where the GL->VK flip puts its GL bottom-left viewport on the image's rows
[imageH - y - h, imageH - y) - 1184..1440 for a 256 face at 1440, where the probe's captures also
copy from - so while baking the term is ( imageH - y ) / h, which maps that face's top row to the
top of its capture.
=============
*/
static float RB_RHI_VkScreenRowOffset( rhi::RHI *r, const viewDef_t *viewDef ) {
	// a view filling the target from its top: 1.0. A glass probe face, and a view the game renders
	// into a crop (double vision, berserk vision: Vulkan flips its GL bottom-left viewport onto the
	// target's bottom rows), sit elsewhere in the image
	if ( !tr.takingEnvProbe && !viewDef->isCropView ) {
		return 1.0f;
	}
	const int imageH = r->SceneImageHeight();
	const int h = viewDef->viewport.y2 - viewDef->viewport.y1 + 1;
	if ( imageH <= 0 || h <= 0 ) {
		return 1.0f;
	}
	const int y = tr.viewportOffset[1] + viewDef->viewport.y1;
	return (float)( imageH - y ) / h;
}

/*
=============
RB_RHI_RenderBuiltinArbStage

Vulkan (Phase 4 M5): a stock custom-ARB stage drawn with its hand-translated
builtin program (heathaze family, colorprocess — see IR_VkBuiltinForArb).
These use the RenderParams model: stage vertexParms land in u_localParam0/1
and the fragmentProgramImages bind by unit, mirroring what the ARB programs
read from program.local[0..1] and their fragment maps.
=============
*/
static void RB_RHI_RenderBuiltinArbStage( rhi::RHI *r, const viewDef_t *viewDef, const drawSurf_t *surf,
                                          const shaderStage_t *pStage, rhi::ShaderHandle program, const float mvp[16],
                                          rhi::BufferHandle vb, int vertOfs, rhi::BufferHandle ib, int idxOfs ) {
	const srfTriangles_t *tri = surf->geo;
	const newShaderStage_t *ns = pStage->newStage;
	const float *regs = surf->shaderRegisters;

	// fragment program images by unit; capture images must hold a real capture
	rhi::DrawArgs da;
	memset( &da, 0, sizeof( da ) );
	for ( int i = 0; i < ns->numFragmentProgramImages && i < 8; i++ ) {
		idImage *img = ns->fragmentProgramImages[i];
		if ( !img ) {
			continue;
		}
		if ( img == globalImages->currentRenderImage || img == globalImages->currentDepthImage
		     || img == globalImages->scratchImage || img == globalImages->scratchImage2
		     || img == globalImages->accumImage ) {
			if ( !img->rhiCaptured || !img->rhiHandle ) {
				RB_RHI_LogOnce( "VK: builtin-ARB stage sampling a never-captured image skipped" );
				return;
			}
			da.textures[i] = img->rhiHandle;
		} else {
			img->Bind();	// upload trigger only under Vulkan
			da.textures[i] = img->rhiHandle;
		}
	}

	rhi::RenderParams parms;
	memset( &parms, 0, sizeof( parms ) );
	memcpy( parms.mvpMatrix, mvp, sizeof( parms.mvpMatrix ) );
	memcpy( parms.modelViewMatrix, surf->space->modelViewMatrix, sizeof( parms.modelViewMatrix ) );
	memcpy( parms.projectionMatrix, viewDef->projectionMatrix, sizeof( parms.projectionMatrix ) );

	// screen POT correction + window coords, as RB_SetProgramEnvironment feeds
	// env[0]/env[1] to the ARB originals
	const int w = viewDef->viewport.x2 - viewDef->viewport.x1 + 1;
	const int h = viewDef->viewport.y2 - viewDef->viewport.y1 + 1;
	const int potW = globalImages->currentRenderImage->uploadWidth > 0 ? globalImages->currentRenderImage->uploadWidth : w;
	const int potH = globalImages->currentRenderImage->uploadHeight > 0 ? globalImages->currentRenderImage->uploadHeight : h;
	parms.screenCorrection[0] = (float)w / potW;
	parms.screenCorrection[1] = (float)h / potH;
	parms.windowCoord[0] = 1.0f / w;
	// this path only runs on Vulkan: top-down gl_FragCoord vs the GL-layout capture —
	// the shaders add u_windowCoord.w to the row term (0 on GL):
	// screenTc = (fragY*(-1/h) + w.w) * screenCorrection.y, and screenCorrection already
	// carries h/potH, so w.w is 1.0 for a view on the target's rows 0..h (a full view), and
	// ( targetH - y ) / h for one elsewhere (a cropped view, a probe face):
	// RB_RHI_VkScreenRowOffset. (The old vidHeight/h only equalled 1.0 when h==vidHeight.)
	parms.windowCoord[1] = -1.0f / h;
	parms.windowCoord[3] = RB_RHI_VkScreenRowOffset( r, viewDef );	// 1.0 but in a glass probe face

	// stage vertexParms -> u_localParam0/1 (the stock programs use locals 0/1)
	for ( int i = 0; i < ns->numVertexParms && i < 2; i++ ) {
		float *dst = i == 0 ? parms.localParam0 : parms.localParam1;
		dst[0] = regs[ns->vertexParms[i][0]];
		dst[1] = regs[ns->vertexParms[i][1]];
		dst[2] = regs[ns->vertexParms[i][2]];
		dst[3] = regs[ns->vertexParms[i][3]];
	}

	rhi::BufferHandle ub;
	int uniOfs = r->AllocUniforms( &parms, sizeof( parms ), &ub );

	rhi::PipelineDesc pd;
	pd.stateBits = ( pStage->drawStateBits & ~GLS_ATEST_BITS );
	if ( !viewDef->viewEntitys ) {
		pd.stateBits |= GLS_DEPTHFUNC_ALWAYS | GLS_DEPTHMASK;
	}
	pd.shader = program;
	pd.vertexLayout = rhi::VL_DRAWVERT;
	pd.cullType = RB_RHI_CullFor( viewDef, surf->material->GetCullType() );
	r->BindPipeline( pd );

	int idxCount = RB_RHI_DeformSubStage( surf, vb, vertOfs, ib, idxOfs );
	da.vertexBuffer = vb;
	da.vertexOffset = vertOfs;
	da.indexBuffer = ib;
	da.firstIndex = idxOfs / (int)sizeof( glIndex_t );
	da.indexCount = idxCount;
	da.uniformBuffer = ub;
	da.uniformOffset = uniOfs;
	da.uniformSize = sizeof( parms );
	r->Draw( da );

	backEnd.pc.c_drawElements++;
	backEnd.pc.c_drawIndexes += tri->numIndexes;
	backEnd.pc.c_drawVertexes += tri->numVerts;
}

/*
=============
RB_RHI_WobbleMatrix

Replicates R_WobbleskyTexGen's per-frame rotation. Returns the 3 rows the
skybox shader dots the (vertex - localViewOrigin) direction against — i.e.
R_LocalPointToGlobal's rows: row[k] = ( m[k], m[4+k], m[8+k] ).
=============
*/
static void RB_RHI_WobbleMatrix( const drawSurf_t *surf, const viewDef_t *viewDef, float rows[3][3] ) {
	const int *parms = surf->material->GetTexGenRegisters();
	float wobbleDegrees = surf->shaderRegisters[parms[0]] * idMath::PI / 180.0f;
	float wobbleSpeed = surf->shaderRegisters[parms[1]] * 2.0f * idMath::PI / 60.0f;
	float rotateSpeed = surf->shaderRegisters[parms[2]] * 2.0f * idMath::PI / 60.0f;

	float a = viewDef->floatTime * wobbleSpeed;
	float s = sin( a ) * sin( wobbleDegrees );
	float c = cos( a ) * sin( wobbleDegrees );
	float z = cos( wobbleDegrees );

	idVec3 axis[3];
	axis[2][0] = c;
	axis[2][1] = s;
	axis[2][2] = z;
	axis[1][0] = -sin( a * 2 ) * sin( wobbleDegrees );
	axis[1][2] = -s * sin( wobbleDegrees );
	axis[1][1] = sqrt( 1.0f - ( axis[1][0] * axis[1][0] + axis[1][2] * axis[1][2] ) );
	axis[1] -= ( axis[2] * axis[1] ) * axis[2];
	axis[1].Normalize();
	axis[0].Cross( axis[1], axis[2] );

	s = sin( rotateSpeed * viewDef->floatTime );
	c = cos( rotateSpeed * viewDef->floatTime );

	float t[16];
	t[0] = axis[0][0] * c + axis[1][0] * s;
	t[4] = axis[0][1] * c + axis[1][1] * s;
	t[8] = axis[0][2] * c + axis[1][2] * s;
	t[1] = axis[1][0] * c - axis[0][0] * s;
	t[5] = axis[1][1] * c - axis[0][1] * s;
	t[9] = axis[1][2] * c - axis[0][2] * s;
	t[2] = axis[2][0];
	t[6] = axis[2][1];
	t[10] = axis[2][2];

	rows[0][0] = t[0]; rows[0][1] = t[4]; rows[0][2] = t[8];
	rows[1][0] = t[1]; rows[1][1] = t[5]; rows[1][2] = t[9];
	rows[2][0] = t[2]; rows[2][1] = t[6]; rows[2][2] = t[10];
}

// ---- DUDE glass reflection probes (docs/ssr.md) ----
// Per portal-area baked cubemaps that replace the generic env/gen* fallback on
// glass while glass SSR is on: head-on panes reflect the actual room (SSR can
// only mirror on-screen content, and a window you face reflects what's behind
// the camera). Baked by the bakeGlassProbe command (queued automatically when
// missing) to fs_savepath envprobes/<map>/, loaded lazily here as native-layout
// cubemaps — the same files the material cubeMap keyword could load.
struct rhiGlassProbe_t {
	int			area;
	idImage *	img;		// NULL until a bake exists on disk
	float		avg;		// mean face brightness [0,1] for energy normalization
	bool		checked;	// disk probed since the last invalidate
	bool		bakeQueued;	// auto-bake buffered once (don't spam the queue)
};
static idList<rhiGlassProbe_t>	rhiGlassProbes;
static idStr					rhiGlassProbeMapName;

// mean RGB brightness [0,1] of a native-layout cube's six faces, or -1 if the
// files can't be loaded. Used to match the probe's energy to the env/gen* cube
// it replaces: materials tuned their stage math for that image's darkness
// (chiglass adds env/gen1 at full vertex colour and stays subtle only because
// gen1 is nearly black), so the swap must not change the average energy.
static float RB_RHI_CubeFilesAvg( const char *base ) {
	byte *pics[6];
	int size = 0;
	ID_TIME_T ts;
	if ( !R_LoadCubeImages( base, CF_NATIVE, pics, &size, &ts ) || size <= 0 ) {
		return -1.0f;
	}
	double sum = 0.0;
	const int pixels = size * size;
	for ( int f = 0; f < 6; f++ ) {
		const byte *p = pics[f];
		for ( int i = 0; i < pixels; i++, p += 4 ) {
			sum += p[0] + p[1] + p[2];
		}
	}
	for ( int f = 0; f < 6; f++ ) {
		R_StaticFree( pics[f] );
	}
	return (float)( sum / ( 6.0 * pixels * 3.0 * 255.0 ) );
}

// cached average brightness of the original env/gen* cubemaps (tiny, loaded once)
struct rhiCubeAvg_t { idStr name; float avg; };
static idList<rhiCubeAvg_t> rhiEnvCubeAvgs;

static float RB_RHI_EnvCubeAvg( const char *name ) {
	for ( int i = 0; i < rhiEnvCubeAvgs.Num(); i++ ) {
		if ( rhiEnvCubeAvgs[i].name.Icmp( name ) == 0 ) {
			return rhiEnvCubeAvgs[i].avg;
		}
	}
	rhiCubeAvg_t e;
	e.name = name;
	e.avg = RB_RHI_CubeFilesAvg( name );
	rhiEnvCubeAvgs.Append( e );
	return e.avg;
}

void RB_RHI_InvalidateGlassProbe( int area ) {
	for ( int i = 0; i < rhiGlassProbes.Num(); i++ ) {
		if ( rhiGlassProbes[i].area == area ) {
			rhiGlassProbes[i].checked = false;
			rhiGlassProbes[i].img = NULL;
			rhiGlassProbes[i].avg = -1.0f;
			rhiGlassProbes[i].bakeQueued = false;
		}
	}
}

static idImage *RB_RHI_GlassProbeForSurface( const viewDef_t *viewDef, const drawSurf_t *surf,
                                             float *probeAvg ) {
	*probeAvg = -1.0f;
	if ( !r_ssrGlassProbes.GetBool() || !tr.primaryWorld ) {
		return NULL;
	}
	// new map: forget the previous map's probes
	const char *mapName = tr.primaryWorld->mapName.c_str();
	if ( rhiGlassProbeMapName.Icmp( mapName ) != 0 ) {
		rhiGlassProbes.Clear();
		rhiGlassProbeMapName = mapName;
	}

	// the pane's area — panes often sit ON an area boundary (window portals), so
	// nudge the center toward the viewer to land on the viewer's side, which is
	// the room the reflection should show
	idVec3 center = surf->geo->bounds.GetCenter();
	idVec3 world;
	R_LocalPointToGlobal( surf->space->modelMatrix, center, world );
	idVec3 toEye = viewDef->renderView.vieworg - world;
	toEye.Normalize();
	int area = tr.primaryWorld->PointInArea( world + toEye * 8.0f );
	if ( area < 0 ) {
		area = tr.primaryWorld->PointInArea( world );
	}
	if ( area < 0 ) {
		return NULL;
	}

	int idx = -1;
	for ( int i = 0; i < rhiGlassProbes.Num(); i++ ) {
		if ( rhiGlassProbes[i].area == area ) {
			idx = i;
			break;
		}
	}
	if ( idx < 0 ) {
		rhiGlassProbe_t e;
		e.area = area;
		e.img = NULL;
		e.avg = -1.0f;
		e.checked = false;
		e.bakeQueued = false;
		idx = rhiGlassProbes.Append( e );
	}
	rhiGlassProbe_t &e = rhiGlassProbes[idx];

	if ( !e.checked ) {
		e.checked = true;
		idStr base;
		R_GlassProbeBasePath( mapName, area, base );
		ID_TIME_T ts;
		if ( fileSystem->ReadFile( va( "%s_px.tga", base.c_str() ), NULL, &ts ) >= 0 ) {
			idImage *img = globalImages->ImageFromFile( base.c_str(), TF_DEFAULT, false,
				TR_CLAMP, TD_HIGH_QUALITY, CF_NATIVE );
			if ( img && img != globalImages->defaultImage ) {
				e.img = img;
				e.avg = RB_RHI_CubeFilesAvg( base.c_str() );
			}
		}
	}

	if ( !e.img && !e.bakeQueued && r_ssrGlassProbeBake.GetBool()
	     && viewDef->viewEntitys && !viewDef->isSubview ) {
		// the bake captures from the current eye position, so only queue while
		// the viewer actually stands in this area; a pane looking into a
		// neighbouring area gets its probe when the player goes there, and the
		// env/gen fallback stands until then
		if ( tr.primaryWorld->PointInArea( viewDef->renderView.vieworg ) == area ) {
			e.bakeQueued = true;
			cmdSystem->BufferCommandText( CMD_EXEC_APPEND, "bakeGlassProbe\n" );
		}
	}
	*probeAvg = e.avg;
	return e.img;
}

/*
=============
RB_RHI_RenderTexgenStage

Fixed-function texgen stages (skybox/wobblesky/diffuse cube, cube reflection,
portal sky) through their dedicated programs. Mirrors RB_PrepareStageTexturing:
the texcoord generation the old path fed glTexGen / a dynamic vertex stream is
reproduced in the shaders from these uniforms and the standard vertex layout.
=============
*/
// RR5c / SSR environment-reflection shaders (used by RB_RHI_RenderTexgenStage below), loaded
// once and shared. File-scope (not function-local) so R_RHI_ResetEnvShaders can re-arm them
// after a full backend teardown: a mod switch (ReloadEngine) or full vid_restart clears the
// backend shader table, leaving these once-cached handles dangling -> reflective ("glass")
// surfaces would dispatch a dead pipeline (stale/wrong reflection, or a crash). Same
// stale-after-teardown class as R_MD5_ResetGpuShaders / R_ResetGpuCullShader.
static rhi::ShaderHandle s_envRtProg = 0;
static bool s_envRtTried = false;
static rhi::ShaderHandle s_envRtBumpProg = 0;
static bool s_envRtBumpTried = false;
static rhi::ShaderHandle s_envSsrProg = 0;
static bool s_envSsrTried = false;

void R_RHI_ResetEnvShaders( void ) {
	s_envRtProg = 0;		s_envRtTried = false;
	s_envRtBumpProg = 0;	s_envRtBumpTried = false;
	s_envSsrProg = 0;		s_envSsrTried = false;
}

static void RB_RHI_RenderTexgenStage( rhi::RHI *r, const viewDef_t *viewDef, const drawSurf_t *surf,
                                      const shaderStage_t *pStage, const rhi::StageIR &si, const float mvp[16],
                                      rhi::BufferHandle vb, int vertOfs, rhi::BufferHandle ib, int idxOfs ) {
	const srfTriangles_t *tri = surf->geo;
	const float *regs = surf->shaderRegisters;

	rhi::RenderParams parms;
	memset( &parms, 0, sizeof( parms ) );
	memcpy( parms.mvpMatrix, mvp, sizeof( parms.mvpMatrix ) );
	parms.color[0] = regs[pStage->color.registers[0]];
	parms.color[1] = regs[pStage->color.registers[1]];
	parms.color[2] = regs[pStage->color.registers[2]];
	parms.color[3] = regs[pStage->color.registers[3]];

	// vertex-colour mode -> modulate/add, exactly as the generic path (and the
	// old fixed-function/ARB reflect stage) does, so environment.vert can fold the
	// stage colour (u_color) into the reflection. SVC_IGNORE zeroes attr_Color and
	// keeps u_color; without this the cube reflection ignored the (dimming) stage
	// colour and washed the surface with a tint.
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

	// DUDE: dampen cube-reflection ("sheen") brightness. On the enhancement
	// backends the scene behind glass is lit brighter than the original renderer
	// (SSAO, emissive fill lights, ambient), so the environment-map sheen — which
	// the reflection modulates by the stage colour (u_color) — reads stronger than
	// on legacy. r_gl3ReflectionScale (default 0.7 = -30%) compensates; 1.0 restores
	// the untouched cube. Only the TG_REFLECT_CUBE (glass etc.) stages are affected.
	// See docs/readme-changes.md.
	if ( si.texgen == TG_REFLECT_CUBE ) {
		const float s = r_gl3ReflectionScale.GetFloat();
		parms.color[0] *= s;
		parms.color[1] *= s;
		parms.color[2] *= s;
	}

	// DUDE: decal sheen control (R_DecalSheenScale). Mod-pack blood/dirt decals add an additive
	// reflect-cube stage; scale it, or drop the stage outright when the decal is matte. The plain
	// environment shader takes the scale through the stage colour; the bumpy one ignores stage
	// colour (vanilla), so it gets the attenuation in u_localParam0.w (0 = untouched, zero-init safe).
	// A scaled decal also stays off the RT/SSR/probe glass reroutes below — those ignore the stage
	// colour too, and a blood splat is not a window pane.
	bool sheenDecal = false;
	if ( si.texgen == TG_REFLECT_CUBE ) {
		const float decalSheen = R_DecalSheenScale( surf->material );
		if ( decalSheen <= 0.0f ) {
			return;
		}
		if ( decalSheen != 1.0f ) {
			sheenDecal = true;
			parms.color[0] *= decalSheen;
			parms.color[1] *= decalSheen;
			parms.color[2] *= decalSheen;
			parms.localParam0[3] = 1.0f - decalSheen;
		}
	}

	// view origin in this surface's local space (skybox/reflection direction)
	idVec3 localViewOrigin;
	R_GlobalPointToLocal( surf->space->modelMatrix, viewDef->renderView.vieworg, localViewOrigin );
	parms.localViewOrigin[0] = localViewOrigin[0];
	parms.localViewOrigin[1] = localViewOrigin[1];
	parms.localViewOrigin[2] = localViewOrigin[2];
	parms.localViewOrigin[3] = 1.0f;

	const bool vkMode = rhi::GetActiveBackendType() == rhi::BT_VULKAN;
	// RR5c: when set (in the TG_REFLECT_CUBE case) this unbumped glass stage traces the shared scene TLAS
	// via environment_rt instead of sampling the baked cube/probe. Gated to the RT tier (r_rtReflections);
	// Nightmare and below leave it false and keep the vanilla cube.
	bool rtGlass = false;
	bool rtGlassBump = false;				// RR5c stage 2: the RT glass is the BUMPED variant (bump map on unit 0)
	rhi::ShaderHandle rtGlassProg = 0;
	bool ssrGlass = false;					// RR5c-SSR: screen-space glass reflection (SSR tier, no RT)
	rhi::ShaderHandle ssrGlassProg = 0;
	rhi::ImageHandle vkTex[2] = { 0, 0 };
	if ( !vkMode ) {
		rhi::gl3ActiveTexture( GL_TEXTURE0 );
		backEnd.glState.currenttmu = 0;
	}

	// mirrorRenderMap / xrayRenderMap stages (GitHub #34): the subview was rendered with this view's
	// projection into its own crop and captured into the stage image, so the vanilla texgen maps it
	// straight from clip space - s,t,q = clip x,y,w through the stage texture matrix (the materials'
	// "translate 0.5, 0.5 / scale 0.5, 0.5" turn NDC into 0..1). mirrorrender.vert does exactly that,
	// so the picture no longer depends on the crop size or the render resolution (FSR), and the
	// stage colour/alpha and blend apply as on ARB2. CropRenderSize makes the crop a power of two,
	// so the capture fills its image and needs no NPOT correction.
	// A plain "screen" + "map _scratch2" stage samples the same kind of capture: R_XrayRender always
	// captures into _scratch2 and nothing else writes it, and RoE's x-ray screen (erebus3,
	// textures/smf/window_scratch) reads the skeleton view that way (#45; it fell to the portal-sky
	// blit below, which samples _currentRender with full-screen coordinates).
	const bool subviewStage = ( si.texgen == TG_SCREEN || si.texgen == TG_SCREEN2 )
		&& ( pStage->texture.dynamic == DI_MIRROR_RENDER || pStage->texture.dynamic == DI_XRAY_RENDER
		     || pStage->texture.image == globalImages->scratchImage2 );

	switch ( si.texgen ) {
	case TG_SCREEN:
	case TG_SCREEN2: {
		if ( subviewStage ) {
			idImage *capImg = pStage->texture.image;
			if ( capImg == NULL || ( vkMode && !capImg->rhiCaptured ) ) {
				return;		// nothing captured yet (first frames of the subview)
			}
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
			capImg->Bind();
			vkTex[0] = capImg->rhiHandle;
			break;
		}
		// screen-position blit: portal sky samples the pre-rendered sky from
		// _currentRender; mirror/xray stages (mirrorRenderMap sets TG_SCREEN +
		// texture.dynamic) sample their own subview capture (_scratch), the
		// image the legacy path bound (RB_SetProgramEnvironment env[0]/[1])
		idImage *screenImg = ( pStage->texture.dynamic && pStage->texture.image )
			? pStage->texture.image : globalImages->currentRenderImage;
		if ( vkMode && !screenImg->rhiCaptured ) {
			return;		// nothing captured yet (first frames of the subview)
		}
		int w = viewDef->viewport.x2 - viewDef->viewport.x1 + 1;
		int h = viewDef->viewport.y2 - viewDef->viewport.y1 + 1;
		int potW = screenImg->uploadWidth > 0 ? screenImg->uploadWidth : w;
		int potH = screenImg->uploadHeight > 0 ? screenImg->uploadHeight : h;
		parms.screenCorrection[0] = (float)w / potW;
		parms.screenCorrection[1] = (float)h / potH;
		parms.windowCoord[0] = 1.0f / w;
		parms.windowCoord[1] = 1.0f / h;
		if ( vkMode ) {
			// Vulkan gl_FragCoord is top-down but the capture keeps GL's bottom-up
			// layout; portalsky.frag adds u_windowCoord.w to the row term (0 on GL).
			// The offset is 1.0 (screenCorrection already carries h/potH); the old
			// vidHeight/h only matched when h==vidHeight and mis-sampled sub-window
			// (cropped) renders — same fix as the heat-haze path above.
			parms.windowCoord[1] = -1.0f / h;
			parms.windowCoord[3] = RB_RHI_VkScreenRowOffset( r, viewDef );	// 1.0 but in a glass probe face
		}
		// DUDE: a Prey skyboxPortal window keeps the depth it sealed (portalsky.vert leaves z alone)
		if ( surf->material->IsPreySkyboxPortal() ) {
			parms.localParam0[3] = 1.0f;
		}
		screenImg->Bind();
		vkTex[0] = screenImg->rhiHandle;
		break;
	}
	case TG_SKYBOX_CUBE:
	case TG_WOBBLESKY_CUBE: {
		float rows[3][3] = { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } };
		if ( si.texgen == TG_WOBBLESKY_CUBE ) {
			RB_RHI_WobbleMatrix( surf, viewDef, rows );
		}
		for ( int i = 0; i < 3; i++ ) {
			float *dst = i == 0 ? parms.modelMatrixRow0 : ( i == 1 ? parms.modelMatrixRow1 : parms.modelMatrixRow2 );
			dst[0] = rows[i][0]; dst[1] = rows[i][1]; dst[2] = rows[i][2]; dst[3] = 0.0f;
		}
		pStage->texture.image->Bind();
		vkTex[0] = pStage->texture.image->rhiHandle;
		break;
	}
	case TG_DIFFUSE_CUBE:
		pStage->texture.image->Bind();
		vkTex[0] = pStage->texture.image->rhiHandle;
		break;
	case TG_REFLECT_CUBE: {
		// model matrix rows for the bumpy variant's tangent->global rotation
		const float *mm = surf->space->modelMatrix;
		for ( int row = 0; row < 3; row++ ) {
			float *dst = row == 0 ? parms.modelMatrixRow0 : ( row == 1 ? parms.modelMatrixRow1 : parms.modelMatrixRow2 );
			dst[0] = mm[row]; dst[1] = mm[row + 4]; dst[2] = mm[row + 8]; dst[3] = mm[row + 12];
		}
		// RR5c: on the RT tier (r_rtReflections, Ultra Nightmare) unbumped glass traces the shared scene
		// TLAS (environment_rt) instead of sampling the baked cube/probe (docs/rtx-reflections.md). Engage
		// only when RT hardware + a built TLAS + geo table + the loaded program are ALL present; otherwise
		// fall through to the vanilla cube path below. The model rows above give environment_rt.vert the
		// world position/normal for the ray; u_rtParms carries the TLAS + geo-table device addresses.
		if ( !sheenDecal && vkMode && r_rtReflections.GetBool() && r->SupportsRayQuery() && !surf->material->GetBumpStage() ) {
			if ( !s_envRtTried ) { s_envRtTried = true; s_envRtProg = r->LoadShader( "environment_rt" ); }
			const unsigned long long tlas = r->GetTlasAddress();
			const unsigned long long geo  = r->GetRtGeoTableAddress();
			if ( s_envRtProg != 0 && tlas != 0 && geo != 0 ) {
				rtGlass = true;
				rtGlassProg = s_envRtProg;
				memcpy( &parms.rtParms[0], &tlas, sizeof( tlas ) );	// u_rtParms.xy = TLAS addr
				memcpy( &parms.rtParms[2], &geo,  sizeof( geo ) );	// u_rtParms.zw = geo-table addr
			}
		}

		// RR5c stage 2: BUMPED glass (chrome / textured panes, GetBumpStage != NULL — the case the unbumped
		// path above deliberately excludes) traces the same scene TLAS via bumpyenvironment_rt, building the
		// reflection normal from the bump map (flattened toward the flat normal for ray stability) instead of
		// sampling the baked cube. Same RT gating; the bump map binds on unit 0 (the cube is skipped, so unit
		// 0 is free — avoids a novel unit-1-without-0 descriptor). VK + RT only.
		if ( !sheenDecal && !rtGlass && vkMode && r_rtReflections.GetBool() && r->SupportsRayQuery() && surf->material->GetBumpStage() ) {
			if ( !s_envRtBumpTried ) { s_envRtBumpTried = true; s_envRtBumpProg = r->LoadShader( "bumpyenvironment_rt" ); }
			const unsigned long long tlas = r->GetTlasAddress();
			const unsigned long long geo  = r->GetRtGeoTableAddress();
			if ( s_envRtBumpProg != 0 && tlas != 0 && geo != 0 ) {
				rtGlass = true;
				rtGlassBump = true;
				rtGlassProg = s_envRtBumpProg;
				memcpy( &parms.rtParms[0], &tlas, sizeof( tlas ) );	// u_rtParms.xy = TLAS addr
				memcpy( &parms.rtParms[2], &geo,  sizeof( geo ) );	// u_rtParms.zw = geo-table addr
			}
		}

		// RR5c: reflectivity for the RT glass paths. environment_rt / bumpyenvironment_rt shade a
		// FULL-BRIGHTNESS ray-traced scene hit, but the cube these panes sample in vanilla is nearly black —
		// env/bland (goggles/visor) ~0.035, env/gen1 (dropship cockpit) ~0.022 — and that darkness IS the
		// material's authored glass reflectivity (an additive/dst-alpha reflect stage with no dimming stage
		// colour). Left raw, a pane reflects the scene like a mirror ("insane" reflectivity on visors and the
		// ship cockpit). We scale the RT reflection by that cube's brightness, but the LINEAR average is so
		// tiny it reads as no reflection at all — so use its PERCEPTUAL brightness sqrt(envAvg) (~gamma 2, i.e.
		// how bright the gamma-displayed cube looked to the artist who judged the pane's shininess): env/gen1
		// 0.022 -> 0.15, env/bland 0.035 -> 0.19, env/gen2 windows 0.295 -> 0.54, a genuine chrome cube ~1 ->
		// 1. That keeps the per-material ordering (windows shinier than goggles, chrome a mirror) while
		// lifting the near-black glass to a visible-but-subtle level, plus the shader's grazing Fresnel boost.
		// r_rtReflGlassScale (default 1 = this baseline) is the taste knob: 0 = clear pane, >1 shinier toward
		// a mirror. Both RT vert shaders fold parms.color into var_Color and the frags do
		// refl*var_Color.rgb*graze, so this needs no shader change. A cube whose files can't be read
		// (envAvg < 0) is left untouched. Cf. the probe swap below, which energy-matches a captured room cube.
		if ( rtGlass ) {
			const float envAvg = RB_RHI_EnvCubeAvg( pStage->texture.image->imgName );
			if ( envAvg > 0.0f ) {
				const float gs = idMath::Sqrt( envAvg ) * r_rtReflGlassScale.GetFloat();
				parms.color[0] *= gs;
				parms.color[1] *= gs;
				parms.color[2] *= gs;
			}
		}

		// RR5c-SSR: on the SSR tier (r_ssr on, no RT) unbumped glass reflects the LIVE scene via a
		// screen-space march (environment_ssr) instead of the baked cube/probe — the SSR-tier analog of
		// rtGlass. Needs the SSR pass's _currentRender + _currentDepth captures (present whenever r_ssr ran
		// this view). VK for now; GL3 keeps the cube until the flip path is validated there.
		if ( !sheenDecal && !rtGlass && vkMode && r_ssr.GetBool() && !surf->material->GetBumpStage()
		     && globalImages->currentDepthImage->rhiCaptured && globalImages->currentRenderImage->rhiCaptured ) {
			if ( !s_envSsrTried ) { s_envSsrTried = true; s_envSsrProg = r->LoadShader( "environment_ssr" ); }
			if ( s_envSsrProg != 0 ) {
				ssrGlass = true;
				ssrGlassProg = s_envSsrProg;
				// model->view for the vert; view->clip for the march projection
				memcpy( parms.modelViewMatrix, surf->space->modelViewMatrix, sizeof( parms.modelViewMatrix ) );
				memcpy( parms.projectionMatrix, viewDef->projectionMatrix, sizeof( parms.projectionMatrix ) );
				const int fW = viewDef->viewport.x2 - viewDef->viewport.x1 + 1;
				const int fH = viewDef->viewport.y2 - viewDef->viewport.y1 + 1;
				const int dW = globalImages->currentDepthImage->uploadWidth;
				const int dH = globalImages->currentDepthImage->uploadHeight;
				const int rW = globalImages->currentRenderImage->uploadWidth;
				const int rH = globalImages->currentRenderImage->uploadHeight;
				parms.localParam0[0] = idMath::ClampFloat( 64.0f, 8192.0f, r_ssrMaxDistance.GetFloat() );	// maxDist
				parms.localParam0[1] = idMath::ClampFloat( 1.0f, 256.0f, r_ssrThickness.GetFloat() );		// thickness
				parms.localParam0[2] = (float)idMath::ClampInt( 4, 48, r_ssrSteps.GetInteger() );			// steps
				parms.screenCorrection[0] = 1.0f / (float)fW;
				parms.screenCorrection[1] = 1.0f / (float)fH;
				parms.screenCorrection[2] = rW > 0 ? (float)fW / (float)rW : 1.0f;	// -> _currentRender POT tc
				parms.screenCorrection[3] = rH > 0 ? (float)fH / (float)rH : 1.0f;
				parms.depthTexRecip[0] = dW > 0 ? 1.0f / (float)dW : 1.0f;			// frag -> depth tc
				rhi::FillDepthParms( parms, backEnd.viewDef ? backEnd.viewDef->projectionMatrix : NULL );	// this view's depth -> view z pair (cinematics cram the near plane)
				parms.depthTexRecip[1] = dH > 0 ? 1.0f / (float)dH : 1.0f;
				parms.windowCoord[2] = -1.0f;	// VK view-Y sign (this path is VK-gated)
			}
		}
		// reflection cube on unit 0; with glass probes on, a baked room probe
		// (docs/ssr.md) replaces the cube so panes reflect the actual room at
		// any angle. Only the generic grey env/gen* cubes are swapped — other
		// cubemaps are authored content (machine chrome, tinted effects) that a
		// room capture shouldn't override. The probe's brightness is normalized
		// to the replaced cube's average energy: materials tune their stage
		// math around that image's darkness (chiglass1blue ADDS env/gen1 at
		// full vertex colour and reads subtle only because gen1 is nearly
		// black), so swapping content must not change the energy budget.
		// r_ssrGlassProbeScale then applies as the glass-only intensity knob
		// (bump-mapped glass ignores stage colour — vanilla behaviour).
		idImage *cubeImg = pStage->texture.image;
		if ( !sheenDecal && !rtGlass && !ssrGlass && r_ssr.GetBool() && r_ssrGlassProbes.GetBool() && !surf->material->GetBumpStage()
		     && idStr::Icmpn( cubeImg->imgName, "env/gen", 7 ) == 0 ) {
			float probeAvg = -1.0f;
			idImage *probe = RB_RHI_GlassProbeForSurface( viewDef, surf, &probeAvg );
			if ( probe ) {
				cubeImg = probe;
				float norm = 1.0f;
				const float envAvg = RB_RHI_EnvCubeAvg( pStage->texture.image->imgName );
				if ( envAvg > 0.0f && probeAvg > 0.001f ) {
					norm = idMath::ClampFloat( 0.02f, 4.0f, envAvg / probeAvg );
				}
				const float ps = norm * r_ssrGlassProbeScale.GetFloat();
				parms.color[0] *= ps;
				parms.color[1] *= ps;
				parms.color[2] *= ps;
			}
		}
		// RR5c: skip the cube when RT or SSR glass owns this stage. environment_rt samples no unit-0 cube
		// (bindless set-2); environment_ssr binds _currentRender + _currentDepth for its screen-space march.
		if ( ssrGlass ) {
			vkTex[0] = globalImages->currentRenderImage->rhiHandle;	// u_currentRender (lit scene)
			vkTex[1] = globalImages->currentDepthImage->rhiHandle;	// u_currentDepth (the march)
		} else if ( !rtGlass ) {
			cubeImg->Bind();
			vkTex[0] = cubeImg->rhiHandle;
		}
		if ( !rtGlass && !ssrGlass && vkMode && vkTex[0] == 0 ) {
			// a white-dummy fallback washes the pane out (additive white);
			// say which cube failed to bridge instead of hiding it
			static int warned = 0;
			if ( warned < 8 ) {
				warned++;
				common->Warning( "VK: reflection cube '%s' has no RHI image - pane will wash out white",
				                 cubeImg->imgName.c_str() );
			}
		}
		const shaderStage_t *bumpStage = surf->material->GetBumpStage();
		if ( bumpStage ) {
			if ( vkMode ) {
				bumpStage->texture.image->Bind();	// upload trigger only
				// RR5c stage 2: bumpyenvironment_rt samples the bump on unit 0 (it skips the cube, unlike the
				// vanilla bumpy shader which keeps the cube on unit 0 + bump on unit 1). Bind accordingly.
				if ( rtGlassBump ) { vkTex[0] = bumpStage->texture.image->rhiHandle; }
				else { vkTex[1] = bumpStage->texture.image->rhiHandle; }
			} else {
				rhi::gl3ActiveTexture( GL_TEXTURE1 );
				backEnd.glState.currenttmu = 1;
				bumpStage->texture.image->Bind();
				rhi::gl3ActiveTexture( GL_TEXTURE0 );
				backEnd.glState.currenttmu = 0;
			}
		}
		break;
	}
	default:
		return;
	}

	rhi::BufferHandle ub;
	int uniOfs = r->AllocUniforms( &parms, sizeof( parms ), &ub );

	// DUDE: a Prey skyboxPortal window sealed its own depth (RB_RHI_IsSkyMaterial), so its stage draws there,
	// as any surface's, rather than pinned to the far plane
	const bool sky = !subviewStage && !surf->material->IsPreySkyboxPortal()
		&& ( si.texgen == TG_SCREEN || si.texgen == TG_SCREEN2 || si.texgen == TG_SKYBOX_CUBE || si.texgen == TG_WOBBLESKY_CUBE );

	rhi::PipelineDesc pd;
	if ( sky ) {
		// sky is pinned to the far plane by the shader; depth-LEQUAL lets all
		// geometry occlude it and GLS_DEPTHMASK keeps it from writing depth (it
		// was skipped in the prepass), so it fills only empty pixels
		pd.stateBits = ( pStage->drawStateBits & ~( GLS_DEPTHFUNC_ALWAYS | GLS_DEPTHFUNC_EQUAL | GLS_ATEST_BITS ) ) | GLS_DEPTHMASK;
	} else {
		pd.stateBits = ( pStage->drawStateBits & ~GLS_ATEST_BITS );
		if ( surf->material->IsPreySkyboxPortal() ) {
			// LEQUAL (Doom 3's GLS_DEPTHFUNC_LESS) against the depth the window sealed, not EQUAL: the prepass
			// and this program transform its vertices separately
			pd.stateBits = ( pd.stateBits & ~( GLS_DEPTHFUNC_ALWAYS | GLS_DEPTHFUNC_EQUAL ) ) | GLS_DEPTHFUNC_LESS | GLS_DEPTHMASK;
		}
		if ( !viewDef->viewEntitys ) {
			pd.stateBits |= GLS_DEPTHFUNC_ALWAYS | GLS_DEPTHMASK;
		}
	}
	pd.shader = rtGlass ? rtGlassProg : ( ssrGlass ? ssrGlassProg : si.program );	// RR5c: RT/SSR glass replace the cube
	pd.vertexLayout = rhi::VL_DRAWVERT;
	pd.cullType = RB_RHI_CullFor( viewDef, surf->material->GetCullType() );
	r->BindPipeline( pd );

	rhi::DrawArgs da;
	memset( &da, 0, sizeof( da ) );
	int idxCount = RB_RHI_DeformSubStage( surf, vb, vertOfs, ib, idxOfs );
	da.vertexBuffer = vb;
	da.vertexOffset = vertOfs;
	da.indexBuffer = ib;
	da.firstIndex = idxOfs / (int)sizeof( glIndex_t );
	da.indexCount = idxCount;
	da.uniformBuffer = ub;
	da.uniformOffset = uniOfs;
	da.uniformSize = sizeof( parms );
	if ( vkMode ) {
		da.textures[0] = vkTex[0];
		da.textures[1] = vkTex[1];
	}
	r->Draw( da );

	backEnd.pc.c_drawElements++;
	backEnd.pc.c_drawIndexes += tri->numIndexes;
	backEnd.pc.c_drawVertexes += tri->numVerts;
}

/*
=============
RB_RHI_ParticleLooksLikeSmoke

Heuristic for the smoke-darkness blend: does this particle material read as
smoke/steam/dust rather than a self-lit effect (fire, sparks, glares, energy)?
Doom 3 draws both with the same additive "blend add" and both span the whole
colour/brightness range, so pixels can't tell them apart - but the material
names can. Doom 3's smoke/steam/dust stages carry those words in the material
name (e.g. textures/particles/smokepuff) while flames use firestrip, pfirebig,
flamesparks, spark3 etc. So additive particles are only dimmed when their
material name matches this allow-list; everything else stays bright. Alpha-
blended particles are dimmed regardless (fire/sparks are additive, so alpha
is safe).
=============
*/
static bool RB_RHI_ParticleLooksLikeSmoke( const idMaterial *mat ) {
	if ( !mat ) {
		return false;
	}
	// The name-keyword classification is done once at IR build and cached (MaterialIR::
	// particleSmoke), instead of copying the name + running ~12 substring searches per
	// additive particle per frame. IR_Get is a hashed lookup, rebuilt on reloadShaders.
	const rhi::MaterialIR *ir = rhi::IR_Get( mat );
	return ir != NULL && ir->particleSmoke;
}

// r_smokeScatter: the narrower DARK-smoke (soot) sub-class — an absorbing medium that obscures
// the scene behind it rather than forward-scattering a blurred copy of it (see MaterialIR.cpp).
static bool RB_RHI_ParticleLooksLikeSooty( const idMaterial *mat ) {
	if ( !mat ) {
		return false;
	}
	const rhi::MaterialIR *ir = rhi::IR_Get( mat );
	return ir != NULL && ir->particleSooty;
}

/*
=============
RB_RHI_RenderSoftParticleStage

SteveL #3878 particle softening on the GL3/Vulkan backends, DUDE's variant (2026-10-26): the
particle quad is drawn as it would be without softening - depth-tested, so whatever is in front of
it hides it - and fades out only over the last few units in front of the geometry it cuts into
(sampled from _currentDepth), so smoke, fire and dust lose the hard seam where they meet walls and
floors and nothing else changes. The Dark Mod's original (still the legacy backend's, in
draw_common.cpp) forced the depth test off and faded a sphere of the particle's radius, plus a fade
near the eye, which let large particles show through anything nearer than that radius.

Only reached for DSF_SOFT_PARTICLE surfaces with a positive radius and an
additive or src-alpha blend; the front-end (R_AddDrawSurf) already gates the
flag to the GL3/Vulkan backends and to r_useSoftParticles + r_enableDepthCapture.
Returns false (leaving nothing drawn) if the softparticle program failed to
build, so the caller can fall through to the generic path.
=============
*/
static bool RB_RHI_RenderSoftParticleStage( rhi::RHI *r, const viewDef_t *viewDef, const drawSurf_t *surf,
                                            const shaderStage_t *pStage, const float *regs, int src_blend,
                                            const float color[4], const float mvp[16], const srfTriangles_t *tri,
                                            rhi::BufferHandle vb, int vertOfs, rhi::BufferHandle ib, int idxOfs ) {
	rhi::ShaderHandle prog = r->LoadShader( "softparticle" );
	if ( !prog ) {
		return false;	// shader unavailable: let the caller draw it generically
	}

	rhi::RenderParams parms;
	memset( &parms, 0, sizeof( parms ) );
	memcpy( parms.mvpMatrix, mvp, sizeof( parms.mvpMatrix ) );

	// diffuse (texture) matrix — identical reg evaluation to the generic path
	if ( pStage->texture.hasMatrix ) {
		parms.diffuseMatrixS[0] = regs[pStage->texture.matrix[0][0]];
		parms.diffuseMatrixS[1] = regs[pStage->texture.matrix[0][1]];
		parms.diffuseMatrixS[2] = 0.0f;
		parms.diffuseMatrixS[3] = regs[pStage->texture.matrix[0][2]];
		parms.diffuseMatrixT[0] = regs[pStage->texture.matrix[1][0]];
		parms.diffuseMatrixT[1] = regs[pStage->texture.matrix[1][1]];
		parms.diffuseMatrixT[2] = 0.0f;
		parms.diffuseMatrixT[3] = regs[pStage->texture.matrix[1][2]];
		if ( parms.diffuseMatrixS[3] < -40.0f || parms.diffuseMatrixS[3] > 40.0f ) {
			parms.diffuseMatrixS[3] -= (int)parms.diffuseMatrixS[3];
		}
		if ( parms.diffuseMatrixT[3] < -40.0f || parms.diffuseMatrixT[3] > 40.0f ) {
			parms.diffuseMatrixT[3] -= (int)parms.diffuseMatrixT[3];
		}
	} else {
		parms.diffuseMatrixS[0] = 1.0f;
		parms.diffuseMatrixT[1] = 1.0f;
	}

	// Particle colour. softparticle.vert computes
	// var_Color = (attr_Color*modulate + add) * u_color, exactly as the generic stage path fills it
	// (RB_RHI_FillStageParms): the particle system fades particles through the per-vertex colour, and the
	// stage colour multiplies it. DUDE (2026-11-25): this used to set the stage colour to 1 whenever the stage
	// used vertex colour, and treated "inverseVertexColor" as plain vertex colour, so softened particles drew
	// brighter than the same stage unsoftened - 20 times for Prey's light shafts (textures/particles/lightbeam1,
	// "rgb 0.05"), seen as bright bands through its portals. Prey has 72 particle materials with vertex colour
	// and a stage colour; Doom 3 and RoE one (textures/particles/p_lightning6), now back to its vanilla level.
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
	parms.color[0] = color[0]; parms.color[1] = color[1]; parms.color[2] = color[2]; parms.color[3] = color[3];

	// env[23]: { radius, 1/fadeRange }. DUDE: a soft particle is drawn as it would be without softening -
	// depth-tested, so what is in front of it hides it, near the viewer too - and fades out only over
	// the last few units in front of what it cuts into (12, or half the particle when smaller): just the
	// hard line where a sprite meets a wall or the floor goes. The Dark Mod's original drew with no depth
	// test and faded a sphere about the sprite, which let a sprite show through anything nearer than its
	// radius (fire through a car's bonnet; 2026-10-26, user).
	parms.particleRadius[0] = surf->particle_radius;
	parms.particleRadius[1] = 1.0f / Min( 12.0f, surf->particle_radius * 0.5f );

	// env[24]: colour-channel mask added to the fade multiplier. Additive blends
	// fade their RGB; alpha blends fade their alpha (leave the rest at 1).
	if ( src_blend == GLS_SRCBLEND_SRC_ALPHA ) {
		parms.channelMask[0] = parms.channelMask[1] = parms.channelMask[2] = 1.0f;
		parms.channelMask[3] = 0.0f;
	} else {	// GLS_SRCBLEND_ONE
		parms.channelMask[0] = parms.channelMask[1] = parms.channelMask[2] = 0.0f;
		parms.channelMask[3] = 1.0f;
	}

	// env[22].xy: reciprocal of the (power-of-two) _currentDepth size, mapping
	// gl_FragCoord to a depth texcoord (RB_SetProgramEnvironment / #3877).
	parms.depthTexRecip[0] = 1.0f / globalImages->currentDepthImage->uploadWidth;
	rhi::FillDepthParms( parms, backEnd.viewDef ? backEnd.viewDef->projectionMatrix : NULL );	// this view's depth -> view z pair (cinematics cram the near plane)
	parms.depthTexRecip[1] = 1.0f / globalImages->currentDepthImage->uploadHeight;
	// env[22].zw: this view's first pixel in the target. Vulkan's depth capture puts the view's
	// rectangle at the image's corner (top-down) and gl_FragCoord is the target's: a view the game
	// renders into a crop lands on the target's bottom rows, so its fragments step back to the
	// capture's origin. 0 for full views, and on GL (the crop sits at the target's origin there).
	if ( rhi::GetActiveBackendType() == rhi::BT_VULKAN && viewDef->isCropView && r->SceneImageHeight() > 0 ) {
		const int viewH = viewDef->viewport.y2 - viewDef->viewport.y1 + 1;
		parms.depthTexRecip[2] = (float)( tr.viewportOffset[0] + viewDef->viewport.x1 );
		parms.depthTexRecip[3] = (float)( r->SceneImageHeight() - ( tr.viewportOffset[1] + viewDef->viewport.y1 + viewH ) );
	}

	// DUDE smoke-darkness blend: dim smoke/steam/dust where the scene behind it is
	// dark, so puffs fade into shadow instead of reading as grey blobs. Snapshot the
	// lit scene into _currentRender once per view — particles sort back-to-front, so
	// opaque geometry, sky and emissive fills are already down when the first smoke
	// draws — then feed the shader the blend params (localParam0) and the render-
	// target size (localParam1) so it can sample the background luminance.
	// localParam0/1 are otherwise unused here.
	//
	// Alpha-blended particles ('blend blend') are dimmed unconditionally — smoke/fog/
	// dust; fire and sparks are additive, so alpha is safe. Additive particles
	// ('blend add', e.g. the common textures/particles/smokepuff steam) are dimmed
	// only when the material name reads as smoke, so additive flames/glares stay
	// bright. The shader branches alpha vs additive on channelMask.a.
	// DUDE lit smoke (r_smokeLit) rides the same classification and background capture: the smoke takes the colour
	// and level of the light around it. Either feature on makes a smoke particle "smoke" here; the shader gates each
	// on its own enable (localParam0.x dark blend, localParam0.w lit strength).
	bool smokeParticle = false;
	if ( src_blend == GLS_SRCBLEND_SRC_ALPHA ) {
		smokeParticle = true;
	} else if ( src_blend == GLS_SRCBLEND_ONE ) {
		smokeParticle = RB_RHI_ParticleLooksLikeSmoke( surf->material );
	}
	// r_smokeDarkBlend is the MASTER switch of environment-aware smoke (the Graphics tab's one toggle): off = the stock
	// smoke, every part below off; on = the darkness blend plus lit smoke and density at their own (debug-tab) levels.
	const bool darkBlendOn = r_smokeDarkBlend.GetBool();
	const float litStrength = darkBlendOn ? idMath::ClampFloat( 0.0f, 1.0f, r_smokeLit.GetFloat() ) : 0.0f;
	// smoke density (r_smokeDensity): what is seen through smoke blurs. Additive smoke is drawn premultiplied so it can
	// also hide what is behind it (smokeAbsorb); alpha smoke keeps its blend and blurs what shows through it.
	const bool smokeDensityOn = smokeParticle && darkBlendOn && r_smokeDensity.GetFloat() > 0.0f;
	const bool smokeAbsorb = smokeDensityOn && src_blend == GLS_SRCBLEND_ONE;
	const bool smokeDark = smokeParticle && ( darkBlendOn || litStrength > 0.0f || smokeDensityOn );
	const bool vkMode = rhi::GetActiveBackendType() == rhi::BT_VULKAN;
	rhi::ImageHandle smokeLightImg = 0;
	// the pre-smoke capture's blur pyramid (RB_RHI_SmokeScenePyramid), made with the capture: once per view
	static rhi::ImageHandle smokePyrImg = 0;
	static float smokePyrMaxLod = 0.0f;
	if ( smokeDark ) {
		if ( !backEnd.smokeBackgroundCaptured ) {
			if ( vkMode ) {
				RB_RHI_CopyCurrentRender( viewDef );	// RHI copy, no GL binds
			} else {
				rhi::gl3ActiveTexture( GL_TEXTURE2 );
				backEnd.glState.currenttmu = 2;
				RB_RHI_CopyCurrentRender( viewDef );	// binds + fills _currentRender on unit 2
				rhi::gl3ActiveTexture( GL_TEXTURE0 );
				backEnd.glState.currenttmu = 0;
			}
			backEnd.smokeBackgroundCaptured = true;
			// the density blur and the lit-smoke light read the scene behind a puff over several taps: a pyramid lets
			// them read it as coarse as the taps' spacing, so they blend instead of showing a copy per tap
			smokePyrImg = 0;
			smokePyrMaxLod = 0.0f;
			if ( darkBlendOn && ( r_smokeDensity.GetFloat() > 0.0f || litStrength > 0.0f ) ) {
				smokePyrImg = RB_RHI_SmokeScenePyramid( r, viewDef->viewport.x2 - viewDef->viewport.x1 + 1,
				                                        viewDef->viewport.y2 - viewDef->viewport.y1 + 1, smokePyrMaxLod );
			}
		}
		parms.localParam0[0] = darkBlendOn ? 1.0f : 0.0f;			// dark-blend enable
		parms.localParam0[1] = r_smokeDarkBlendFloor.GetFloat();	// opacity on a black background
		parms.localParam0[2] = idMath::ClampFloat( 0.05f, 1.0f, r_smokeDarkBlendKnee.GetFloat() );	// knee luma -> full
		parms.localParam0[3] = litStrength;							// lit smoke strength (0 = off)
		// windowCoord.x = the projection's focal length in pixels (the lit / density taps spread over the puff's size on
		// screen); .y = the smoke-density gain (0 = off: the puff stays additive)
		parms.windowCoord[0] = viewDef->projectionMatrix[0] * 0.5f * (float)( viewDef->viewport.x2 - viewDef->viewport.x1 + 1 );
		parms.windowCoord[1] = smokeDensityOn ? 2.0f * idMath::ClampFloat( 0.0f, 1.0f, r_smokeDensity.GetFloat() ) : 0.0f;
		// .z = the blur pyramid's last level, .w = 1 when there is one (unit 4; 0 = the taps read the capture)
		parms.windowCoord[2] = smokePyrMaxLod;
		parms.windowCoord[3] = smokePyrImg != 0 ? 1.0f : 0.0f;
		// r_smokeScatter: DARK, absorbing smoke (soot) obscures the scene behind it instead of
		// passing a blurred, forward-scattered copy of it through the way bright vapour does.
		// particleRadius.z = 1 when this material names as soot (smoke/smog/fume/exhaust/soot);
		// .w = the fraction of the vapour forward-scatter such smoke keeps (the puff's own
		// darkness scales it further in the shader). Steam/fog/mist/dust leave .z 0 and are
		// unchanged. Only read in the shader's density branches (windowCoord.y > 0).
		parms.particleRadius[2] = RB_RHI_ParticleLooksLikeSooty( surf->material ) ? 1.0f : 0.0f;
		parms.particleRadius[3] = idMath::ClampFloat( 0.0f, 1.0f, r_smokeScatter.GetFloat() );
		if ( litStrength > 0.0f ) {
			// the light: Path Tracing's albedo-free DI buffer (unit 3) when there is one, else the background capture.
			// screenCorrection = ( 1 / view size for the DI buffer, its scale, the reference level ); windowCoord.x = the
			// projection's focal length in pixels, so the shader spreads its taps over the puff's size on screen.
			float lightScale = 1.0f;
			bool lightLinear = false;
			smokeLightImg = vkMode ? RB_RHI_SmokeLightSource( r, lightScale, lightLinear ) : 0;
			const int vw = viewDef->viewport.x2 - viewDef->viewport.x1 + 1;
			const int vh = viewDef->viewport.y2 - viewDef->viewport.y1 + 1;
			parms.localParam1[2] = smokeLightImg == 0 ? 0.0f : ( lightLinear ? 2.0f : 1.0f );
			parms.screenCorrection[0] = vw > 0 ? 1.0f / vw : 0.0f;
			parms.screenCorrection[1] = vh > 0 ? 1.0f / vh : 0.0f;
			parms.screenCorrection[2] = lightScale;
			parms.screenCorrection[3] = idMath::ClampFloat( 0.05f, 2.0f, r_smokeLitRef.GetFloat() );
		}
		const float rw = (float)globalImages->currentRenderImage->uploadWidth;
		const float rh = (float)globalImages->currentRenderImage->uploadHeight;
		parms.localParam1[0] = rw > 0.0f ? 1.0f / rw : 0.0f;
		parms.localParam1[1] = rh > 0.0f ? 1.0f / rh : 0.0f;
		// GitHub #40: the capture can be bigger than the view (it keeps the largest size copied into it; the view
		// fills its bottom-left corner, as RB_RHI_SmokeScenePyramid's level 0 assumes). Taps spread up to 64 px past
		// the right / top edge of the screen then read stale texels of older frames (or maps): bright colour
		// blow-ups that look different every time. diffuseModifier.xy = the view's last valid capture texcoord,
		// .zw = the first (half a texel in); every capture / pyramid tap clamps to that rectangle.
		{
			const int vw = viewDef->viewport.x2 - viewDef->viewport.x1 + 1;
			const int vh = viewDef->viewport.y2 - viewDef->viewport.y1 + 1;
			parms.diffuseModifier[0] = rw > 0.0f ? ( Min( (float)vw, rw ) - 0.5f ) / rw : 1.0f;
			parms.diffuseModifier[1] = rh > 0.0f ? ( Min( (float)vh, rh ) - 0.5f ) / rh : 1.0f;
			parms.diffuseModifier[2] = rw > 0.0f ? 0.5f / rw : 0.0f;
			parms.diffuseModifier[3] = rh > 0.0f ? 0.5f / rh : 0.0f;
		}
		if ( vkMode && rh > 0.0f ) {
			// Vulkan gl_FragCoord is top-down but the capture keeps GL's
			// bottom-up layout: y' = (targetHeight - fragY) / rh -- the height of the target this
			// pass draws into: the scene buffer (the world render size under sub-native FSR2), else
			// the window
			const int targetH = ( rbHdrActiveThisFrame && !rbHdrCompositeActive ) ? rhiHdrH : glConfig.vidHeight;
			parms.localParam1[1] = -1.0f / rh;
			parms.localParam1[3] = (float)targetH / rh;
		}
	}

	rhi::BufferHandle ub;
	int uniOfs = r->AllocUniforms( &parms, sizeof( parms ), &ub );

	// unit 0 = particle diffuse, unit 1 = _currentDepth
	rhi::ImageHandle vkTex[5] = { 0, 0, 0, 0, 0 };
	if ( vkMode ) {
		if ( pStage->texture.image ) {
			pStage->texture.image->Bind();	// upload trigger only under Vulkan
			vkTex[0] = pStage->texture.image->rhiHandle;
		}
		vkTex[1] = globalImages->currentDepthImage->rhiHandle;
		if ( smokeDark && globalImages->currentRenderImage->rhiCaptured ) {
			vkTex[2] = globalImages->currentRenderImage->rhiHandle;
		}
		vkTex[3] = smokeLightImg;		// lit smoke: the DI buffer (0 = none; the shader reads it only when localParam1.z > 0)
		if ( smokeDark ) {
			vkTex[4] = smokePyrImg;		// the blur pyramid (0 = none; read only when windowCoord.w > 0)
		}
	} else {
		rhi::gl3ActiveTexture( GL_TEXTURE0 );
		backEnd.glState.currenttmu = 0;
		if ( pStage->texture.image ) {
			pStage->texture.image->Bind();
		}
		rhi::gl3ActiveTexture( GL_TEXTURE1 );
		backEnd.glState.currenttmu = 1;
		globalImages->currentDepthImage->Bind();
		if ( smokeDark ) {
			// unit 2 = _currentRender (captured lit scene) for the darkness blend
			rhi::gl3ActiveTexture( GL_TEXTURE2 );
			backEnd.glState.currenttmu = 2;
			globalImages->currentRenderImage->Bind();
			if ( smokePyrImg != 0 ) {
				// unit 4 = the blur pyramid (a render target, not an idImage: raw bind, the tmu cache told)
				rhi::gl3ActiveTexture( GL_TEXTURE4 );
				qglBindTexture( GL_TEXTURE_2D, (GLuint)smokePyrImg );
				backEnd.glState.tmu[4].current2DMap = -1;
			}
		}
		rhi::gl3ActiveTexture( GL_TEXTURE0 );
		backEnd.glState.currenttmu = 0;
	}

	// the stage's own depth test (see env[23] above); strip alpha-test bits, which the soft-particle
	// shader doesn't implement
	rhi::PipelineDesc pd;
	pd.stateBits = pStage->drawStateBits & ~GLS_ATEST_BITS;
	if ( smokeAbsorb ) {
		// smoke density: premultiplied (ONE, ONE_MINUS_SRC_ALPHA) - the RGB still adds the puff's glow, alpha = its density
		// takes that share of the scene behind (softparticle.frag returns most of it, blurred)
		pd.stateBits = ( pd.stateBits & ~( GLS_SRCBLEND_BITS | GLS_DSTBLEND_BITS ) ) | GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE_MINUS_SRC_ALPHA;
	}
	pd.shader = prog;
	pd.vertexLayout = rhi::VL_DRAWVERT;
	pd.cullType = RB_RHI_CullFor( viewDef, surf->material->GetCullType() );
	r->BindPipeline( pd );

	// No RB_RHI_DeformSubStage redirect (unlike the ARB/texgen helpers): a soft particle
	// is a view-oriented, all-additive/alpha sprite, never a classifier-approved tess body,
	// so tri->tessDeformVB is always 0 here and the deform would be a no-op anyway.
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
	if ( vkMode ) {
		da.textures[0] = vkTex[0];
		da.textures[1] = vkTex[1];
		da.textures[2] = vkTex[2];
		da.textures[3] = vkTex[3];
		da.textures[4] = vkTex[4];
	}
	r->Draw( da );

	// unbind _currentDepth (and _currentRender) so later stages expecting only
	// unit 0 aren't fed a stale binding
	if ( !vkMode ) {
		rhi::gl3ActiveTexture( GL_TEXTURE1 );
		backEnd.glState.currenttmu = 1;
		globalImages->BindNull();
		if ( smokeDark ) {
			rhi::gl3ActiveTexture( GL_TEXTURE2 );
			backEnd.glState.currenttmu = 2;
			globalImages->BindNull();
			if ( smokePyrImg != 0 ) {
				// the pyramid is rebuilt into this texture next view: never leave it bound while it is a target
				rhi::gl3ActiveTexture( GL_TEXTURE4 );
				qglBindTexture( GL_TEXTURE_2D, 0 );
				backEnd.glState.tmu[4].current2DMap = -1;
			}
		}
		rhi::gl3ActiveTexture( GL_TEXTURE0 );
		backEnd.glState.currenttmu = 0;
	}

	backEnd.pc.c_drawElements++;
	backEnd.pc.c_drawIndexes += tri->numIndexes;
	backEnd.pc.c_drawVertexes += tri->numVerts;
	return true;
}

/*
=============
RB_RHI_StagePolyOffset{Begin,End}

Per-stage polygon offset (Material privatePolygonOffset): some weapon/decal stages
carry their own offset on top of any material-level MF_POLYGONOFFSET. Stock GL applies
it in RB_PrepareStageTexturing / disables it in RB_FinishStageTexturing
(draw_common.cpp:87,260); the RHI stage path never ported it (VK doubly so — qgl* are
NULL no-ops, only r->SetPolygonOffset -> vkCmdSetDepthBias lands). Mirrors the
material-level dual pattern at the top of RB_RHI_RenderShaderPasses. End restores the
material-level offset (or none) rather than leaving the stage's value latched, because
on VK the dynamic depth bias persists per-draw and would bleed into the following stages.

DEPTHFUNC_EQUAL stages take the offset too (docs/burn-away-ember.md). At EQUAL a stage
must match the sealed prepass depth exactly, so the depth prepasses (RB_RHI_FillDepthBuffer
and the merged gbuffer prepass) bracket every live alpha-tested stage with this SAME
per-stage offset -- stock RB_T_FillDepthBuffer does it via RB_PrepareStageTexturing. That
is the whole burning-corpse mechanism: the imp's two "if parm7" dissolve stages alpha-test
the same imp_dis map at thresholds 0.05+0.3t (skin, no offset) and 0.3t (fire,
privatePolygonOffset -1 = pushed AWAY). The prepass seals the skin at depth D and the
thin band where only the lower threshold passes at D+bias; the lit interaction passes
match only D, the fire stage (also biased) matches only the band. So the ember shows
ONLY along the receding edge, exactly as vanilla. Skipping the offset here (or in the
prepass) collapses both thresholds onto one depth and the ember floods the whole body.
Material-level MF_POLYGONOFFSET composes the same way: the prepass applies it as well.
=============
*/
bool RB_RHI_StageWantsPolyOffset( const shaderStage_t *pStage ) {
	return pStage->privatePolygonOffset != 0.0f;
}

void RB_RHI_StagePolyOffsetBegin( rhi::RHI *r, const shaderStage_t *pStage ) {
	if ( !RB_RHI_StageWantsPolyOffset( pStage ) ) {
		return;
	}
	if ( qglEnable != NULL ) {
		qglEnable( GL_POLYGON_OFFSET_FILL );
		qglPolygonOffset( r_offsetFactor.GetFloat(), r_offsetUnits.GetFloat() * pStage->privatePolygonOffset );
	}
	r->SetPolygonOffset( true, r_offsetFactor.GetFloat(), r_offsetUnits.GetFloat() * pStage->privatePolygonOffset );
}

void RB_RHI_StagePolyOffsetEnd( rhi::RHI *r, const shaderStage_t *pStage, const idMaterial *shader ) {
	if ( !RB_RHI_StageWantsPolyOffset( pStage ) ) {
		return;
	}
	if ( shader->TestMaterialFlag( MF_POLYGONOFFSET ) ) {
		// a material-level offset wraps the whole stage loop — restore it (matches
		// draw_common.cpp:260 leaving MF_POLYGONOFFSET's offset in place)
		if ( qglEnable != NULL ) {
			qglPolygonOffset( r_offsetFactor.GetFloat(), r_offsetUnits.GetFloat() * shader->GetPolygonOffset() );
		}
		r->SetPolygonOffset( true, r_offsetFactor.GetFloat(), r_offsetUnits.GetFloat() * shader->GetPolygonOffset() );
	} else {
		if ( qglDisable != NULL ) {
			qglDisable( GL_POLYGON_OFFSET_FILL );
		}
		r->SetPolygonOffset( false, 0.0f, 0.0f );
	}
}

/*
=============
RB_RHI_FillStageParms

Fills the per-stage RenderParams for a generic ambient stage: texture matrix,
the berserk / hell-time display overrides, vertex-color mode, stage color, the
C-lite HDR additive overbright, and the fixed-function alpha-test translation.
Lifted verbatim from RB_RHI_RenderShaderPasses; parms is owned by the caller so
the later tess fill + AllocUniforms still see it.
=============
*/
static void RB_RHI_FillStageParms( rhi::RenderParams &parms, const float mvp[16],
        const shaderStage_t *pStage, const float *regs, const float color[4],
        bool isBerserkBlit, rhi::ImageHandle berserkTrail,
        bool isHelltimeDraw, rhi::ImageHandle helltimeTrail, float helltimeSsX, float helltimeSsY,
        bool litHighlight ) {
	memset( &parms, 0, sizeof( parms ) );
	memcpy( parms.mvpMatrix, mvp, sizeof( parms.mvpMatrix ) );

	// texture matrix (same reg evaluation as R_SetDrawInteraction)
	if ( pStage->texture.hasMatrix ) {
		parms.diffuseMatrixS[0] = regs[pStage->texture.matrix[0][0]];
		parms.diffuseMatrixS[1] = regs[pStage->texture.matrix[0][1]];
		parms.diffuseMatrixS[2] = 0.0f;
		parms.diffuseMatrixS[3] = regs[pStage->texture.matrix[0][2]];
		parms.diffuseMatrixT[0] = regs[pStage->texture.matrix[1][0]];
		parms.diffuseMatrixT[1] = regs[pStage->texture.matrix[1][1]];
		parms.diffuseMatrixT[2] = 0.0f;
		parms.diffuseMatrixT[3] = regs[pStage->texture.matrix[1][2]];
		// keep scroll offsets from growing unbounded
		if ( parms.diffuseMatrixS[3] < -40.0f || parms.diffuseMatrixS[3] > 40.0f ) {
			parms.diffuseMatrixS[3] -= (int)parms.diffuseMatrixS[3];
		}
		if ( parms.diffuseMatrixT[3] < -40.0f || parms.diffuseMatrixT[3] > 40.0f ) {
			parms.diffuseMatrixT[3] -= (int)parms.diffuseMatrixT[3];
		}
	} else {
		parms.diffuseMatrixS[0] = 1.0f;
		parms.diffuseMatrixT[1] = 1.0f;
	}

	// berserk vision display (berserk.frag): show the accumulated feedback buffer when
	// present (hasTrail → .z), else the plain captured scene. The stage's texture matrix
	// (the _scratch V-flip) still drives var_TexCoord for both.
	if ( isBerserkBlit ) {
		parms.localParam0[2] = berserkTrail ? 1.0f : 0.0f;
	}
	// hell-time display: same `berserk` display shader — show the accumulated trail (which
	// already folds the sharp centre + the edge zoom-trail) when present, else the plain scene.
	if ( isHelltimeDraw ) {
		parms.localParam0[2] = helltimeTrail ? 1.0f : 0.0f;
		if ( helltimeTrail ) {
			// map cr_draw's [0..shiftScale] stretchpic texcoords onto the full 0..1 trail RT
			// (see the shiftScale computation above). Only when a trail exists; the no-trail
			// fallback keeps cr_draw's own texcoords so it samples _currentRender correctly.
			parms.diffuseMatrixS[0] = ( helltimeSsX > 0.0f ) ? 1.0f / helltimeSsX : 1.0f;
			parms.diffuseMatrixS[1] = 0.0f;
			parms.diffuseMatrixS[3] = 0.0f;
			parms.diffuseMatrixT[0] = 0.0f;
			parms.diffuseMatrixT[1] = ( helltimeSsY > 0.0f ) ? 1.0f / helltimeSsY : 1.0f;
			parms.diffuseMatrixT[3] = 0.0f;
		}
	}

	// vertex color mode: var_Color = (attr_Color*modulate + add) * u_color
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
	parms.color[0] = color[0];
	parms.color[1] = color[1];
	parms.color[2] = color[2];
	parms.color[3] = color[3];

	// DUDE C-lite HDR overbright (docs/hdr-pipeline.md Phase C): scale additive
	// self-illum stages (blend add — lamps, monitor screens, fire, glares) so they
	// exceed 1.0 in the float scene buffer, giving the tonemap curve real highlight
	// range and eye-adaptation bright anchors to measure. Only while the HDR float
	// target is bound (on the 8-bit path >1 would just clip to white) AND a tonemap
	// curve is active (r_hdrTonemap>=1, like r_hdrExposure — so the faithful mode-0
	// look is never touched), RGB only (alpha untouched), and only for the ONE|ONE
	// additive blend. The >1 guard makes r_hdrOverbright 1 skip entirely, so it stays
	// bit-identical whenever it is off. Boosts the old-style generic stages here; soft
	// particles, custom-ARB and texgen stages took an earlier branch and stay unboosted.
	// (not a decal highlight scaled by the wall's light, r_decalLitHighlights: it reflects, it doesn't emit)
	if ( rbHdrActiveThisFrame && R_HdrOverbrightEnabled() && !litHighlight
	     && ( pStage->drawStateBits & ( GLS_SRCBLEND_BITS | GLS_DSTBLEND_BITS ) ) == ( GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE ) ) {
		const float ob = r_hdrOverbright.GetFloat();
		parms.color[0] *= ob;
		parms.color[1] *= ob;
		parms.color[2] *= ob;
		// pre-saturate so the tonemap doesn't wash coloured emissive (fire/lava) to white;
		// generic.frag reads localParam0.x (>1 = boost, white is unaffected).
		parms.localParam0[0] = r_hdrOverbrightSat.GetFloat();
	}

	// DUDE: the stock renderer drew into 8-bit targets, which clamp a stage's output to 0..1 before it blends, so a
	// stage that multiplies what is already there - filter (dstColor, zero), modulate (zero, srcColor), 2x modulate
	// (dstColor, srcColor), (zero, oneMinusSrcColor) - could only darken it or leave it, whatever its colour. Prey's
	// floor grime decals (textures/decals/grime*: a filter with "rgb 2.0") rely on that: twice a mid-grey texture is
	// neutral, darker grime darkens, and the brighter texels clip to 1. The HDR float scene buffer clamps nothing, so
	// those texels brightened the floor and every decal showed as a lit rectangle. generic.frag clamps such a stage's
	// output (localParam0.w) as the 8-bit target did. Additive and alpha-blended stages keep their HDR range.
	if ( rbHdrActiveThisFrame ) {
		const int srcBlend = pStage->drawStateBits & GLS_SRCBLEND_BITS;
		const int dstBlend = pStage->drawStateBits & GLS_DSTBLEND_BITS;
		if ( litHighlight || srcBlend == GLS_SRCBLEND_DST_COLOR
		     || dstBlend == GLS_DSTBLEND_SRC_COLOR || dstBlend == GLS_DSTBLEND_ONE_MINUS_SRC_COLOR ) {
			parms.localParam0[3] = 1.0f;
		}
	}

	// fixed-function alpha test bits -> in-shader test (fail if a < ref)
	switch ( pStage->drawStateBits & GLS_ATEST_BITS ) {
	case GLS_ATEST_GE_128:
		parms.alphaTest[0] = 0.5f;
		parms.alphaTest[1] = 1.0f;
		break;
	case GLS_ATEST_EQ_255:
		parms.alphaTest[0] = 1.0f;
		parms.alphaTest[1] = 1.0f;
		break;
	case GLS_ATEST_LT_128:
		RB_RHI_LogOnce( "GLS_ATEST_LT_128 stages" );
		break;
	default:
		break;
	}
}

/*
=============
RB_RHI_BuildStagePipeline

Translates a generic stage's draw-state bits into a PipelineDesc and binds it:
the 2D-view depth-always override, the hell-time opaque-replace override, the
berserk / hell-time `berserk` display shader, cull, and the tessellate flag.
Lifted verbatim from RB_RHI_RenderShaderPasses.
=============
*/
// DUDE: Prey's glow overlay (RB_RHI_PreyGlowOverlay) is drawing its glow-only view: the shader
// passes draw only glowStage stages, and leave the scene's depth as it is
static bool rbPreyGlowView = false;

static bool RB_RHI_MaterialHasPreyGlow( const idMaterial *material ) {
	for ( int i = 0; material != NULL && i < material->GetNumStages(); i++ ) {
		if ( material->GetStageExtra( material->GetStage( i ) ).preyGlowStage ) {
			return true;
		}
	}
	return false;
}

static void RB_RHI_BuildStagePipeline( rhi::RHI *r, const viewDef_t *viewDef,
        const idMaterial *shader, const shaderStage_t *pStage, const rhi::StageIR &si,
        bool tess, bool isBerserkBlit, bool isHelltimeDraw, bool litHighlight, bool parallax ) {
	// 2D views: legacy disables depth test entirely; equivalent here is
	// depth-always + no depth writes
	rhi::PipelineDesc pd;
	pd.stateBits = ( pStage->drawStateBits & ~GLS_ATEST_BITS );
	if ( litHighlight ) {
		// DUDE r_decalLitHighlights: the decal's painted-on highlight, ONE,ONE as authored, becomes
		// DST_COLOR,ONE - added in proportion to the light already on the wall (src * dst), so it
		// shows where the wall is lit and is gone on a wall in darkness
		pd.stateBits = ( pd.stateBits & ~GLS_SRCBLEND_BITS ) | GLS_SRCBLEND_DST_COLOR;
	}
	if ( !viewDef->viewEntitys ) {
		// 2D views (menu/console/HUD/loading): force depth-always. Clear any
		// authored depth-func first -- a stage that carries GLS_DEPTHFUNC_EQUAL
		// (e.g. the menu idlogo cinematic) would otherwise be left with BOTH
		// the EQUAL and ALWAYS bits set, and the compare-op translation picks
		// EQUAL (checked first), discarding every fragment against the 2D depth
		// buffer -> the surface renders black. (In 3D the EQUAL is legit: the
		// depth prepass gives it something to match, which is why the same
		// videoMap materials play fine in-game.)
		pd.stateBits = ( pd.stateBits & ~( GLS_DEPTHFUNC_EQUAL | GLS_DEPTHFUNC_ALWAYS ) )
			| GLS_DEPTHFUNC_ALWAYS | GLS_DEPTHMASK;
	}
	// Prey's glow-only view: each stage keeps its own depth test against the scene's depth (retail
	// draws it after a depth fill), but writes no depth - the scene keeps its own
	if ( rbPreyGlowView ) {
		pd.stateBits |= GLS_DEPTHMASK;
	}
	// hell-time display: cr_draw's stock blend is gl_dst_alpha, but the trail already folds
	// the sharp centre + edge zoom-trail, so draw it as an opaque replace of the clean-scene
	// framebuffer — the game's Blendback then cross-fades it in/out by the fader alpha.
	if ( isHelltimeDraw ) {
		pd.stateBits = GLS_DEPTHFUNC_ALWAYS | GLS_DEPTHMASK;
	}
	// berserk / hell-time vision: blit the accumulated feedback buffer through the `berserk`
	// display shader instead of a plain stretch — the zoom-trail lives in that buffer.
	pd.shader = ( isBerserkBlit || isHelltimeDraw ) ? r->LoadShader( "berserk" ) : si.program;
	if ( parallax ) {
		pd.shader = r->LoadShader( "generic_parallax" );	// the generic stage + the relief march (RB_RHI_StageParallax)
	}
	pd.vertexLayout = rhi::VL_DRAWVERT;
	pd.cullType = RB_RHI_CullFor( viewDef, shader->GetCullType() );
	pd.tessellate = tess;
	r->BindPipeline( pd );
}

/*
=============
RB_RHI_EmitStageDraw

Builds the DrawArgs for a generic stage (deform-once vs streamed geometry,
uniform binding, unit-0 stage image, tess bump/height on units 1/15, and the
berserk / hell-time trail on unit 1), issues the draw, and bumps the element/
index/vertex counters. Lifted verbatim from RB_RHI_RenderShaderPasses.
=============
*/
static void RB_RHI_EmitStageDraw( rhi::RHI *r, const srfTriangles_t *tri, const drawSurf_t *surf,
        const rhi::RenderParams &parms, rhi::BufferHandle ub, int uniOfs,
        rhi::BufferHandle vb, int vertOfs, rhi::BufferHandle ib, int idxOfs,
        rhi::ImageHandle stageImage, bool tess, idImage *tessBump, bool useDeform,
        bool isBerserkBlit, rhi::ImageHandle berserkTrail, bool isHelltimeDraw, rhi::ImageHandle helltimeTrail,
        rhi::ImageHandle parallaxHeight ) {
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
	da.textures[0] = stageImage;	// Vulkan path; 0 on GL3 (binds went via idImage)
	da.parallax = parallaxHeight;	// unit 11 for generic_parallax (Vulkan; 0 = none)
	if ( tess ) {
		// unit 1 = displacement bump for generic.tese (Vulkan-only; GL3 never
		// tessellates). tessBump is flatNormalMap when the material has no bump.
		idImage *bumpImg = tessBump ? tessBump : globalImages->flatNormalMap;
		bumpImg->Bind();		// upload trigger under Vulkan
		da.textures[1] = bumpImg->rhiHandle ? bumpImg->rhiHandle
		                                    : globalImages->flatNormalMap->rhiHandle;
		// DUDE: unit 15 = the SIGNED displacement height generic.tese actually pushes
		// with. Set straight on DrawArgs (this pass never went through RB_RHI_BindUnit),
		// and with the SAME image the zfill prepass used for this surface, or the blend
		// stage displaces to a different depth and fails depth-EQUAL against the seal.
		idImage *heightImg = RB_RHI_TessHeightImage( surf, true );
		heightImg->Bind();		// upload trigger under Vulkan
		da.tessHeight = heightImg->rhiHandle;
	}
	if ( isBerserkBlit ) {
		// unit 1 = the ghost trail (Vulkan needs it in DrawArgs; GL already bound it
		// in RB_RHI_BerserkAccum). Without a trail, bind _scratch as a placeholder so
		// the u_trail sampler is valid on Vulkan — the shader ignores it (hasTrail=0).
		da.textures[1] = berserkTrail ? berserkTrail : stageImage;
	}
	if ( isHelltimeDraw ) {
		// unit 1 = the hell-time trail (VK via DrawArgs; GL bound in RB_RHI_HelltimeAccum).
		// Placeholder = the stage's _currentRender when there's no trail (hasTrail=0).
		da.textures[1] = helltimeTrail ? helltimeTrail : stageImage;
	}
	r->Draw( da );

	backEnd.pc.c_drawElements++;
	backEnd.pc.c_drawIndexes += tri->numIndexes;
	backEnd.pc.c_drawVertexes += tri->numVerts;
}

/*
=============
RB_RHI_RenderShaderPasses

Ambient stages of one surface, driven by the Material IR: old-style stages
through the generic program, newStage customs through their transpiled ARB
pairs. Mirrors RB_STD_T_RenderShaderPasses stage for stage.
=============
*/
static void RB_RHI_RenderShaderPasses( rhi::RHI *r, const viewDef_t *viewDef, const drawSurf_t *surf,
                                       const viewEntity_t *&currentSpace, float mvp[16] ) {
	const srfTriangles_t *tri = surf->geo;
	const idMaterial *shader = surf->material;

	if ( !shader->HasAmbient() || shader->IsPortalSky() ) {
		return;
	}

	// an xray subview draws ambient passes for its x-ray entities only (xrayIndex 2, the skeletons), as
	// RB_STD_DrawShaderPasses does: the world, and the x-ray screen's own black stage in front of them,
	// stay out of the capture (#45)
	if ( viewDef->isXraySubview && surf->space->entityDef && surf->space->entityDef->parms.xrayIndex != 2 ) {
		return;
	}

	if ( surf->space != currentSpace ) {
		currentSpace = surf->space;
		RB_RHI_SpaceMvp( viewDef, surf->space, mvp );
	}

	// track scissor state in backEnd.currentScissor like every legacy pass —
	// split tracking desyncs from the GL state the world pass leaves behind
	// (the last light's scissor rect), clipping every surface drawn after
	if ( r_useScissor.GetBool() && !backEnd.currentScissor.Equals( surf->scissorRect ) ) {
		backEnd.currentScissor = surf->scissorRect;
		r->SetScissor( viewDef->viewport.x1 + backEnd.currentScissor.x1,
		               viewDef->viewport.y1 + backEnd.currentScissor.y1,
		               backEnd.currentScissor.x2 + 1 - backEnd.currentScissor.x1,
		               backEnd.currentScissor.y2 + 1 - backEnd.currentScissor.y1 );
	}

	if ( !tri->numIndexes ) {
		return;
	}
	// a GPU-skinned surface (r_gpuSkinNoUpload) has no ambient cache — it rasterizes from gpuSkinVB,
	// which RB_RHI_StreamAmbient binds directly — so treat gpuSkinVB as satisfying this precondition.
	if ( !tri->ambientCache && !tri->gpuSkinVB ) {
		return;
	}

	const float *regs = surf->shaderRegisters;

	// MATERIAL-level polygon offset (MF_POLYGONOFFSET): coplanar decals (bullet/blood
	// hits, signs) rely on it to win the depth test against the wall they sit on. The
	// GL path enables it via qglPolygonOffset; on Vulkan qglEnable is NULL, so the RHI
	// dynamic depth bias (SetPolygonOffset -> vkCmdSetDepthBias) is the only thing that
	// lands. Without it decals z-fight the wall and flicker in/out with the camera. This
	// offset wraps the WHOLE stage loop; the matching disable is at the end of this
	// function (mirrors RB_RHI_FillDepthBuffer). The separate PER-STAGE offset
	// (privatePolygonOffset: dissolve/weapon stages) is bracketed per draw inside the
	// loop by RB_RHI_StagePolyOffset{Begin,End}, which restore this material offset.
	if ( shader->TestMaterialFlag( MF_POLYGONOFFSET ) ) {
		if ( qglEnable != NULL ) {
			qglEnable( GL_POLYGON_OFFSET_FILL );
			qglPolygonOffset( r_offsetFactor.GetFloat(), r_offsetUnits.GetFloat() * shader->GetPolygonOffset() );
		}
		r->SetPolygonOffset( true, r_offsetFactor.GetFloat(),
		                     r_offsetUnits.GetFloat() * shader->GetPolygonOffset() );
	}

	// depth range hacks (matrix side handled by RB_RHI_SpaceMvp; these are
	// core-safe depth range calls, mirroring RB_STD_T_RenderShaderPasses)
	if ( surf->space->weaponDepthHack ) {
		RB_EnterWeaponDepthHack();
	}
	// (soft particles too: they keep the depth test, so they take the hack as unsoftened ones do)
	if ( surf->space->modelDepthHack != 0.0f ) {
		RB_EnterModelDepthHack( surf->space->modelDepthHack );
	}

	// stream this surface's frame-temporary geometry once, draw per stage
	rhi::BufferHandle vb, ib;
	int vertOfs, idxOfs;
	RB_RHI_StreamAmbient( r, tri, vb, vertOfs, ib, idxOfs );

	const rhi::MaterialIR *ir = rhi::IR_Get( shader );

	// DUDE berserk vision: the stock effect is a recursive _scratch feedback
	// (textures/decals/berserk zooms the previous frame 3% each frame) that doesn't
	// accumulate on the RHI path. Reproduce the "streak zoom" instead as a TEMPORAL ghost
	// trail (berserk_accum ping-pong) composited under the live scene: skip the broken
	// overlay here (note berserk is active this frame), then drive the trail + composite
	// when the fullscreen _scratch is blitted back. Legacy keeps its original feedback path.
	if ( ir->berserkMaterial ) {		// classified once at IR build (was an Icmp per surface/frame)
		rbBerserkFrame = true;
		return;	// _scratch stays the clean scene; the effect happens at the blit
	}
	// the fullscreen blit of the captured scene during berserk (dvMaterial == "_scratch").
	// rbBerserkFrame catches the active powerup (its overlay was seen this frame);
	// r_berserkFade (game-driven) additionally keeps the effect alive through the 2s
	// wind-down after berserk ends, when that overlay is no longer drawn.
	const float berserkFadeCvar = r_berserkFade.GetFloat();
	const bool isBerserkBlit = ( rbBerserkFrame || berserkFadeCvar > 0.0f ) && !viewDef->viewEntitys
		&& idStr::Icmp( shader->GetName(), "_scratch" ) == 0;

	// advance the feedback buffer once for this blit (before the per-stage draw so it's
	// bound for the display). rbBerserkFrame with a not-yet-updated fade cvar (SMP skew on
	// the first active frame) falls back to full strength.
	rhi::ImageHandle berserkTrail = 0;
	if ( isBerserkBlit ) {
		const float berserkFade = ( berserkFadeCvar > 0.0f ) ? berserkFadeCvar : 1.0f;
		if ( R_BackendSupportsEnhancements() ) {
			// baked-in look: 0.95 centerscale per 60fps-frame, full radial-mask feedback,
			// full-res (÷1) trail. See berserk_accum.frag for the stock-faithful math.
			berserkTrail = RB_RHI_BerserkAccum( r, viewDef, 0.95f, 1.0f, berserkFade, 1,
			                                    Sys_Milliseconds() );
		}
	}

	// DUDE hell-time / Artifact vision (D3XP FullscreenFX_Helltime): the stock effect recursively
	// zooms the previous frame into _accum (textures/smf/bloodorb{1,2,3}/ac_capture, masked by
	// bloodorb3.tga) — the same cross-frame capture that can't accumulate on the RHI (like
	// berserk's _scratch), so it shows "ghost duplicates". Suppress the broken capture/draw halves
	// and, at the final cr_draw blit, drive a ping-pong trail (RB_RHI_HelltimeAccum) + composite.
	// The material name carries the level (bloodorb1/2/3). The game's FxFader + Blendback fade the
	// effect in/out automatically, so no bridge cvar is needed. Legacy keeps its own _accum path.
	// hell-time level/pass classified once at IR build (was a Cmpn + char tests per surface/frame)
	bool isHelltimeDraw = false;
	if ( !viewDef->viewEntitys && ir->helltimeLevel >= 0 ) {
		rbHelltimeFrame = true;
		rbHelltimeLevel = ir->helltimeLevel;
		if ( ir->helltimeDraw ) {
			isHelltimeDraw = true;					// the display: composite the trail here
		} else {
			return;	// ac_init / ac_capture / cr_capture / ac_draw: kill the broken recursion
		}
	}
	rhi::ImageHandle helltimeTrail = 0;
	float helltimeSsX = 1.0f, helltimeSsY = 1.0f;
	if ( isHelltimeDraw && R_BackendSupportsEnhancements() ) {
		helltimeTrail = RB_RHI_HelltimeAccum( r, viewDef, rbHelltimeLevel, Sys_Milliseconds() );
		// cr_draw's stretchpic texcoords span only [0..shiftScale] (the _currentRender POT
		// convention), but the trail RT is a full-viewport 0..1 buffer. Rescale the display
		// texcoords by 1/shiftScale so the whole trail shows full-screen (centred).
		const int potW = globalImages->currentRenderImage->uploadWidth;
		const int potH = globalImages->currentRenderImage->uploadHeight;
		const int vw = viewDef->viewport.x2 - viewDef->viewport.x1 + 1;
		const int vh = viewDef->viewport.y2 - viewDef->viewport.y1 + 1;
		if ( potW > 0 ) { helltimeSsX = (float)vw / potW; }
		if ( potH > 0 ) { helltimeSsY = (float)vh / potH; }
	}

	for ( int k = 0; k < ir->surfaceStages.Num(); k++ ) {
		const rhi::StageIR &si = ir->surfaceStages[k];
		const shaderStage_t *pStage = shader->GetStage( si.stageNum );

		if ( regs[pStage->conditionRegister] == 0 ) {
			continue;
		}
		if ( rbPreyGlowView && !shader->GetStageExtra( pStage ).preyGlowStage ) {
			continue;		// Prey's glow-only view draws its glowStage stages alone
		}
		// skip ( GL_ZERO, GL_ONE ) stages, used for some alpha masks
		if ( ( pStage->drawStateBits & ( GLS_SRCBLEND_BITS | GLS_DSTBLEND_BITS ) ) == ( GLS_SRCBLEND_ZERO | GLS_DSTBLEND_ONE ) ) {
			continue;
		}
		if ( si.kind == rhi::SK_SKIP ) {
			continue;	// reason logged once at IR build
		}
		if ( si.kind == rhi::SK_CUSTOM_ARB ) {
			// _currentRender-sampling stages (heat haze, the RoE grabber warp)
			// are drawn in the post-process pass, after the framebuffer copy —
			// materials referencing _currentRender auto-sort to SS_POST_PROCESS
			RB_RHI_StagePolyOffsetBegin( r, pStage );
			RB_RHI_RenderCustomStage( r, viewDef, surf, pStage, si.program, mvp, vb, vertOfs, ib, idxOfs );
			RB_RHI_StagePolyOffsetEnd( r, pStage, shader );
			continue;
		}
		if ( si.kind == rhi::SK_BUILTIN_ARB ) {
			// Vulkan: stock customs through their hand-translated builtins (M5)
			RB_RHI_StagePolyOffsetBegin( r, pStage );
			RB_RHI_RenderBuiltinArbStage( r, viewDef, surf, pStage, si.program, mvp, vb, vertOfs, ib, idxOfs );
			RB_RHI_StagePolyOffsetEnd( r, pStage, shader );
			continue;
		}
		if ( si.kind == rhi::SK_TEXGEN ) {
			// fixed-function texgen (skybox / cube reflection / portal sky);
			// M5: cube images bind through DrawArgs on Vulkan (the descriptor
			// writer uses each image's own view — cube views included)
			RB_RHI_StagePolyOffsetBegin( r, pStage );
			RB_RHI_RenderTexgenStage( r, viewDef, surf, pStage, si, mvp, vb, vertOfs, ib, idxOfs );
			RB_RHI_StagePolyOffsetEnd( r, pStage, shader );
			continue;
		}

		float color[4];
		color[0] = regs[pStage->color.registers[0]];
		color[1] = regs[pStage->color.registers[1]];
		color[2] = regs[pStage->color.registers[2]];
		color[3] = regs[pStage->color.registers[3]];

		// skip stages that would draw nothing
		if ( ( pStage->drawStateBits & ( GLS_SRCBLEND_BITS | GLS_DSTBLEND_BITS ) ) == ( GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE )
			&& color[0] <= 0 && color[1] <= 0 && color[2] <= 0 ) {
			continue;
		}
		if ( ( pStage->drawStateBits & ( GLS_SRCBLEND_BITS | GLS_DSTBLEND_BITS ) ) == ( GLS_SRCBLEND_SRC_ALPHA | GLS_DSTBLEND_ONE_MINUS_SRC_ALPHA )
			&& color[3] <= 0 ) {
			continue;
		}

		// per-stage polygon offset (privatePolygonOffset: dissolve/burning corpse,
		// some weapon stages) wraps the actual draw below — the soft-particle helper
		// or the generic stage. Restored at each exit so it never latches into the
		// next stage on Vulkan's persistent dynamic depth bias. The depth prepasses
		// apply the same offset to the stage's alpha-tested coverage, so an EQUAL
		// stage (the burning-corpse fire) lands on its own biased depth band.
		RB_RHI_StagePolyOffsetBegin( r, pStage );

		// soft particles (#3878): fade this quad against captured scene depth
		// instead of drawing it as a hard billboard. The front-end flags the
		// surface + radius (GL3/Vulkan only); we only soften additive / src-alpha
		// blends, and only once _currentDepth has actually been captured.
		const int src_blend = pStage->drawStateBits & GLS_SRCBLEND_BITS;
		// "depth captured yet": uploadWidth on GL, rhiCaptured on Vulkan (a
		// demand-load can set uploadWidth there without a real capture)
		const bool depthCaptured = rhi::GetActiveBackendType() == rhi::BT_VULKAN
			? globalImages->currentDepthImage->rhiCaptured
			: globalImages->currentDepthImage->uploadWidth > 0;
		if ( ( surf->dsFlags & DSF_SOFT_PARTICLE ) && surf->particle_radius > 0.0f
			&& ( src_blend == GLS_SRCBLEND_ONE || src_blend == GLS_SRCBLEND_SRC_ALPHA )
			&& depthCaptured ) {
			if ( RB_RHI_RenderSoftParticleStage( r, viewDef, surf, pStage, regs, src_blend, color, mvp, tri, vb, vertOfs, ib, idxOfs ) ) {
				RB_RHI_StagePolyOffsetEnd( r, pStage, shader );
				continue;
			}
		}

		// DUDE r_decalLitHighlights: a decal's painted-on highlight scaled by the wall's light
		const bool litHighlight = r_decalLitHighlights.GetBool() && R_DecalLitHighlightStage( shader, pStage );

		rhi::RenderParams parms;
		RB_RHI_FillStageParms( parms, mvp, pStage, regs, color, isBerserkBlit, berserkTrail,
		                       isHelltimeDraw, helltimeTrail, helltimeSsX, helltimeSsY, litHighlight );

		// DUDE tessellation (docs/tessellation.md): this pass draws a material's ambient/emissive
		// stages. Two cases:
		//  - Roadmap B deform-once: a listed BODY surface was pre-deformed into tri->tessDeformVB this
		//    frame -- draw THAT (the same expanded, uniform-L buffer the zfill prepass sealed from) so a
		//    DEPTHFUNC_EQUAL emissive stage (e.g. the imp burning-corpse glow) matches the deformed depth
		//    instead of failing EQUAL against it. Gating on tessDeformVB!=0 means only a surface actually
		//    deform-dispatched (the body) takes it; a particle glow and the blood decal have none.
		//  - Otherwise (no deform buffer): fixed-function PN-tessellate via generic.tese (forBlendPass
		//    =true). generic.tese ALSO runs dudeTessDisplace off the surface bump (bound on unit 1 below),
		//    so an on-body EQUAL blend stage — the burning-corpse ember, a self-illum add, a mod emissive —
		//    lands on the displaced zfill depth instead of failing EQUAL wherever the body is pushed out
		//    (the bug that left the ember only on flat patches like the soles of the feet). The hard list
		//    gives a listed material the same answer here as in zfill, so the two always agree. A blood-
		//    overlay decal is a SEPARATE surface with no bump stage, so it binds flatNormalMap => relief 0
		//    => it merely follows the PN base with no push. Particles a corpse emits (`deform particle`,
		//    e.g. the RoE soul aura) carry their own unlisted materials and stay flat.
		bool useDeform = false;
		bool tess = RB_RHI_TessellateSurf( surf, true );
		if ( RB_RHI_TessellateSurf( surf, false ) && tri->tessDeformVB && tri->tessDeformIB ) {
			useDeform = true;
			tess = false;			// deform-once supersedes fixed-function tess for the body
		}
		idImage *tessBump = NULL;
		if ( tess ) {
			RB_RHI_SetTessParms( parms );
			// Bind the surface bump on unit 1 so generic.tese displaces this on-body blend
			// stage (the imp/zombie burning-corpse ember, a self-illum add, a mod emissive)
			// with the SAME bump texel / seam / strength as the zfill prepass it must match
			// at depth-EQUAL. Without it the stage PN-follows but does NOT displace, so it
			// fails EQUAL everywhere the body is displaced and survives only on flat patches
			// (the soles of the feet). Bump-less surfaces (blood decals) get flatNormalMap =>
			// relief 0 => no push, unchanged. u_bumpMatrix* is filled into parms here too.
			tessBump = RB_RHI_TessBumpForZfill( surf, parms );
		}

		// DUDE parallax (docs/parallax.md "Pass parity"): an emissive / overlay stage of a surface whose lit passes march
		// its relief samples where they shifted it. World surfaces only, which never tessellate or deform-once.
		rhi::ImageHandle parallaxHeight = 0;
		const bool parallax = si.kind == rhi::SK_GENERIC && si.texgen != TG_SCREEN && !tess && !useDeform && viewDef->viewEntitys != NULL
			&& !isBerserkBlit && !isHelltimeDraw && RB_RHI_StageParallax( surf, viewDef, parms, parallaxHeight );

		rhi::BufferHandle ub;
		int uniOfs = r->AllocUniforms( &parms, sizeof( parms ), &ub );

		rhi::ImageHandle stageImage = RB_RHI_BindStageImage( pStage, viewDef );
		if ( stageImage == RHI_SKIP_STAGE_IMAGE ) {
			RB_RHI_LogOnce( "VK: stage sampling a never-captured _currentRender/_scratch skipped" );
			RB_RHI_StagePolyOffsetEnd( r, pStage, shader );
			continue;
		}

		RB_RHI_BuildStagePipeline( r, viewDef, shader, pStage, si, tess, isBerserkBlit, isHelltimeDraw, litHighlight, parallax );

		RB_RHI_EmitStageDraw( r, tri, surf, parms, ub, uniOfs, vb, vertOfs, ib, idxOfs,
		                      stageImage, tess, tessBump, useDeform,
		                      isBerserkBlit, berserkTrail, isHelltimeDraw, helltimeTrail, parallaxHeight );

		RB_RHI_StagePolyOffsetEnd( r, pStage, shader );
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

/*
=============
RB_RHI_FsrCaptureOpaque

R1/D: snapshot the opaque scene for FSR2's auto-reactive mask, at the opaque/translucent
split of the primary fullscreen view. Only when this frame will actually dispatch FSR2
(same conditions as the dispatch site) — otherwise the copy is wasted bandwidth.
=============
*/
static void RB_RHI_FsrCaptureOpaque( rhi::RHI *r, const viewDef_t *viewDef ) {
	if ( R_TemporalUpscaler() != TU_FSR2 || !r_fsrReactive.GetBool() || !rbHdrActiveThisFrame || !rhiHdrRT
	     || rhi::GetActiveBackendType() != rhi::BT_VULKAN ) {
		return;
	}
	if ( !viewDef->viewEntitys || viewDef->isSubview ) {
		return;
	}
	const bool fullscreenView = viewDef->isWindowView;	// the primary scene view (set by RenderScene)
	if ( !fullscreenView ) {
		return;
	}
	r->Fsr2CaptureOpaque( rhiHdrRT );
}

/*
=============
RB_RHI_DrawView
=============
*/
static bool rhiCinematicView = false;

bool RB_RHI_CinematicView( void ) {
	return rhiCinematicView;
}

/*
=============
RB_RHI_PortalSkyCapture

DUDE: the end of a portal sky subview (R_PortalSkyRender). Its picture is kept in _portalSky
(and in _currentRender, which RoE's portalSky surfaces sample, as RoE captures it), then the
frame's colour is cleared again: the views of this frame share one colour target, and
Vulkan's merged normal prepass never writes scene colour, so sky left there would show under
the primary view's lit geometry. Called with the view's pass open; leaves the clear pass open
for the caller's EndPass.
=============
*/
static void RB_RHI_PortalSkyCapture( rhi::RHI *r, const viewDef_t *viewDef ) {
	const int x = viewDef->viewport.x1;
	const int y = viewDef->viewport.y1;
	const int w = viewDef->viewport.x2 - viewDef->viewport.x1 + 1;
	const int h = viewDef->viewport.y2 - viewDef->viewport.y1 + 1;
	globalImages->portalSkyImage->CopyFramebuffer( x, y, w, h, true );
	globalImages->currentRenderImage->CopyFramebuffer( x, y, w, h, true );

	r->EndPass();
	// GL clears follow the scissor; Vulkan clears the whole target, which this frame has
	// drawn nothing else into yet (the sky is its first world view)
	r->SetScissor( tr.viewportOffset[0] + x, tr.viewportOffset[1] + y, w, h );
	rhi::ClearArgs clear;
	clear.color = true;
	clear.depth = true;
	clear.stencil = true;
	clear.rgba[0] = clear.rgba[1] = clear.rgba[2] = 0.0f;
	clear.rgba[3] = 1.0f;
	clear.stencilValue = (unsigned char)( 1 << ( glConfig.stencilBits - 1 ) );
	r->BeginPass( &clear );
}

/*
=============
RB_RHI_PortalSkyComposite

DUDE: the portal sky behind the primary view's world. One fullscreen quad through the
portalsky program (RoE's portal-sky shader): it pins the quad to the far plane (z = w) and
samples _portalSky by screen position, so with depth-LEQUAL and no depth write it fills only
the pixels the world left empty - Quake 4's sky, where skycaulk brushes left no surfaces.
Runs right after the world, before SSR, the RT applies (which skip far-depth pixels), FSR2's
opaque snapshot, fog and the post-process surfaces. Screen parameters as the screen texgen
stage computes them (RB_RHI_RenderTexgenStage, TG_SCREEN).
=============
*/
static void RB_RHI_PortalSkyComposite( rhi::RHI *r, const viewDef_t *viewDef ) {
	if ( !viewDef->drewPortalSky ) {
		return;
	}
	idImage *img = globalImages->portalSkyImage;
	const bool vkMode = rhi::GetActiveBackendType() == rhi::BT_VULKAN;
	if ( vkMode && ( !img->rhiCaptured || img->rhiHandle == 0 ) ) {
		return;
	}
	rhi::ShaderHandle prog = r->LoadShader( "portalsky" );
	if ( !prog ) {
		return;
	}

	const int w = viewDef->viewport.x2 - viewDef->viewport.x1 + 1;
	const int h = viewDef->viewport.y2 - viewDef->viewport.y1 + 1;
	const int potW = img->uploadWidth > 0 ? img->uploadWidth : w;
	const int potH = img->uploadHeight > 0 ? img->uploadHeight : h;
	rhi::RenderParams parms;
	memset( &parms, 0, sizeof( parms ) );
	RB_RHI_IdentityMvp( parms.mvpMatrix );
	parms.screenCorrection[0] = (float)w / potW;
	parms.screenCorrection[1] = (float)h / potH;
	parms.windowCoord[0] = 1.0f / w;
	parms.windowCoord[1] = 1.0f / h;
	if ( vkMode ) {
		parms.windowCoord[1] = -1.0f / h;	// top-down gl_FragCoord vs the GL-layout capture
		parms.windowCoord[3] = RB_RHI_VkScreenRowOffset( r, viewDef );
	}

	// the light loop left the scissor on the last light's screen rect: back to the view's own,
	// as RB_RHI_DrawView set it at the start
	r->SetScissor( tr.viewportOffset[0] + viewDef->viewport.x1 + viewDef->scissor.x1,
	               tr.viewportOffset[1] + viewDef->viewport.y1 + viewDef->scissor.y1,
	               viewDef->scissor.x2 + 1 - viewDef->scissor.x1,
	               viewDef->scissor.y2 + 1 - viewDef->scissor.y1 );
	backEnd.currentScissor = viewDef->scissor;

	rhi::BufferHandle vb, ib, ub;
	int vertOfs, idxOfs;
	RB_RHI_AllocFullscreenQuad( r, &vb, &vertOfs, &ib, &idxOfs );
	const int uniOfs = r->AllocUniforms( &parms, sizeof( parms ), &ub );

	rhi::PipelineDesc pd;
	pd.stateBits = GLS_DEPTHMASK;			// depth-LEQUAL, no depth write, opaque
	pd.shader = prog;
	pd.vertexLayout = rhi::VL_DRAWVERT;
	pd.cullType = CT_TWO_SIDED;
	r->BindPipeline( pd );

	rhi::DrawArgs da;
	memset( &da, 0, sizeof( da ) );
	if ( vkMode ) {
		da.textures[0] = img->rhiHandle;
	} else {
		rhi::gl3ActiveTexture( GL_TEXTURE0 );
		backEnd.glState.currenttmu = 0;
		img->Bind();
	}
	da.vertexBuffer = vb;
	da.vertexOffset = vertOfs;
	da.indexBuffer = ib;
	da.firstIndex = idxOfs / (int)sizeof( glIndex_t );
	da.indexCount = 6;
	da.uniformBuffer = ub;
	da.uniformOffset = uniOfs;
	da.uniformSize = sizeof( parms );
	r->Draw( da );
	backEnd.pc.c_drawElements++;
}

/*
=============
RB_RHI_HdrMeterCropView

DUDE: eye adaptation and bloom for a frame whose world view the game rendered into a crop -
Quake 4's double vision (512x256, copied to _scratch and drawn twice over the screen in 2D),
RoE / Lost Mission's g_lowresFullscreenFX (512x512). They measure the crop's own rows of the
frame target, at the point a full view measures (its end, before the 2D composite and the HUD),
so the bloom - stretched over the screen as the game stretches the crop - and the exposure follow
what the player sees. The resolve then tone-maps the composite and the HUD as on any frame. Rows
are passed in memory order: GL keeps bottom-up rows, Vulkan's colour targets store the view
upright and flip a GL bottom-left rect at y onto rows [H - y - h, H - y) (ApplyDynState). A
rect outside the target measures nothing: no bloom, and the resolve holds the exposure.
=============
*/
static void RB_RHI_HdrMeterCropView( rhi::RHI *r, const viewDef_t *viewDef ) {
	if ( !rbHdrActiveThisFrame || !rbHdrFrameActive ) {
		return;		// the RGBA8 off-HDR post target has no tone map to feed
	}
	const rhi::RenderTargetHandle rt = rbHdrCompositeActive ? rhiHdrCompositeRT : rhiHdrRT;
	const int tw = rbHdrCompositeActive ? rhiHdrCompW : rhiHdrW;
	const int th = rbHdrCompositeActive ? rhiHdrCompH : rhiHdrH;
	const int x = tr.viewportOffset[0] + viewDef->viewport.x1;
	const int y = tr.viewportOffset[1] + viewDef->viewport.y1;
	const int w = viewDef->viewport.x2 - viewDef->viewport.x1 + 1;
	const int h = viewDef->viewport.y2 - viewDef->viewport.y1 + 1;
	if ( rt == 0 || tw <= 0 || th <= 0 || w <= 0 || h <= 0 || x < 0 || y < 0 || x + w > tw || y + h > th ) {
		return;
	}
	const int row = ( rhi::GetActiveBackendType() == rhi::BT_VULKAN ) ? th - y - h : y;
	const float uvRect[4] = { (float)x / tw, (float)row / th, (float)w / tw, (float)h / th };
	const rhi::ImageHandle sceneImg = r->GetRenderTargetImage( rt );
	rbEyeExposureImg = RB_RHI_EyeAdaptExposure( r, sceneImg, uvRect );
	// the glow goes into the crop itself, before the game copies the crop out and stretches it in 2D
	// (so it is stretched with it) and before any fade / HUD draws over the screen
	const rhi::ImageHandle bloomImg = RB_RHI_Bloom( r, sceneImg, uvRect );
	RB_RHI_BloomComposite( r, bloomImg, x, y, w, h );
}

// the view's pass: a 3D view clears depth/stencil and draws the world (shadow maps, light loop, interactions),
// the DI apply and the portal sky; a 2D view draws over the existing contents
static void RB_RHI_DrawViewBegin( rhi::RHI *r, viewDef_t *viewDef ) {
	if ( viewDef->viewEntitys ) {
		// 3D world view: clear depth/stencil like RB_BeginDrawingView (color
		// is never cleared — the r_clear pass at frame start handles that),
		// then depth prepass + stencil shadows + interactions
		rhi::ClearArgs clear;
		clear.color = false;
		clear.depth = true;
		clear.stencil = true;
		clear.rgba[0] = clear.rgba[1] = clear.rgba[2] = 0.0f; clear.rgba[3] = 1.0f;
		clear.stencilValue = (unsigned char)( 1 << ( glConfig.stencilBits - 1 ) );
		r->BeginPass( &clear );

		r->GpuScopeBegin( "world" );		// shadow maps + light loop + interactions (prepass/ao/rtgi/rtblur nest under this)
		RB_RHI_DrawWorld( r, viewDef );
		r->GpuScopeEnd();
		// ReSTIR DI (r_rtReStirDIApply): the direct light of every DI-covered surface goes in HERE, right after the
		// light loop, exactly where the forward interactions left theirs - BEFORE the shader passes. Decal-sorted
		// stages (an NPC's eyes are a 'blend filter' decal over the skin, blood and dirt likewise) multiply / blend
		// over the LIT surface; applied at the opaque split instead, they drew over an unlit surface and the light
		// then landed on top of them (eyes vanished under DI). The split-site and post-site calls stay as no-ops.
		r->GpuScopeBegin( "restir.di.apply" );
		RB_RHI_ReStirDIApply( r, viewDef );
		r->GpuScopeEnd();
		// DUDE: the portal sky subview's picture behind everything the world drew
		if ( viewDef->drewPortalSky ) {
			r->GpuScopeBegin( "portalsky" );
			RB_RHI_PortalSkyComposite( r, viewDef );
			r->GpuScopeEnd();
		}
	} else {
		// 2D view (menu/console/HUD/loading): draw over existing contents
		r->BeginPass( NULL );
	}
}

// the opaque/translucent split: reflections, the DI and RTGI applies (opaque-surface lighting, inside FSR2's
// opaque snapshot) and that snapshot. Called once per view: at the first translucent surface, else after the loop.
static void RB_RHI_DrawViewOpaqueSplit( rhi::RHI *r, viewDef_t *viewDef ) {
	r->GpuScopeBegin( "reflections" );	// screen-space SSR or RT reflections (whichever ran; see rtrefl.* vs no children)
	RB_RHI_ScreenSpaceReflections( r, viewDef );
	r->GpuScopeEnd();
	// H6c RT GI apply, HERE (before the snapshot) rather than after post: the bounce is additive
	// opaque-surface lighting, so it must be part of FSR2's opaque snapshot — added afterwards it
	// looked like flash/particle content to the auto-reactive mask and got de-ghosted into a
	// blocky "square" over strong-GI regions. No-op unless r_rtgi is on; idempotent per view.
	// ReSTIR DI Stage D: the direct-lighting apply, same site + same reasons (opaque-surface lighting,
	// must be inside FSR2's opaque snapshot). No-op unless r_rtReStirDIApply lit this view.
	r->GpuScopeBegin( "restir.di.apply" );
	RB_RHI_ReStirDIApply( r, viewDef );
	r->GpuScopeEnd();
	r->GpuScopeBegin( "rtgi apply" );
	RB_RHI_RtgiApply( r, viewDef );
	r->GpuScopeEnd();
	// R1/D: snapshot the opaque scene (incl. the SSR composite — reflections live on
	// opaque surfaces, as does the GI bounce just applied) for FSR2's auto-reactive mask,
	// before particles/blends draw
	RB_RHI_FsrCaptureOpaque( r, viewDef );
}

/*
=============
RB_RHI_PreyGlowOverlay

DUDE: Prey's glow overlay, at the end of a world view's forward stage (after fog and the
post-process surfaces, before the post chain and the HUD), where retail's RB_STD_GlowOverlay runs.
The view's glowStage stages are drawn again, alone, over black; RB_RHI_PreyGlowEnd (RhiWorld.cpp)
shrinks and blurs that and adds it to the scene. Not in subviews (mirrors, portals, cameras), as in
retail; only when some surface of the view has a glowStage stage - only Prey's materials do.
Retail's skybox subview drawing its own glow stages first is not done (docs/prey-port.md 6.1).
=============
*/
static void RB_RHI_PreyGlowOverlay( rhi::RHI *r, viewDef_t *viewDef ) {
	if ( r_skipGlowOverlay.GetBool() || r_glowStrength.GetFloat() <= 0.0f
	     || !viewDef->viewEntitys || viewDef->isSubview || viewDef->isEditor ) {
		return;
	}
	drawSurf_t **drawSurfs = (drawSurf_t **)&viewDef->drawSurfs[0];
	int first = 0;
	while ( first < viewDef->numDrawSurfs && !RB_RHI_MaterialHasPreyGlow( drawSurfs[first]->material ) ) {
		first++;
	}
	if ( first == viewDef->numDrawSurfs ) {
		return;
	}
	r->GpuScopeBegin( "preyglow" );
	if ( RB_RHI_PreyGlowBegin( r, viewDef ) ) {
		rbPreyGlowView = true;
		const viewEntity_t *currentSpace = NULL;
		float mvp[16];
		for ( int i = first; i < viewDef->numDrawSurfs; i++ ) {
			const idMaterial *material = drawSurfs[i]->material;
			if ( material->SuppressInSubview() || !RB_RHI_MaterialHasPreyGlow( material ) ) {
				continue;
			}
			RB_RHI_RenderShaderPasses( r, viewDef, drawSurfs[i], currentSpace, mvp );
		}
		rbPreyGlowView = false;
		RB_RHI_PreyGlowEnd( r, viewDef );
	}
	r->GpuScopeEnd();
}

// RoE's x-ray screen (#45): a material showing the x-ray capture, through an xrayRenderMap stage or a stage
// mapping _scratch2, the image R_XrayRender captures into
static bool RB_RHI_IsXrayScreenMaterial( const idMaterial *material ) {
	for ( int s = 0; s < material->GetNumStages(); s++ ) {
		const shaderStage_t *stage = material->GetStage( s );
		if ( stage->texture.dynamic == DI_XRAY_RENDER || stage->texture.image == globalImages->scratchImage2 ) {
			return true;
		}
	}
	return false;
}

// the forward stage: ambient/emissive/decal passes, the opaque split, fog + volumetrics, the post-process-sort
// surfaces. For a 2D view (no world) this is the GUI/HUD/menu draw.
static void RB_RHI_DrawViewForward( rhi::RHI *r, viewDef_t *viewDef ) {
	// ambient/emissive shader passes (both view types); for 2D views the GL
	// scissor was just set to the view rect, keep the tracking in sync
	if ( !viewDef->viewEntitys ) {
		backEnd.currentScissor = viewDef->scissor;
	}
	// forward shading stage: ambient/emissive/decal + SSR + fog + volumetrics + translucent + deferred
	// post-sort surfaces. For a 2D view (no world) this is the GUI/HUD/menu draw, named apart.
	const char *fwdScope = viewDef->viewEntitys ? "scene.fwd" : "gui/2d";
	r->GpuScopeBegin( fwdScope );
	const viewEntity_t *currentSpace = NULL;
	float mvp[16];
	backEnd.currentRenderCopied = false;
	backEnd.smokeBackgroundCaptured = false;

	// non-light-dependent shading. Post-process-sort surfaces (which sample
	// _currentRender) are deferred until after fog, matching RB_STD_DrawView;
	// the drawSurfs are sort-ordered so the first one ends the ambient run.
	// DUDE SSR (docs/ssr.md) composites at the translucent split: once the
	// opaque/emissive/decal surfaces (sort <= SS_DECAL) are down, reflections
	// are added before glass and particles draw over them.
	drawSurf_t **drawSurfs = (drawSurf_t **)&viewDef->drawSurfs[0];
	int i;
	// Dispatch the reflection pass (RB_RHI_ScreenSpaceReflections) at the opaque/translucent split when EITHER
	// screen-space SSR or RT reflections want it. RT reflections are decoupled from r_ssr since 2026-09-23 (they
	// own every reflective pixel and skip the SSR march), so r_ssr off + r_rtReflections on must still reach the
	// pass - else RT-only mode draws no reflections.
	const bool rtReflWants = r_rtReflections.GetBool()
		&& rhi::GetActiveBackendType() == rhi::BT_VULKAN && r->SupportsRayQuery();
	bool ssrDone = !viewDef->viewEntitys || ( !r_ssr.GetBool() && !rtReflWants );
	for ( i = 0; i < viewDef->numDrawSurfs; i++ ) {
		if ( drawSurfs[i]->material->SuppressInSubview() ) {
			continue;
		}
		if ( viewDef->viewEntitys && drawSurfs[i]->material->GetSort() >= SS_POST_PROCESS ) {
			break;
		}
		if ( !ssrDone && drawSurfs[i]->material->GetSort() > SS_DECAL ) {
			ssrDone = true;
			RB_RHI_DrawViewOpaqueSplit( r, viewDef );
		}
		RB_RHI_RenderShaderPasses( r, viewDef, drawSurfs[i], currentSpace, mvp );
	}
	if ( !ssrDone ) {
		RB_RHI_DrawViewOpaqueSplit( r, viewDef );	// the view had no translucent surfaces; fog/post still draw after this point
	}

	// fog and blend lights
	if ( viewDef->viewEntitys ) {
		r->GpuScopeBegin( "fog" );
		RB_RHI_FogAllLights( r, viewDef );
		r->GpuScopeEnd();
		// DUDE volumetric lighting (r_volumetrics): after the stock fog, BEFORE the post-process-sort
		// surfaces so heat haze distorts the shafts with the scene and no 2D/HUD is ever touched; FSR2,
		// eye adaptation and bloom downstream all see the shafts as part of the scene.
		r->GpuScopeBegin( "volumetrics" );
		const bool volComposited = RB_RHI_VolumetricLighting( r, viewDef );
		r->GpuScopeEnd();
		// RoE's x-ray screen (#45) is translucent, so it writes no depth: the march ran through it into the room
		// behind and the shafts landed on the screen. Draw the x-ray screen surfaces once more over the in-scatter;
		// their opaque black base stage covers it as a wall would. Nothing changes in a view without volumetrics.
		if ( volComposited ) {
			currentSpace = NULL;
			for ( int x = 0; x < i; x++ ) {
				if ( !drawSurfs[x]->material->SuppressInSubview() && RB_RHI_IsXrayScreenMaterial( drawSurfs[x]->material ) ) {
					RB_RHI_RenderShaderPasses( r, viewDef, drawSurfs[x], currentSpace, mvp );
				}
			}
		}
	}

	// post-process-sort surfaces, now that fog is down; copy _currentRender
	// first (only in a 3D view) so the SS_POST_PROCESS stages can sample it
	if ( i < viewDef->numDrawSurfs && !r_skipPostProcess.GetBool() ) {
		r->GpuScopeBegin( "fwd.postsurf" );		// SS_POST_PROCESS surfaces (glass/particles that sample _currentRender) + the copy
		if ( viewDef->viewEntitys ) {
			RB_RHI_CopyCurrentRender( viewDef );
			backEnd.currentRenderCopied = true;
		}
		currentSpace = NULL;	// force an mvp reload for the first deferred surface
		for ( ; i < viewDef->numDrawSurfs; i++ ) {
			if ( drawSurfs[i]->material->SuppressInSubview() ) {
				continue;
			}
			RB_RHI_RenderShaderPasses( r, viewDef, drawSurfs[i], currentSpace, mvp );
		}
		r->GpuScopeEnd();	// end fwd.postsurf
	}
	RB_RHI_PreyGlowOverlay( r, viewDef );
	r->GpuScopeEnd();	// end fwdScope
}

// the FSR2 temporal resolve of the primary view (VK-only; the display-size composite takes the frame from here on)
static void RB_RHI_DrawViewFsr2( rhi::RHI *r, const viewDef_t *viewDef ) {
	// R1/C2: FSR2 Native-AA temporal resolve. Reads the pre-tonemap HDR scene, its
	// depth, and A2's per-object velocity; the backend writes the resolved image back
	// over rhiHdrRT (copy-back, Native-AA-exact), so the eye-adapt/bloom measurement
	// below and everything after — HUD composite, tonemap, grain — consume the
	// stabilised scene. VK-only; inert when the velocity MRT wasn't produced.
	// Only the TRUE primary view runs FSR2, not a portal-sky background view. A portal-sky map
	// (D3XP/LM) issues two full-screen, non-subview RenderScene calls per frame -- the sky view,
	// then the main view -- and BOTH pass isWindowView. The per-frame FSR/composite state (one
	// FfxFsr2Context, rbFsrRanThisFrame, rbHdrCompositeActive, the SetFrameTarget(composite)
	// reroute) is built for ONE primary view, so running FSR2 on the sky view too corrupted what
	// the main view resolves ("only sky, geometry gone" with r_fsr on). RenderScene sets
	// tr.primaryView before each top-level view, so by backend time it names the LAST one = the
	// main view; the sky view fails this test and renders plainly for its _currentRender capture.
	const temporalUpscaler_t upscaler = R_TemporalUpscaler();
	if ( upscaler != TU_NONE && rbHdrActiveThisFrame && rhiHdrRT && viewDef == tr.primaryView
	     && rhi::GetActiveBackendType() == rhi::BT_VULKAN ) {
		const rhi::RenderTargetHandle velRT = RB_RHI_VelocityTargetThisView();
		if ( velRT != 0 ) {
			// wall-clock delta between dispatches (FSR2 wants ms; menus/paused frames
			// still advance it, which is correct — history ages in real time)
			static int fsrPrevMs = 0;
			const int nowMs = Sys_Milliseconds();
			float dtMs = ( fsrPrevMs > 0 ) ? (float)( nowMs - fsrPrevMs ) : 16.6f;
			fsrPrevMs = nowMs;
			dtMs = idMath::ClampFloat( 0.1f, 200.0f, dtMs );

			rhi::TemporalUpscaleArgs fa;
			memset( &fa, 0, sizeof( fa ) );
			fa.upscaler = upscaler;
			fa.sceneRT = rhiHdrRT;
			fa.velocityRT = velRT;
			fa.jitterX = viewDef->jitter[0];
			fa.jitterY = viewDef->jitter[1];
			fa.frameTimeMs = dtMs;
			fa.fovYRadians = DEG2RAD( viewDef->renderView.fov_y );
			fa.zNear = r_znear.GetFloat();
			fa.reset = RB_RHI_TemporalFsrReset( viewDef );
			// DUDE: FSR2's history is only last frame's if it ran last frame: after frames that
			// skipped it (Quake 4's double vision renders into a crop for seconds, a worldless
			// menu) the history is that old, and only a camera jump reset it
			static int fsrPrevFrame = -100;
			if ( fsrPrevFrame != tr.frameCount - 1 ) {
				fa.reset = true;
			}
			fsrPrevFrame = tr.frameCount;
			fa.sharpness = r_fsrSharpness.GetFloat() > 0.0f ? r_fsrSharpness.GetFloat() : -1.0f;
			// auto-reactive (R1/D): only meaningful when this frame's opaque snapshot was
			// captured (the backend also guards on that); < 0 disables
			fa.reactiveScale = r_fsrReactive.GetBool() ? r_fsrReactiveScale.GetFloat() : -1.0f;
			// sub-native: the display-size composite receives the output (0 = the Native-AA
			// copy-back over the scene, kept as the fallback when no composite exists)
			fa.outputRT = rhiHdrCompositeRT;
			// DLSS Ray Reconstruction (r_dlssRR, docs/dlss-ray-reconstruction.md RR2): this view's guides + matrices when its DI
			// pass kept the signal raw for RR; 0 = Super Resolution
			if ( upscaler == TU_DLSS ) {
				fa.rrGuideRT = RB_RHI_DlssRRGuidesFor( viewDef );
				if ( fa.rrGuideRT != 0 ) {
					memcpy( fa.worldToView, viewDef->worldSpace.modelViewMatrix, sizeof( fa.worldToView ) );
					memcpy( fa.viewToClip, viewDef->unjitteredProjectionMatrix, sizeof( fa.viewToClip ) );
				}
			}
			r->GpuScopeBegin( upscaler == TU_DLSS ? ( fa.rrGuideRT != 0 ? "dlss.rr" : "dlss" ) : "fsr2" );
			rbFsrRanThisFrame = r->RunTemporalUpscale( fa );
			r->GpuScopeEnd();
			// the scene/HUD reorder: from here on the frame draws into the display-size
			// composite -- the eye-adapt/bloom measurement, chroma, the HUD / console / menus,
			// and the resolve all consume the upscaled scene. Film grain stays where it was:
			// folded into the resolve over THIS display-size image, never inside FSR2's input.
			if ( rbFsrRanThisFrame && rhiHdrCompositeRT ) {
				r->SetFrameTarget( rhiHdrCompositeRT );
				rbHdrCompositeActive = true;
			}
		}
	}
}

// the primary 3D view's post chain: GL AA/post, the apply fallbacks, debug overlays, DoF, FSR2, eye adaptation +
// bloom, chromatic aberration; a crop-view frame meters its first world view instead
static void RB_RHI_DrawViewPost( rhi::RHI *r, viewDef_t *viewDef ) {
	// DUDE film grain / chromatic aberration over the finished 3D view, before
	// any 2D/GUI (improvements menu, default off). Fullscreen primary view only:
	// subviews (mirrors, camera monitors) are composited into it and grained
	// with it, and cropped GUI-renderDef models (the menu planet) aren't the
	// scene — same fullscreen-and-not-subview test RhiWorld uses.
	const bool fullscreenView = viewDef->isWindowView;	// the primary scene view (set by RenderScene)
	if ( viewDef->viewEntitys && !viewDef->isSubview && fullscreenView ) {
		r->GpuScopeBegin( "post" );		// DoF + FSR2 + eye-adapt + bloom + chroma/tonemap resolve (fsr2 nests here)
		// The GL per-view post chain (AA / film grain / chromatic aberration) is GL-only
		// here; Vulkan folds grain/chroma into the scene resolve instead (RB_RHI_HdrResolve,
		// over the HDR float buffer or the RGBA8 off-HDR post target — see RB_RHI_HdrBeginFrame).
		if ( rhi::GetActiveBackendType() != rhi::BT_VULKAN && !rbHdrActiveThisFrame ) {
			// post-resolve antialiasing (FXAA) first, so film grain / chromatic
			// aberration are applied on top of the resolved image rather than smoothed
			RB_RHI_AAPass( r, viewDef );
			RB_RHI_PostProcess( r, viewDef );
		}
		// H6c RT GI apply FALLBACK: normally the apply already ran at the opaque/translucent split above
		// (so it lands in FSR2's opaque snapshot). This covers the one path that has no split — r_ssr off,
		// where no snapshot is taken anyway, so applying here before DoF/FSR2/bloom is fine. Idempotent:
		// a no-op when the split already applied it. No-op unless r_rtgi is on.
		r->GpuScopeBegin( "restir.di.apply" );			// ReSTIR DI fallback site (same idempotence as RtgiApply)
		RB_RHI_ReStirDIApply( r, viewDef );
		r->GpuScopeEnd();
		r->GpuScopeBegin( "rtgi apply" );
		RB_RHI_RtgiApply( r, viewDef );
		r->GpuScopeEnd();
		// r_ssaoDebug: overlay the AO buffer on top of the finished view. RHI fullscreen
		// draw, so it works on both backends (the SSAO buffer is produced on Vulkan too).
		RB_RHI_SSAODebugOverlay( r, viewDef );
		// r_pbrDebugView: the material attachment's AO / roughness / metalness (Phase D sidecars)
		RB_RHI_PbrDebugOverlay( r, viewDef );
		// r_rtaoDebug: overlay the RTAO chain's intermediates (H4a raw rays / H4c denoised)
		RB_RHI_RtaoDebugOverlay( r, viewDef );
		// r_rtgiDebug: overlay the raw RT GI radiance gather (H6a bring-up)
		RB_RHI_RtgiDebugOverlay( r, viewDef );
		// r_rtReStirDIDebug: overlay the raw ReSTIR DI unshadowed irradiance (Stage 1 bring-up)
		RB_RHI_ReStirDIDebugOverlay( r, viewDef );
		// r_dlssRRDebug: overlay one DLSS Ray Reconstruction guide image (RR1)
		RB_RHI_DlssRRDebugOverlay( r, viewDef );
		// r_rtgiCacheDebug: overlay the RT irradiance cache's cells / values / age / history (docs/rtx-irradiance-cache.md)
		RB_RHI_RtgiCacheDebugOverlay( r, viewDef );
		// r_rtLightGridDebug: overlay the RT light grid's cascades / candidate counts / dominant light (docs/rtx-light-grid.md)
		RB_RHI_LightGridDebugOverlay( r, viewDef );
		// r_rtEmissiveTableDebug: draw the RT emissive triangle table over the view (docs/rtx-emissive-triangles.md E1d)
		RB_RHI_RtEmissiveDebugOverlay( r, viewDef );
		// DUDE weapon-reload depth-of-field (r_dof): after the full scene incl. the
		// weapon, on both backends and under HDR. Zero cost unless a reload is easing
		// r_weaponReloadFocus above 0 (idPlayerView writes it).
		RB_RHI_DepthOfField( r, viewDef );
		// DUDE motion blur (r_motionBlur, VK): the blur vectors + tiles at the render size, while the scene depth is
		// still the frame target's. No-op unless on and the velocity buffer exists for this view.
		RB_RHI_MotionBlurPrepare( r, viewDef );
		RB_RHI_DrawViewFsr2( r, viewDef );
		// sub-native FSR2: the frame target is now the display-size composite, so the scene-only passes
		// below cover THAT rect (the view's viewport is the smaller render size)
		idScreenRect compositeRect;
		compositeRect.x1 = 0;
		compositeRect.y1 = 0;
		compositeRect.x2 = rhiHdrCompW - 1;
		compositeRect.y2 = rhiHdrCompH - 1;
		// ... and the gather, after FSR2 (AMD places motion blur after the upscale: a clean temporal input and
		// the blur at display resolution) and BEFORE the eye-adapt / bloom measurement, so bloom sees the
		// streaked highlights as a lens would. Linear HDR, before the HUD composite. No-op without a prepare.
		RB_RHI_MotionBlur( r, viewDef, rbHdrCompositeActive ? &compositeRect : NULL );
		rhi::ImageHandle bloomImg = 0;
		// HDR eye adaptation (Phase B1): measure the SCENE luminance HERE — end of the primary
		// 3D view, before the HUD / console / menus are composited into the HDR buffer — so the
		// adapted exposure tracks the world, not the UI. The resolve samples rbEyeExposureImg.
		if ( rbHdrActiveThisFrame && rhiHdrRT ) {
			const rhi::ImageHandle sceneImg = r->GetRenderTargetImage( rbHdrCompositeActive ? rhiHdrCompositeRT : rhiHdrRT );
			rbEyeExposureImg = RB_RHI_EyeAdaptExposure( r, sceneImg );
			// HDR bloom (Phase C): same scene-only point — threshold + blur the bright scene into a
			// half-res glow, added into the scene below (after chroma), before the HUD.
			bloomImg = RB_RHI_Bloom( r, sceneImg );
		}
		// DUDE chromatic aberration, scene-only, BEFORE the HUD / console / FPS counter
		// composite into the scene buffer — so the RGB split fringes the world, not the UI.
		// Only on the resolve-folded frames (VK always; GL3 + r_hdr), where the resolve would
		// otherwise fold chroma over scene+HUD together; GL3 without HDR already did chroma
		// pre-HUD via RB_RHI_PostProcess above. Runs after FSR (clean temporal input) and the
		// eye-adapt/bloom measurement (clean scene luminance). No-op at strength 0.
		if ( rbHdrActiveThisFrame ) {
			RB_RHI_ChromaticAberration( r, viewDef, rbHdrCompositeActive ? &compositeRect : NULL );	// rect: see above
		}
		// HDR bloom composite: add the glow into the whole scene buffer it was measured from (the
		// resolve's source), HERE rather than in the resolve, so everything 2D drawn over the scene
		// from now on (the game's screen fades, letterbox bars, the HUD, menus) covers it. After
		// chroma, whose input stays the bloom-free scene as before. Then back to the view's rect.
		if ( bloomImg != 0 ) {
			const int bw = rbHdrCompositeActive ? rhiHdrCompW : rhiHdrW;
			const int bh = rbHdrCompositeActive ? rhiHdrCompH : rhiHdrH;
			RB_RHI_BloomComposite( r, bloomImg, 0, 0, bw, bh );
			const idScreenRect &vr = rbHdrCompositeActive ? compositeRect : viewDef->viewport;
			r->SetViewport( tr.viewportOffset[0] + vr.x1, tr.viewportOffset[1] + vr.y1, vr.x2 - vr.x1 + 1, vr.y2 - vr.y1 + 1 );
			r->SetScissor( tr.viewportOffset[0] + vr.x1, tr.viewportOffset[1] + vr.y1, vr.x2 - vr.x1 + 1, vr.y2 - vr.y1 + 1 );
		}
		// r_mvDebug: overlay the per-object velocity buffer (R1/A2; VK-only, no-op otherwise)
		RB_RHI_MotionVectorDebugOverlay( r, viewDef );
		r->GpuScopeEnd();	// end "post"
	} else if ( rbHdrCropFrame && !rbHdrCropMetered && viewDef->viewEntitys && !viewDef->isSubview
	            && viewDef->isCropView ) {
		// DUDE: a frame whose world view the game rendered into a crop (RB_RHI_FrameHasWorldScene)
		// meters the first such view, before the game copies it out and stretches it in 2D
		rbHdrCropMetered = true;
		r->GpuScopeBegin( "post" );
		RB_RHI_HdrMeterCropView( r, viewDef );
		r->GpuScopeEnd();
	}
}

// the debug visualisation (r_showTris, r_showNormals, debug lines/polygons, ...) over a 3D view
static void RB_RHI_DrawViewDebugTools( rhi::RHI *r, viewDef_t *viewDef ) {
	// debug visualization (r_showTris, r_showNormals, debug lines/polygons, …)
	// — Chunk G. Renders through idImmediateMode's core path; each sub-view
	// early-outs on its own cvar, so this is free when nothing is enabled.
	// (Surface-indexed views like r_showTris await the core RB_DrawElements
	// path; the idImmediateMode-based views work now — on Vulkan too, M6, where
	// RB_RenderDebugTools runs the qgl-safe subset.)
	if ( viewDef->viewEntitys ) {
		if ( rbHdrCompositeActive && rbFsrRanThisFrame && viewDef == tr.primaryView && rhiHdrCompW > 0 && rhiHdrCompH > 0 ) {
			// sub-native FSR2: the frame now draws into the display-size composite, while the view's
			// viewport is the smaller render size - the debug lines (bse_showBounds, r_showLights, ...)
			// landed in that corner. They take the composite's whole rect: the same projection, mapped
			// onto the upscaled image (a screenshot renders unscaled, where the two were the same).
			// Not a crop-view frame's composite (no upscale: the crop keeps its own viewport).
			viewDef_t display = *viewDef;
			display.viewport.x1 = display.viewport.y1 = 0;
			display.viewport.x2 = rhiHdrCompW - 1;
			display.viewport.y2 = rhiHdrCompH - 1;
			display.scissor = display.viewport;
			const viewDef_t *saved = backEnd.viewDef;
			backEnd.viewDef = &display;
			r->SetViewport( tr.viewportOffset[0], tr.viewportOffset[1], rhiHdrCompW, rhiHdrCompH );
			r->SetScissor( tr.viewportOffset[0], tr.viewportOffset[1], rhiHdrCompW, rhiHdrCompH );
			backEnd.currentScissor = display.scissor;
			RB_RenderDebugTools( (drawSurf_t **)&viewDef->drawSurfs[0], viewDef->numDrawSurfs );
			backEnd.viewDef = saved;
		} else {
			RB_RenderDebugTools( (drawSurf_t **)&viewDef->drawSurfs[0], viewDef->numDrawSurfs );
		}
	}
}

static void RB_RHI_DrawView( rhi::RHI *r, viewDef_t *viewDef ) {
	backEnd.viewDef = viewDef;	// engine helpers (cinematics, counters) read this

	// Is the main world view a cinematic camera? Read off the VIEW itself, so it works with any
	// game DLL (mods included) and needs no game-side signal:
	//   - viewID 0: not a player's first-person eye (cameras, third person, death cam), and
	//   - near plane below 2: idGameLocal::SetCamera sets r_znear to 1 for as long as a cinematic
	//     camera is active and restores 3 when it ends (stock behaviour in every SDK-derived DLL;
	//     taken from the projection that was actually built: P[14] = -2 * zNear).
	// Latched per main view (world, not a subview); the HDR resolve that consumes it runs after
	// the HUD's 2D view, whose viewDef would say nothing about the scene.
	if ( viewDef->viewEntitys && !viewDef->isSubview ) {
		rhiCinematicView = viewDef->renderView.viewID == 0 && viewDef->projectionMatrix[14] > -4.0f;
	}

	// window clipping, matching RB_BeginDrawingView
	r->SetViewport( tr.viewportOffset[0] + viewDef->viewport.x1,
	                tr.viewportOffset[1] + viewDef->viewport.y1,
	                viewDef->viewport.x2 + 1 - viewDef->viewport.x1,
	                viewDef->viewport.y2 + 1 - viewDef->viewport.y1 );
	r->SetScissor( tr.viewportOffset[0] + viewDef->viewport.x1 + viewDef->scissor.x1,
	               tr.viewportOffset[1] + viewDef->viewport.y1 + viewDef->scissor.y1,
	               viewDef->scissor.x2 + 1 - viewDef->scissor.x1,
	               viewDef->scissor.y2 + 1 - viewDef->scissor.y1 );

	// r_upscaleMipBias (docs/upscale-mip-bias.md): non-zero only for the view a temporal upscaler
	// resolves (R_SetupProjection); every other view, the HUD and menus included, draws unbiased
	r->SetTextureMipBias( viewDef->textureMipBias );

	RB_RHI_DrawViewBegin( r, viewDef );

	RB_RHI_DrawViewForward( r, viewDef );

	RB_RHI_DrawViewPost( r, viewDef );

	RB_RHI_DrawViewDebugTools( r, viewDef );

	// DUDE: a portal sky subview hands its picture to the view that drew it
	if ( viewDef->isPortalSkyView ) {
		RB_RHI_PortalSkyCapture( r, viewDef );
	}

	r->EndPass();
	r->SetTextureMipBias( 0.0f );
}

/*
=============
RB_RHI_ExecuteBackEndCommands

RHI-based replacement for RB_ExecuteBackEndCommands (legacy path untouched).
Backend-neutral: drives whichever rhi::RHI is active (GL3 today, Vulkan later).
=============
*/
void RB_RHI_ExecuteBackEndCommands( const emptyCommand_t *cmds ) {
	rhi::RHI *r = rhi::GetRHI();
	// backend CPU time (com_speeds bk:, the timeDemo benchmark); the legacy executor
	// times itself the same way in RB_ExecuteBackEndCommands
	const double backEndStartF = Sys_MillisecondsPrecise();

	// Phase 4 M3 (docs/vulkan-backend.md): the Vulkan backend draws 2D views
	// and, for world views, the depth prepass + ambient shader passes
	// (RB_RHI_DrawWorld stops before lights/shadows until M4). The GL-only
	// helper passes (HDR routing, gamma, capture, ImGui-on-GL) stay off until
	// their milestones.
	const bool vkMode = ( rhi::GetActiveBackendType() == rhi::BT_VULKAN );

	// Present only when this command list ends in RC_SWAP_BUFFERS. The frontend also issues
	// swap-less lists — CaptureRenderToFile -> R_IssueRenderCommands (the PDA objective cam
	// shots, savegame previews). GL only swaps in the RC_SWAP_BUFFERS case, so those never
	// reach the screen there; the Vulkan backend used to present every EndFrame, flashing the
	// cropped capture (plus any stale 2D gui-model content the crop flushed with it) for a frame.
	bool wantPresent = false;
	for ( const emptyCommand_t *c = cmds; c; c = (const emptyCommand_t *)c->next ) {
		if ( c->commandId == RC_SWAP_BUFFERS ) {
			wantPresent = true;
			break;
		}
	}
	r->SetFramePresent( wantPresent );

	r->BeginFrame( glConfig.vidWidth, glConfig.vidHeight );

	// Phase 2 GPU skinning: dispatch all recorded MD5 skin jobs now, in the pre-scene window
	// (frame cb open, no render pass yet) so the compute->vertex barrier lands before any draw.
	// r_vkGpuTime 2 scopes for this pre-scene work (2026-11-04: it had none - ~1.1 ms of a demo1 frame was outside every pass)
	r->GpuScopeBegin( "skin" );				// every MD5 GPU-skinning job of the frame
	RB_RHI_FlushSkinJobs();
	r->GpuScopeEnd();
	// Roadmap B: deform-once tessellation dispatches, immediately AFTER the skin jobs so a deform that
	// reads a surface's gpuSkinVB is ordered by the skin dispatch's trailing COMPUTE->COMPUTE barrier.
	r->GpuScopeBegin( "tess.deform" );
	RB_RHI_FlushTessJobs();
	r->GpuScopeEnd();
	// R3.5 S3 (docs/rtx-animated-blas.md): build/refit the per-entity animated BLASes from the
	// now-current gpuSkinVB, on the frame cb, before any draw's shadow rays. Ordered after the skin
	// flush by PostComputeBarrier's RT-gated compute->AS-build stage; inert when nothing was staged.
	r->GpuScopeBegin( "rt.animblas" );		// the per-entity animated BLAS builds / refits (+ the TLAS build they defer to here)
	r->RefreshAnimBlas();
	r->GpuScopeEnd();

	rbBerserkFrame = false;	// set when the berserk material is seen (crop overlay), read at the _scratch blit
	rbHelltimeFrame = false;	// set when a bloodorbN hell-time material is seen, read at its cr_draw blit

	// route the whole frame into the RGBA16F scene buffer (r_hdr) before any clear
	// or view command lands; a no-op that stays on the backbuffer when r_hdr is
	// off or the frame is worldless (menu/GUI/cinematic — see RB_RHI_HdrBeginFrame).
	// M7: live on Vulkan too, via the color render-target family in VulkanBackend.
	RB_RHI_HdrBeginFrame( r, cmds );
	if ( vkMode && r_hdr.GetBool() && RB_RHI_HdrCaptureActive() ) {
		RB_RHI_LogOnce( "VK: HDR scene buffer active (r_hdr) - RGBA16F frame target" );
	}

	for ( ; cmds; cmds = (const emptyCommand_t *)cmds->next ) {
		switch ( cmds->commandId ) {
		case RC_NOP:
			break;
		case RC_DRAW_VIEW:
			// r_fsr (R1/C2): the FSR2 dispatch runs INSIDE the primary world view's DrawView
			// (after DoF, before the eye-adapt/bloom measurement) and copies its resolved
			// output back over rhiHdrRT — so the frame structure here is unchanged: HUD
			// views still composite into the HDR buffer after the world view, and the
			// single resolve at swap tonemaps scene+HUD together (no reorder; the
			// display-res composite split waits for the upscaling increment).
			RB_RHI_DrawView( r, ((const drawSurfsCommand_t *)cmds)->viewDef );
			break;
		case RC_SET_BUFFER: {
			// single (back) buffer only; keep frame counter + clear semantics
			// exactly matching RB_SetBuffer (r_clear defaults to 2 = black)
			const setBufferCommand_t *cmd = (const setBufferCommand_t *)cmds;
			backEnd.frameCount = cmd->frameCount;
			if ( r_clear.GetFloat() || idStr::Length( r_clear.GetString() ) != 1
				|| r_lockSurfaces.GetBool() || r_singleArea.GetBool() || r_showOverDraw.GetBool() ) {
				rhi::ClearArgs clear;
				clear.color = true;
				clear.depth = clear.stencil = false;
				clear.stencilValue = 0;
				float c[3];
				if ( sscanf( r_clear.GetString(), "%f %f %f", &c[0], &c[1], &c[2] ) == 3 ) {
					clear.rgba[0] = c[0]; clear.rgba[1] = c[1]; clear.rgba[2] = c[2];
				} else if ( r_clear.GetInteger() == 2 ) {
					clear.rgba[0] = clear.rgba[1] = clear.rgba[2] = 0.0f;
				} else if ( r_showOverDraw.GetBool() ) {
					clear.rgba[0] = clear.rgba[1] = clear.rgba[2] = 1.0f;
				} else {
					clear.rgba[0] = 0.4f; clear.rgba[1] = 0.0f; clear.rgba[2] = 0.25f;
				}
				clear.rgba[3] = 1.0f;
				r->BeginPass( &clear );
				r->EndPass();
			}
			break;
		}
		case RC_COPY_RENDER: {
			// explicit _currentRender/_currentDepth copies (e.g. mirror/xray
			// setup); direct-GL idImage copy like the legacy RB_CopyRender
			const copyRenderCommand_t *cmd = (const copyRenderCommand_t *)cmds;
			// M5: on Vulkan CopyFramebuffer routes to the RHI capture copy
			if ( cmd->image && !r_skipCopyTexture.GetBool() ) {
				cmd->image->CopyFramebuffer( cmd->x, cmd->y, cmd->imageWidth, cmd->imageHeight, false );
			}
			break;
		}
		case RC_SWAP_BUFFERS:
			if ( vkMode ) {
				// M7: resolve the scene post-target back onto the scene image, then
				// present. When HDR is on this is the RGBA16F buffer (+FXAA/SMAA); when
				// HDR is off but grain/chroma/gamma want it, it's the RGBA8 off-HDR post
				// target; a no-op (target never bound) when nothing wants it. Folds in
				// film grain + chroma + r_gammaInShader gamma/brightness (the VK backend
				// has no separate LDR gamma tail), and must run before EndFrame blits the
				// scene image to the swapchain.
				r->GpuScopeBegin( "resolve" );	// scene resolve + tonemap + grain/chroma/gamma (+ FXAA/SMAA)
				RB_RHI_HdrResolve( r );
				r->GpuScopeEnd();
				// present happens in the backend's EndFrame below (swap capture is
				// serviced after EndFrame). ImGui renders through the backend:
				// EndFrame here runs ImGui::Render and hands the draw data over,
				// drawn into the swapchain image between the scene blit and present.
				D3::ImGuiHooks::EndFrame();
				break;
			}
			// resolve the RGBA16F scene buffer back onto the backbuffer (r_hdr);
			// no-op when HDR is off. Must precede gamma + capture so both operate
			// on the finished LDR image on the backbuffer.
			RB_RHI_HdrResolve( r );
			// correct the finished frame for r_gamma / r_brightness in-shader
			// (core has no fixed-function/hardware gamma); before the capture
			// and the ImGui overlay so screenshots match what's on screen
			RB_RHI_GammaBrightness( r );
			// DUDE CRT monitor post (r_postCrt), GL: the outermost pass over the finished
			// frame (scene + HUD), after gamma and before the capture so screenshots match.
			// Vulkan folds this into RB_RHI_HdrResolve instead. No-op when r_postCrt is 0.
			// The VHS tape (r_postVhs) comes first: the tape is the signal, the CRT shows it.
			RB_RHI_VhsPass( r );
			RB_RHI_CrtPass( r );
			if ( rbCaptureDest ) {
				// back buffer still holds the finished frame; front-buffer
				// reads after swap are undefined under compositors
				qglReadPixels( 0, 0, glConfig.vidWidth, glConfig.vidHeight,
				               GL_RGB, GL_UNSIGNED_BYTE, rbCaptureDest );
				rbCaptureDest = NULL;
			}
			// draw the ImGui menus (F10 DUDE settings) on top of the frame —
			// the legacy path does this in RB_SwapBuffers, which the core
			// executor bypasses. Drawn after the capture so it stays out of
			// screenshots, matching the legacy behaviour.
			D3::ImGuiHooks::EndFrame();
			GLimp_SwapBuffers();
			break;
		default:
			common->Error( "RB_RHI_ExecuteBackEndCommands: bad commandId" );
			break;
		}
	}

	r->EndFrame();

	backEnd.pc.ms = Sys_MillisecondsPrecise() - backEndStartF;
	backEnd.pc.msec = (int)backEnd.pc.ms;

	// M6: Vulkan swap capture (screenshots / tiled captures) — the GL path
	// reads the back buffer in the RC_SWAP_BUFFERS case above; here the scene
	// image still holds the completed frame after present, so read it back now
	if ( vkMode && rbCaptureDest ) {
		if ( !r->ReadPixelsRGB( rbCaptureDest, 0, 0, glConfig.vidWidth, glConfig.vidHeight ) ) {
			RB_RHI_LogOnce( "VK: swap capture readback failed" );
		}
		rbCaptureDest = NULL;
	}
}
