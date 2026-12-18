/*
===========================================================================
Doom 3 GPL Source Code (see ArbProgram.h for license header)
===========================================================================
*/

#ifndef __GL3LOCAL_H__
#define __GL3LOCAL_H__

// DUDE GL 3.3 core backend internals — shared between GL3Backend.cpp and
// GL3Shaders.cpp only. Not part of the public RHI.
//
// The legacy path loads its GL entry points in R_CheckPortableExtensions,
// which is skipped entirely on a core profile; the GL3 backend loads its own
// core-function pointers here (gl3* prefix, never touching the qgl* set).

#include "renderer/qgl.h"
#include "idlib/Str.h"

// constants that very old bundled GL headers may lack
#ifndef GL_ARRAY_BUFFER
#define GL_ARRAY_BUFFER					0x8892
#define GL_ELEMENT_ARRAY_BUFFER			0x8893
#endif
#ifndef GL_STREAM_DRAW
#define GL_STREAM_DRAW					0x88E0
#define GL_STATIC_DRAW					0x88E4
#define GL_DYNAMIC_DRAW					0x88E8
#endif
#ifndef GL_UNIFORM_BUFFER
#define GL_UNIFORM_BUFFER				0x8A11
#define GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT	0x8A34
#endif
#ifndef GL_FRAGMENT_SHADER
#define GL_FRAGMENT_SHADER				0x8B30
#define GL_VERTEX_SHADER				0x8B31
#endif
#ifndef GL_COMPILE_STATUS
#define GL_COMPILE_STATUS				0x8B81
#define GL_LINK_STATUS					0x8B82
#define GL_INFO_LOG_LENGTH				0x8B84
#endif
#ifndef GL_INVALID_INDEX
#define GL_INVALID_INDEX				0xFFFFFFFFu
#endif
#ifndef GL_TEXTURE0
#define GL_TEXTURE0						0x84C0
#endif
// framebuffer objects + depth-texture / shadow-sampler state (shadow maps)
#ifndef GL_FRAMEBUFFER
#define GL_FRAMEBUFFER					0x8D40
#define GL_DEPTH_ATTACHMENT				0x8D00
#define GL_COLOR_ATTACHMENT0			0x8CE0
#define GL_FRAMEBUFFER_COMPLETE			0x8CD5
#endif
#ifndef GL_RGBA8
#define GL_RGBA8						0x8058
#endif
#ifndef GL_DEPTH_COMPONENT24
#define GL_DEPTH_COMPONENT24			0x81A6
#endif
// HDR scene target (RGBA16F color) + combined depth-stencil attachment
#ifndef GL_RGBA16F
#define GL_RGBA16F						0x881A
#endif
#ifndef GL_HALF_FLOAT
#define GL_HALF_FLOAT					0x140B
#endif
#ifndef GL_DEPTH24_STENCIL8
#define GL_DEPTH24_STENCIL8				0x88F0
#endif
#ifndef GL_DEPTH_STENCIL
#define GL_DEPTH_STENCIL				0x84F9
#endif
#ifndef GL_UNSIGNED_INT_24_8
#define GL_UNSIGNED_INT_24_8			0x84FA
#endif
#ifndef GL_DEPTH_STENCIL_ATTACHMENT
#define GL_DEPTH_STENCIL_ATTACHMENT		0x821A
#endif
#ifndef GL_TEXTURE_COMPARE_MODE
#define GL_TEXTURE_COMPARE_MODE			0x884C
#define GL_TEXTURE_COMPARE_FUNC			0x884D
#define GL_COMPARE_REF_TO_TEXTURE		0x884E
#endif
#ifndef GL_CLAMP_TO_EDGE
#define GL_CLAMP_TO_EDGE				0x812F
#endif
// SSAO Phase 1 mipped linear-depth target (docs/ssao-perf-optimization.md)
#ifndef GL_TEXTURE_MAX_LEVEL
#define GL_TEXTURE_MAX_LEVEL			0x813D
#endif
#ifndef GL_LINEAR_MIPMAP_NEAREST
#define GL_LINEAR_MIPMAP_NEAREST		0x2701
#endif
#ifndef GL_NEAREST_MIPMAP_NEAREST
#define GL_NEAREST_MIPMAP_NEAREST		0x2700
#endif
// SSAO Phase 2 (docs/ssao-perf-optimization.md): single-channel half-float storage
// for the linear-depth mip — quarter the bandwidth of the RGBA16F first cut, same .r.
#ifndef GL_R16F
#define GL_R16F							0x822D
#endif
#ifndef GL_RED
#define GL_RED							0x1903
#endif
// cube-map depth targets (point-light shadow maps)
#ifndef GL_TEXTURE_CUBE_MAP
#define GL_TEXTURE_CUBE_MAP				0x8513
#define GL_TEXTURE_CUBE_MAP_POSITIVE_X	0x8515
#endif
#ifndef GL_TEXTURE_WRAP_R
#define GL_TEXTURE_WRAP_R				0x8072
#endif
#ifndef GL_TEXTURE_CUBE_MAP_SEAMLESS
#define GL_TEXTURE_CUBE_MAP_SEAMLESS	0x884F
#endif
#ifndef GL_CLAMP_TO_BORDER
#define GL_CLAMP_TO_BORDER				0x812D
#define GL_TEXTURE_BORDER_COLOR			0x1004
#endif
// vendor VRAM-size queries (used to auto-size the shadow cache budget)
#ifndef GL_GPU_MEMORY_INFO_DEDICATED_VIDMEM_NVX
#define GL_GPU_MEMORY_INFO_DEDICATED_VIDMEM_NVX			0x9047	// total dedicated VRAM, KB
#endif
#ifndef GL_TEXTURE_FREE_MEMORY_ATI
#define GL_TEXTURE_FREE_MEMORY_ATI						0x87FC	// [0] = total texture pool, KB
#endif

// every core entry point the backend uses beyond fixed GL 1.1 (qgl covers those).
// X-macro: GL3F( pointer-typedef, NameWithoutGlPrefix )
#define GL3_CORE_FUNCS \
	/* shaders / programs */ \
	GL3F( PFNGLCREATESHADERPROC,			CreateShader ) \
	GL3F( PFNGLSHADERSOURCEPROC,			ShaderSource ) \
	GL3F( PFNGLCOMPILESHADERPROC,			CompileShader ) \
	GL3F( PFNGLGETSHADERIVPROC,				GetShaderiv ) \
	GL3F( PFNGLGETSHADERINFOLOGPROC,		GetShaderInfoLog ) \
	GL3F( PFNGLDELETESHADERPROC,			DeleteShader ) \
	GL3F( PFNGLCREATEPROGRAMPROC,			CreateProgram ) \
	GL3F( PFNGLATTACHSHADERPROC,			AttachShader ) \
	GL3F( PFNGLDETACHSHADERPROC,			DetachShader ) \
	GL3F( PFNGLLINKPROGRAMPROC,				LinkProgram ) \
	GL3F( PFNGLGETPROGRAMIVPROC,			GetProgramiv ) \
	GL3F( PFNGLGETPROGRAMINFOLOGPROC,		GetProgramInfoLog ) \
	GL3F( PFNGLUSEPROGRAMPROC,				UseProgram ) \
	GL3F( PFNGLDELETEPROGRAMPROC,			DeleteProgram ) \
	GL3F( PFNGLGETUNIFORMLOCATIONPROC,		GetUniformLocation ) \
	GL3F( PFNGLUNIFORM1IPROC,				Uniform1i ) \
	GL3F( PFNGLGETUNIFORMBLOCKINDEXPROC,	GetUniformBlockIndex ) \
	GL3F( PFNGLUNIFORMBLOCKBINDINGPROC,		UniformBlockBinding ) \
	/* buffers */ \
	GL3F( PFNGLGENBUFFERSPROC,				GenBuffers ) \
	GL3F( PFNGLDELETEBUFFERSPROC,			DeleteBuffers ) \
	GL3F( PFNGLBINDBUFFERPROC,				BindBuffer ) \
	GL3F( PFNGLBUFFERDATAPROC,				BufferData ) \
	GL3F( PFNGLBUFFERSUBDATAPROC,			BufferSubData ) \
	GL3F( PFNGLMAPBUFFERRANGEPROC,			MapBufferRange ) \
	GL3F( PFNGLUNMAPBUFFERPROC,				UnmapBuffer ) \
	GL3F( PFNGLBINDBUFFERRANGEPROC,			BindBufferRange ) \
	/* textures */ \
	GL3F( PFNGLACTIVETEXTUREPROC,			ActiveTexture ) \
	/* vertex arrays */ \
	GL3F( PFNGLGENVERTEXARRAYSPROC,			GenVertexArrays ) \
	GL3F( PFNGLDELETEVERTEXARRAYSPROC,		DeleteVertexArrays ) \
	GL3F( PFNGLBINDVERTEXARRAYPROC,			BindVertexArray ) \
	GL3F( PFNGLENABLEVERTEXATTRIBARRAYPROC,	EnableVertexAttribArray ) \
	GL3F( PFNGLVERTEXATTRIBPOINTERPROC,		VertexAttribPointer ) \
	/* framebuffer objects (shadow maps / offscreen targets) */ \
	GL3F( PFNGLGENFRAMEBUFFERSPROC,			GenFramebuffers ) \
	GL3F( PFNGLDELETEFRAMEBUFFERSPROC,		DeleteFramebuffers ) \
	GL3F( PFNGLBINDFRAMEBUFFERPROC,			BindFramebuffer ) \
	GL3F( PFNGLFRAMEBUFFERTEXTURE2DPROC,	FramebufferTexture2D ) \
	GL3F( PFNGLCHECKFRAMEBUFFERSTATUSPROC,	CheckFramebufferStatus ) \
	GL3F( PFNGLDRAWBUFFERSPROC,				DrawBuffers ) \
	GL3F( PFNGLGENERATEMIPMAPPROC,			GenerateMipmap )	/* SSAO Phase 1 depth mip chain */

namespace rhi {

// pointer declarations (defined + loaded in GL3Backend.cpp)
#define GL3F( type, name ) extern type gl3##name;
GL3_CORE_FUNCS
#undef GL3F

// loads all GL3_CORE_FUNCS via GLimp_ExtensionPointer; on failure returns
// false with the missing names appended to `missing`
bool GL3_LoadCoreFunctions( idStr &missing );

// ---- GLSL program cache (GL3Shaders.cpp) ----
// Programs load shaders/<name>.vert + .frag as an inseparable pair, so
// hand-written and transpiled shaders (different varying conventions, see
// neo/shaders/README.md) can never cross-link by construction.
void			GL3_InitShaderCache();		// (re)load boot set; called from Init, incl. after vid_restart
void			GL3_ShutdownShaderCache();
unsigned int	GL3_FindProgram( const char *name );	// ShaderHandle; loads on demand, 0 = failed (degrade, don't crash)
unsigned int	GL3_FindProgramFromSource( const char *name, const char *vertBody, const char *fragBody );	// transpiled ARB (Material IR)
unsigned int	GL3_ProgramObject( unsigned int handle );	// GL program object for a handle, 0 if failed

} // namespace rhi

// ---- RHI command executor internals (RhiBackend.cpp / RhiWorld.cpp) ----
struct viewDef_s;
struct drawSurf_s;
struct srfTriangles_s;
namespace rhi { struct RenderParams; }

void RB_RHI_LogOnce( const char *what );

// per-frame geometry streaming with dedup: the same surface streamed once
// per frame no matter how many passes reference it (depth fill, per-light
// interactions, shader passes)
void RB_RHI_StreamAmbient( rhi::RHI *r, const srfTriangles_s *tri, rhi::BufferHandle &vb, int &vertOfs, rhi::BufferHandle &ib, int &idxOfs );
void RB_RHI_StreamShadow( rhi::RHI *r, const srfTriangles_s *tri, rhi::BufferHandle &vb, int &vertOfs, rhi::BufferHandle &ib, int &idxOfs );
// Roadmap B (docs/tessellation.md): rebind a classifier-approved tess surface's draw to its pre-deformed
// expanded buffer + index count and clear `tess`, when it was deform-once dispatched this frame. No-op
// otherwise. Call after RB_RHI_StreamAmbient + RB_RHI_TessellateSurf, passing that `tess` result.
void RB_RHI_ApplyDeform( const srfTriangles_s *tri, rhi::BufferHandle &vb, int &vertOfs, rhi::BufferHandle &ib, int &idxOfs, int &idxCount, bool &tess );

// MVP for a model space, including the weapon/model depth hack projection
// tweaks (the depth range part stays in RB_Enter/LeaveDepthHack)
void RB_RHI_SpaceMvp( const viewDef_s *viewDef, const struct viewEntity_s *space, float mvp[16] );

// material cull type adjusted for mirror views
int RB_RHI_CullFor( const viewDef_s *viewDef, int cullType );

// 3D world: depth prepass + stencil shadows + light interactions (RhiWorld.cpp)
void RB_RHI_DrawWorld( rhi::RHI *r, viewDef_s *viewDef );

// fog + blend lights: the last fixed-function passes, added after the ambient
// shader passes (RhiWorld.cpp), mirroring RB_STD_FogAllLights
void RB_RHI_FogAllLights( rhi::RHI *r, viewDef_s *viewDef );

// GTAO debug overlay (r_ssaoDebug): blit the AO buffer over the finished 3D view.
// Called at end-of-view so the scene passes don't overwrite it (RhiWorld.cpp).
void RB_RHI_SSAODebugOverlay( rhi::RHI *r, const viewDef_s *viewDef );
void RB_RHI_PbrDebugOverlay( rhi::RHI *r, const viewDef_s *viewDef );	// r_pbrDebugView
void RB_RHI_RtaoDebugOverlay( rhi::RHI *r, const viewDef_s *viewDef );
void RB_RHI_RtgiApply( rhi::RHI *r, const viewDef_s *viewDef );
void RB_RHI_RtgiDebugOverlay( rhi::RHI *r, const viewDef_s *viewDef );
void RB_RHI_ReStirDIApply( rhi::RHI *r, const viewDef_s *viewDef );		// Stage D: DI direct lighting added at the opaque/translucent split
void RB_RHI_ReStirDIDebugOverlay( rhi::RHI *r, const viewDef_s *viewDef );
void RB_RHI_DlssRRDebugOverlay( rhi::RHI *r, const viewDef_s *viewDef );	// r_dlssRRDebug (docs/dlss-ray-reconstruction.md RR1)
void RB_RHI_DlssRRResetTargets( void );
rhi::RenderTargetHandle RB_RHI_DlssRRGuidesFor( const viewDef_s *viewDef );	// RR2: this view's guide MRT for the DLSS resolve (0 = SR)
void RB_RHI_RtgiCacheDebugOverlay( rhi::RHI *r, const viewDef_s *viewDef );	// r_rtgiCacheDebug: the RT irradiance cache's cells / values / age / history over the view
void RB_RHI_LightGridDebugOverlay( rhi::RHI *r, const viewDef_s *viewDef );	// r_rtLightGridDebug: the RT light grid's cascades / candidate counts / dominant light over the view
void RB_RHI_RtEmissiveDebugOverlay( rhi::RHI *r, const viewDef_s *viewDef );	// r_rtEmissiveTableDebug: the RT emissive triangle table drawn over the view (docs/rtx-emissive-triangles.md E1d)
void RB_RHI_DepthOfField( rhi::RHI *r, const viewDef_s *viewDef );
// DUDE: Prey's glow overlay (RB_RHI_PreyGlowOverlay): capture the scene and black the view out for the
// glow-only stages; then capture those, put the scene back and add them shrunk and blurred
bool RB_RHI_PreyGlowBegin( rhi::RHI *r, const viewDef_s *viewDef );
void RB_RHI_PreyGlowEnd( rhi::RHI *r, const viewDef_s *viewDef );
// DUDE volumetric lighting (docs/volumetric-lighting.md): light shafts marched into the HDR scene, after fog
bool RB_RHI_VolumetricLighting( rhi::RHI *r, const viewDef_s *viewDef );	// true = composited into this view
// Chromatic aberration (r_postChromaticAberration): scene-only fullscreen pass at the
// end of the 3D view, before the HUD composites — so the RGB split never touches the
// HUD / FPS counter. Split out of the swap-time resolve for the resolve-folded frames
// (Vulkan always; GL3 + r_hdr); GL3 without HDR uses RB_RHI_PostProcess instead.
void RB_RHI_ChromaticAberration( rhi::RHI *r, const viewDef_s *viewDef, const idScreenRect *rectOverride = NULL );	// DUDE sub-native FSR2: rect of the display-size composite once the frame target switched to it
// DUDE motion blur (r_motionBlur, docs/motion-blur.md; VK): Prepare builds the blur vectors + tiles at the render
// size BEFORE FSR2; MotionBlur gathers over the (upscaled) scene after it, before eye-adapt/bloom and the HUD
void RB_RHI_MotionBlurPrepare( rhi::RHI *r, const viewDef_s *viewDef );
void RB_RHI_MotionBlur( rhi::RHI *r, const viewDef_s *viewDef, const idScreenRect *rectOverride = NULL );	// rectOverride: as RB_RHI_ChromaticAberration's
// HDR eye adaptation (Phase B1): measure scene luminance, update the adapted exposure,
// return the 1x1 exposure image for the resolve to sample (0 = use the static r_hdrExposure).
// uvRect: the part of sceneImg the scene fills (offset.xy, scale.zw); NULL = all of it.
rhi::ImageHandle RB_RHI_EyeAdaptExposure( rhi::RHI *r, rhi::ImageHandle sceneImg, const float *uvRect = NULL );
// DUDE: the last adapted exposure, held (a crop-view frame that could not be metered); 0 = none.
rhi::ImageHandle RB_RHI_EyeAdaptHeld( rhi::RHI *r );
// True while the frame's main world view is a CINEMATIC camera (RB_RHI_DrawView latches it).
// Effects that model the PLAYER's eye - eye adaptation - stand down for it and resume by
// themselves afterwards; no cvar is touched, so there is nothing to restore.
bool RB_RHI_CinematicView( void );
// HDR bloom (Phase C): threshold + blur the bright HDR scene, return the half-res glow
// (0 = bloom off) for RB_RHI_BloomComposite to add into the scene before the HUD.
// uvRect as RB_RHI_EyeAdaptExposure's.
rhi::ImageHandle RB_RHI_Bloom( rhi::RHI *r, rhi::ImageHandle sceneImg, const float *uvRect = NULL );
// Add the glow RB_RHI_Bloom returned into the live scene target over the GL-convention rect
// x, y, w, h (the part of the target it was measured from), before the 2D draws land, so screen
// fades, letterbox bars, the HUD and menus cover it. No-op for bloomImg 0.
void RB_RHI_BloomComposite( rhi::RHI *r, rhi::ImageHandle bloomImg, int x, int y, int w, int h );

// motion-vector debug overlay (r_mvDebug; docs/fsr-temporal-pipeline.md R1/A2): blit the
// velocity MRT over the finished 3D view. No-op unless r_motionVectors + r_mvDebug are on (VK).
void RB_RHI_MotionVectorDebugOverlay( rhi::RHI *r, const viewDef_s *viewDef );

// FSR2 dispatch inputs (R1/C2): this view's velocity 3-MRT target (0 = not produced) and
// the shared temporal discontinuity (true = drop FSR2 history: first frame / cut / teleport).
rhi::RenderTargetHandle RB_RHI_VelocityTargetThisView( void );
bool RB_RHI_TemporalFsrReset( const viewDef_s *viewDef );

// DUDE screen-space reflections (docs/ssr.md): additive composite over the lit
// opaque scene. Called at the shader-pass translucent split point (RhiWorld.cpp);
// no-op unless r_ssr produced this view's MRT G-buffer.
void RB_RHI_ScreenSpaceReflections( rhi::RHI *r, const viewDef_s *viewDef );

// DUDE berserk vision feedback (docs / memory berserk-vision-rhi): advance the ping-pong
// accumulator one frame (faithful port of the stock ARB material textures/decals/berserk)
// and return the accumulated image, bound on unit 1, for the display blit in
// RB_RHI_RenderShaderPasses. Returns 0 if the buffer can't be built (caller shows the
// plain scene). fade is the 0..1 wind-down strength (1 = active berserk).
rhi::ImageHandle RB_RHI_BerserkAccum( rhi::RHI *r, const viewDef_s *viewDef,
                                      float baseScale, float feedback, float fade,
                                      int trailDiv, int timeMs );

// D3XP hell-time / Artifact vision feedback (RB_RHI_HelltimeAccum, RhiWorld.cpp): advance the
// per-level ping-pong trail one frame and return it (bound on unit 1) for the bloodorbN/cr_draw
// display composite. level 0/1/2 = HELLTIME/BERSERK/INVULNERABILITY. Returns 0 if unbuildable.
rhi::ImageHandle RB_RHI_HelltimeAccum( rhi::RHI *r, const viewDef_s *viewDef, int level, int timeMs );

// DUDE parallax for a material's ambient / emissive stages (RB_RHI_StageParallax, RhiWorld.cpp): when this surface
// marches its relief in the lit passes, fill parms for generic_parallax (the march parms, the eye in surface space and
// the height's own texture matrix in u_bumpMatrix) and bind the height on unit 11; vkHeight = its handle for
// DrawArgs::parallax on Vulkan (0 on GL3). False (parallaxParms.x = 0) when the surface does not march.
bool RB_RHI_StageParallax( const drawSurf_s *surf, const viewDef_s *viewDef, rhi::RenderParams &parms,
                           rhi::ImageHandle &vkHeight );

// DUDE lit smoke (r_smokeLit, RB_RHI_SmokeLightSource, RhiWorld.cpp): the Path Tracing tier's albedo-free direct + bounce
// light buffer (the ReSTIR DI buffer) for the soft-particle pass, sampled at gl_FragCoord * 1 / view size; scale = its
// multiplier, linear = false for NRD-YCoCg. 0 = none this view (other tiers, GL3): the caller uses the background colour.
rhi::ImageHandle RB_RHI_SmokeLightSource( rhi::RHI *r, float &scale, bool &linear );

// DUDE environment-aware smoke (RB_RHI_SmokeScenePyramid, RhiWorld.cpp): a mip pyramid of the pre-smoke capture, built
// on the GPU right after it, so softparticle.frag's blur taps read a level as coarse as their spacing (no tap copies).
// viewW/H = the view's size in the capture; maxLod = its last level; 0 = none (the shader reads the capture).
rhi::ImageHandle RB_RHI_SmokeScenePyramid( rhi::RHI *r, int viewW, int viewH, float &maxLod );

// screenshot support: composited desktops return garbage for front-buffer
// reads, so R_ReadTiledPixels registers a destination and the executor
// captures GL_BACK right before the next swap (GL_RGB, pack alignment 4)
void RB_RHI_CaptureNextSwap( unsigned char *dest );

// vid_restart / renderer teardown: forget the world backend's cached render-target
// handles (shadow/SSAO/SSR/normal) so they rebuild against the fresh GL context.
// Part of the strong shutdown orchestrated by RB_RHI_Shutdown (RhiBackend.cpp).
void RB_RHI_ResetWorldTargets( void );


// DUDE (structural pass): two idioms the RHI world/backend passes wrote out by hand dozens of times.
// A fullscreen pass's model-view-projection is the identity (its quad is already in clip space):
static ID_INLINE void RB_RHI_IdentityMvp( float m[16] ) {
	m[0] = m[5] = m[10] = m[15] = 1.0f;
}
// A 64-bit device address rides in two floats of a uniform block as a BIT-CAST of its low and
// high words (the shader rebuilds the uint64 with floatBitsToUint), never a value conversion:
static ID_INLINE void RB_RHI_PackAddr( float *dst2, unsigned long long addr ) {
	const unsigned int lo = (unsigned int)( addr & 0xFFFFFFFFull );
	const unsigned int hi = (unsigned int)( addr >> 32 );
	memcpy( &dst2[0], &lo, sizeof( lo ) );
	memcpy( &dst2[1], &hi, sizeof( hi ) );
}

#endif /* !__GL3LOCAL_H__ */
