/*
===========================================================================
Doom 3 GPL Source Code (see ArbProgram.h for license header)
===========================================================================
*/

// DUDE Vulkan backend — Phase 4 (docs/vulkan-backend.md).
//
// M1: instance / device / swapchain bring-up. The backend can clear the
// offscreen scene image and present it (blit → swapchain); the executor runs
// its frames as begin/clear/present only (RhiBackend.cpp vkClearOnly). Every
// draw-path entry point is a safe no-op until M2+.
//
// Architecture (decided 2026-08-02, see the milestone doc):
// - the scene always renders into an offscreen color+depth/stencil image and
//   is blitted to the swapchain at EndFrame; swapchain images stay
//   single-purpose
// - 2 frames in flight; per-slot command pool/fence/acquire semaphore,
//   per-swapchain-image release semaphore
// - r_swapInterval maps to the present mode (1+ FIFO, 0 IMMEDIATE, <0
//   FIFO_RELAXED), swapchain recreates on change/resize/out-of-date
// - Vulkan 1.1 baseline, classic render passes
//
// Compiled only with DHEWM3_VULKAN=ON (CMake source list + this #ifdef).

#ifdef DHEWM3_VULKAN

#include "sys/sys_sdl.h"
#if SDL_VERSION_ATLEAST(3, 0, 0)
  #include <SDL3/SDL_vulkan.h>
#elif SDL_VERSION_ATLEAST(2, 0, 0)
  #include <SDL_vulkan.h>
#endif

#include <vulkan/vulkan.h>

#ifdef DUDE_HAVE_SHADERC
// runtime GLSL->SPIR-V for custom (mod) ARB material stages (CreateShaderFromGlsl)
#include <shaderc/shaderc.h>
#endif

// VMA implementation lives in this TU (header-only, vendored at libs/vma/).
// We link the real loader and compile with prototypes, so VMA can call the
// API statically. The pragmas keep its (vendored) warnings out of our build.
#define VMA_STATIC_VULKAN_FUNCTIONS 1
#define VMA_DYNAMIC_VULKAN_FUNCTIONS 0
#define VMA_IMPLEMENTATION
#if defined(__GNUC__) || defined(__clang__)
  #pragma GCC diagnostic push
  #pragma GCC diagnostic ignored "-Wunused-parameter"
  #pragma GCC diagnostic ignored "-Wunused-variable"
  #pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#endif
#include <vk_mem_alloc.h>
#if defined(__GNUC__) || defined(__clang__)
  #pragma GCC diagnostic pop
#endif

#include <vector>
#include <mutex>
#include <ctime>

#include <unordered_map>

#include "framework/FileSystem.h"
#include "renderer/tr_local.h"
#include "renderer/FrameTrace.h"

// r_frameTrace (docs/benchmark.md): every queue / device idle of this file is a DRAIN (the GPU runs dry behind it), every
// image / buffer allocation an event - timed into the frame's trace row when it records. (The VMA implementation above
// is compiled before these names are redirected.)
static VkResult FT_vkQueueWaitIdle( VkQueue q ) {
	frameTraceScope_t fts( FTS_WAIT_DRAIN );
	return vkQueueWaitIdle( q );
}
static VkResult FT_vkDeviceWaitIdle( VkDevice d ) {
	frameTraceScope_t fts( FTS_WAIT_DRAIN );
	return vkDeviceWaitIdle( d );
}
static VkResult FT_vmaCreateImage( VmaAllocator a, const VkImageCreateInfo *ci, const VmaAllocationCreateInfo *ai, VkImage *img,
		VmaAllocation *al, VmaAllocationInfo *info ) {
	frameTraceScope_t fts( FTS_EV_TARGET );
	return vmaCreateImage( a, ci, ai, img, al, info );
}
static VkResult FT_vmaCreateBuffer( VmaAllocator a, const VkBufferCreateInfo *ci, const VmaAllocationCreateInfo *ai, VkBuffer *buf,
		VmaAllocation *al, VmaAllocationInfo *info ) {
	frameTraceScope_t fts( FTS_EV_BUFFER );
	return vmaCreateBuffer( a, ci, ai, buf, al, info );
}
#define vkQueueWaitIdle FT_vkQueueWaitIdle
#define vkDeviceWaitIdle FT_vkDeviceWaitIdle
#define vmaCreateImage FT_vmaCreateImage
#define vmaCreateBuffer FT_vmaCreateBuffer
#include "renderer/rhi/RHI.h"
#include "renderer/rhi/RenderParams.h"	// M6: DrawImmediate fills the generic UBO
#include "renderer/rhi/MaterialIR.h"		// IR_Purge on shader-cache lifecycle
#include "renderer/rhi/vk/VulkanImGui.h"	// M6: ImGui glue (impl at the end of this TU)
#include "ffx_fsr2.h"						// vendored FidelityFX FSR2 (docs/fsr-temporal-pipeline.md, R1)
#include "vk/ffx_fsr2_vk.h"					// FSR2 Vulkan backend init (against our VkDevice)
#include "NRD.h"							// vendored NVIDIA NRD v4.18 (H2 denoiser framework, docs/rtx-nrd.md)
#include "renderer/rhi/vk/NgxRuntime.h"		// DLSS through the driver's NGX runtime, loaded at run time (docs/dlss.md)
#include "framework/CmdSystem.h"              // cmdSystem for registering console commands
#ifndef _WIN32
#include <dlfcn.h>								// dladdr: the caller of a buffer that landed in system RAM (vkMemReport)
#endif
#include "sys/sys_public.h"                     // Sys_DLL_Load (portable NVML load), Sys_Milliseconds

// auto-reactive mask flags (R1/D): CPU/shader ABI values from the vendored
// shaders/ffx_fsr2_resources.h (a GLSL-shared header the C API doesn't re-export)
#ifndef FFX_FSR2_AUTOREACTIVEFLAGS_APPLY_TONEMAP
#define FFX_FSR2_AUTOREACTIVEFLAGS_APPLY_TONEMAP		1
#define FFX_FSR2_AUTOREACTIVEFLAGS_APPLY_INVERSETONEMAP	2
#define FFX_FSR2_AUTOREACTIVEFLAGS_APPLY_THRESHOLD		4
#define FFX_FSR2_AUTOREACTIVEFLAGS_USE_COMPONENTS_MAX	8
#endif

#ifndef IMGUI_DISABLE
  #include "../../../libs/imgui/imgui.h"
  #include "../../../libs/imgui/backends/imgui_impl_vulkan.h"
#endif

// dev-time validation layer (VK_LAYER_KHRONOS_validation). Default OFF: it deep-
// checks every API call and its per-descriptor-set bookkeeping scales with draw
// count, so it costs a large, draw-count-dependent chunk of frame time — a dev
// tool, not something to ship on. Enable with +set r_vkValidation 1 when chasing
// correctness (every milestone's exit bar is still "validation clean" with it on).
// Not archived: a missing layer must never stick.
static idCVar r_vkValidation( "r_vkValidation", "0", CVAR_RENDERER | CVAR_BOOL,
	"Vulkan: enable the Khronos validation layer if installed (dev; costs FPS)" );
// explicit adapter pick; -1 = auto (first discrete GPU, else first usable)
static idCVar r_vkDevice( "r_vkDevice", "-1", CVAR_RENDERER | CVAR_ARCHIVE | CVAR_INTEGER,
	"Vulkan: physical device index to use (-1 = auto-select)" );
// dev bring-up aid (seeds the M6 capture path): dump the next presented scene
// image to vkdump.tga in fs_savepath, then self-reset. Blocks one frame.
static idCVar r_vkDumpNextFrame( "r_vkDumpNextFrame", "0", CVAR_RENDERER | CVAR_BOOL,
	"Vulkan: write the next frame's scene image to vkdump.tga (dev)" );

static idCVar r_vkGpuTime( "r_vkGpuTime", "0", CVAR_RENDERER | CVAR_INTEGER,
	"Vulkan backend GPU timing: 1 = print GPU frame time (ms), averaged once per second; 2 = also the named per-pass scopes (nested/indented: a coarse stage like 'world' or 'post' contains its sub-passes; ms and calls per frame); 3 = like 2 but averaged over a 5-second window (steadier numbers); 4 = like 3 plus one scope per NRD denoiser dispatch (inside restir.di.denoise / rtgi.denoise / ...)" );

// Enable writing on-disk crash logs when a fatal Vulkan event (eg. VK_ERROR_DEVICE_LOST)
// is observed. Default OFF; opt-in dev tool that writes a dudelog-crash-YYYYMMDD-HHMMSS.txt
// file into the save path when a device-lost occurs.
static idCVar r_vkCrashLogging( "r_vkCrashLogging", "0", CVAR_RENDERER | CVAR_ARCHIVE | CVAR_BOOL,
	"Vulkan: enable on-disk crash logging when device lost occurs (dev tool)" );

// Deep-dive debug HUD overlay: GPU clock/temp/power (NVML), VRAM (VMA), validation errors +
// recent messages. Archived so it survives a vid_restart while hunting a device-loss.
static idCVar r_vkDebugHud( "r_vkDebugHud", "0", CVAR_RENDERER | CVAR_ARCHIVE | CVAR_BOOL,
	"Vulkan: deep-dive debug HUD overlay (GPU clock/temp/power, VRAM, validation errors)" );

static idCVar r_vkComputeTest( "r_vkComputeTest", "0", CVAR_RENDERER | CVAR_BOOL,
	"Vulkan backend: run the compute-lane self-test (dispatch a kernel doubling a storage buffer, read back, verify) and print PASS/FAIL. Set to 1 to trigger (docs/gpu-offload-plan.md Phase 1)" );
// G0 register-headroom readout (docs/rtx-irradiance-cache.md / docs/rtx-mcpg-guiding.md): the gather shaders are the
// heaviest in the engine and the guiding work adds live state to them, so the question "how many registers does
// restir_di.frag use, does it spill" must be answerable on the real driver. VK_KHR_pipeline_executable_properties
// reports exactly that per pipeline stage (NVIDIA / RADV name the statistics differently; everything the driver
// returns is printed). Pipelines are created once and cached, so set the filter BEFORE they exist: e.g.
// `r_vkPipelineStats restir_di` then `vid_restart`, and read the console when the DI gather first draws.
static idCVar r_vkPipelineStats( "r_vkPipelineStats", "", CVAR_RENDERER,
	"Vulkan backend: print the driver's per-stage pipeline statistics (register count, spills, binary size, ...) for every pipeline created whose shader name contains this text; '*' = all pipelines, empty = off. Pipelines are cached for the session, so set it and then vid_restart to see the ones already built. Needs VK_KHR_pipeline_executable_properties (dev tool)" );
static idCVar r_fsr2Test( "r_fsr2Test", "0", CVAR_RENDERER | CVAR_BOOL,
	"Vulkan backend: FSR2 bring-up self-test - size the scratch, build the FSR2 VK interface, create a Native-AA FSR2 context (no dispatch), destroy it, and print PASS/FAIL. Set to 1 to trigger (docs/fsr-temporal-pipeline.md, R1/C0)" );
static idCVar r_dlssTest( "r_dlssTest", "0", CVAR_RENDERER | CVAR_BOOL,
	"Vulkan backend: DLSS bring-up self-test (docs/dlss.md, D0) - init the NVIDIA driver's NGX runtime, report whether DLSS Super Resolution is available (it needs NVIDIA's DLSS library, " NGX_DLSS_LIBRARY_NAME ", next to the dude executable), print the recommended render sizes for this window, create + release a Super Resolution feature per preset (K, M, L) and print PASS/FAIL. No rendering effect. Set to 1 to trigger" );
extern idCVar r_dlssRR;			// RhiWorld.cpp (docs/dlss-ray-reconstruction.md RR2)
extern idCVar r_dlssRRPreset;
extern idCVar r_dlssRRDebug;
static idCVar r_dlssRRTest( "r_dlssRRTest", "0", CVAR_RENDERER | CVAR_BOOL,
	"Vulkan backend: DLSS Ray Reconstruction bring-up self-test (docs/dlss-ray-reconstruction.md, RR0) - init the NVIDIA driver's NGX runtime, report whether Ray Reconstruction is available (built into driver 620 and newer), print its recommended render sizes for this window, create + release a feature per model preset (D, E, F, default), then denoise a synthetic noisy plane for 32 frames and print PASS/FAIL. No rendering effect. Set to 1 to trigger" );
static idCVar r_nrdTest( "r_nrdTest", "0", CVAR_RENDERER | CVAR_BOOL,
	"Vulkan backend: NRD bring-up self-test (H2b, docs/rtx-nrd.md) - create an NRD instance (REBLUR_DIFFUSE_OCCLUSION + REBLUR_DIFFUSE[_SH], + SIGMA_SHADOW when r_nrdSigma), build every compute pipeline from the embedded SPIR-V, allocate the texture pools + constant-buffer ring, enumerate a frame's dispatches CPU-side, tear it all down, and print PASS/FAIL. No rendering effect. Set to 1 to trigger" );
static idCVar r_mrt3Test( "r_mrt3Test", "0", CVAR_RENDERER | CVAR_BOOL,
	"Vulkan backend: MRT plumbing self-test - create + destroy a 3-attachment velocity gbuffer (RGBA8 normal + RGBA8 SSR + RG16F velocity + depth, a distinct pass class) and print PASS/FAIL. Proves RG16F color attachments work on this driver. Set to 1 to trigger (docs/fsr-temporal-pipeline.md, R1/A0)" );

static idCVar r_vkIndirectTest( "r_vkIndirectTest", "0", CVAR_RENDERER | CVAR_BOOL,
	"Vulkan backend: route every indexed draw through the DrawIndexedIndirect primitive (a per-draw 1-command indirect ring) instead of vkCmdDrawIndexed. A pixel-identical A/B validating the Phase-3 indirect-draw seed (docs/gpu-offload-plan.md)" );

static idCVar r_vkBdaTest( "r_vkBdaTest", "0", CVAR_RENDERER | CVAR_BOOL,
	"Vulkan backend: run the buffer-device-address self-test (a compute kernel sums a storage buffer read through its raw GPU pointer, not a bound buffer) and print PASS/FAIL. Set to 1 to trigger. Validates the Phase-3.2b BDA primitive (docs/gpu-offload-plan.md)" );

static idCVar r_vkTextureUploadAsync( "r_vkTextureUploadAsync", "1", CVAR_RENDERER | CVAR_ARCHIVE | CVAR_BOOL,
	"Vulkan: a texture loaded mid-game (first sight) is copied on a small per-frame command buffer submitted just ahead of the "
	"frame that draws it, instead of a synchronous upload the CPU waits for. That wait sits behind every queued frame (~2 frame "
	"times: the 15-25 ms spikes when a new texture comes into view). Same texture, ready before the first draw that samples it. "
	"Level loads keep the batched upload. 1 = pre-frame (default), 0 = the old synchronous upload" );
static idCVar r_vkCubeUploadAsync( "r_vkCubeUploadAsync", "1", CVAR_RENDERER | CVAR_ARCHIVE | CVAR_BOOL,
	"Vulkan: a cube map loaded mid-game (an entity spawning with a cubeMap / cameraCubeMap material) takes the same pre-frame "
	"upload as r_vkTextureUploadAsync (which must be on) instead of a synchronous upload that waits out the frames in flight "
	"(~17 ms). 1 = pre-frame (default), 0 = synchronous" );
static idCVar r_rtAsGrowNoDrain( "r_rtAsGrowNoDrain", "1", CVAR_RENDERER | CVAR_ARCHIVE | CVAR_BOOL,
	"Ray tracing: when the per-frame TLAS or the animated-caster BLAS outgrows its buffers (entities spawning mid-game), "
	"retire the old ones for a few frames instead of draining the GPU queue before freeing them. The drain waits out the "
	"frame still in flight: ~10 ms on each of two consecutive frames (one per frame slot). 1 = retire (default), 0 = drain" );
static idCVar r_rtBlasAsync( "r_rtBlasAsync", "1", CVAR_RENDERER | CVAR_ARCHIVE | CVAR_BOOL,
	"Ray tracing: a model that enters the RT scene mid-game (CreateBlasFromBuffers) gets its BLAS built at the head of the next "
	"frame's command buffer, ahead of the TLAS build that first reads it, instead of draining the GPU queue and building it "
	"synchronously. The drain waits out every queued frame (~2 frame times: the 20 ms 1%-low spikes of Path Tracing). "
	"Same BLAS, built one frame-start later; a model can only be traced through a TLAS built after it. 1 = queued (default), "
	"0 = the old synchronous build" );
static idCVar r_rayQueryTest( "r_rayQueryTest", "0", CVAR_RENDERER | CVAR_BOOL,
	"Vulkan backend: run the ray-query self-test - build a synthetic BLAS/TLAS (two known triangles), trace a 16x16 ray grid from a compute shader via GL_EXT_ray_query, and diff every hit's t + primitive index against a CPU reference. Prints PASS/FAIL. Set to 1 to trigger. Validates the R2 acceleration-structure foundation (docs/rtx-shadow-roadmap.md)" );

static idCVar r_vkBdaZfill( "r_vkBdaZfill", "0", CVAR_RENDERER | CVAR_INTEGER,
	"Vulkan backend: route the world-static depth prepass (zfill) through buffer-device-address geometry fetch. 0 = off (bound attributes); 1 = per-draw BDA vertex fetch; 2 = batched indirect (one vkCmdDrawIndirect over the solid-opaque bucket, indices+verts via BDA). Pixel-identical A/B; the Phase 3.2b consume (docs/gpu-offload-plan.md). Addressable persistent geometry only; animated/streamed/tessellated/perforated surfaces fall back." );

static idCVar r_vkBdaVerbose( "r_vkBdaVerbose", "0", CVAR_RENDERER | CVAR_BOOL,
	"Vulkan backend: print the r_vkBdaZfill firing counter once/sec (per-draw / batched / fell-back) to confirm the BDA z-fill path is live. Diagnostic only, off by default so enabling the offload doesn't chatter to the console." );

namespace rhi {

// Forward declarations for the crash-dump helpers implemented later in this TU.
static void WriteVulkanCrashDump( const char *what, VkResult res );
static void WriteVulkanCrashDumpForced( const char *what, VkResult res );
static void VkSampleTelemetry();		// advance the NVML telemetry ring (impl near the debug HUD)

// Console command: force a CPU-only crash dump to disk. Useful to manually capture engine
// state without waiting for an actual device-lost. Usage: vk_dump_state [label]
static void Vk_MemReport_f( const idCmdArgs &args );	// vkMemReport (impl after CreateBuffer)
static const char *Vk_BufferUsageName( BufferUsage u );

static void Vk_ForceCrashDump_f( const idCmdArgs &args ) {
	const char *label = ( args.Argc() > 1 ) ? args.Argv(1) : "manual";
	char what[256];
	idStr::snPrintf( what, sizeof(what), "Console-forced dump: %s", label );
	WriteVulkanCrashDumpForced( what, VK_SUCCESS );
}


static const int FRAMES_IN_FLIGHT = 2;

/*
===============================================================================

	VulkanBackend

===============================================================================
*/

// CreateDeviceAndVma: the optional device extensions the physical device offers (ProbeDeviceExtensions)
struct devExtProbe_t {
	bool haveAccelExt, haveRayQueryExt, haveDeferredOpsExt, haveComputeDerivExt, haveMemoryBudgetExt, havePipelineExecPropsExt;
	bool haveLowLatency2Ext, havePresentIdExt;	// NVIDIA Reflex: VK_NV_low_latency2 + VK_KHR_present_id (docs/low-latency.md)
	bool haveAntiLagExt;						// AMD Anti-Lag: VK_AMD_anti_lag (docs/low-latency.md)
	int ngxDeviceExtsOffered;		// DLSS: how many of NgxRuntime's device extensions the device offers
};
// CreateDeviceAndVma: the feature structs one vkGetPhysicalDeviceFeatures2 fills (QueryDeviceFeatures); supported13 heads the chain
struct devFeatureQuery_t {
	VkPhysicalDeviceFeatures supported;
	VkPhysicalDeviceVulkan13Features supported13;
	VkPhysicalDeviceVulkan12Features supported12;
	VkPhysicalDeviceVulkan11Features supported11;
	VkPhysicalDeviceAccelerationStructureFeaturesKHR supportedAccel;
	VkPhysicalDeviceRayQueryFeaturesKHR supportedRq;
	VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR supportedCsd;
	VkPhysicalDevicePipelineExecutablePropertiesFeaturesKHR supportedPep;
	VkPhysicalDevicePresentIdFeaturesKHR supportedPid;
	VkPhysicalDeviceAntiLagFeaturesAMD supportedAl;
};
// CreateDeviceAndVma: the feature structs vkCreateDevice enables (EnableDeviceFeatures); enabled13 heads the pNext chain
struct devFeatureEnable_t {
	VkPhysicalDeviceFeatures enabled;
	VkPhysicalDeviceVulkan13Features enabled13;
	VkPhysicalDeviceVulkan12Features enabled12;
	VkPhysicalDeviceVulkan11Features enabled11;
	VkPhysicalDeviceAccelerationStructureFeaturesKHR enabledAccel;
	VkPhysicalDeviceRayQueryFeaturesKHR enabledRq;
	VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR enabledCsd;
	VkPhysicalDevicePipelineExecutablePropertiesFeaturesKHR enabledPep;
	VkPhysicalDevicePresentIdFeaturesKHR enabledPid;
	VkPhysicalDeviceAntiLagFeaturesAMD enabledAl;
};

class VulkanBackend final : public RHI {
public:
	VulkanBackend() = default;		// members carry their own initializers

	// ---- lifecycle ----
	virtual bool	Init();
	virtual void	Shutdown();

	// ---- frame ----
	virtual void	BeginFrame( int windowWidth, int windowHeight );
	virtual int		SceneImageHeight();
	virtual void	EndFrame();
	virtual void	SetFramePresent( bool present );

	// ---- passes ----
	virtual void	BeginPass( const ClearArgs *clear );
	virtual void	BeginTargetPass( RenderTargetHandle rt, const ClearArgs *clear );
	virtual void	EndPass();
	virtual void	SetViewport( int x, int y, int w, int h );
	virtual void	SetScissor( int x, int y, int w, int h );
	virtual void	SetNextTargetPassArea( int x, int y, int w, int h );
	virtual void	SetNextTargetPassLoad();
	virtual void	SetNextTargetHonorsDepthRange();
	virtual void	SetDepthRange( float minDepth, float maxDepth );
	virtual void	SetPolygonOffset( bool enable, float factor, float units );
	virtual void	ClearStencilBuffer( int value );

	// ---- resources ----
	// persistent static vertex/index buffers: host-visible + mapped, so the
	// vertexCache uploads level/model geometry once instead of re-streaming every
	// surface through the ring each frame (the old CPU-cache "SLOW" path).
	virtual BufferHandle	CreateBuffer( BufferUsage usage, int size, const void *data );
	virtual void			UpdateBuffer( BufferHandle b, int offset, int size, const void *data );
	virtual void			DestroyBuffer( BufferHandle b );
	virtual bool			ReadBuffer( BufferHandle b, void *dst, int size );
	virtual unsigned long long	GetBufferDeviceAddress( BufferHandle b );
	virtual ImageHandle		CreateImage( ImageFormat, int, int, const void * ) { return 0; }	// render-target era API; M7
	virtual void			DestroyImage( ImageHandle h );
	virtual bool			GetImageSize( ImageHandle h, int &w, int &hgt );
	virtual ImageHandle		CreateTexture2D( int w, int h, const void *pixels,
	                                         int textureFilter, int textureRepeat, bool allowMips,
	                                         bool singleChannel = false );
	virtual ImageHandle		CreateTexture2DPrebuilt( int w, int h, const PrebuiltMip *levels,
	                                                 int numLevels, int textureFilter,
	                                                 int textureRepeat, bool singleChannel = false );
	ImageHandle				UploadTexture2DLevels( int w, int h, const PrebuiltMip *levels,
	                                               int numLevels, int textureFilter,
	                                               int textureRepeat, bool singleChannel );	// shared by the two above
	virtual bool			TextureCompressionAvailable( void ) const { return haveBC; }
	virtual ImageHandle		CreateTexture2DCompressed( int w, int h, CompressedFormat format, const CompressedMip *levels,
	                                                   int numLevels, int textureFilter, int textureRepeat );
	struct uploadLevel_t { const byte *data; int w, h; VkDeviceSize bytes; };
	ImageHandle				UploadTexture2DImpl( int w, int h, VkFormat format, const std::vector<uploadLevel_t> &levels,
	                                             bool packRed, int textureFilter, int textureRepeat );	// the GPU half of the three above
	virtual void			BeginTextureUploadBatch( void );
	virtual void			EndTextureUploadBatch( void );
	virtual ImageHandle		CreateTextureCube( int size, const void * const pics[6],
	                                           int textureFilter, bool allowMips );
	virtual ShaderHandle	LoadShader( const char *name );
	virtual ShaderHandle	CreateShaderFromGlsl( const char *name, const char *vertSrc, const char *fragSrc );
	virtual ShaderHandle	CreateComputeShader( const char *name, const char *glslSrc );
	virtual ShaderHandle	LoadComputeShader( const char *name );	// build-time .comp.spv (docs/rtx-irradiance-cache.md C0)

	// M7 render-target family. Live: depth targets (2D + cube shadow maps),
	// color-only + color+depth-stencil targets (the HDR RGBA16F scene buffer and
	// its FXAA ping). Still stubbed: color+depth for the SSAO normal G-buffer /
	// SSR material buffer (return 0 → those features stay off until the SSAO slice).
	virtual RenderTargetHandle	CreateRenderTarget( ImageFormat fmt, int w, int h );
	virtual RenderTargetHandle	CreateRenderTargetCube( ImageFormat fmt, int size );
	virtual RenderTargetHandle	CreateRenderTargetColorDepth( ImageFormat fmt, int w, int h, int colorCount );
	virtual RenderTargetHandle	CreateRenderTargetColorDepthStencil( ImageFormat fmt, int w, int h );
	virtual RenderTargetHandle	CreateRenderTargetMipped( ImageFormat fmt, int w, int h, int mipLevels );
	virtual RenderTargetHandle	CreateRenderTargetRtaoMrt( int w, int h );
	virtual RenderTargetHandle	CreateRenderTargetRtgiMrt( int w, int h );
	virtual RenderTargetHandle	CreateRenderTargetReStirDIMrt( int w, int h );	// R1: att1 RG16F ( viewZ, gradient lum ), att3.w = light row
	virtual RenderTargetHandle	CreateRenderTargetRtgiShMrt( int w, int h );
	virtual RenderTargetHandle	CreateRenderTargetBlurRay( int w, int h );
	virtual void				BeginTargetMipPass( RenderTargetHandle rt, int mipLevel, const ClearArgs *clear );
	virtual ImageHandle			GetRenderTargetMipImage( RenderTargetHandle rt, int mipLevel );
	virtual void				DestroyRenderTarget( RenderTargetHandle rt );
	virtual void				SetFrameTarget( RenderTargetHandle rt );
	virtual ImageHandle			GetFrameColorSampleImage();		// RR12: lit scene, sampleable, or 0
	virtual void				BeginCubeFacePass( RenderTargetHandle rt, int face, const ClearArgs *clear );
	virtual RenderTargetHandle	BeginNormalPrepass( int w, int h, const ClearArgs *clear, bool wantMrt, bool wantVel );
	virtual ImageHandle			GetRenderTargetImage( RenderTargetHandle rt );
	virtual ImageHandle			GetRenderTargetImage2( RenderTargetHandle rt );
	virtual ImageHandle			GetRenderTargetImage3( RenderTargetHandle rt );
	virtual ImageHandle			GetRenderTargetImage4( RenderTargetHandle rt );

	virtual int		AllocUniforms( const void *data, int size, BufferHandle *buffer );
	virtual int		AllocVertices( const void *data, int size, BufferHandle *buffer );
	virtual int		AllocIndices( const void *data, int size, BufferHandle *buffer );
	virtual int		AllocStorage( const void *data, int size, BufferHandle *buffer );
	virtual int		StreamGeneration() { return streamGen; }

	// ---- drawing ----
	virtual void	BindPipeline( const PipelineDesc &desc );
	virtual void	Draw( const DrawArgs &args );
	virtual void	DrawIndexedIndirect( const DrawArgs &args, BufferHandle argsBuffer, int argsOffset,
	                                     int drawCount, int stride, BufferHandle countBuffer, int countOffset );
	virtual void	DrawZfillBatch( const ZfillBatchItem *items, int count,
	                                const ZfillBatchGroup *groups, int groupCount );
	virtual bool	ZfillBatchEnabled() {
		return r_vkBdaZfill.GetInteger() >= 2 && haveBufferDeviceAddress && zfillBatchShaderHandle != 0
		       && haveDrawIndirectFirstInstance && haveMultiDrawIndirect;
	}
	virtual void	Dispatch( const ComputeArgs &args );
	virtual void	PostComputeBarrier();
	virtual void	FragmentStorageBarrier();
	virtual void	DispatchSync( const ComputeArgs &args );
	virtual bool	RunTemporalUpscale( const TemporalUpscaleArgs &args );
	bool			RunFsr2( const TemporalUpscaleArgs &args );	// RunTemporalUpscale's TU_FSR2 path
	bool			RunDlss( const TemporalUpscaleArgs &args );	// RunTemporalUpscale's TU_DLSS path (docs/dlss.md)
	virtual bool	DlssAvailable();
	virtual bool	DlssLibraryMissing();
	virtual bool	DlssRescan();
	virtual bool	RayReconstructionAvailable();
	virtual bool	DlssRenderSize( int displayW, int displayH, int mode, int &w, int &h );
	virtual void	SetTextureMipBias( float bias );
	virtual bool	LowLatencyAvailable() { return haveReflex || haveAntiLag; }
	virtual const char *	LowLatencyName() { return haveReflex ? "NVIDIA Reflex" : ( haveAntiLag ? "AMD Anti-Lag" : NULL ); }
	virtual void	LowLatencyFrameStart();
	virtual void	LowLatencyRenderStart();
	VkSampler		BiasedSampler( VkSampler base );	// base's mip-biased twin (material samplers only)
	void			DropBiasedSamplers();				// retire the twins + the sets that hold them
	virtual void	Fsr2CaptureOpaque( RenderTargetHandle sceneRT );
	virtual ImageHandle	CreateCaptureImage( int w, int h, bool depth, bool hdrFloat );
	virtual void	CopyFramebufferToImage( ImageHandle dst, int dstX, int dstY,
	                                        int srcX, int srcY, int w, int h, bool depth );
	virtual void	RetireImage( ImageHandle img );
	virtual void	UpdateTexture2D( ImageHandle dst, int w, int h, const void *pixels );
	virtual bool	ReadPixelsRGB( unsigned char *dest, int x, int y, int w, int h );
	virtual void	DrawImmediate( const void *verts, int numVerts, unsigned int primMode,
	                               const float mvp[16], bool textured );

private:
	// compute lane (docs/gpu-offload-plan.md Phase 1)
	VkPipeline		GetComputePipeline( ShaderHandle shader );	// build/cache a VkPipeline for a compute shader
	void			PrintPipelineStats( VkPipeline pipeline, const char *name );	// r_vkPipelineStats: the driver's per-stage statistics (registers / spills)
	VkDescriptorSet	RecordDispatch( VkCommandBuffer cb, const ComputeArgs &args );	// bind+dispatch; returns the set to reclaim
	void			ComputeSelfTest();							// r_vkComputeTest: dispatch a trivial kernel, read back, verify
	void			BdaSelfTest();								// r_vkBdaTest: sum a buffer through its device-address pointer (Phase 3.2b BDA primitive)
	void			Fsr2SelfTest();								// r_fsr2Test: init the vendored FSR2 VK backend + create/destroy a context
	void			DlssSelfTest();								// r_dlssTest: NGX init + Super Resolution availability + create/release per preset
	void			DlssRRSelfTest();							// r_dlssRRTest: Ray Reconstruction availability + create/release + a denoise validator

	// NRD denoiser framework (H2b, docs/rtx-nrd.md): translation layer for the vendored
	// NRD library — VK pipelines from its embedded SPIR-V, pooled textures, CB ring.
	bool			NrdCreate( int w, int h );					// build all VK objects for the denoiser lineup at this resolution
	void			NrdDestroy( bool deviceIdle );				// tear everything down (resize, vid_restart, shutdown)
	bool			NrdRecordDispatches( VkCommandBuffer cb, const nrd::Identifier *ids, uint32_t idCount );	// record a frame's denoiser dispatches
	void			NrdSelfTest();								// r_nrdTest: create -> denoise a synthetic noisy signal on the GPU -> assert -> destroy, PASS/FAIL
	void			Mrt3SelfTest();								// r_mrt3Test: create/destroy a 3-MRT RG16F velocity gbuffer target
	void			RayQuerySelfTest();							// r_rayQueryTest: BLAS/TLAS build + compute ray trace vs CPU reference (R2 foundation)

	// ---- ray-query acceleration structures (R2, docs/rtx-shadow-roadmap.md) ----
	bool			SupportsRayQuery() override;
	BlasHandle		CreateBlas( const float *positions, int numVerts, int posStride,
	                            const int *indexes, int numIndexes ) override;
	BlasHandle		CreateBlasFromBuffers( const BlasGeometry *geoms, int count, bool allowUpdate ) override;
	void			RefitBlas( BlasHandle blas, const BlasGeometry *geoms, int count ) override;
	void			DestroyBlas( BlasHandle blas ) override;
	unsigned long long	BuildTlas( const RtInstance *instances, int count ) override;
	unsigned long long	BuildStandaloneTlas( const RtInstance *instances, int count ) override;
	void			DestroyStandaloneTlas() override;
	unsigned long long	GetTlasAddress() override;
	unsigned long long	GetStaticTlasAddress() override;
	void			UpdateTlas( const RtInstance *instances, int count ) override;
	void			UpdateDynamicGeometry( const float *worldPositions, int numVerts,
	                                       const int *indexes, int numIndexes ) override;
	void			DestroyRtScene() override;
	// FSR2 runtime (R1/C2): persistent context + output image, sized to the scene target.
	bool			Fsr2EnsureContext( int rw, int rh, int dw, int dh );	// (re)create the FSR2 context + output image on a render/display size change
	void			Fsr2DestroyContext( bool deviceIdle );		// tear down context/scratch/output (vid_restart, resize, shutdown)

	bool			CreateInstance();
	bool			PickPhysicalDevice();
	bool			CreateDeviceAndVma();
	bool			CreateSwapchain();
	void			DestroySwapchain( bool destroyHandle );
	bool			CreateSceneTargets();
	void			DestroySceneTargets();
	bool			CreateFrameSlots();
	void			DestroyFrameSlots();
	bool			RecreateSwapchain();
	void			QueryDrawableSize( int &w, int &h );
	VkPresentModeKHR	PickPresentMode();
	void			FillGlConfig();

	// core objects
	VkInstance					instance = VK_NULL_HANDLE;
	VkDebugUtilsMessengerEXT	messenger = VK_NULL_HANDLE;
	VkSurfaceKHR				surface = VK_NULL_HANDLE;
	VkPhysicalDevice			physical = VK_NULL_HANDLE;
	VkPhysicalDeviceProperties	physProps = {};
	uint32_t					gfxFamily = 0;
	uint32_t					presentFamily = 0;
	VkDevice					device = VK_NULL_HANDLE;
	VkQueue						gfxQueue = VK_NULL_HANDLE;
	VkQueue						presentQueue = VK_NULL_HANDLE;
	VmaAllocator				vma = NULL;

	// swapchain
	VkSwapchainKHR				swapchain = VK_NULL_HANDLE;
	VkFormat					swapFormat = VK_FORMAT_UNDEFINED;
	VkExtent2D					swapExtent = {};
	std::vector<VkImage>		swapImages;
	std::vector<VkSemaphore>	releaseSems;	// per swapchain image
	bool						swapchainDirty = false;
	// r_swapInterval the current present mode was built for. The shared cvar modified-flag can't be
	// the trigger here: core R_CheckCvars (and the settings menu) clear it earlier in the same frame,
	// before BeginFrame sees it, so a live vsync change never reached the swapchain. BeginFrame instead
	// compares the live value against this. We store the REQUESTED interval, not the resulting present
	// mode, so a requested mode the device lacks can't spin an every-frame rebuild loop.
	int							appliedSwapInterval = 0;

	// offscreen scene target (color + depth/stencil) + its passes
	VkImage						sceneColor = VK_NULL_HANDLE;
	VmaAllocation				sceneColorAlloc = NULL;
	VkImageView					sceneColorView = VK_NULL_HANDLE;
	VkFormat					sceneDepthFormat = VK_FORMAT_UNDEFINED;
	VkImage						sceneDepth = VK_NULL_HANDLE;
	VmaAllocation				sceneDepthAlloc = NULL;
	VkImageView					sceneDepthView = VK_NULL_HANDLE;
	VkRenderPass				passClear = VK_NULL_HANDLE;	// clears color + depth/stencil
	VkRenderPass				passLoad = VK_NULL_HANDLE;	// loads everything
	VkRenderPass				passClearDS = VK_NULL_HANDLE;	// keeps color, clears depth/stencil (world-view begin)
	VkFramebuffer				sceneFb = VK_NULL_HANDLE;
	VkExtent2D					sceneExtent = {};
	bool						sceneEverWritten = false;	// false until the first clear pass after (re)create

	// frames in flight
	struct FrameSlot {
		VkCommandPool	pool = VK_NULL_HANDLE;
		VkCommandBuffer	cb = VK_NULL_HANDLE;
		VkFence			fence = VK_NULL_HANDLE;
		VkSemaphore		acquireSem = VK_NULL_HANDLE;
	};
	FrameSlot					frames[FRAMES_IN_FLIGHT];
	int							frameIndex = 0;
	uint32_t					imageIndex = 0;

	// per-frame state
	bool						frameOpen = false;
	bool						skipFrame = false;			// minimized / acquire failed
	bool						framePresent = true;		// SetFramePresent: one-shot, consumed by BeginFrame
	bool						frameWillPresent = true;	// this frame acquires a swapchain image and presents
	bool						insideScenePass = false;
	bool						sceneWritten = false;
	int							fakePassDepth = 0;			// balanced no-op target passes
	int							presentedFrames = 0;		// session diagnostic (shutdown summary)

	// GPU frame timing (r_vkGpuTime) — a VK_QUERY_TYPE_TIMESTAMP pool holding two
	// stamps (begin+end) per frame slot. Each slot's pair is read back at that
	// slot's next BeginFrame, after its fence proves the GPU is done, so the read
	// never stalls. Mirrors the GL3 backend's r_gl3GpuTime.
	VkQueryPool					gpuTimerPool = VK_NULL_HANDLE;
	bool						gpuTimerSupported = false;	// device+queue can timestamp
	bool						gpuTimerBusy[FRAMES_IN_FLIGHT] = {};	// slot holds an unread pair
	bool						gpuTimerActive = false;		// begin stamp written this frame
	double						gpuTimerPeriodNs = 1.0;		// ns per timestamp tick
	uint64_t					gpuTimerMask = ~0ULL;		// valid-bit mask (queue timestampValidBits)
	double						gpuTimeAccumMs = 0.0;		// summed since last print
	int							gpuTimeSamples = 0;
	unsigned int				gpuTimeLastPrint = 0;
	bool						gpuTimerRequested = false;	// benchmark wants the timer even with r_vkGpuTime off
	double						gpuLastFrameMs = 0.0;		// latest completed frame's GPU time
	int							gpuSlotFrame[FRAMES_IN_FLIGHT] = {};	// r_frameTrace: tr.frameCount each slot's stamps belong to
	int							gpuLastSerial = 0;			// bumps per new sample (0 = none yet)
	void						GpuTimerReadback( int slot );
	void						SetGpuTimerRequested( bool on ) override { gpuTimerRequested = on; }
	bool						GetGpuFrameMs( double &ms, int &serial ) override {
		if ( !gpuLastSerial ) {
			return false;
		}
		ms = gpuLastFrameMs;
		serial = gpuLastSerial;
		return true;
	}
	// named scopes (r_vkGpuTime >= 2): begin/end stamp pairs after the per-slot frame pairs in the same pool.
	// Scopes NEST (a coarse stage scope like "world" contains the fine ones like "rtblur.ray"): each Begin
	// allocates its own pair and pushes it on a per-frame stack; End pops and stamps the matching pair, so
	// overlapping timestamp spans are fine. gpuScopeDepthOf records each pair's nesting depth for the indented
	// print. (GPU_SCOPE_MAX_PAIRS/_DEPTH are far above the ~25 scopes / depth ~3 actually used, so the
	// allocate-fails-mid-nest desync is only theoretical — matched to the old code's pragmatism.)
	static const int			GPU_SCOPE_MAX_PAIRS = 256;
	static const int			GPU_SCOPE_MAX_DEPTH = 16;
	const char *				gpuScopeName[FRAMES_IN_FLIGHT][GPU_SCOPE_MAX_PAIRS] = {};
	uint8_t						gpuScopeDepthOf[FRAMES_IN_FLIGHT][GPU_SCOPE_MAX_PAIRS] = {};
	int							gpuScopeStack[FRAMES_IN_FLIGHT][GPU_SCOPE_MAX_DEPTH] = {};	// pair indices of the currently-open scopes
	int							gpuScopeDepth[FRAMES_IN_FLIGHT] = {};		// how many scopes are open right now
	int							gpuScopeCount[FRAMES_IN_FLIGHT] = {};
	bool						gpuScopesActive = false;	// this frame records scopes
	bool						gpuScopesBeginFrame = false;	// BeginFrame's pre-scene AS builds open a scope before frameOpen ("rt.frameas")
	struct GpuScopeAccum { const char *name; double ms; int calls; int depth; };
	std::vector<GpuScopeAccum>	gpuScopeAccum;
	uint32_t					GpuScopeQuery( int slot, int pair ) const { return (uint32_t)( 2 * FRAMES_IN_FLIGHT + ( slot * GPU_SCOPE_MAX_PAIRS + pair ) * 2 ); }
	void						GpuScopeBegin( const char *name ) override;
	void						GpuScopeEnd() override;

	// ================= M2: rings / shaders / pipelines / images =================

	// M2 helpers
	struct RingBuf;					// defined below (member struct, not ::rhi::RingBuf)
	bool			CreateM2Resources();
	void			DestroyM2Resources();
	void			CreatePipelineCache();		// seed the driver pipeline cache from disk
	void			SavePipelineCache();		// write the driver pipeline cache back to disk
	void			EnsureScenePass();
	// Shared per-draw binding (viewport/scissor/bias, pipeline, descriptor sets, vertex+index
	// buffers) for both Draw and DrawIndexedIndirect. Returns false + the caller draws nothing
	// when the frame/pass/pipeline/buffers aren't ready. Does NOT gate on args.indexCount (the
	// indirect path's count lives in the args buffer).
	bool			BindForDraw( const DrawArgs &args, VkCommandBuffer &cbOut );
	void			ApplyDynState( VkCommandBuffer cb, bool effFlipY );	// viewport/scissor/depth-bias (shared by BindForDraw + DrawZfillBatch)
	int				AllocFromRing( RingBuf &ring, const void *data, int size, int align,
	                               int wrapReserve, BufferHandle *buffer );
	VkSampler		BuildSampler( int textureFilter, int textureRepeat, bool hasMips );	// create (no cache)
	VkSampler		GetSampler( int textureFilter, int textureRepeat, bool hasMips );	// cached
	VkSampler		BuildSampler( int textureFilter, int textureRepeat, bool hasMips, float lodBias );
	void			RefreshAnisotropySamplers();	// rebuild TF_DEFAULT samplers when image_anisotropy changes (live)
	VkPipeline		GetPipeline( const PipelineDesc &desc );
	VkBuffer		LookupBuffer( BufferHandle h ) const {
		return ( h >= 1 && h <= (BufferHandle)bufferTable.size() ) ? bufferTable[h - 1] : VK_NULL_HANDLE;
	}

	// per-draw uniform slice ceiling: ArbParams (1536 B) is the largest block;
	// the dynamic-UBO descriptor's fixed range must cover whatever a shader
	// reads past the dynamic offset
	static const int MAX_UNIFORM_SLICE = 2048;
	static const int UBO_RING_SIZE  = 16 << 20;		// per frame slot
	// geometry rings: sized so complex D3 scenes (M7 streams a lot of shadow-volume
	// + multi-pass geometry) fit without the mid-frame doubling in GrowRing. The
	// GL3 4MB/2MB defaults grew to 16MB on busy views; start there so the grow is a
	// rare safety net, not a per-scene warm-up cost.
	static const int VERT_RING_SIZE = 16 << 20;
	static const int IDX_RING_SIZE  = 8 << 20;
	static const int STAGING_RING_SIZE = 2 << 20;	// mid-frame texture updates (cinematics)
	static const int INDIRECT_RING_SIZE = 1 << 20;	// r_vkIndirectTest 1-command-per-draw ring (~52k draws; grows)
	static const int STORAGE_RING_SIZE = 1 << 20;	// AllocStorage: per-frame compute inputs (GPU-skin joint palettes; grows)
	static const int MAX_FRAME_SETS = 4096;			// per-draw texture sets per frame
	// set-1 combined image samplers: units 0-7, shadow cube 8, SSAO 9, occlusion 10,
	// parallax 11, dynamic shadow cube 12, blurred RT shadow mask 13 (r_rtShadowBlur)
	static const int VK_TEX_BINDINGS = 17;	// 0-7 material units, 8-14 named, 15 = tess height, 16 = contact-shadow depth (DUDE)

	struct RingBuf {
		VkBuffer		buffer = VK_NULL_HANDLE;
		VmaAllocation	alloc = NULL;
		byte *			mapped = NULL;
		int				size = 0;
		int				offset = 0;
		BufferHandle	handle = 0;
		VkBufferUsageFlags	usage = 0;	// growth (GrowRing) recreates with the same usage
		int				demand = 0;	// UBO ring: bytes this frame asked for, counting past an overflow (sizes the next grow)
	};
	RingBuf						uboRing[FRAMES_IN_FLIGHT];
	RingBuf						vertRing[FRAMES_IN_FLIGHT];
	RingBuf						idxRing[FRAMES_IN_FLIGHT];
	// M5: transfer-source ring for mid-frame texture updates (cinematic
	// frames); grows like the geometry rings. A 512x512 RGB video frame is
	// 1 MB, so 2 MB covers the common case without growth.
	RingBuf						stagingRing[FRAMES_IN_FLIGHT];
	// r_vkIndirectTest: per-frame ring of VkDrawIndexedIndirectCommand written one-per-draw
	// (host-visible+INDIRECT). A per-frame-in-flight partition (like the geometry rings) so a
	// draw's command survives until its frame's fence, unread by the next frame's writes.
	RingBuf						indirectRing[FRAMES_IN_FLIGHT];
	// DUDE: per-frame compute inputs (AllocStorage) - the GPU skinner's joint palette per animated entity was a
	// CreateBuffer + DestroyBuffer each frame (~330 a second in a Quake 4 fight). Same lifetime rules as the rings above.
	RingBuf						storageRing[FRAMES_IN_FLIGHT];
	int							streamGen = 0;
	int							uboAlign = 256;
	int							storageAlign = 256;		// minStorageBufferOffsetAlignment
	bool						ringOverflowWarned = false;
	// UBO ring growth (it can't grow mid-frame, see AllocFromRing): an overflow raises the target and each slot
	// is re-created at that size the next time its fence has passed (BeginFrameRecycleSlot -> ResizeUboRing)
	int							uboRingTarget = UBO_RING_SIZE;
	static const int			UBO_RING_MAX = 256 << 20;
	// geometry rings grow on mid-frame overflow instead of wrapping (a wrap
	// stomps data in-flight draws still read — M4's "flying triangles"). The
	// old buffer must outlive this slot's frame: destroyed after the slot's
	// next fence wait in BeginFrame.
	struct RetiredRing {
		BufferHandle	handle;
		VkBuffer		buffer;
		VmaAllocation	alloc;
	};
	std::vector<RetiredRing>	retiredRings[FRAMES_IN_FLIGHT];
	bool						GrowRing( RingBuf &ring, int minSize );
	bool						ResizeUboRing( int slot, int newSize );
	int							UboZeroSlice( const RingBuf &ring ) const { return ring.size - MAX_UNIFORM_SLICE; }
	void						DrainRetiredRings( int slot );

	std::vector<VkBuffer>		bufferTable;			// handle = index + 1
	// parallel to bufferTable, kept in lockstep at every push site. A non-NULL
	// alloc marks a *persistent* buffer (CreateBuffer) that this backend owns and
	// must vmaDestroy; ring slots leave these NULL (the RingBuf owns their alloc)
	// so teardown never double-frees. bufferMapped is the persistent buffer's
	// host pointer (host-visible storage) for UpdateBuffer.
	std::vector<VmaAllocation>	bufferAllocs;
	std::vector<byte *>			bufferMapped;
	// parallel to bufferTable: cached GPU device address (BDA), computed once at
	// creation for buffers with SHADER_DEVICE_ADDRESS usage; 0 = not addressable
	// (ring slots, non-BDA usages, or the feature is unsupported). Cached so
	// GetBufferDeviceAddress never calls vkGetBufferDeviceAddress on a buffer that
	// lacks the usage bit (which would be invalid). (Phase 3.2b.)
	std::vector<uint64_t>		bufferAddr;
	std::vector<uint32_t>		freeBufferSlots;		// DestroyBuffer'd slots, reused by CreateBuffer
	// A DestroyBuffer'd persistent buffer can still be referenced by up to
	// FRAMES_IN_FLIGHT in-flight command buffers (a dynamic shadow/interaction
	// rebuilt this frame, or the whole level's geometry freed at map unload).
	// Destroying it immediately makes the GPU read freed memory → blinking shadows
	// / unload-time UAF. So retire it with a TTL and vmaDestroy only after that many
	// BeginFrame fence waits: DestroyBuffer runs at arbitrary points in the frame
	// cycle (often *between* frames, after frameIndex advanced), so a per-slot list
	// can drain too early — a TTL counted down once per BeginFrame is correct
	// regardless of when the free happens. TTL = FRAMES_IN_FLIGHT+1 guarantees every
	// slot's fence has been waited at least once (all referencing frames done).
	struct RetiredBuffer {
		VkBuffer		buffer;
		VmaAllocation	alloc;
		int				ttl;
	};
	std::vector<RetiredBuffer>	retiredBuffers;
	void						DrainRetiredBuffers( bool force );

	struct ImageRec {
		VkImage			image = VK_NULL_HANDLE;
		VmaAllocation	alloc = NULL;
		VkImageView		view = VK_NULL_HANDLE;
		VkSampler		sampler = VK_NULL_HANDLE;		// borrowed from the sampler cache
		bool			live = false;
		// M5 capture/cinematic images transition between transfer-dst and
		// shader-read mid-frame; regular textures stay SHADER_READ_ONLY.
		// UNDEFINED means never written (first transition discards).
		VkImageLayout	layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		bool			isDepth = false;				// capture: scene depth format
		// a color render target (CreateColorTarget) is stored top-down like the
		// scene, unlike the bottom-up M5 captures — so a fullscreen pass sampling it
		// with the shared GL quad needs the negative-height flip cancelled (Draw).
		bool			isColorTarget = false;
		int				width = 0, height = 0;
	};
	std::vector<ImageRec>		imageTable;				// handle = index + 1

	// M5: mid-frame image destruction (capture/cinematic reallocation). The
	// handle's slot is cleared immediately; the Vulkan objects live until this
	// frame slot's next fence wait (same lifetime rule as retiredRings).
	struct RetiredImage {
		VkImage			image;
		VmaAllocation	alloc;
		VkImageView		view;
	};
	std::vector<RetiredImage>	retiredImages[FRAMES_IN_FLIGHT];
	void						DrainRetiredImages( int slot );

	struct ShaderRec {
		idStr			name;
		VkShaderModule	vert = VK_NULL_HANDLE;
		VkShaderModule	frag = VK_NULL_HANDLE;
		// optional tessellation stages (DUDE tessellation, docs/tessellation.md).
		// Loaded when shaders/spv/<name>.tesc.spv + .tese.spv exist; a pipeline
		// built with PipelineDesc::tessellate appends them and switches to a
		// patch-list topology. NULL for every shader without a tess variant.
		VkShaderModule	tesc = VK_NULL_HANDLE;
		VkShaderModule	tese = VK_NULL_HANDLE;
		// compute stage (docs/gpu-offload-plan.md Phase 1). Set by CreateComputeShader;
		// vert/frag stay NULL for a compute rec, and GetComputePipeline reads this.
		VkShaderModule	comp = VK_NULL_HANDLE;
		bool			failed = false;
	};
	std::vector<ShaderRec>		shaderTable;			// handle = index + 1
	idHashIndex					shaderNameHash;			// IHash(name) -> shaderTable index; the frontend asks for its programs by name every pass

	// name -> shaderTable index (-1 = none). Case-insensitive like the names in the table.
	int FindShaderIndex( const char *name ) const {
		for ( int i = shaderNameHash.First( idStr::IHash( name ) ); i >= 0; i = shaderNameHash.Next( i ) ) {
			if ( shaderTable[i].name.Icmp( name ) == 0 ) {
				return i;
			}
		}
		return -1;
	}
	// appends (and indexes) a shader record; returns its handle, 0 for a failed record
	ShaderHandle AddShaderRec( const ShaderRec &rec ) {
		shaderNameHash.Add( idStr::IHash( rec.name ), (int)shaderTable.size() );
		shaderTable.push_back( rec );
		return rec.failed ? 0 : (ShaderHandle)shaderTable.size();
	}

	std::vector<std::pair<unsigned int, VkSampler> >	samplerCache;	// key = filter|repeat|mips
	// Live anisotropy (image_anisotropy): GL sets it per texture object, but VK bakes it into the
	// sampler, so a change needs the TF_DEFAULT samplers rebuilt. Old handles retire here for a
	// fence-safe destroy (same slot-cycle rule as retiredTexSets). appliedAnisotropy is the value
	// the current samplers were built with; -1 = adopt the live value on the first frame (no rebuild).
	std::vector<VkSampler>		retiredSamplers[FRAMES_IN_FLIGHT];
	float						appliedAnisotropy = -1.0f;
	// r_upscaleMipBias (docs/upscale-mip-bias.md): mip-biased twins of the TF_DEFAULT mipped (material)
	// samplers, same key as samplerCache, all built for biasedSamplerLod. They live only in texture
	// sets built while texMipBias != 0 (TexSetKey.biased), never in an ImageRec or a bindless slot, so
	// a bias change retires them + the texture-set cache and nothing else.
	std::vector<std::pair<unsigned int, VkSampler> >	biasedSamplerCache;
	float						biasedSamplerLod = 0.0f;
	float						texMipBias = 0.0f;		// the current view's bias; 0 = plain samplers

	// descriptor model (prelude.vk.glsl): set 0 = per-draw UBO (dynamic
	// offset), set 1 = combined image samplers, units 0-7 + cube at 8
	VkDescriptorSetLayout		setLayoutUbo = VK_NULL_HANDLE;
	VkDescriptorSetLayout		setLayoutTex = VK_NULL_HANDLE;
	VkPipelineLayout			pipeLayout = VK_NULL_HANDLE;
	// RR4 bindless materials (docs/rtx-reflections.md): set 2 = a variable-count array of every
	// resident texture, indexed by ImageHandle-1, sampled by the RT reflection shader at a ray hit.
	// Present only when the device reports the 1.2 descriptor-indexing features (haveDescriptorIndexing).
	bool						haveDescriptorIndexing = false;
	VkDescriptorSetLayout		setLayoutBindless = VK_NULL_HANDLE;
	VkDescriptorPool			bindlessPool = VK_NULL_HANDLE;
	VkDescriptorSet				bindlessSet = VK_NULL_HANDLE;
	uint32_t					bindlessCapacity = 0;
	void						SyncBindlessSlot( ImageHandle h );	// RR4: point slot h-1 at the image's view+sampler (or dummy)

	// VK_NV_device_diagnostic_checkpoints (r_vkCrashLogging): every GPU scope begin/end also stamps a checkpoint
	// marker into the command buffer; after a device loss vkGetQueueCheckpointDataNV returns the LAST markers the
	// GPU reached (top / bottom of pipe), naming the pass that hung. Markers are pointers the driver hands back,
	// so the names live in a fixed ring that outlives the frame.
	bool						haveCheckpoints = false;
	// DLSS (docs/dlss.md): the NVIDIA driver's NGX runtime, opened at run time. Its device extensions are enabled only
	// on an NVIDIA GPU whose driver ships NGX and offers all of them (inert otherwise); NGX itself starts on first use.
	NgxRuntime					ngx;
	int							dlssAvail = -1;				// DlssAvailable: -1 not asked yet on this device, 0 no, 1 yes
	dudeNgx::FeatureHandle *	dlssFeature = NULL;
	uint32_t					dlssRW = 0, dlssRH = 0, dlssDW = 0, dlssDH = 0;
	int							dlssQuality = -1, dlssPreset = -1;	// the live feature's quality value + model
	int							dlssSizeKey[5] = { 0, 0, -1, 0, -1 };	// DlssRenderSize cache: display w, h, r_dlssMode, Custom scale (x1000), size table (0 SR, 1 RR)
	int							dlssSizeW = 0, dlssSizeH = 0;
	VkImage						dlssOut = VK_NULL_HANDLE;		// display-size RGBA16F storage image DLSS writes, copied out like fsr2Out
	VmaAllocation				dlssOutAlloc = NULL;
	VkImageView					dlssOutView = VK_NULL_HANDLE;
	bool						dlssOutWritten = false;		// false until the first copy-out (layout UNDEFINED)
	bool						dlssFirstEval = true;		// force reset on a new feature's first evaluate
	bool						dlssIsRR = false;			// the live feature is Ray Reconstruction (RR2), not Super Resolution
	int							rrAvail = -1;				// RayReconstructionAvailable: -1 not asked yet, 0 no, 1 yes
	PFN_vkCmdSetCheckpointNV			pfnCmdSetCheckpointNV = NULL;
	// NVIDIA Reflex through VK_NV_low_latency2 (r_lowLatency, docs/low-latency.md). The extension, VK_KHR_present_id
	// and the timeline-semaphore + presentId features are enabled whenever the driver has them all (inert alone);
	// only a swapchain created with latencyModeEnable - while r_lowLatency is on - changes anything.
	bool						haveReflex = false;
	bool						swapchainLatency = false;	// the live swapchain was created in low-latency mode
	int							appliedLowLatency = 0;		// r_lowLatency the swapchain / sleep mode was set for
	VkSemaphore					reflexSem = VK_NULL_HANDLE;	// timeline semaphore vkLatencySleepNV signals
	uint64_t					reflexSemValue = 0;
	uint64_t					presentIdNext = 1;			// the present id the next present carries (markers use it)
	uint64_t					reflexSleptFor = 0;			// the present id the last sleep was for (one sleep per present)
	unsigned int				reflexMarked = 0;			// marker bits already sent for presentIdNext
	PFN_vkSetLatencySleepModeNV	pfnSetLatencySleepModeNV = NULL;
	PFN_vkLatencySleepNV		pfnLatencySleepNV = NULL;
	PFN_vkSetLatencyMarkerNV	pfnSetLatencyMarkerNV = NULL;
	PFN_vkGetLatencyTimingsNV	pfnGetLatencyTimingsNV = NULL;
	bool						appliedLowLatencyStats = false;	// r_lowLatencyStats the swapchain was built for
	// r_lowLatencyStats: the driver's per-frame timings, accumulated between prints (docs/low-latency.md)
	uint64_t					statsLastId = 0;			// newest present id already accumulated
	double						statsSum[5] = {};			// input->GPU end, sim, render CPU, queue wait, GPU (us)
	int							statsFrames = 0;
	int							statsPollCount = 0;
	int							statsLastPrintMs = 0;
	int							statsPresents = 0;			// presents since the print window opened (the fps readout)
	int							statsWindowMs = 0;			// when that window opened
	void						LowLatencyStatsPoll();
	// AMD Anti-Lag through VK_AMD_anti_lag (r_lowLatency, docs/low-latency.md): extension + its antiLag feature, enabled
	// whenever the driver has them (inert alone). vkAntiLagUpdateAMD at the frame start (INPUT stage, it sleeps there)
	// and before the present (PRESENT stage), both naming presentIdNext as the frame index.
	bool						haveAntiLag = false;
	bool						antiLagOn = false;			// r_lowLatency was on at the last frame start (mode ON sent)
	uint64_t					antiLagInputFor = 0;		// the frame index the last INPUT stage named
	PFN_vkAntiLagUpdateAMD		pfnAntiLagUpdateAMD = NULL;
	void						AntiLagUpdate( VkAntiLagModeAMD mode, VkAntiLagStageAMD stage, bool withStage );
	void						ApplyReflexSleepMode( bool announce );
	void						ReflexMarker( VkLatencyMarkerNV marker );
	// VK_KHR_pipeline_executable_properties (r_vkPipelineStats, docs/rtx-irradiance-cache.md G0): the driver's
	// per-stage pipeline statistics - register count, spills, binary size - the register-headroom readout the RT
	// gather shader work keys on. Enabled whenever the driver offers it; inert until a pipeline is created while
	// r_vkPipelineStats names it (the capture bit is only set then).
	bool						havePipelineExecProps = false;
	PFN_vkGetPipelineExecutablePropertiesKHR	pfnGetPipelineExecutablePropertiesKHR = NULL;
	PFN_vkGetPipelineExecutableStatisticsKHR	pfnGetPipelineExecutableStatisticsKHR = NULL;
	PFN_vkGetQueueCheckpointDataNV		pfnGetQueueCheckpointDataNV = NULL;
	enum { CKPT_RING = 512, CKPT_NAME = 40, CKPT_STACK = 16 };
	char						ckptRing[CKPT_RING][CKPT_NAME];
	int							ckptRingHead = 0;
	const char *				ckptStack[CKPT_STACK];
	int							ckptDepth = 0;
	void						CheckpointMark( const char *name, bool end );
	void						CheckpointMarkCb( VkCommandBuffer cb, const char *literal );	// marker into a sync cb (literal must be static)
public:
	void						DumpQueueCheckpoints( FILE *f );		// called by the crash-dump writer (file-scope static)
private:
	// compute lane (docs/gpu-offload-plan.md Phase 1): one set of 8 storage-buffer
	// bindings + a 128-byte push-constant range, its own pipeline layout, a pool for
	// per-dispatch sets, and a shader-handle-keyed compute pipeline cache. Kept fully
	// separate from the graphics layouts/pipelines above.
	VkDescriptorSetLayout		setLayoutCompute = VK_NULL_HANDLE;
	VkPipelineLayout			computePipeLayout = VK_NULL_HANDLE;
	VkDescriptorPool			computePool = VK_NULL_HANDLE;
	std::unordered_map<ShaderHandle, VkPipeline>	computePipelineCache;
	std::vector<VkDescriptorSet>	retiredComputeSets[FRAMES_IN_FLIGHT];	// freed behind the frame fence
	VkDescriptorPool			persistentPool = VK_NULL_HANDLE;	// holds the per-slot set-0s
	VkDescriptorSet				uboSet[FRAMES_IN_FLIGHT] = {};
	VkDescriptorPool			framePool[FRAMES_IN_FLIGHT] = {};	// per-draw set-1s, reset per frame
	VkDescriptorPool			texturePool = VK_NULL_HANDLE;	// persistent pool for repeated texture combos
	// Cross-frame texture-set cache, keyed on the referenced ImageHandles. Those
	// handles are recycled (shadow-map eviction frees + reuses imageTable slots,
	// RetireImage the same for captures/cinematics), so a set cached in an earlier
	// frame can end up referencing a VkImageView that was destroyed and its handle
	// reassigned. InvalidateTextureSets() drops the whole cache whenever any handle
	// is retired; the sets themselves are deferred-freed a frame slot later (they
	// may still be bound in in-flight command buffers, same lifetime rule as
	// retiredImages/retiredTargets), so no live command buffer ever loses its set.
	// Identity of a per-draw set-1 binding: the 17 image handles in binding order (units 0-7,
	// shadowCube, ssao, occlusion, parallax, shadowCubeDyn, shadowMask, decalMask, tessHeight,
	// contactDepth). The cache is keyed on this EXACT identity, not a hash of it: a 64-bit hash
	// key silently collided (adjacent-unit handle pairs cancelled in the old mixer), binding one
	// material's textures for another. Equal handles => identical descriptor writes below, so this
	// is a correct cache key and the correct last-bound fast-path key.
	struct TexSetKey {
		ImageHandle h[VK_TEX_BINDINGS] = {};
		uint32_t biased = 0;	// built with the mip-biased material samplers (r_upscaleMipBias)
		bool operator==( const TexSetKey &o ) const { return biased == o.biased && memcmp( h, o.h, sizeof( h ) ) == 0; }
	};
	struct TexSetKeyHash {
		size_t operator()( const TexSetKey &k ) const {
			size_t seed = 0xcbf29ce484222325ull;		// FNV-1a over the 17 handles
			for ( int i = 0; i < VK_TEX_BINDINGS; i++ ) { seed = ( seed ^ k.h[i] ) * 0x100000001b3ull; }
			return ( seed ^ k.biased ) * 0x100000001b3ull;
		}
	};
	std::unordered_map<TexSetKey, VkDescriptorSet, TexSetKeyHash> textureSetCache;
	std::vector<VkDescriptorSet> retiredTexSets[FRAMES_IN_FLIGHT];
	void						InvalidateTextureSets();
	void						InvalidateTextureSetsFor( const ImageHandle *handles, int count );
	bool						framePoolWarned = false;
	ImageHandle					dummyImage = 0;			// 1x1 white for unused sampler slots
	ImageHandle					dummyCube = 0;			// 1x1 white cube (samplerCube slots)
	// DUDE: unit 15 (tess height) must fall back to MID-GREY, not white. The tess-eval
	// shader displaces by (h - 0.5), so a white dummy would push every tessellated
	// surface out by the full strength instead of leaving it PN-smooth.
	ImageHandle					dummyGrey = 0;			// 1x1 mid-grey (signed-height slots)

	// M4: shaders statically use sampler2DShadow / samplerCubeShadow (unit 7/8
	// of interaction.frag) even when the runtime path never samples them, so
	// empty slots need depth-format views with compare-enabled samplers.
	struct ShadowDummy {
		VkImage			image = VK_NULL_HANDLE;
		VmaAllocation	alloc = NULL;
		VkImageView		view = VK_NULL_HANDLE;
		VkSampler		sampler = VK_NULL_HANDLE;	// owned (compare sampler, not in the cache)
	};
	ShadowDummy					dummyShadow2D;
	ShadowDummy					dummyShadowCube;
	bool						CreateShadowDummy( ShadowDummy &d, bool cube );
	void						DestroyShadowDummy( ShadowDummy &d );

	// ================= M7: offscreen render targets =================
	// Depth-only targets for shadow maps: a 2D depth image (projected/spot
	// lights) or a 6-face cube depth image (point lights). Rendered into with
	// BeginTargetPass / BeginCubeFacePass and sampled through the ordinary
	// DrawArgs path — GetRenderTargetImage registers a sampleable ImageRec with
	// a depth-compare sampler (unit 7 = 2D map, unit 8 = cube map), so the
	// descriptor writer needs no shadow-specific code. The color / color+depth
	// (+stencil) variants that SSAO, SSR and the HDR frame target need are not
	// built yet (their Create* methods still return 0).
	struct RenderTarget {
		bool			live = false;
		bool			cube = false;
		int				w = 0, h = 0;
		VkFormat		depthFormat = VK_FORMAT_UNDEFINED;
		VkImage			depthImage = VK_NULL_HANDLE;
		VmaAllocation	depthAlloc = NULL;
		VkImageView		sampleView = VK_NULL_HANDLE;	// 2D depth / cube view (sampled)
		VkImageView		faceView[6] = {};				// per-face single-layer views (rendered into)
		VkRenderPass	pass = VK_NULL_HANDLE;			// depth clear → shader-read
		VkFramebuffer	fb[6] = {};						// [0] = 2D; [0..5] = cube faces
		ImageHandle		sampleImage = 0;				// imageTable handle GetRenderTargetImage returns

		// ---- M7 color targets (HDR scene buffer, later SSAO/SSR) ----
		// A color target carries 1-2 sampleable color attachments (colorImage[]),
		// each registered as a SHADER_READ_ONLY ImageRec (colorSampleImage[]), plus
		// an optional depth(-stencil) attachment. Two usage shapes share the fields:
		//   * frame target (SetFrameTarget): the whole scene renders into it across
		//     several BeginPass/EndPass passes, so it needs clear/load/clearDS pass
		//     variants + everWritten tracking, exactly like the swapchain sceneColor.
		//   * nested target (BeginTargetPass): one begin→draw→EndPass fullscreen pass,
		//     served by colorClearPass alone.
		bool			colorTarget = false;
		int				colorCount = 0;					// 1-3 color attachments (3 = velocity gbuffer, R1/A0)
		VkFormat		colorFormat[4] = {};			// per-attachment format (mixed for the 3-MRT velocity target; [3] = RTGI albedo, docs/rtx-rtgi.md H6c)
		VkImage			colorImage[4] = {};
		VmaAllocation	colorAlloc[4] = {};
		VkImageView		colorView[4] = {};				// level-0 attachment view (framebuffer)
		// SSAO Phase 1 mip chain (colorMipLevels > 1, colorImage[0] only). colorView[0]
		// stays level-0-only for the linearize framebuffer; colorSampleView[0] spans every
		// level so the sampleable ImageRec can textureLod into coarser mips. The chain is
		// built by a per-level max-downsample: colorLevelView[L]/colorLevelFb[L] render
		// into level L, colorLevelInput[L] is a single-level ImageRec feeding level L as
		// the next level's source. 1 = plain single-mip (none of the mip fields used).
		int				colorMipLevels = 1;
		static const int MAX_MIP = 8;
		VkImageView		colorSampleView[4] = {};		// all-levels sample view (= colorView[] when 1 mip)
		VkImageView		colorLevelView[MAX_MIP] = {};	// per-level single-level attachment/sample views (L>=1)
		VkFramebuffer	colorLevelFb[MAX_MIP] = {};		// per-level downsample framebuffers (L>=1)
		ImageHandle		colorLevelInput[MAX_MIP] = {};	// per-level single-level sampleable handles (source binds)
		ImageHandle		colorSampleImage[4] = { 0, 0, 0, 0 };	// handles GetRenderTargetImage / 2 / 3 / 4 return
		bool			hasDepth = false;				// depth or depth-stencil attachment present
		VkImage			dsImage = VK_NULL_HANDLE;
		VmaAllocation	dsAlloc = NULL;
		VkImageView		dsView = VK_NULL_HANDLE;
		VkRenderPass	colorClearPass = VK_NULL_HANDLE;	// clear color(+ds) → shader-read
		VkRenderPass	colorLoadPass = VK_NULL_HANDLE;		// load color(+ds) → shader-read (frame target only)
		VkRenderPass	colorClearDSPass = VK_NULL_HANDLE;	// keep color, clear depth-stencil (world-view begin)
		VkFramebuffer	colorFb = VK_NULL_HANDLE;
		bool			everWritten = false;			// false until this target's first clear pass this session
		uint8_t			passClass = 0;					// pipeline-key discriminator (format signature)
	};
	std::vector<RenderTarget>	targetTable;			// handle = index + 1
	VkSampler					shadowCompareSampler = VK_NULL_HANDLE;	// shared LINEAR + LEQUAL compare
	// one shared depth-only render pass (D32_SFLOAT, clear→shader-read); every
	// depth target's framebuffer and every shadow-map pipeline is built against
	// it (2D + cube faces share the structure, so all are render-pass compatible)
	VkRenderPass				shadowPass = VK_NULL_HANDLE;
	bool						EnsureShadowPass();
	// Shadow-cache eviction/reallocation destroys targets mid-frame (the cube/2D
	// caches, RhiWorld.cpp), so target destruction is deferred to this slot's next
	// fence wait — same lifetime rule as retiredImages/retiredRings.
	std::vector<RenderTarget>	retiredTargets[FRAMES_IN_FLIGHT];
	// RenderTargetHandle generation stamp (ReloadEngine teardown hardening). On a full backend
	// teardown DestroyAllTargets clears targetTable and the slots are reissued from 1, so a handle
	// minted by a PREVIOUS backend lifetime would alias a new, unrelated target and silently defeat
	// the GetRenderTargetImage()==0 lost-context guard the frontend caches rely on -> the shadow-map
	// and render-target caches thrash (recreate every frame) and leak after a mod switch. Encoding
	// rtGen in the handle's high bits makes a stale-generation handle resolve to invalid, so every
	// cache rebuilds cleanly. rtGen stays 0 for the first backend lifetime (handle == slot+1, i.e.
	// unchanged) and bumps on each teardown; it is static so it survives backend-object recreation
	// across a ReloadEngine. Capped to 1..126 after the first bump so it never forms the
	// MERGE_NORMAL_HANDLE (0x7FFF0001) gen field (0x7F).
	static const unsigned int	RT_GEN_SHIFT = 24;
	static const unsigned int	RT_IDX_MASK = ( 1u << RT_GEN_SHIFT ) - 1u;	// 0x00FFFFFF
	static unsigned int			rtGen;
	RenderTargetHandle	EncodeTargetHandle( int slot ) const {
		return (RenderTargetHandle)( ( rtGen << RT_GEN_SHIFT ) | ( (unsigned int)( slot + 1 ) & RT_IDX_MASK ) );
	}
	int					TargetSlotIndex( RenderTargetHandle h ) const {	// 0-based slot, or -1 if stale/invalid
		if ( h == 0 || ( h >> RT_GEN_SHIFT ) != rtGen ) { return -1; }
		unsigned int idx = h & RT_IDX_MASK;
		return ( idx >= 1 && idx <= (unsigned int)targetTable.size() ) ? (int)( idx - 1 ) : -1;
	}
	RenderTarget *				LookupTarget( RenderTargetHandle h ) {
		int idx = TargetSlotIndex( h );
		return ( idx >= 0 && targetTable[idx].live ) ? &targetTable[idx] : NULL;
	}
	int				AllocTargetSlot();			// index of a free targetTable slot (grows the table if needed)
	int			ClampTargetSize( int size, const char *kind, bool cube = false ) const;
	bool		CreateDepthTarget( RenderTarget &t, int w, int h, bool cube );
	// color target: colorCount 1-3 sampleable color attachments (colorFmt, or per-attachment
	// via mrtFormats for the mixed 3-MRT velocity gbuffer), plus a depth-stencil attachment
	// when wantDepthStencil. frameCapable builds the extra load/clearDS pass variants a
	// SetFrameTarget scene buffer needs (HDR).
	bool			CreateColorTarget( RenderTarget &t, int w, int h, VkFormat colorFmt,
	                                   int colorCount, bool wantDepthStencil, bool frameCapable,
	                                   int mipLevels = 1, const VkFormat *mrtFormats = NULL );
	bool			BuildColorPasses( RenderTarget &t, bool frameCapable );
	void			FreeTargetObjects( RenderTarget &t );	// frees VK objects only (not the imageTable slot)
	void			ReleaseTargetSampleSlots( RenderTarget &t );	// frees the imageTable slots a target lent out
	// shared tail of BeginTargetPass / BeginCubeFacePass: retarget viewport + pipeline pass
	void			EnterTargetPass( int w, int h, bool flipY, VkRenderPass pipePass, uint8_t passClass, int colorAtt );
	void			DrainRetiredTargets( int slot );
	void			DestroyAllTargets();
	VkSampler		ShadowCompareSampler();
	// classify a color target's format signature into the pipeline-key pass class,
	// so scene pipelines built for the RGBA8 swapchain path and the RGBA16F HDR
	// path stay distinct cache entries (render-pass-incompatible attachment formats)
	uint8_t			PassClassFor( VkFormat colorFmt, bool hasDepth, int colorCount ) const;

	// SetFrameTarget: 0 = the swapchain sceneColor path (default); otherwise the
	// scene renders into this color target (the HDR RGBA16F scene buffer). BeginPass
	// and the shadow/AA nested passes' EndPass resume route through it.
	RenderTargetHandle			frameTarget = 0;
	// render pass + key-class the next pipeline is built for. Updated whenever the
	// active draw destination changes (scene target, frame target, nested target).
	VkRenderPass				curPipelinePass = VK_NULL_HANDLE;	// canonical pass to build against
	uint8_t						curPassClass = 0;
	int							curColorAtt = 1;	// color attachments of the active pass (0 = depth-only shadow, 2 = MRT)
	bool						lastEffFlipY = true;	// effective Y-flip last applied to the viewport (post passes cancel it)
	// the color/depth images the current frame target resolves to, for the M5
	// _currentRender / _currentDepth captures (sceneColor by default, the HDR
	// buffer while a frame target is set). Layout differs: sceneColor sits in
	// TRANSFER_SRC between passes, a sampled color target in SHADER_READ_ONLY.
	VkImage			FrameColorImage() const;
	VkImageLayout	FrameColorBetweenLayout() const;
	VkImage			FrameDepthImage() const;
	VkImageView		FrameDepthView() const;		// view backing FrameDepthImage (for the merged normal fb)

	// SSAO normal-pass merge (docs/ssao-normal-merge.md): a dedicated normal color image
	// rendered alongside the *scene* depth (FrameDepthImage) in the depth prepass. The
	// framebuffer is rebuilt when the scene depth image changes (HDR toggle / resize).
	// B1 uses depth storeOp DONT_CARE — it shares the depth attachment but the scene pass
	// still clears + reseals it via zfill, so nothing here changes the scene depth.
	VkImage			mergeNormalImage = VK_NULL_HANDLE;
	VmaAllocation	mergeNormalAlloc = NULL;
	VkImageView		mergeNormalView = VK_NULL_HANDLE;
	ImageHandle		mergeNormalSampleImage = 0;
	int				mergeNormalW = 0, mergeNormalH = 0;
	VkRenderPass	mergeNormalPass = VK_NULL_HANDLE;	// {normal clear->shader-read, depth clear->dontcare}
	VkFramebuffer	mergeNormalFb = VK_NULL_HANDLE;
	VkImage			mergeNormalFbDepth = VK_NULL_HANDLE;	// depth image the fb was built against
	RenderTargetHandle mergeNormalTarget = 0;			// wraps mergeNormalImage for GetRenderTargetImage
	// optional 2nd color attachment (SSR roughness/metalness MRT) so the merge serves SSR too
	VkImage			mergeMatImage = VK_NULL_HANDLE;
	VmaAllocation	mergeMatAlloc = NULL;
	VkImageView		mergeMatView = VK_NULL_HANDLE;
	ImageHandle		mergeMatSampleImage = 0;			// GetRenderTargetImage2 of the merged handle
	bool			mergeNormalMrt = false;				// the merged image/pass/fb currently carry the MRT
	// optional 3rd color attachment (RG16F per-object velocity, R1/A2) so the merge also
	// serves motion vectors / FSR2 — this is what lets Ultra/Nightmare fold the standalone
	// normal pass away instead of being forced onto it by velWants
	VkImage			mergeVelImage = VK_NULL_HANDLE;
	VmaAllocation	mergeVelAlloc = NULL;
	VkImageView		mergeVelView = VK_NULL_HANDLE;
	ImageHandle		mergeVelSampleImage = 0;			// GetRenderTargetImage3 of the merged handle
	bool			mergeNormalVel = false;				// the merged image/pass/fb currently carry velocity
	bool			EnsureMergeNormal( int w, int h, bool wantMrt, bool wantVel );
	void			DestroyMergeNormal();
	ImageHandle		RegisterMergeSampleImage( VkImage img, VkImageView view, int w, int h );

	// device features actually enabled (queried before device creation)
	bool						haveAnisotropy = false;
	bool						haveFillModeNonSolid = false;
	// VK_EXT_memory_budget: makes vmaGetHeapBudgets report the OS-level free VRAM (total minus other
	// processes, and usage including non-VMA allocations like the swapchain + FSR2) instead of VMA's
	// 80%-of-heap / VMA-blocks-only fallback. The auto shadow-cache budget (r_shadowMapCacheMB -1,
	// GetDeviceLocalMemory) depends on this being accurate. BeginFrame refreshes it per frame.
	bool						haveMemoryBudget = false;
	// tessellationShader (optional; universal on desktop). Gates the whole DUDE
	// tessellation feature: without it no tess pipeline is ever built and the
	// tess shader modules are skipped. maxTessGenLevel bounds the slider.
	bool						haveTessellation = false;
	bool						haveBC = false;			// DUDE: textureCompressionBC, BC1-BC7 sampled images (the .dds path)
	uint32_t					maxTessGenLevel = 64;
	// GPU-driven indirect draw (docs/gpu-offload-plan.md Phase 3). The 1.4 floor guarantees
	// the vkCmdDrawIndexedIndirect[Count] *commands* exist, but the FEATURES are still explicit
	// opt-in at device creation: drawIndirectCount gates the count-buffer form, multiDrawIndirect
	// gates any drawCount>1. Universal on desktop; enabled when present, gated when not.
	bool						haveDrawIndirectCount = false;
	bool						haveBufferDeviceAddress = false;	// VK_KHR_buffer_device_address (core 1.2); gates BDA usage + the VMA flag
	// FSR2 Native-AA runtime (docs/fsr-temporal-pipeline.md R1/C2). The context and its
	// scratch persist across frames (they hold the temporal history); recreated when the
	// scene-target size changes. fsr2Out is the display-res UAV FSR2 writes, copied back
	// over the scene color each dispatch. fsr2DepthView is a depth-only-aspect view of the
	// scene target's combined depth-stencil image (a sampled view may carry only one
	// aspect), keyed on fsr2DepthSrc so a target realloc rebuilds it.
	bool						haveSeparateDepthStencilLayouts = false;	// core 1.2; FSR2's depth barriers need it

	// R2 ray-query foundation (docs/rtx-shadow-roadmap.md): VK_KHR_acceleration_structure +
	// VK_KHR_ray_query (+ their required VK_KHR_deferred_host_operations). Deliberately NOT the
	// RT-pipeline/SBT extension - shadows trace inline from existing shaders. No fallback
	// in-spec: pre-Turing/pre-RDNA2 hardware lacks the extensions and every RT feature stays
	// off (capability gate, not emulation). Extension entry points are not exported by the
	// loader, so they resolve via vkGetDeviceProcAddr after device creation.
	bool						haveRayQuery = false;
	uint32_t					asScratchAlignment = 256;	// minAccelerationStructureScratchOffsetAlignment
	PFN_vkGetAccelerationStructureBuildSizesKHR		pfnGetAsBuildSizes = NULL;
	PFN_vkCreateAccelerationStructureKHR			pfnCreateAs = NULL;
	PFN_vkDestroyAccelerationStructureKHR			pfnDestroyAs = NULL;
	PFN_vkCmdBuildAccelerationStructuresKHR			pfnCmdBuildAs = NULL;
	PFN_vkGetAccelerationStructureDeviceAddressKHR	pfnGetAsDeviceAddress = NULL;

	// R2 AS plumbing: raw VMA buffers with the AS-specific usage bits BufferHandle doesn't
	// carry (build-input / AS-storage / scratch), host-visible + BDA. Tiny per-AS metadata;
	// device-local staging is a later perf pass, mirroring the static-vertex-buffer history.
	struct RtBuf {
		VkBuffer			buf = VK_NULL_HANDLE;
		VmaAllocation		alloc = NULL;
		VkDeviceAddress		addr = 0;
		void *				map = NULL;			// persistent host mapping (all RtBufs are host-visible)
	};
	struct RtBlas {
		VkAccelerationStructureKHR	as = VK_NULL_HANDLE;	// VK_NULL_HANDLE = freed slot
		RtBuf						buf;
		VkDeviceAddress				addr = 0;				// AS device address (TLAS instances consume this)
		// RR5: the per-geometry descriptors this BLAS was built from (device-buffer-fed BLASes only).
		// UpdateTlas copies them into the geometry table so a reflection ray can fetch st + material at a
		// world hit. Empty for CPU-fed CreateBlas (positions only) -> those instances get a zero defer row.
		std::vector<BlasGeometry>	geoms;
		// R3.5 animated (device-buffer-fed) BLAS: built with ALLOW_UPDATE and refit in place from
		// gpuSkinVB each pose change. updateScratch is the persistent scratch RefitBlas reuses; both
		// stay unset (0/false) for the synchronous CPU-fed CreateBlas path.
		RtBuf						updateScratch;
		bool						updatable = false;
	};
	std::vector<RtBlas>			rtBlases;					// BlasHandle = index + 1
	VkAccelerationStructureKHR	rtTlas = VK_NULL_HANDLE;
	RtBuf						rtTlasBuf;
	VkDeviceAddress				rtTlasAddr = 0;				// synchronous-scene TLAS address (fallback)
	// R3.5 validator (r_rtAnimBlasTest): a throwaway TLAS built independently of the scene above, so a
	// validator can trace test geometry without clobbering the live rtTlas / per-frame slots.
	VkAccelerationStructureKHR	rtTestTlas = VK_NULL_HANDLE;
	RtBuf						rtTestTlasBuf;
	VkDeviceAddress				rtTestTlasAddr = 0;
	// translate RtInstance[] -> VK instances + build one TLAS synchronously into the caller's target
	// objects (shared by BuildTlas + BuildStandaloneTlas; the caller clears the target first)
	unsigned long long	BuildTlasInto( const RtInstance *instances, int count,
	                                   VkAccelerationStructureKHR &tlas, RtBuf &tlasBuf, VkDeviceAddress &tlasAddr );

	// R3.5 S3: per-entity animated BLAS cache. Each visible GPU-skinned monster gets one refit-capable
	// BLAS built from its gpuSkinVB, keyed by a stable entity id + a topology signature. Built/refit on
	// the frame cb in RefreshAnimBlas (after the skin flush), so it captures the current-frame pose.
	struct AnimBlas {
		uint32_t					key = 0;			// entity id (0 = free slot)
		unsigned long long			topoSig = 0;		// model + per-surface counts + gpuSkinVB handles; change => rebuild
		VkAccelerationStructureKHR	as = VK_NULL_HANDLE;
		RtBuf						buf;				// AS storage
		RtBuf						scratch;			// persistent scratch (sized to max(build,update); reused by refits)
		VkDeviceAddress				addr = 0;
		uint32_t					maxPrims = 0;		// triangles the AS was built for (refit must match)
		int							lastSeenFrame = -1;
	};
	std::vector<AnimBlas>		animBlasCache;
	struct AnimCasterStaged {						// a copy of one RHI::AnimCaster (backend-owned)
		uint32_t					key;
		unsigned long long			topoSig;
		float						transform[12];
		uint32_t					mask;
		int							geomFirst, geomCount;	// slice into animStagedGeoms
	};
	std::vector<AnimCasterStaged>	animStaged;			// this frame's staged casters (UpdateAnimCasters)
	std::vector<BlasGeometry>		animStagedGeoms;	// flattened per-caster geometry
	std::vector<VkAccelerationStructureInstanceKHR>	animPendInst;	// S4: this frame's animated TLAS instances (appended in RefreshAnimBlas)
	std::vector<uint32_t>		animPendGeoFirst;	// RR0: parallel to animPendInst — geomFirst into animStagedGeoms
	std::vector<uint32_t>		animPendGeoCount;	// RR0: parallel to animPendInst — geometry (surface) count
	// UpdateTlas per-frame scratch: reused (clear() keeps capacity) so the per-frame TLAS refresh
	// doesn't malloc/free two vectors every frame.
	std::vector<VkAccelerationStructureInstanceKHR>	rtInstScratch;
	std::vector<BlasHandle>		rtInstBlasScratch;	// parallel to rtInstScratch — the BLAS behind each instance (0 = none)
	struct RetiredAs { VkAccelerationStructureKHR as; RtBuf buf; RtBuf scratch; int ttl; };
	std::vector<RetiredAs>		retiredAnimAs;			// fence-safe deferred AS destroys (TTL = FRAMES_IN_FLIGHT)
	// r_rtBlasAsync: CreateBlasFromBuffers builds queued instead of drained + built synchronously. The AS object and its
	// address exist at once (a TLAS instance can name it); the build is recorded at the head of the next command buffer
	// that could read it - BeginFrameRtBuilds (before the per-frame TLAS) or BeginSyncUpload (before any synchronous
	// TLAS build / prime) - so no TLAS is ever built over an unbuilt BLAS. The scratch lives until that build retires.
	struct PendingBlasBuild { BlasHandle blas; RtBuf scratch; };
	std::vector<PendingBlasBuild>	pendingBlasBuilds;
	VkDeviceSize				pendingBlasScratchBytes = 0;
	std::vector<RtBuf>			uploadBlasScratch;		// scratch of builds recorded on uploadCb: freed after its fence wait
	void		RecordPendingBlasBuilds( VkCommandBuffer cb, bool onUploadCb );
	void		DiscardPendingBlasBuilds( BlasHandle only );	// never-recorded builds: free their scratch (0 = all)
	int							animBlasFrameCounter = 0;
	int							animStatBuilds = 0, animStatRefits = 0, animStatRetires = 0;	// cumulative
	AnimBlas *	FindOrAllocAnimBlas( uint32_t key );
	bool		RecordAnimBlasBuild( AnimBlas &e, const BlasGeometry *geoms, int count, VkCommandBuffer cb );
	void		RecordAnimBlasRefit( AnimBlas &e, const BlasGeometry *geoms, int count, VkCommandBuffer cb );
	void		RetireAnimBlas( AnimBlas &e );				// move to retiredAnimAs (fence-safe destroy later)
	void		DrainRetiredAnimAs( bool force );			// destroy retired ASes whose TTL elapsed
	void		RetireFrameAs( VkAccelerationStructureKHR &as, RtBuf &buf, RtBuf &scratch );	// r_rtAsGrowNoDrain: hand to retiredAnimAs, clear
	void			UpdateAnimCasters( const AnimCaster *casters, int count ) override;
	void			RefreshAnimBlas() override;
	void			AnimBlasStats( int &builds, int &refits, int &retires, int &live ) override;
	bool			GetDeviceLocalMemory( uint64_t &usageBytes, uint64_t &budgetBytes ) override;
	// Buffers that landed in SYSTEM RAM although the GPU reads them (2026-11-04): with Resizable BAR off the CPU-visible
	// VRAM window is ~256 MB, and an upload / vertex / index buffer created once it is full silently goes to host memory -
	// read over PCIe. CreateBuffer warns for the first few per usage, then EndFrame sums the rest up once a minute
	// (HostPlacedSummary; per-buffer warnings flooded a 14-minute Quake 4 session's log with 3000 lines); vkMemReport
	// lists them. BU_STORAGE is host memory by design (CPU read-back) and only counted.
	struct HostPlacedBuf { BufferUsage usage; int size; };
	std::unordered_map<uint32_t, HostPlacedBuf> hostPlaced;			// buffer slot -> what landed there
	int				hostPlacedWarnings[16] = {};					// placed in system RAM since start, per usage
	int				bufferCreates[16] = {};							// CreateBuffer calls since start, per usage
	// the summary's window, and vkMemReport's "since the last report" rates
	unsigned int	hostPlacedSummaryMs = 0;
	int				hostPlacedAtSummary[16] = {};
	int				createsAtSummary[16] = {};
	unsigned int	memReportMs = 0;
	int				memReportFrames = 0;
	int				hostPlacedAtMemReport[16] = {};
	int				createsAtMemReport[16] = {};
	void			CpuVisibleVram( uint64_t &usedBytes, uint64_t &sizeBytes, bool &resizableBar );
	void			WarnHostPlaced( BufferUsage usage, int size, void *caller );
	void			HostPlacedSummary();									// EndFrame: at most once a minute
 public:
	void			MemReport();									// vkMemReport
 private:
	void			RtReflStats( int &geoRows, int &geoMonsterRows ) override;
	unsigned long long	GetRtGeoTableAddress() override { return (unsigned long long)rtCurrentGeoAddr; }

	// R3 per-frame TLAS lane (movers): a TLAS slot per frame-in-flight, fully rebuilt each
	// frame from CURRENT instance transforms. UpdateTlas (frontend, between frames) waits the
	// slot's fence (its last use was FRAMES_IN_FLIGHT frames ago), uploads the instances and
	// arms the slot; BeginFrame records the build on the frame cb AHEAD of every draw, then
	// barriers AS-build writes against fragment-shader ray reads. The synchronous rtTlas
	// stays as the liveness anchor + address fallback when no per-frame build is live.
	VkAccelerationStructureKHR	rtFrameTlas[FRAMES_IN_FLIGHT] = {};
	RtBuf						rtFrameTlasBuf[FRAMES_IN_FLIGHT];
	RtBuf						rtFrameInstBuf[FRAMES_IN_FLIGHT];
	RtBuf						rtFrameScratch[FRAMES_IN_FLIGHT];
	uint32_t					rtFrameCapacity[FRAMES_IN_FLIGHT] = {};	// instances each slot is sized for
	uint32_t					rtFrameCount[FRAMES_IN_FLIGHT] = {};	// instances armed for the pending build
	// RT reflections RR0 (docs/rtx-reflections.md): a per-slot geometry table parallel to the instance
	// buffer. One RtGeoDesc row per (instance, geometry); each instance's instanceCustomIndex is its base
	// row. Monster rows carry the surface's gpuSkinVB/index device addresses so the reflection shader can
	// fetch + shade the hit; static/mover rows are zero (vtxAddr 0 = "no attributes, defer to SSR").
	struct RtGeoDesc {			// std430 / GL_EXT_buffer_reference layout (32 B, 8-aligned)
		uint64_t				vtxAddr;
		uint64_t				idxAddr;
		uint32_t				vtxStride;
		uint32_t				flags;			// bit0 = has attributes (monster); bit1 = alpha-tested perforated caster, bits 8-15 = its alpha ref * 255; bits 16-31 = RR16g self-illum glow bindless slot+1 (0 = none)
		uint32_t				baseColor;		// RR3: material average colour, packed RGBA8 (unpackUnorm4x8)
		uint32_t				texIndex;		// RR4: bindless texture slot+1 (0 = none -> shader uses baseColor)
	};
	static const uint32_t		RT_GEO_MONSTER = 1u;
	RtBuf						rtFrameGeoTable[FRAMES_IN_FLIGHT];		// device-addressable RtGeoDesc[]
	uint32_t					rtFrameGeoCap[FRAMES_IN_FLIGHT] = {};	// rows each slot is sized for
	uint32_t					rtFrameGeoRows[FRAMES_IN_FLIGHT] = {};	// rows filled this frame (running)
	int							rtReflStatRows = 0, rtReflStatMonsterRows = 0;	// RR0 debug readout (last frame)
	VkDeviceAddress				rtFrameAddr[FRAMES_IN_FLIGHT] = {};
	bool						rtFrameBuilt[FRAMES_IN_FLIGHT] = {};	// slot holds a completed build (safe to traverse)
	int							rtPendingSlot = -1;						// slot awaiting its BeginFrame build
	// R3.5 S4: when animated casters are staged, UpdateTlas defers this slot's TLAS build to
	// RefreshAnimBlas (after the skin flush), which appends one model-space instance per monster and
	// records the build on the frame cb — capturing the current-frame pose. -1 when not deferred.
	int							rtAnimTlasDeferredSlot = -1;
	VkDeviceAddress				rtCurrentAddr = 0;						// per-frame TLAS address (0 = use rtTlasAddr)
	VkDeviceAddress				rtCurrentGeoAddr = 0;					// RR2: geo table for the slot rtCurrentAddr names (0 = none)
	void	RecordFrameTlasBuild( VkCommandBuffer cb, int slot );		// build + AS-write -> frag-read barrier
	bool	EnsureFrameGeoTable( int slot, uint32_t rows );				// RR0: (re)create the per-slot RtGeoDesc table
	void	DestroyRtFrameSlots();

	// R3 animated casters (monsters): one combined WORLD-space triangle-soup BLAS per frame
	// slot, rebuilt each frame the frontend supplies geometry. The slot's dyn-BLAS build is
	// recorded on the frame cb AHEAD of the TLAS build (dyn-BLAS-write -> TLAS-read barrier),
	// and UpdateTlas appends one identity instance for it. Fresh slots prime synchronously so
	// a fresh TLAS prime that references the dyn-BLAS finds it built.
	VkAccelerationStructureKHR	rtFrameDynBlas[FRAMES_IN_FLIGHT] = {};
	RtBuf						rtFrameDynBlasBuf[FRAMES_IN_FLIGHT];
	RtBuf						rtFrameDynVb[FRAMES_IN_FLIGHT];
	RtBuf						rtFrameDynIb[FRAMES_IN_FLIGHT];
	RtBuf						rtFrameDynScratch[FRAMES_IN_FLIGHT];
	uint32_t					rtFrameDynVertCap[FRAMES_IN_FLIGHT] = {};	// verts each slot's dyn-BLAS is sized for
	uint32_t					rtFrameDynTriCap[FRAMES_IN_FLIGHT] = {};	// triangles ditto
	uint32_t					rtFrameDynVerts[FRAMES_IN_FLIGHT] = {};		// verts armed for the pending build (maxVertex)
	uint32_t					rtFrameDynTris[FRAMES_IN_FLIGHT] = {};		// triangles armed for the pending build
	VkDeviceAddress				rtFrameDynAddr[FRAMES_IN_FLIGHT] = {};
	bool						rtFrameDynBuilt[FRAMES_IN_FLIGHT] = {};
	int							rtDynArmedSlot = -1;						// slot whose dyn-BLAS UpdateTlas must append (one-shot)
	int							rtDynPendingSlot = -1;						// slot whose dyn-BLAS BeginFrame must rebuild (steady state)
	void	RecordFrameDynBlasBuild( VkCommandBuffer cb, int slot );		// rebuild + AS-write -> AS-read barrier
	// deviceLocal = true for GPU-only buffers (AS storage + build scratch): places them in device-local
	// VRAM, unmapped, so ray traversal / AS builds read BVH nodes from VRAM instead of across PCIe.
	// Those callers always pass data == NULL (the host never seeds them). The default (false) keeps the
	// buffer host-visible + mapped for the build-input / instance / geometry-table buffers the host writes.
	bool	CreateRtBuffer( VkBufferUsageFlags usage, VkDeviceSize size, const void *data, RtBuf &rb, bool deviceLocal = false );
	void	DestroyRtBuffer( RtBuf &rb );
	// size + create + build one AS on the upload cb, synchronously (scratch is transient)
	bool	BuildAsSync( VkAccelerationStructureTypeKHR type, const VkAccelerationStructureGeometryKHR &geom,
	                     uint32_t primCount, RtBuf &asBuf, VkAccelerationStructureKHR &as );
	// NRD denoiser state (H2b, docs/rtx-nrd.md). One pipeline/texture per InstanceDesc
	// entry; everything sized/rebuilt by NrdCreate and torn down by NrdDestroy.
	struct NrdTexture {
		VkImage			image = VK_NULL_HANDLE;
		VmaAllocation	alloc = VK_NULL_HANDLE;
		VkImageView		view = VK_NULL_HANDLE;
		VkFormat		format = VK_FORMAT_UNDEFINED;
		uint16_t		w = 0, h = 0;
	};
	struct NrdPipe {
		VkDescriptorSetLayout	setLayout = VK_NULL_HANDLE;		// resources set (SRV/UAV space)
		VkPipelineLayout		layout = VK_NULL_HANDLE;
		VkPipeline				pipeline = VK_NULL_HANDLE;
		bool					hasConstantData = false;
	};
	nrd::Instance *				nrdInstance = NULL;
	VkDescriptorSetLayout		nrdCbSetLayout = VK_NULL_HANDLE;	// shared CB+samplers set (its own space)
	std::vector<NrdPipe>		nrdPipes;
	std::vector<NrdTexture>		nrdPermTex;			// survives across frames (history)
	std::vector<NrdTexture>		nrdTransTex;		// scratch within one frame
	VkSampler					nrdSamplers[8] = {};
	uint32_t					nrdSamplerCount = 0;
	// per-frame-slot descriptor pools + CB ring slices: a recorded frame's sets/constants
	// must survive until that slot's fence has been waited (the self-test's submit-and-wait
	// hid this; per-frame use with FRAMES_IN_FLIGHT would otherwise reset live sets)
	VkDescriptorPool			nrdDescPools[FRAMES_IN_FLIGHT] = {};
	VkBuffer					nrdCb = VK_NULL_HANDLE;			// per-dispatch constant ring
	VmaAllocation				nrdCbAlloc = VK_NULL_HANDLE;
	void *						nrdCbMapped = NULL;
	uint32_t					nrdCbStride = 0;	// constantBufferMaxDataSize, UBO-aligned
	uint32_t					nrdCbSets = 0;		// ring capacity per frame slot (= setsMaxNum * NRD_FRAME_PASSES)
	// NRD can record more than once onto the same frame cb/slot — a portal-sky map issues two
	// full-window views (D3XP/LM), each denoising. The slot's pool is reset and its CB ring cursor
	// restarted only ONCE per frame (keyed on streamGen), not per call, so the second call never frees
	// the first's still-recorded sets or overwrites its constants. nrdCbSets is sized for all passes.
	static const int			NRD_FRAME_PASSES = 4;	// denoise CALLS per frame slot: portal-sky + main view, each DI + its separate bounce (r_rtReStirDIGiSeparate)
	int							nrdSlotGen[FRAMES_IN_FLIGHT] = { -1, -1 };	// streamGen this slot's pool was last reset at
	uint32_t					nrdSlotCursor[FRAMES_IN_FLIGHT] = {};		// running CB/descriptor cursor within the frame
	int							nrdW = 0, nrdH = 0;
	bool						nrdSigma = false;		// R0: SIGMA_SHADOW is in the instance only when r_nrdSigma was set at create time
	bool						nrdRelax = false;		// R2: RELAX_DIFFUSE(_SH) are in the instance; R6: created whenever r_rtReStirDI was on at create time (DI is ReLAX-only)
	bool						nrdGiSep = false;		// the separate-bounce RELAX_DIFFUSE_SH (NRD_ID_RELAX_GI_SH) is in the instance (r_rtReStirDIGiSeparate at create time)
	bool						nrdPoolsReady = false;	// pool images transitioned to GENERAL
	// per-denoiser history-primed flag, indexed by NRD_ID_* (REBLUR_AO 0 / SIGMA 1 / REBLUR_GI 2). A
	// denoiser's temporal history lives in the shared permanent pool, which NrdCreate allocates but
	// never clears; until a denoiser has run once with CLEAR_AND_RESTART its history is garbage, so
	// running CONTINUE over it ghosts. Cleared on (re)create, set once the denoiser records -- so
	// switching RTAO<->RTGI at an unchanged NRD size still clears the newly-selected denoiser's history.
	bool						nrdPrimed[7] = {};		// sized for every NRD_ID_* (0..6)
	// NrdRecordDispatches per-dispatch scratch: reused (clear() keeps capacity) so each dispatch's
	// descriptor writes don't malloc/free two vectors.
	std::vector<VkWriteDescriptorSet>		nrdWriteScratch;
	std::vector<VkDescriptorImageInfo>		nrdImageInfoScratch;
	// user (non-pool) resources for NrdRecordDispatches, indexed by nrd::ResourceType —
	// the caller points these at its IN_*/OUT_* images (GENERAL layout) before recording
	VkImageView					nrdUserViews[(uint32_t)nrd::ResourceType::MAX_NUM] = {};

	// REBLUR_DIFFUSE (RTGI) writes IN_MV in its temporal-stabilization pass, so NRD needs a
	// WRITABLE motion-vector image. The game's velocity buffer is read-only here and FSR2
	// samples it later in the frame, so we can't let NRD clobber it: give NRD a storage
	// scratch, copy velocity into it each denoise, and let NRD read + overwrite the copy.
	// RG16F to match the velocity attachment; sized to the velocity (guide) resolution.
	VkImage						nrdMvScratch = VK_NULL_HANDLE;
	VmaAllocation				nrdMvScratchAlloc = NULL;
	VkImageView					nrdMvScratchView = VK_NULL_HANDLE;
	int							nrdMvScratchW = 0, nrdMvScratchH = 0;
	bool						NrdEnsureMvScratch( int w, int h );

	// H4 RTAO (docs/rtx-rtao.md): denoised-occlusion output — an R16F STORAGE image NRD's
	// last dispatch writes; lives in GENERAL for its whole life and is sampled by the
	// resolve/debug passes via rtaoOut.sample. Recreated on resize.
	virtual bool		RtaoDenoise( const rhi::RtaoDenoiseArgs &args );
	// DUDE: a backend-owned STORAGE image a denoiser writes and the passes sample: image + view + its slot in the merge
	// sample table. StorageImageCreate / StorageImageDrain / StorageImageDestroy are its one lifecycle (structural pass).
	struct storageImage_t {
		VkImage			image = VK_NULL_HANDLE;
		VmaAllocation	alloc = NULL;
		VkImageView		view = VK_NULL_HANDLE;
		ImageHandle		sample = 0;
	};
	bool				StorageImageCreate( storageImage_t &si, VkFormat format, int w, int h, const char *tag );
	void				StorageImageDrain();
	void				StorageImageDestroy( storageImage_t &si );
	virtual ImageHandle	GetRtaoOutputImage() { return rtaoOut.sample; }
	bool				RtaoEnsureOutput( int w, int h );
	void				RtaoDestroyOutput();
	storageImage_t		rtaoOut;
	int					rtaoOutW = 0, rtaoOutH = 0;
	bool				rtaoOutReady = false;	// transitioned UNDEFINED->GENERAL
	// H6b RT GI (docs/rtx-rtgi.md): denoised GI radiance — RGBA16F STORAGE (radiance .rgb, occlusion .w)
	// that REBLUR_DIFFUSE writes via the RtaoDenoise giMode path; same lifecycle as the RTAO output.
	virtual ImageHandle	GetRtgiOutputImage() { return rtgiOut.sample; }
	virtual ImageHandle	GetRtgiOutputSh1Image() { return rtgiOutSh1.sample; }
	// R0 (docs/rtx-restir-di.md Plan R0): NRD OUT_VALIDATION, an RGBA8 overlay NRD renders when CommonSettings::enableValidation
	// is set (accumulated frames, history resets, antilag firing per pixel). Sized to the denoise that asked for it; shared
	// by every consumer (one asks per frame). Same mid-frame destroy contract as the RTGI output.
	virtual ImageHandle	GetNrdValidationImage() { return nrdValid.sample; }
	bool				NrdEnsureValidation( int w, int h );
	void				NrdDestroyValidation();
	storageImage_t		nrdValid;
	int					nrdValidW = 0, nrdValidH = 0;
	bool				nrdValidReady = false;
	storageImage_t		rtgiOutSh1;			// SH mode: OUT_DIFF_SH1 (same size / lifecycle as rtgiOut)
	// r_rtReStirDIGiSeparate (docs/rtx-restir-di.md "Separate GI denoise"): the DI gather's bounce, denoised by its own RELAX_DIFFUSE_SH
	// (NRD_ID_RELAX_GI_SH, RtaoDenoiseArgs::channel 1) into its own SH0 / SH1 pair - created on the first such denoise, freed with rtgiOut
	virtual ImageHandle	GetRtgiBounceImage() { return rtgiBncOut.sample; }
	virtual ImageHandle	GetRtgiBounceSh1Image() { return rtgiBncOutSh1.sample; }
	storageImage_t		rtgiBncOut, rtgiBncOutSh1;
	int					rtgiBncOutW = 0, rtgiBncOutH = 0;
	bool				rtgiBncOutReady = false;
	bool				RtgiEnsureBounceOutput( int w, int h );
	void				RtgiDestroyBounceOutput();
	bool				RtgiEnsureOutput( int w, int h );
	void				RtgiDestroyOutput();
	storageImage_t		rtgiOut;
	int					rtgiOutW = 0, rtgiOutH = 0;
	bool				rtgiOutReady = false;
	bool						haveComputeDerivatives = false;	// VK_KHR_compute_shader_derivatives (quads)

	FfxFsr2Context *			fsr2Ctx = NULL;
	void *						fsr2Scratch = NULL;
	int							fsr2W = 0, fsr2H = 0;			// the context's RENDER size (the scene target)
	int							fsr2DispW = 0, fsr2DispH = 0;	// its DISPLAY size (the output image); == render at Native-AA
	// The FSR render size the last frame committed to. BeginFrame drains the GPU and tears the
	// FSR2 context down at the frame boundary when this changes (an r_renderScale switch), so the
	// transition frame's many render-target resizes never race in-flight work. 0 = first frame.
	int							fsrAppliedW = 0, fsrAppliedH = 0;
	// Belt-and-suspenders: a signature of the resource-reconfiguring graphics cvars (feature toggles,
	// resolution scales, shadow sizes). BeginFrame drains the GPU once whenever it changes, so a preset
	// flip or a single toggle never reconfigures targets / the RT scene / NRD / FSR2 while the previous
	// frame is still in flight (the "VK device dead" on a settings change). Continuous uniform sliders are
	// deliberately NOT in the signature, so dragging them never hitches.
	uint64_t					gfxCfgSig = 0;
	bool						gfxCfgSigValid = false;
	uint64_t					ComputeGfxCfgSignature() const;
	VkImage						fsr2Out = VK_NULL_HANDLE;
	VmaAllocation				fsr2OutAlloc = NULL;
	VkImageView					fsr2OutView = VK_NULL_HANDLE;
	bool						fsr2OutWritten = false;		// false until first dispatch (layout UNDEFINED)
	VkImage						fsr2DepthSrc = VK_NULL_HANDLE;
	VkImageView					fsr2DepthView = VK_NULL_HANDLE;
	bool						fsr2WarnedNoFeature = false;
	bool						fsr2FirstDispatch = true;	// force reset on the first dispatch of a context
	// R1/D auto-reactive: opaque-only scene snapshot (Fsr2CaptureOpaque, straight copy at
	// the translucent split) + the R8 reactive mask FSR2 generates from opaque-vs-final.
	// fsr2OpaqueValid is per-frame (cleared in BeginFrame): the mask is only meaningful
	// when the snapshot came from THIS frame's opaque scene.
	VkImage						fsr2Opaque = VK_NULL_HANDLE;
	VmaAllocation				fsr2OpaqueAlloc = NULL;
	VkImageView					fsr2OpaqueView = VK_NULL_HANDLE;
	int							fsr2OpaqueW = 0, fsr2OpaqueH = 0;
	bool						fsr2OpaqueWritten = false;	// layout: false = UNDEFINED, true = SHADER_READ_ONLY
	bool						fsr2OpaqueValid = false;	// captured this frame (cleared each BeginFrame)
	VkImage						fsr2Reactive = VK_NULL_HANDLE;
	VmaAllocation				fsr2ReactiveAlloc = NULL;
	VkImageView					fsr2ReactiveView = VK_NULL_HANDLE;
	bool						fsr2ReactiveWritten = false;	// false = UNDEFINED, true = SHADER_READ_ONLY (post-dispatch)
	// r_vkBdaZfill (Phase 3.2b): cached handles for the depth-prepass BDA consume.
	// Loaded on the cvar's first enable; the flat zfill draw is identified by
	// currentDesc.shader == zfillShaderHandle. zfillBdaShaderHandle 0 = variant absent.
	ShaderHandle				zfillShaderHandle = 0;
	ShaderHandle				zfillBdaShaderHandle = 0;	// per-draw BDA vertex fetch (mode 1)
	ShaderHandle				zfillBatchShaderHandle = 0;	// batched indirect, verts+indices via BDA (mode 2)
	// r_vkBdaZfill firing counters (confirmation the consume path is active, not
	// silently falling back — a pixel-identical A/B looks the same either way).
	int							bdaZfillDraws = 0;		// zfill draws routed via device address last frame
	int							bdaZfillFallback = 0;	// candidate zfill draws that fell back (buffer not addressable)
	int							bdaZfillBatched = 0;	// surfaces folded into batched indirect draws last frame
	int							bdaZfillBatchDraws = 0;	// number of indirect draws (one per distinct scissor group)
	unsigned int				bdaZfillLastPrint = 0;
	// mode-2 batch: per-frame double-buffered SSBO of ObjRec + the VkDrawIndirectCommand[]. Both
	// BU_STORAGE (addressable + INDIRECT usage); grown on demand and updated each frame (host-visible).
	BufferHandle				batchObjBuf[FRAMES_IN_FLIGHT] = { 0 };
	BufferHandle				batchCmdBuf[FRAMES_IN_FLIGHT] = { 0 };
	int							batchCapacity[FRAMES_IN_FLIGHT] = { 0 };	// objects each buffer pair holds
	bool						haveMultiDrawIndirect = false;
	bool						haveDrawIndirectFirstInstance = false;	// non-zero firstInstance in indirect cmds (Phase 3.2b batch)
	bool						indirectFeatureWarned = false;

	std::unordered_map<unsigned long long, VkPipeline>	pipelineCache;
	// disk-persisted DRIVER pipeline cache (distinct from the map above, which is our
	// CPU permutation->VkPipeline table): seeded from a blob at Init, fed to every
	// vkCreateGraphicsPipelines, written back at Shutdown so first-use compile cost is
	// paid once across runs, not every session.
	VkPipelineCache				diskPipelineCache = VK_NULL_HANDLE;
	PipelineDesc				currentDesc;
	VkPipeline					boundPipeline = VK_NULL_HANDLE;
	TexSetKey					boundTexKey;		// identity of the set currently bound at set 1 (all-zero = none/dummy)
	VkDescriptorSet				boundTexSet = VK_NULL_HANDLE;
	VkBuffer					boundIb = VK_NULL_HANDLE;	// DUDE: last-bound index buffer; the sole vkCmdBindIndexBuffer site skips a repeat
	bool						bindlessBoundThisCb = false;	// RR4: set 2 (bindless array) bound once per frame cb
	bool						dynStateDirty = true;	// (re)emit viewport+scissor before next draw
	float						depthRangeMin = 0.0f;	// SetDepthRange window (weapon/model depth hacks)
	float						depthRangeMax = 1.0f;
	float						polyOfsFactor = 0.0f;	// SetPolygonOffset (shadow volumes); dynamic depth bias
	float						polyOfsUnits = 0.0f;
	int							vpRect[4] = { 0, 0, 0, 0 };	// GL-convention viewport (origin bottom-left)
	int							scRect[4] = { 0, 0, 0, 0 };
	// M7: while rendering into an offscreen target (shadow map) the viewport is
	// NOT Y-flipped (unlike the scene pass) and uses the target's height, so the
	// projective shadow write/read stays self-consistent — matching GL exactly.
	bool						insideTargetPass = false;
	// The merged normal prepass (BeginNormalPrepass) is a target pass that seals the *scene*
	// depth, so unlike every other target it must honour SetDepthRange: the interactions
	// depth-EQUAL against it WITH the weapon/model depth hack applied, exactly as zfill does.
	bool						targetHonorsDepthRange = false;
	int							curRenderH = 0;			// viewport/scissor height of the active pass
	bool						curFlipY = true;		// scene = flipped; offscreen target = not
	int							nextPassArea[4] = { 0, 0, 0, 0 };	// SetNextTargetPassArea (GL rect); w <= 0 = none pending
	bool						nextPassLoad = false;				// SetNextTargetPassLoad: next BeginTargetPass keeps the target's content
	bool						nextTargetHonorsDepthRange = false;	// SetNextTargetHonorsDepthRange: the NEXT BeginTargetPass
																	// keeps the weapon/model depth-range hack (scene-depth-sealing
																	// prepasses), instead of the shadow-map default of full [0,1]
	int							savedVpRect[4] = { 0, 0, 0, 0 };	// restored by the target's EndPass
	int							savedScRect[4] = { 0, 0, 0, 0 };

	// synchronous upload plumbing (image staging at load time)
	VkCommandPool				uploadPool = VK_NULL_HANDLE;
	VkCommandBuffer				uploadCb = VK_NULL_HANDLE;
	VkFence						uploadFence = VK_NULL_HANDLE;
	// r_vkTextureUploadAsync: per-slot "pre-frame" upload cbs. A mid-game texture upload records here instead of a sync
	// submit + wait; the cb is submitted right before its slot's frame cb (EndFrame), or earlier ahead of any synchronous
	// submit (BeginSyncUpload) / an idle-path image free (DestroyImage). Queue order + the upload's own barriers put it
	// before every draw that samples the texture; the slot's frame fence covers it (staging freed at that slot's BeginFrame).
	VkCommandPool				preUploadPool[FRAMES_IN_FLIGHT] = {};
	VkCommandBuffer				preUploadCb[FRAMES_IN_FLIGHT] = {};
	bool						preUploadOpen = false;
	int							preUploadSlot = -1;
	int							preUploadBlockedSlot = -1;		// submitted early this frame: its pool can't be reset until the next frame submit
	std::vector<std::pair<VkBuffer, VmaAllocation>>	preUploadPending;					// staging of the open pre-upload cb
	std::vector<std::pair<VkBuffer, VmaAllocation>>	preUploadStaging[FRAMES_IN_FLIGHT];	// submitted: freed after the slot's fence
	uint32_t					frameSubmitSerial = 0;			// frame cbs submitted
	std::vector<std::pair<uint32_t, uint32_t>>	recentImageFrees;	// (image slot, frameSubmitSerial at DestroyImage): not reused async until aged
	VkCommandBuffer				OpenPreUpload();
	enum preUploadSubmit_t { PRE_UPLOAD_BEFORE_FRAME, PRE_UPLOAD_EARLY, PRE_UPLOAD_WAIT_IDLE };
	void						SubmitPreUpload( preUploadSubmit_t mode );
	void						DrainPreUploadStaging( int slot );
	// DUDE: batched texture uploads (BeginTextureUploadBatch / EndTextureUploadBatch): the
	// level load and the live reload hand over a chunk of worker-built pyramids at a time, and
	// one command buffer + one submit + one fence wait per chunk replaces one of each per image
	VkCommandBuffer				batchCb = VK_NULL_HANDLE;
	VkFence						batchFence = VK_NULL_HANDLE;
	bool						batchOpen = false;
	int							batchImages = 0;
	VkDeviceSize				batchStagingBytes = 0;
	std::vector< std::pair<VkBuffer, VmaAllocation> >	batchStaging;
	static const VkDeviceSize	BATCH_STAGING_LIMIT = 256u << 20;		// staging in flight before a mid-chunk flush
	void						SubmitTextureUploadBatch( void );
	// DUDE: the synchronous upload-cb bracket every load-time / validation path shares (structural
	// pass): reset + begin + checkpoint, then end + submit on uploadFence + guarded wait
	void						BeginSyncUpload( const char *checkpoint );
	bool						EndSyncUpload( const char *waitName );
	// DUDE: a freshly created colour image starts in a defined state: cleared to zero and in
	// SHADER_READ_ONLY (one sync submit at creation; see the definition)
	void						InitColorImage( VkImage *images, int count, uint32_t mipLevels, const char *tag );
	// DUDE: true after a vkDeviceWaitIdle with nothing submitted since, so DestroyImage between
	// frames waits once for a run of destroys (a reload purges thousands of images in a row)
	bool						deviceIdle = false;
	VkResult					QueueSubmit( uint32_t count, const VkSubmitInfo *si, VkFence fence ) { deviceIdle = false; return vkQueueSubmit( gfxQueue, count, si, fence ); }

public:
	// ================= M6: ImGui on Vulkan (VulkanImGui.h glue) =================
	// Renders into the swapchain image between the scene blit and present, so
	// ImGui stays out of screenshots (they read the scene image), like GL.
	bool						ImGuiInit();
	void						ImGuiShutdown();
	bool						ImGuiUp() const { return imguiUp; }
	void						ImGuiSetDrawData( void *dd ) { imguiDrawData = dd; }
	void						DrawDebugHud();			// r_vkDebugHud overlay (telemetry / VRAM / errors)
private:
	bool						CreateImGuiTargets();	// pass + per-swap-image views/framebuffers
	void						DestroyImGuiTargets();
	VkRenderPass				imguiPass = VK_NULL_HANDLE;
	VkFormat					imguiPassFormat = VK_FORMAT_UNDEFINED;
	std::vector<VkImageView>	imguiViews;
	std::vector<VkFramebuffer>	imguiFbs;
	bool						imguiUp = false;
	void *						imguiDrawData = NULL;	// ImDrawData* for this frame
	// ---- structural pass: the stage helpers of the big functions ----
	// CreateDeviceAndVma
	void						ProbeDeviceExtensions( devExtProbe_t &p );
	void						QueryDeviceFeatures( const devExtProbe_t &p, devFeatureQuery_t &q ) const;
	void						EnableDeviceFeatures( const devExtProbe_t &p, const devFeatureQuery_t &q, devFeatureEnable_t &e, const char **devExts, uint32_t &devExtCount );
	void						ResolveDeviceEntryPoints();
	bool						CreateVma();
	// BeginFrame
	void						BeginFrameIdleRebuild();
	void						BeginFrameSelfTests();
	bool						BeginFrameAcquire( FrameSlot &f );
	void						BeginFrameGpuTimer( FrameSlot &f );
	void						BeginFrameRecycleSlot();
	void						BeginFrameRtBuilds( FrameSlot &f );
	// CreateM2Resources
	void						CreateGpuTimerPool();
	bool						CreateRings();
	bool						CreateGraphicsLayouts();
	bool						CreateComputeLayout();
	bool						CreateDescriptorPools();
	bool						CreateUploadPlumbing();
	bool						CreateDummyImages();
	// NrdCreate
	bool						NrdCreateInstance( bool wantSigma, bool wantRelax, bool wantGiSep );
	bool						NrdCreateSamplers( const nrd::LibraryDesc &lib, const nrd::InstanceDesc &inst );
	bool						NrdCreatePipelines( const nrd::LibraryDesc &lib, const nrd::InstanceDesc &inst, uint32_t cbSpace, uint32_t resSpace );
	bool						NrdCreateTexturePools( const nrd::InstanceDesc &inst, int w, int h );
	bool						NrdCreateConstantRing( const nrd::InstanceDesc &inst );
	bool						NrdCreateDescriptorPools( const nrd::InstanceDesc &inst );
	// RtaoDenoise: the resolved inputs its stage helpers share
	struct rtaoDenoiseCtx_t {
		RenderTarget *ray, *vz, *norm;
		ImageRec *vel, *conf, *mix;
		int vzAtt, nmAtt;
		bool haveConf, haveMix, shMode, relax, validation, mvScratch;
		VkImage outImg;
		VkImageView outView;
		VkImage outSh1Img;			// SH mode's OUT_DIFF_SH1 (rtgiOutSh1, or the separate bounce's rtgiBncOutSh1)
		VkImageView outSh1View;
		bool *outReady;
		nrd::Identifier denId;
	};
	bool						RtaoDenoiseCommonSettings( const rhi::RtaoDenoiseArgs &a, rtaoDenoiseCtx_t &c );
	bool						RtaoDenoiseRelaxSettings( const rhi::RtaoDenoiseArgs &a, const rtaoDenoiseCtx_t &c );
	bool						RtaoDenoiseReblurSettings( const rhi::RtaoDenoiseArgs &a, const rtaoDenoiseCtx_t &c );
	void						RtaoDenoiseBindViews( const rhi::RtaoDenoiseArgs &a, const rtaoDenoiseCtx_t &c );
	void						RtaoDenoiseStageVelocity( VkCommandBuffer cb, const rtaoDenoiseCtx_t &c );
	void						RtaoDenoisePreBarriers( VkCommandBuffer cb, const rhi::RtaoDenoiseArgs &a, const rtaoDenoiseCtx_t &c );
	void						RtaoDenoisePostBarriers( VkCommandBuffer cb, const rhi::RtaoDenoiseArgs &a, const rtaoDenoiseCtx_t &c );
	// RunFsr2: the resolved inputs of one dispatch
	struct fsr2Inputs_t {
		RenderTarget *scene, *out;
		VkImage velImage;
		VkImageView velView;
		uint32_t dw, dh;
	};
	bool						UpscaleResolveInputs( const TemporalUpscaleArgs &args, fsr2Inputs_t &in );	// FSR2 + DLSS
	bool						Fsr2ResolveInputs( const TemporalUpscaleArgs &args, fsr2Inputs_t &in );
	bool						Fsr2EnsureDepthView( const RenderTarget *scene );
	void						UpscalePreBarriers( VkCommandBuffer cb, const RenderTarget *scene, VkImage outImage, bool outWritten, VkImageMemoryBarrier pre[2] );
	void						Fsr2GenerateReactive( VkCommandBuffer cb, const TemporalUpscaleArgs &args, FfxFsr2DispatchDescription &dd, uint32_t w, uint32_t h );
	void						Fsr2DispatchParms( const TemporalUpscaleArgs &args, FfxFsr2DispatchDescription &dd, uint32_t w, uint32_t h ) const;
	void						Fsr2DispatchFailed( VkCommandBuffer cb, const VkImageMemoryBarrier &depthPre, FfxErrorCode err );
	void						UpscaleCopyOut( VkCommandBuffer cb, const RenderTarget *scene, const RenderTarget *out, uint32_t dw, uint32_t dh, VkImage src, bool &srcWritten );
	void						UpscaleDepthBack( VkCommandBuffer cb, const VkImageMemoryBarrier &depthPre );
	// RunDlss: the Super Resolution feature + its display-size storage output, (re)made on a size change
	bool						DlssEnsureFeature( VkCommandBuffer cb, uint32_t rw, uint32_t rh, uint32_t dw, uint32_t dh, bool rr );
	bool						DlssFeatureStale() const;	// the live feature's mode / model no longer match the cvars
	dudeNgx::SrPreset			DlssResolvedPreset() const;	// r_dlssPreset with "auto" resolved for this GPU
	dudeNgx::RrPreset			RrResolvedPreset() const;	// r_dlssRRPreset
	void						DlssDestroy( bool deviceIdle );
	// GetPipeline
	static uint32_t				PipelineStages( const ShaderRec &sh, bool tessellate, VkPipelineShaderStageCreateInfo stages[4] );
	static void					PipelineVertexInput( const PipelineDesc &desc, VkVertexInputBindingDescription &binding, VkVertexInputAttributeDescription attrs[6], VkPipelineVertexInputStateCreateInfo &vin );
	static void					PipelineInputAssembly( const PipelineDesc &desc, bool tessellate, VkPipelineInputAssemblyStateCreateInfo &ia );
	static void					PipelineDepthStencil( const PipelineDesc &desc, unsigned int bits, VkPipelineDepthStencilStateCreateInfo &ds );
	static void					PipelineBlendAttachment( unsigned int bits, VkPipelineColorBlendAttachmentState &att );
};

static VulkanBackend vkBackend;

RHI *GetVulkanRHI() {
	return &vkBackend;
}

// identity strings glConfig points at (glConfig keeps const char* only)
static char vkVendorStr[64];
static char vkRendererStr[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE + 16];
static char vkVersionStr[128];

static int vkValidationErrors = 0;

// Set the moment vkCheck sees VK_ERROR_DEVICE_LOST (independent of crash logging) so the
// per-frame dead-device guards engage by default; cleared in Init() so vid_restart recovers.
static bool vkDeviceDead = false;

// Once-only guard for the on-disk device-lost dump. Decoupled from vkDeviceDead so the
// mitigation (guards) and the diagnostic (dump) never gate each other. Reset in Init().
static bool vkCrashDumpWritten = false;

// After a device loss the per-frame guards stop all Vulkan work: the game runs on behind a frozen
// picture (GitHub #12). Recover the way a player would have to by hand - a renderer restart, which
// creates a new device - at most r_vkDeviceLostRestart times per session, so a GPU that keeps
// hanging can't loop forever; from the second loss on, one ray-tracing tier lower (dudeRtStepDown).
// vkDeviceLostRestarts counts the session (Init does not reset it);
// the notice latch belongs to one loss (one notice, one restart) and is reset in Init().
static idCVar r_vkDeviceLostRestart( "r_vkDeviceLostRestart", "3", CVAR_RENDERER | CVAR_ARCHIVE | CVAR_INTEGER,
	"Vulkan: when the GPU device is lost (a driver reset after a GPU hang: the picture freezes while the game runs on), restart the renderer automatically - at most this many times per session; 0 = never (then vid_restart by hand)" );
static int vkDeviceLostRestarts = 0;
static bool vkDeviceLostNoticeShown = false;

static void VK_OnDeadDevice( const char *where ) {
	if ( !vkDeviceLostNoticeShown ) {
		vkDeviceLostNoticeShown = true;
		common->Warning( "VK: the GPU device was lost (driver reset after a GPU hang); rendering stopped at %s", where );
		if ( vkDeviceLostRestarts < r_vkDeviceLostRestart.GetInteger() ) {
			vkDeviceLostRestarts++;
			common->Printf( "VK: restarting the renderer to recover (%d of %d this session)\n",
				vkDeviceLostRestarts, r_vkDeviceLostRestart.GetInteger() );
			// from the second loss on, the same load hung the GPU again: come back one ray-tracing
			// tier lower (Path Tracing -> Ray Tracing -> off), for this session only (Common.cpp)
			if ( vkDeviceLostRestarts >= 2 ) {
				cmdSystem->BufferCommandText( CMD_EXEC_APPEND, "dudeRtStepDown\n" );
			}
			cmdSystem->BufferCommandText( CMD_EXEC_APPEND, "vid_restart\n" );
		} else {
			common->Warning( "VK: not restarting the renderer again (r_vkDeviceLostRestart %d reached this session): "
				"use vid_restart, or lower the ray tracing setting", r_vkDeviceLostRestart.GetInteger() );
		}
	}
}

// Short ring of recent validation / debug messages for the crash dump and the debug HUD.
// Guarded by vkDebugMsgMutex: the debug-utils callback can run off the main thread while
// the HUD / dump reads it.
static const int VK_DEBUG_MSG_HISTORY = 64;
static std::vector<idStr> vkDebugMsgHistory;
static std::mutex vkDebugMsgMutex;

// One GPU telemetry sample. The ring of these is the crash dump's most useful forensic signal:
// it shows the P-state / clock / power trajectory in the seconds before a device loss, which is
// exactly what a boost-transition (di/dt) hypothesis needs to confirm. Sampled ~10 Hz in
// BeginFrame via NVML (implementation lives near the debug HUD at the end of this TU).
struct VkTelemetrySample {
	unsigned int       timeMs = 0;      // Sys_Milliseconds() when sampled
	unsigned           smClockMHz = 0;
	unsigned           memClockMHz = 0;
	unsigned           tempC = 0;
	unsigned           powerW = 0;      // instantaneous board draw (rounded)
	unsigned           pstate = 32;     // NVML perf state P0..P15 (0 = max); 32 = unknown
};
static const int          VK_TELEMETRY_RING = 256;   // ~25 s of history at 10 Hz
static VkTelemetrySample  vkTelemetryRing[VK_TELEMETRY_RING];
static int                vkTelemetryHead = 0;        // next write slot
static int                vkTelemetryCount = 0;
static unsigned int       vkTelemetryLastMs = 0;
// slow-changing extras for the HUD's power-limit / VRAM lines (refreshed ~1 Hz)
static unsigned           vkTelemetryPowerLimitW = 0;
static unsigned long long vkTelemetryMemUsedMB = 0, vkTelemetryMemTotalMB = 0;
static unsigned int       vkTelemetryExtraMs = 0;

/*
====================
WriteVulkanCrashDumpBody

Best-effort, CPU-only crash dump written into fs_savepath. Avoids every Vulkan call (the
device may be lost) and uses a portable save-path lookup (no Posix_* — this TU is also
compiled for the Windows cross-build). `suffix` distinguishes the forced dump's filename.
====================
*/
class VulkanBackend;
static VulkanBackend *s_vkMemReportBackend = NULL;		// vkMemReport's backend, set once it is up
static VulkanBackend *s_vkCheckpointBackend = NULL;	// set once the device is up; NULL = no checkpoint support
static void WriteVulkanCrashDumpBody( const char *what, VkResult res, const char *suffix ) {
	const char *savePath = cvarSystem->GetCVarString( "fs_savepath" );
	if ( savePath == NULL || savePath[0] == '\0' ) {
		return;
	}

	time_t now = time( NULL );
	// one-shot crash path: plain localtime()'s static buffer is fine here, and it sidesteps
	// the localtime_r (POSIX) vs localtime_s (Win) signature split for the cross-build.
	struct tm *tmnow = localtime( &now );
	char timestr[64];
	if ( tmnow != NULL ) {
		idStr::snPrintf( timestr, sizeof(timestr), "%04d%02d%02d-%02d%02d%02d",
				tmnow->tm_year + 1900, tmnow->tm_mon + 1, tmnow->tm_mday,
				tmnow->tm_hour, tmnow->tm_min, tmnow->tm_sec );
	} else {
		idStr::Copynz( timestr, "unknown-time", sizeof( timestr ) );
	}

	char fname[1024];
	idStr::snPrintf( fname, sizeof(fname), "%s/dudelog-crash-%s%s.txt", savePath, timestr, suffix ? suffix : "" );

	FILE *f = fopen( fname, "w" );
	if ( !f ) {
		common->Warning( "VK: failed to open crash dump file '%s' for writing", fname );
		return;
	}

	fprintf( f, "DUDE Vulkan crash dump\n" );
	fprintf( f, "Timestamp: %s\n", timestr );
	fprintf( f, "Event: %s\n", what ? what : "(null)" );
	fprintf( f, "VkResult: %d\n\n", (int)res );

	// Static / global runtime state we can safely gather without calling Vulkan.
#ifdef ID_DEDICATED
	fprintf( f, "Engine build: dedicated\n" );
#else
	fprintf( f, "Engine build: client\n" );
#endif
	fprintf( f, "glConfig vendor: %s\n", glConfig.vendor_string );
	fprintf( f, "glConfig renderer: %s\n", glConfig.renderer_string );
	fprintf( f, "glConfig version: %s\n", glConfig.version_string );
	fprintf( f, "glConfig maxTextureSize: %d\n", glConfig.maxTextureSize );
	fprintf( f, "Estimated VRAM (glConfig.vidMemMB): %d MB\n\n", glConfig.vidMemMB );

	// CVar summary useful for reproduction
	fprintf( f, "CVar snapshot:\n" );
	fprintf( f, "  r_vkValidation = %d\n", r_vkValidation.GetInteger() );
	fprintf( f, "  r_vkCrashLogging = %d\n", r_vkCrashLogging.GetInteger() );
	fprintf( f, "  r_hdr = %d\n", r_hdr.GetInteger() );
	fprintf( f, "  r_shadows = %d\n", r_shadows.GetInteger() );
	fprintf( f, "  r_ssr = %d\n", cvarSystem->GetCVarInteger( "r_ssr" ) );
	fprintf( f, "  r_ssao = %d\n", cvarSystem->GetCVarInteger( "r_ssao" ) );
	// FSR2 state: r_fsr is the master toggle, r_renderScale the sub-native render scale. (The old
	// "r_fsr2" line read a cvar that doesn't exist -> always 0.) The scale matters for resize /
	// device-lost reproductions, so record it and the live render-vs-display size.
	fprintf( f, "  r_fsr = %d\n", cvarSystem->GetCVarInteger( "r_fsr" ) );
	fprintf( f, "  r_renderScale = %.3f\n", cvarSystem->GetCVarFloat( "r_renderScale" ) );
	fprintf( f, "  r_dlss = %d  r_dlssMode = %d  r_dlssPreset = %d\n", r_dlss.GetInteger(),
		r_dlssMode.GetInteger(), r_dlssPreset.GetInteger() );
	{
		int fw = 0, fh = 0;
		R_FsrWorldSize( fw, fh );
		fprintf( f, "  upscaler render size: %dx%d  (display %dx%d)\n", fw, fh, glConfig.vidWidth, glConfig.vidHeight );
	}
	fprintf( f, "\n" );

	fprintf( f, "Validation errors this session: %d\n\n", vkValidationErrors );

	// Include the last N validation/debug messages collected by the debug callback.
	fprintf( f, "Recent Vulkan validation/debug messages (newest last):\n" );
	{
		std::lock_guard<std::mutex> lock( vkDebugMsgMutex );
		for ( size_t i = 0; i < vkDebugMsgHistory.size(); ++i ) {
			fprintf( f, "  %s\n", vkDebugMsgHistory[i].c_str() );
		}
	}
	if ( r_vkValidation.GetInteger() == 0 ) {
		fprintf( f, "  (validation layer was OFF — set r_vkValidation 1 to capture messages here next time)\n" );
	}
	fprintf( f, "\n" );

	// Telemetry trajectory: the clock / P-state / power history right before the event. For a
	// suspected boost-transition (di/dt) crash this is the key signal — watch the P-state and SM
	// clock in the newest rows (t-ms counts down to ~0 at the dump). A large P8->P0 jump / clock
	// ramp immediately before the loss supports "a current spike on the way back up killed it".
	fprintf( f, "GPU telemetry ring (~10 Hz; t-ms = ms before this dump, newest last):\n" );
	if ( vkTelemetryCount == 0 ) {
		fprintf( f, "  (none — NVML unavailable, or neither r_vkCrashLogging nor r_vkDebugHud was on before the crash)\n" );
	} else {
		fprintf( f, "  %8s  %-6s  %8s  %6s  %7s  %8s\n", "t-ms", "Pstate", "SMclkMHz", "TempC", "PowerW", "MEMclk" );
		const int          n = vkTelemetryCount;
		const int          newestIdx = ( vkTelemetryHead - 1 + VK_TELEMETRY_RING ) % VK_TELEMETRY_RING;
		const unsigned int newestMs = vkTelemetryRing[newestIdx].timeMs;
		const int          start = ( vkTelemetryHead - n + VK_TELEMETRY_RING * 2 ) % VK_TELEMETRY_RING;
		for ( int k = 0; k < n; k++ ) {
			const VkTelemetrySample &s = vkTelemetryRing[ ( start + k ) % VK_TELEMETRY_RING ];
			char pst[8];
			if ( s.pstate <= 15 ) { idStr::snPrintf( pst, sizeof( pst ), "P%u", s.pstate ); }
			else                  { idStr::Copynz( pst, "P?", sizeof( pst ) ); }
			fprintf( f, "  %8u  %-6s  %8u  %6u  %7u  %8u\n",
				(unsigned)( newestMs - s.timeMs ), pst, s.smClockMHz, s.tempC, s.powerW, s.memClockMHz );
		}
	}
	fprintf( f, "\n" );

	// GPU checkpoints (VK_NV_device_diagnostic_checkpoints): the one Vulkan query that IS meant for a lost
	// device - it names the last pass marker the queue reached.
	if ( s_vkCheckpointBackend != NULL ) {
		s_vkCheckpointBackend->DumpQueueCheckpoints( f );
	}

	fprintf( f, "Notes:\n" );
	fprintf( f, "  - This is a CPU-only best-effort dump. Vulkan objects are not queried because the device may be lost.\n" );
	fprintf( f, "  - For vendor-specific details (Xid on NVIDIA / GPU hang reason) check kernel logs: dmesg or journalctl -k.\n" );
	fprintf( f, "  - Re-run with r_vkValidation=1 and r_vkCrashLogging=1 to capture more validation messages next time.\n" );

	fclose( f );
	common->Printf( "VK: crash dump written to %s\n", fname );
}

// device-lost path: honors the r_vkCrashLogging opt-in and writes at most once per session.
static void WriteVulkanCrashDump( const char *what, VkResult res ) {
	if ( !r_vkCrashLogging.GetBool() || vkCrashDumpWritten ) {
		return;
	}
	vkCrashDumpWritten = true;
	WriteVulkanCrashDumpBody( what, res, NULL );
}

// forced (vk_dump_state console cmd): always writes a snapshot, regardless of the opt-in.
static void WriteVulkanCrashDumpForced( const char *what, VkResult res ) {
	WriteVulkanCrashDumpBody( what, res, "-forced" );
}


static bool vkCheck( VkResult res, const char *what ) {
	if ( vkDeviceDead ) {
		// once the device is considered dead, warn once. The call already executed (it is this
		// function's argument), so report its ACTUAL result rather than a blanket false: a create that
		// still succeeded must not be treated as failed, or the caller drops a live handle and the
		// recovery vid_restart trips VMA's unfreed-allocation assert on teardown.
		static bool warned = false;
		if ( !warned ) {
			common->Warning( "VK: device is dead, skipping Vulkan call check for %s", what );
			warned = true;
		}
		return res == VK_SUCCESS;
	}
	if ( res == VK_SUCCESS ) {
		return true;
	}
	common->Warning( "VK: %s failed (VkResult %d)", what, (int)res );

	// A device-lost is terminal: mark the device dead so the per-frame guards stop issuing
	// Vulkan calls (this IS the mitigation, and it must engage regardless of crash logging),
	// then emit a best-effort dump if the user opted in.
	if ( res == VK_ERROR_DEVICE_LOST ) {
		WriteVulkanCrashDump( what, res );
		vkDeviceDead = true;
	}
	return false;
}

/*
====================
VulkanDebugCallback
====================
*/
// DUDE: the GPU scopes open on the main thread right now (string literals, pushed by GpuScopeBegin
// whether or not the timers run), so a validation message can say which pass it came from
static const char *s_vkScopeOpen[32];
static int s_vkScopeDepth = 0;
// DUDE: NRD's own SPIR-V declares its spherical-harmonics transients as float3 (RELAX_SH_TYPE /
// REBLUR_SH_TYPE) while its pool asks for RGBA16F - a known upstream violation of
// VUID-vkCmdDispatch-OpImageWrite-08795 that every hardware writes as xyz. Counted apart, printed
// once, so the session's "validation clean" bar is about our own usage.
static int s_vkNrdShWritesSuppressed = 0;

static VKAPI_ATTR VkBool32 VKAPI_CALL VulkanDebugCallback(
		VkDebugUtilsMessageSeverityFlagBitsEXT severity,
		VkDebugUtilsMessageTypeFlagsEXT types,
		const VkDebugUtilsMessengerCallbackDataEXT *data,
		void *userData ) {
	// loader chatter (e.g. a broken third-party implicit layer being skipped)
	// is not our API usage — report it, but don't count it against the
	// "validation clean" bar that gates every milestone
	const bool loaderMsg = ( data->pMessageIdName != NULL
		&& idStr::Icmp( data->pMessageIdName, "Loader Message" ) == 0 );
	if ( data->pMessageIdName != NULL && data->pMessage != NULL
			&& strstr( data->pMessageIdName, "VUID-vkCmdDispatch-OpImageWrite-08795" ) != NULL
			&& strstr( data->pMessage, "\"gOut_" ) != NULL ) {
		if ( s_vkNrdShWritesSuppressed++ == 0 ) {
			common->Printf( "VK validation: NRD's SH shaders write float3 into RGBA16F transients (upstream, VUID-vkCmdDispatch-OpImageWrite-08795); counted apart from here on\n" );
		}
		return VK_FALSE;
	}
	const char *scope = ( s_vkScopeDepth > 0 && s_vkScopeOpen[s_vkScopeDepth - 1] ) ? s_vkScopeOpen[s_vkScopeDepth - 1] : NULL;
	if ( ( severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT ) && !loaderMsg ) {
		vkValidationErrors++;
		common->Warning( "VK validation ERROR%s%s: %s", scope ? " in " : "", scope ? scope : "", data->pMessage );
	} else {
		common->Warning( "VK %s%s%s: %s", loaderMsg ? "loader" : "validation", scope ? " in " : "", scope ? scope : "", data->pMessage );
	}

	// Append to the in-memory history for the crash dump / debug HUD. Keep the ring bounded.
	// Locked: this callback can run off the main thread while the HUD reads the ring.
	if ( data->pMessage ) {
		std::lock_guard<std::mutex> lock( vkDebugMsgMutex );
		if ( vkDebugMsgHistory.size() >= VK_DEBUG_MSG_HISTORY ) {
			vkDebugMsgHistory.erase( vkDebugMsgHistory.begin() );
		}
		vkDebugMsgHistory.emplace_back( data->pMessage );
	}

	return VK_FALSE;
}

/*
====================
VulkanBackend::CreateInstance
====================
*/
bool VulkanBackend::CreateInstance() {
	SDL_Window *win = (SDL_Window *)GLimp_GetSDLWindow();
	if ( win == NULL ) {
		common->Warning( "VK: no SDL window - GLimp_Init must run first" );
		return false;
	}

	// instance-level Vulkan version — the loader must give us 1.4. If it can't,
	// we bail and R_InitOpenGL falls back to a GL backend (no crash); the whole
	// backend targets a single 1.4 baseline rather than juggling older versions.
	uint32_t instVersion = VK_API_VERSION_1_0;
	vkEnumerateInstanceVersion( &instVersion );
	if ( instVersion < VK_API_VERSION_1_4 ) {
		common->Warning( "VK: loader only supports Vulkan %u.%u (baseline is 1.4) - update your Vulkan runtime/drivers",
			VK_API_VERSION_MAJOR( instVersion ), VK_API_VERSION_MINOR( instVersion ) );
		return false;
	}

	// surface extensions from SDL
	std::vector<const char *> exts;
#if SDL_VERSION_ATLEAST(3, 0, 0)
	{
		Uint32 extCount = 0;
		const char * const * sdlExts = SDL_Vulkan_GetInstanceExtensions( &extCount );
		if ( sdlExts == NULL ) {
			common->Warning( "VK: SDL_Vulkan_GetInstanceExtensions failed: %s", SDL_GetError() );
			return false;
		}
		for ( Uint32 i = 0; i < extCount; i++ ) {
			exts.push_back( sdlExts[i] );
		}
	}
#else
	{
		unsigned int extCount = 0;
		if ( !SDL_Vulkan_GetInstanceExtensions( win, &extCount, NULL ) ) {
			common->Warning( "VK: SDL_Vulkan_GetInstanceExtensions failed: %s", SDL_GetError() );
			return false;
		}
		exts.resize( extCount );
		SDL_Vulkan_GetInstanceExtensions( win, &extCount, exts.data() );
	}
#endif

	// DLSS (docs/dlss.md): the NGX runtime wants these instance extensions; add the ones the loader offers
	// when the driver ships NGX (nothing changes on a system without it)
	if ( ngx.LoadCore() ) {
		uint32_t availCount = 0;
		vkEnumerateInstanceExtensionProperties( NULL, &availCount, NULL );
		std::vector<VkExtensionProperties> avail( availCount );
		if ( availCount > 0 ) {
			vkEnumerateInstanceExtensionProperties( NULL, &availCount, avail.data() );
		}
		for ( int n = 0; n < NgxRuntime::NumInstanceExtensions(); n++ ) {
			const char *name = NgxRuntime::InstanceExtension( n );
			bool offered = false, already = false;
			for ( uint32_t i = 0; i < availCount; i++ ) {
				offered |= ( strcmp( avail[i].extensionName, name ) == 0 );
			}
			for ( size_t i = 0; i < exts.size(); i++ ) {
				already |= ( strcmp( exts[i], name ) == 0 );
			}
			if ( offered && !already ) {
				exts.push_back( name );
			}
		}
	}

	// validation layer, if requested and installed
	bool wantValidation = r_vkValidation.GetBool();
	bool haveValidation = false;
	const char *validationLayer = "VK_LAYER_KHRONOS_validation";
	if ( wantValidation ) {
		uint32_t layerCount = 0;
		vkEnumerateInstanceLayerProperties( &layerCount, NULL );
		std::vector<VkLayerProperties> layers( layerCount );
		vkEnumerateInstanceLayerProperties( &layerCount, layers.data() );
		for ( uint32_t i = 0; i < layerCount; i++ ) {
			if ( idStr::Cmp( layers[i].layerName, validationLayer ) == 0 ) {
				haveValidation = true;
				break;
			}
		}
		if ( haveValidation ) {
			exts.push_back( VK_EXT_DEBUG_UTILS_EXTENSION_NAME );
		} else {
			common->Printf( "VK: validation requested (r_vkValidation) but %s is not installed\n", validationLayer );
		}
	}

	VkApplicationInfo app = {};
	app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
	app.pApplicationName = "DUDE";
	app.pEngineName = "DUDE";
	app.apiVersion = VK_API_VERSION_1_4;

	VkInstanceCreateInfo ici = {};
	ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
	ici.pApplicationInfo = &app;
	ici.enabledExtensionCount = (uint32_t)exts.size();
	ici.ppEnabledExtensionNames = exts.data();
	if ( haveValidation ) {
		ici.enabledLayerCount = 1;
		ici.ppEnabledLayerNames = &validationLayer;
	}

	if ( !vkCheck( vkCreateInstance( &ici, NULL, &instance ), "vkCreateInstance" ) ) {
		return false;
	}

	if ( haveValidation ) {
		PFN_vkCreateDebugUtilsMessengerEXT createMessenger =
			(PFN_vkCreateDebugUtilsMessengerEXT)vkGetInstanceProcAddr( instance, "vkCreateDebugUtilsMessengerEXT" );
		if ( createMessenger ) {
			VkDebugUtilsMessengerCreateInfoEXT mci = {};
			mci.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
			mci.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT
			                    | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
			mci.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT
			                | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT
			                | VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
			mci.pfnUserCallback = VulkanDebugCallback;
			createMessenger( instance, &mci, NULL, &messenger );
		}
	}

	common->Printf( "VK: instance created (loader Vulkan %u.%u.%u, validation %s)\n",
		VK_API_VERSION_MAJOR( instVersion ), VK_API_VERSION_MINOR( instVersion ),
		VK_API_VERSION_PATCH( instVersion ),
		haveValidation ? "ON" : "off" );

	// surface
#if SDL_VERSION_ATLEAST(3, 0, 0)
	if ( !SDL_Vulkan_CreateSurface( win, instance, NULL, &surface ) ) {
#else
	if ( !SDL_Vulkan_CreateSurface( win, instance, &surface ) ) {
#endif
		common->Warning( "VK: SDL_Vulkan_CreateSurface failed: %s", SDL_GetError() );
		return false;
	}

	return true;
}

/*
====================
VulkanBackend::PickPhysicalDevice

Auto-pick prefers the first discrete GPU that can render to our surface;
r_vkDevice pins an enumeration index explicitly.
====================
*/
bool VulkanBackend::PickPhysicalDevice() {
	uint32_t count = 0;
	vkEnumeratePhysicalDevices( instance, &count, NULL );
	if ( count == 0 ) {
		common->Warning( "VK: no Vulkan physical devices" );
		return false;
	}
	std::vector<VkPhysicalDevice> devices( count );
	vkEnumeratePhysicalDevices( instance, &count, devices.data() );
	r_vkDeviceNames.Clear();		// the settings menu's GPU list (index = r_vkDevice)

	int best = -1;
	int bestScore = -1;
	uint32_t bestGfx = 0, bestPresent = 0;

	for ( uint32_t i = 0; i < count; i++ ) {
		VkPhysicalDeviceProperties props;
		vkGetPhysicalDeviceProperties( devices[i], &props );

		const char *type =
			props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? "discrete" :
			props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? "integrated" :
			props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU ? "cpu" : "other";
		r_vkDeviceNames.Append( va( "%s (%s)", props.deviceName, type ) );
		common->Printf( "VK: device %u: %s (%s, api %u.%u.%u)\n", i, props.deviceName, type,
			VK_API_VERSION_MAJOR( props.apiVersion ), VK_API_VERSION_MINOR( props.apiVersion ),
			VK_API_VERSION_PATCH( props.apiVersion ) );

		if ( props.apiVersion < VK_API_VERSION_1_4 ) {
			common->Printf( "VK:   skipped (needs Vulkan 1.4)\n" );
			continue;
		}

		// needs the swapchain extension
		uint32_t extCount = 0;
		vkEnumerateDeviceExtensionProperties( devices[i], NULL, &extCount, NULL );
		std::vector<VkExtensionProperties> exts( extCount );
		vkEnumerateDeviceExtensionProperties( devices[i], NULL, &extCount, exts.data() );
		bool hasSwapchain = false;
		for ( uint32_t e = 0; e < extCount; e++ ) {
			if ( idStr::Cmp( exts[e].extensionName, VK_KHR_SWAPCHAIN_EXTENSION_NAME ) == 0 ) {
				hasSwapchain = true;
				break;
			}
		}
		if ( !hasSwapchain ) {
			common->Printf( "VK:   skipped (no %s)\n", VK_KHR_SWAPCHAIN_EXTENSION_NAME );
			continue;
		}

		// queue families: graphics + present (prefer one family doing both)
		uint32_t famCount = 0;
		vkGetPhysicalDeviceQueueFamilyProperties( devices[i], &famCount, NULL );
		std::vector<VkQueueFamilyProperties> fams( famCount );
		vkGetPhysicalDeviceQueueFamilyProperties( devices[i], &famCount, fams.data() );

		int gfx = -1, present = -1;
		for ( uint32_t f = 0; f < famCount; f++ ) {
			VkBool32 canPresent = VK_FALSE;
			vkGetPhysicalDeviceSurfaceSupportKHR( devices[i], f, surface, &canPresent );
			bool isGfx = ( fams[f].queueFlags & VK_QUEUE_GRAPHICS_BIT ) != 0;
			if ( isGfx && canPresent ) {
				gfx = present = (int)f;		// combined family — done
				break;
			}
			if ( isGfx && gfx < 0 ) {
				gfx = (int)f;
			}
			if ( canPresent && present < 0 ) {
				present = (int)f;
			}
		}
		if ( gfx < 0 || present < 0 ) {
			common->Printf( "VK:   skipped (no graphics+present queues for this surface)\n" );
			continue;
		}

		int score = 1;
		if ( props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ) {
			score = 3;
		} else if ( props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ) {
			score = 2;
		}

		if ( r_vkDevice.GetInteger() == (int)i ) {
			score = 1000;	// explicit user pick wins
		}

		if ( score > bestScore ) {
			bestScore = score;
			best = (int)i;
			bestGfx = (uint32_t)gfx;
			bestPresent = (uint32_t)present;
		}
	}

	if ( best < 0 ) {
		common->Warning( "VK: no usable Vulkan device (need 1.1 + swapchain + surface support)" );
		return false;
	}
	if ( r_vkDevice.GetInteger() >= 0 && r_vkDevice.GetInteger() != best ) {
		common->Warning( "VK: r_vkDevice %d is not usable; using device %d", r_vkDevice.GetInteger(), best );
	}

	physical = devices[best];
	gfxFamily = bestGfx;
	presentFamily = bestPresent;
	vkGetPhysicalDeviceProperties( physical, &physProps );
	common->Printf( "VK: using device %d: %s (queue families: gfx %u, present %u)\n",
		best, physProps.deviceName, gfxFamily, presentFamily );
	return true;
}

// which optional device extensions the physical device offers (+ haveCheckpoints)
void VulkanBackend::ProbeDeviceExtensions( devExtProbe_t &p ) {
	// R2 ray-query foundation: probe for the RT extension trio. deferred_host_operations is a
	// hard dependency of acceleration_structure even though we never use host builds. All other
	// dependencies (BDA, descriptor indexing) are core on our 1.4 floor.
	// H2b: also probe VK_KHR_compute_shader_derivatives — NRD's vendored SPIR-V is built
	// with quad intrinsics (libs/nrd/README-DUDE.md) and needs the quads feature bit.
	uint32_t extCount = 0;
	vkEnumerateDeviceExtensionProperties( physical, NULL, &extCount, NULL );
	std::vector<VkExtensionProperties> extProps( extCount );
	if ( extCount > 0 ) {
		vkEnumerateDeviceExtensionProperties( physical, NULL, &extCount, extProps.data() );
	}
	for ( uint32_t i = 0; i < extCount; i++ ) {
		if ( !strcmp( extProps[i].extensionName, VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME ) ) {
			p.haveAccelExt = true;
		} else if ( !strcmp( extProps[i].extensionName, VK_KHR_RAY_QUERY_EXTENSION_NAME ) ) {
			p.haveRayQueryExt = true;
		} else if ( !strcmp( extProps[i].extensionName, VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME ) ) {
			p.haveDeferredOpsExt = true;
		} else if ( !strcmp( extProps[i].extensionName, VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME ) ) {
			p.haveComputeDerivExt = true;
		} else if ( !strcmp( extProps[i].extensionName, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME ) ) {
			p.haveMemoryBudgetExt = true;
		} else if ( !strcmp( extProps[i].extensionName, VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME ) ) {
			haveCheckpoints = true;		// NVIDIA: hang localisation markers (see CheckpointMark)
		} else if ( !strcmp( extProps[i].extensionName, VK_KHR_PIPELINE_EXECUTABLE_PROPERTIES_EXTENSION_NAME ) ) {
			p.havePipelineExecPropsExt = true;	// r_vkPipelineStats: per-stage register / spill readout (dev tool)
		} else if ( !strcmp( extProps[i].extensionName, VK_NV_LOW_LATENCY_2_EXTENSION_NAME ) ) {
			p.haveLowLatency2Ext = true;		// NVIDIA Reflex (r_lowLatency)
		} else if ( !strcmp( extProps[i].extensionName, VK_KHR_PRESENT_ID_EXTENSION_NAME ) ) {
			p.havePresentIdExt = true;			// Reflex markers name their frame by present id
		} else if ( !strcmp( extProps[i].extensionName, VK_AMD_ANTI_LAG_EXTENSION_NAME ) ) {
			p.haveAntiLagExt = true;			// AMD Anti-Lag (r_lowLatency)
		}
		for ( int n = 0; n < NgxRuntime::NumDeviceExtensions(); n++ ) {
			if ( !strcmp( extProps[i].extensionName, NgxRuntime::DeviceExtension( n ) ) ) {
				p.ngxDeviceExtsOffered++;
			}
		}
	}
}

// what the device supports: the core features and the 1.1 / 1.2 / 1.3 + extension feature structs (chained for one query)
void VulkanBackend::QueryDeviceFeatures( const devExtProbe_t &p, devFeatureQuery_t &q ) const {
	const bool haveAccelExt = p.haveAccelExt;
	const bool haveRayQueryExt = p.haveRayQueryExt;
	const bool haveDeferredOpsExt = p.haveDeferredOpsExt;
	const bool haveComputeDerivExt = p.haveComputeDerivExt;
	const bool havePipelineExecPropsExt = p.havePipelineExecPropsExt;
	VkPhysicalDeviceFeatures &supported = q.supported;
	vkGetPhysicalDeviceFeatures( physical, &supported );
	// discard in fragment shaders compiles to OpDemoteToHelperInvocation under
	// the vulkan1.4 SPIR-V target (modern helper-invocation semantics rather
	// than the old OpKill); the capability needs shaderDemoteToHelperInvocation,
	// a core + required feature since Vulkan 1.3, so guaranteed on our 1.4 floor.
	VkPhysicalDeviceVulkan13Features &supported13 = q.supported13;
	supported13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
	// Vulkan 1.2 feature struct: drawIndirectCount (the vkCmdDraw*IndirectCount form) lives here.
	VkPhysicalDeviceVulkan12Features &supported12 = q.supported12;
	supported12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
	supported13.pNext = &supported12;
	// Vulkan 1.1 feature struct: 16-bit storage, needed by FSR2's fp16 shader permutations.
	VkPhysicalDeviceVulkan11Features &supported11 = q.supported11;
	supported11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
	supported12.pNext = &supported11;
	// R2: acceleration-structure + ray-query feature structs, chained into the query only when
	// the extensions actually exist (an unrecognized pNext struct is not valid otherwise).
	VkPhysicalDeviceAccelerationStructureFeaturesKHR &supportedAccel = q.supportedAccel;
	supportedAccel.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR;
	VkPhysicalDeviceRayQueryFeaturesKHR &supportedRq = q.supportedRq;
	supportedRq.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR;
	if ( haveAccelExt && haveRayQueryExt && haveDeferredOpsExt ) {
		supported11.pNext = &supportedAccel;
		supportedAccel.pNext = &supportedRq;
	}
	// H2b: compute-shader derivatives feature query (chained only when the ext exists)
	VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR &supportedCsd = q.supportedCsd;
	supportedCsd.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_KHR;
	if ( haveComputeDerivExt ) {
		supportedCsd.pNext = supported11.pNext;
		supported11.pNext = &supportedCsd;
	}
	// r_vkPipelineStats: pipeline-executable-properties feature query (chained only when the ext exists)
	VkPhysicalDevicePipelineExecutablePropertiesFeaturesKHR &supportedPep = q.supportedPep;
	supportedPep.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_EXECUTABLE_PROPERTIES_FEATURES_KHR;
	if ( havePipelineExecPropsExt ) {
		supportedPep.pNext = supported11.pNext;
		supported11.pNext = &supportedPep;
	}
	// Reflex (r_lowLatency): the presentId feature query (chained only when the ext exists)
	VkPhysicalDevicePresentIdFeaturesKHR &supportedPid = q.supportedPid;
	supportedPid.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR;
	if ( p.havePresentIdExt ) {
		supportedPid.pNext = supported11.pNext;
		supported11.pNext = &supportedPid;
	}
	// AMD Anti-Lag (r_lowLatency): the antiLag feature query (chained only when the ext exists)
	VkPhysicalDeviceAntiLagFeaturesAMD &supportedAl = q.supportedAl;
	supportedAl.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ANTI_LAG_FEATURES_AMD;
	if ( p.haveAntiLagExt ) {
		supportedAl.pNext = supported11.pNext;
		supported11.pNext = &supportedAl;
	}
	VkPhysicalDeviceFeatures2 supported2 = {};
	supported2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
	supported2.pNext = &supported13;
	vkGetPhysicalDeviceFeatures2( physical, &supported2 );
}

// what we enable (and the have* flags the rest of the backend keys off): the core features, the chained 1.1 / 1.2 / 1.3 +
// extension feature structs (e.enabled13 heads the chain) and the extension names they need
void VulkanBackend::EnableDeviceFeatures( const devExtProbe_t &p, const devFeatureQuery_t &q, devFeatureEnable_t &e, const char **devExts, uint32_t &devExtCount ) {
	const bool haveAccelExt = p.haveAccelExt;
	const bool haveRayQueryExt = p.haveRayQueryExt;
	const bool haveDeferredOpsExt = p.haveDeferredOpsExt;
	const bool haveComputeDerivExt = p.haveComputeDerivExt;
	const bool haveMemoryBudgetExt = p.haveMemoryBudgetExt;
	const bool havePipelineExecPropsExt = p.havePipelineExecPropsExt;
	const VkPhysicalDeviceFeatures &supported = q.supported;
	const VkPhysicalDeviceVulkan13Features &supported13 = q.supported13;
	const VkPhysicalDeviceVulkan12Features &supported12 = q.supported12;
	const VkPhysicalDeviceVulkan11Features &supported11 = q.supported11;
	const VkPhysicalDeviceAccelerationStructureFeaturesKHR &supportedAccel = q.supportedAccel;
	const VkPhysicalDeviceRayQueryFeaturesKHR &supportedRq = q.supportedRq;
	const VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR &supportedCsd = q.supportedCsd;
	const VkPhysicalDevicePipelineExecutablePropertiesFeaturesKHR &supportedPep = q.supportedPep;
	// optional features the M2+ paths use when present: sampler anisotropy
	// (TF_DEFAULT textures) and line-fill mode (GLS_POLYMODE_LINE debug draws)
	VkPhysicalDeviceFeatures &enabled = e.enabled;
	haveAnisotropy = supported.samplerAnisotropy == VK_TRUE;
	haveFillModeNonSolid = supported.fillModeNonSolid == VK_TRUE;
	enabled.samplerAnisotropy = haveAnisotropy ? VK_TRUE : VK_FALSE;
	enabled.fillModeNonSolid = haveFillModeNonSolid ? VK_TRUE : VK_FALSE;
	// DUDE tessellation (docs/tessellation.md): PN-triangle smoothing of enemy/
	// prop meshes. Optional feature, but present on every desktop GPU we target.
	haveTessellation = supported.tessellationShader == VK_TRUE;
	enabled.tessellationShader = haveTessellation ? VK_TRUE : VK_FALSE;
	// DUDE precompressed .dds: block-compressed sampled images (one feature bit covers BC1-BC7)
	haveBC = supported.textureCompressionBC == VK_TRUE;
	enabled.textureCompressionBC = haveBC ? VK_TRUE : VK_FALSE;
	if ( haveTessellation ) {
		maxTessGenLevel = physProps.limits.maxTessellationGenerationLevel;
	}
	// shaderClipDistance: no DUDE shader writes gl_ClipDistance any more (the subview clip plane is a
	// per-fragment discard in zfill.frag since 2026-11-25); still enabled where supported, harmless
	if ( supported.shaderClipDistance ) {
		enabled.shaderClipDistance = VK_TRUE;
	} else {
		common->Warning( "VK: device lacks shaderClipDistance - the depth prepass shader may fail" );
	}

	// H2b: NRD's compute shaders declare the Int16 capability (16-bit arithmetic in the
	// packing helpers); enable when supported so their shader modules validate. Universal
	// on the RT-capable hardware NRD is gated to.
	enabled.shaderInt16 = supported.shaderInt16;

	// GPU-offload hardening (docs/gpu-offload-plan.md): with robustBufferAccess an out-of-bounds
	// vertex/index/storage fetch returns 0 / is clamped instead of faulting the device. The compute
	// offload paths (skinning, tessellate-once) hand the rasterizer buffers produced this frame, so a
	// bug there must degrade to a visible glitch — never a GPU page fault that device-losts and hangs
	// the machine. Universally supported on desktop and near-zero cost; enable whenever present.
	if ( supported.robustBufferAccess ) {
		enabled.robustBufferAccess = VK_TRUE;
	}

	// GPU-driven indirect draw (Phase 3): multiDrawIndirect gates a >1 drawCount in a single
	// vkCmdDrawIndexedIndirect; the count-buffer form (drawIndirectCount) is a Vulkan 1.2 feature
	// enabled below via the pNext chain. Both universal on desktop; enable when present.
	haveMultiDrawIndirect = supported.multiDrawIndirect == VK_TRUE;
	enabled.multiDrawIndirect = haveMultiDrawIndirect ? VK_TRUE : VK_FALSE;
	// Phase 3.2b batched zfill: each VkDrawIndirectCommand carries a non-zero firstInstance to
	// index the per-object SSBO (gl_InstanceIndex). A non-zero indirect firstInstance needs this
	// feature; without it the batch is disabled (ZfillBatchEnabled) and mode 2 degrades to per-draw.
	haveDrawIndirectFirstInstance = supported.drawIndirectFirstInstance == VK_TRUE;
	enabled.drawIndirectFirstInstance = haveDrawIndirectFirstInstance ? VK_TRUE : VK_FALSE;

	VkPhysicalDeviceVulkan13Features &enabled13 = e.enabled13;
	enabled13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
	if ( supported13.shaderDemoteToHelperInvocation ) {
		enabled13.shaderDemoteToHelperInvocation = VK_TRUE;
	} else {
		common->Warning( "VK: device lacks shaderDemoteToHelperInvocation - alpha-tested (discard) shaders may fail" );
	}

	// GPU-driven indirect draw (Phase 3): the count-buffer form needs drawIndirectCount enabled
	// explicitly (the 1.4 command floor does not imply the feature). Chained after enabled13.
	VkPhysicalDeviceVulkan12Features &enabled12 = e.enabled12;
	enabled12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
	haveDrawIndirectCount = supported12.drawIndirectCount == VK_TRUE;
	enabled12.drawIndirectCount = haveDrawIndirectCount ? VK_TRUE : VK_FALSE;
	// Buffer device address (Phase 3.2b): lets a shader dereference a buffer via a raw 64-bit
	// pointer (GL_EXT_buffer_reference) instead of a bound vertex buffer — the modern path to
	// per-draw geometry without one unified vb. Core in 1.2; enable only if reported, and gate
	// the VMA allocator flag + buffer usage bit on the same flag (all three must agree).
	haveBufferDeviceAddress = supported12.bufferDeviceAddress == VK_TRUE;
	enabled12.bufferDeviceAddress = haveBufferDeviceAddress ? VK_TRUE : VK_FALSE;
	// FSR2 (docs/fsr-temporal-pipeline.md) auto-selects fp16 shader permutations on GPUs that
	// support half precision; enable shaderFloat16 + 16-bit storage when present so those
	// pipelines create. Enabled only when supported, so device creation is unchanged on GPUs
	// that lack them, and the features are inert unless FSR2 actually runs.
	enabled12.shaderFloat16 = supported12.shaderFloat16;
	// FSR2 C2: the vendored VK backend emits depth-ONLY-aspect barriers on the sampled scene
	// depth, which a combined D24S8/D32S8 image only permits with separateDepthStencilLayouts
	// (core 1.2). Enable when supported; RunFsr2 refuses (once, with a warning) without it.
	haveSeparateDepthStencilLayouts = supported12.separateDepthStencilLayouts == VK_TRUE;
	enabled12.separateDepthStencilLayouts = haveSeparateDepthStencilLayouts ? VK_TRUE : VK_FALSE;
	// RR4 bindless materials (docs/rtx-reflections.md): descriptor indexing lets the RT passes sample
	// any resident texture from one variable-count set-2 array. All five bits are core Vulkan 1.2;
	// enable when the device reports them (guaranteed on our 1.4 floor). haveDescriptorIndexing gates
	// the set-2 layout + the pipeLayout's third set built later.
	haveDescriptorIndexing = supported12.runtimeDescriptorArray
		&& supported12.shaderSampledImageArrayNonUniformIndexing
		&& supported12.descriptorBindingPartiallyBound
		&& supported12.descriptorBindingSampledImageUpdateAfterBind
		&& supported12.descriptorBindingVariableDescriptorCount;
	if ( haveDescriptorIndexing ) {
		enabled12.runtimeDescriptorArray = VK_TRUE;
		enabled12.shaderSampledImageArrayNonUniformIndexing = VK_TRUE;
		enabled12.descriptorBindingPartiallyBound = VK_TRUE;
		enabled12.descriptorBindingSampledImageUpdateAfterBind = VK_TRUE;
		enabled12.descriptorBindingVariableDescriptorCount = VK_TRUE;
	}
	enabled13.pNext = &enabled12;

	VkPhysicalDeviceVulkan11Features &enabled11 = e.enabled11;
	enabled11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
	enabled11.storageBuffer16BitAccess = supported11.storageBuffer16BitAccess;
	enabled11.uniformAndStorageBuffer16BitAccess = supported11.uniformAndStorageBuffer16BitAccess;
	enabled12.pNext = &enabled11;

	// R2 ray-query foundation: enable the RT trio when the extensions AND both features AND BDA
	// (AS builds consume raw device addresses) are all present. One flag gates every RT feature
	// downstream; device creation is byte-identical on hardware that lacks any piece.
	haveRayQuery = haveAccelExt && haveRayQueryExt && haveDeferredOpsExt
		&& supportedAccel.accelerationStructure == VK_TRUE
		&& supportedRq.rayQuery == VK_TRUE
		&& haveBufferDeviceAddress;
	VkPhysicalDeviceAccelerationStructureFeaturesKHR &enabledAccel = e.enabledAccel;
	enabledAccel.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR;
	VkPhysicalDeviceRayQueryFeaturesKHR &enabledRq = e.enabledRq;
	enabledRq.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR;
	if ( haveRayQuery ) {
		enabledAccel.accelerationStructure = VK_TRUE;
		enabledRq.rayQuery = VK_TRUE;
		enabled11.pNext = &enabledAccel;
		enabledAccel.pNext = &enabledRq;
		devExts[devExtCount++] = VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME;
		devExts[devExtCount++] = VK_KHR_RAY_QUERY_EXTENSION_NAME;
		devExts[devExtCount++] = VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME;
	}

	// H2b: enable quad derivatives in compute when present — NRD's shaders require it
	// (NRD_SUPPORTS_QUAD_INTRINSICS=1 in the vendored SPIR-V). Device creation is
	// unchanged on hardware without the extension; NrdCreate refuses there.
	haveComputeDerivatives = haveComputeDerivExt && supportedCsd.computeDerivativeGroupQuads == VK_TRUE;
	VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR &enabledCsd = e.enabledCsd;
	enabledCsd.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_KHR;
	if ( haveComputeDerivatives ) {
		enabledCsd.computeDerivativeGroupQuads = VK_TRUE;
		enabledCsd.computeDerivativeGroupLinear = supportedCsd.computeDerivativeGroupLinear;
		enabledCsd.pNext = enabled11.pNext;
		enabled11.pNext = &enabledCsd;
		devExts[devExtCount++] = VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME;
	}

	// VK_EXT_memory_budget: no feature struct, just the extension; VMA reads the OS budget through it.
	haveMemoryBudget = haveMemoryBudgetExt;
	if ( haveMemoryBudget ) {
		devExts[devExtCount++] = VK_EXT_MEMORY_BUDGET_EXTENSION_NAME;
	}
	// VK_NV_device_diagnostic_checkpoints: no feature struct; the markers cost ~nothing and only stamp while
	// r_vkCrashLogging is on, so enable it whenever the driver offers it.
	if ( haveCheckpoints ) {
		devExts[devExtCount++] = VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME;
	}
	// VK_KHR_pipeline_executable_properties (r_vkPipelineStats, docs/rtx-irradiance-cache.md G0): a feature bit + the
	// extension. No behaviour change until a pipeline is created with the capture-statistics bit, which only the
	// pipelines the cvar names get - so enabling it whenever the driver offers it is free.
	havePipelineExecProps = havePipelineExecPropsExt && supportedPep.pipelineExecutableInfo == VK_TRUE;
	VkPhysicalDevicePipelineExecutablePropertiesFeaturesKHR &enabledPep = e.enabledPep;
	enabledPep.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_EXECUTABLE_PROPERTIES_FEATURES_KHR;
	if ( havePipelineExecProps ) {
		enabledPep.pipelineExecutableInfo = VK_TRUE;
		enabledPep.pNext = enabled11.pNext;
		enabled11.pNext = &enabledPep;
		devExts[devExtCount++] = VK_KHR_PIPELINE_EXECUTABLE_PROPERTIES_EXTENSION_NAME;
	}
	// DLSS (docs/dlss.md): the NGX runtime needs its device extensions on the device it runs on. Enabled only on an
	// NVIDIA GPU whose driver ships NGX and offers every one of them (+ the BDA feature, already on): none of them
	// changes a draw, so the frame is unchanged; NGX itself only starts on first use (r_dlssTest / r_dlss).
	const bool ngxDevice = ngx.CoreLoaded() && physProps.vendorID == 0x10DE && haveBufferDeviceAddress
		&& p.ngxDeviceExtsOffered == NgxRuntime::NumDeviceExtensions();
	if ( ngxDevice ) {
		for ( int n = 0; n < NgxRuntime::NumDeviceExtensions(); n++ ) {
			devExts[devExtCount++] = NgxRuntime::DeviceExtension( n );
		}
	}
	ngx.SetDeviceReady( ngxDevice );

	// NVIDIA Reflex (r_lowLatency, docs/low-latency.md): VK_NV_low_latency2 needs present ids (VK_KHR_present_id + its
	// feature) and a timeline semaphore for vkLatencySleepNV. Enabled when all are there; none changes a frame - only a
	// swapchain created with latencyModeEnable (r_lowLatency on) does.
	haveReflex = p.haveLowLatency2Ext && p.havePresentIdExt && q.supportedPid.presentId == VK_TRUE
		&& q.supported12.timelineSemaphore == VK_TRUE;
	VkPhysicalDevicePresentIdFeaturesKHR &enabledPid = e.enabledPid;
	enabledPid.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR;
	if ( haveReflex ) {
		e.enabled12.timelineSemaphore = VK_TRUE;
		enabledPid.presentId = VK_TRUE;
		enabledPid.pNext = e.enabled11.pNext;
		e.enabled11.pNext = &enabledPid;
		devExts[devExtCount++] = VK_KHR_PRESENT_ID_EXTENSION_NAME;
		devExts[devExtCount++] = VK_NV_LOW_LATENCY_2_EXTENSION_NAME;
	}

	// AMD Anti-Lag (r_lowLatency): the extension + its antiLag feature, no other dependency. Inert until
	// vkAntiLagUpdateAMD is called with mode ON, which only happens while r_lowLatency is on.
	haveAntiLag = p.haveAntiLagExt && q.supportedAl.antiLag == VK_TRUE;
	VkPhysicalDeviceAntiLagFeaturesAMD &enabledAl = e.enabledAl;
	enabledAl.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ANTI_LAG_FEATURES_AMD;
	if ( haveAntiLag ) {
		enabledAl.antiLag = VK_TRUE;
		enabledAl.pNext = e.enabled11.pNext;
		e.enabled11.pNext = &enabledAl;
		devExts[devExtCount++] = VK_AMD_ANTI_LAG_EXTENSION_NAME;
	}
}

// the checkpoint, pipeline-statistics and acceleration-structure entry points (+ the AS scratch alignment); a failure drops the capability whole
void VulkanBackend::ResolveDeviceEntryPoints() {
	// NVIDIA Reflex (r_lowLatency): the three entry points + the timeline semaphore vkLatencySleepNV signals
	if ( haveReflex ) {
		pfnSetLatencySleepModeNV = (PFN_vkSetLatencySleepModeNV)vkGetDeviceProcAddr( device, "vkSetLatencySleepModeNV" );
		pfnLatencySleepNV = (PFN_vkLatencySleepNV)vkGetDeviceProcAddr( device, "vkLatencySleepNV" );
		pfnSetLatencyMarkerNV = (PFN_vkSetLatencyMarkerNV)vkGetDeviceProcAddr( device, "vkSetLatencyMarkerNV" );
		pfnGetLatencyTimingsNV = (PFN_vkGetLatencyTimingsNV)vkGetDeviceProcAddr( device, "vkGetLatencyTimingsNV" );	// r_lowLatencyStats (optional)
		VkSemaphoreTypeCreateInfo tci = {};
		tci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
		tci.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
		tci.initialValue = 0;
		VkSemaphoreCreateInfo sci = {};
		sci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
		sci.pNext = &tci;
		reflexSemValue = 0;
		if ( !pfnSetLatencySleepModeNV || !pfnLatencySleepNV || !pfnSetLatencyMarkerNV
				|| vkCreateSemaphore( device, &sci, NULL, &reflexSem ) != VK_SUCCESS ) {
			reflexSem = VK_NULL_HANDLE;
			haveReflex = false;
		}
		common->Printf( "VK: NVIDIA Reflex (VK_NV_low_latency2) %s\n",
			haveReflex ? "available (r_lowLatency)" : "entry points missing - unavailable" );
	}
	if ( haveAntiLag ) {
		pfnAntiLagUpdateAMD = (PFN_vkAntiLagUpdateAMD)vkGetDeviceProcAddr( device, "vkAntiLagUpdateAMD" );
		haveAntiLag = pfnAntiLagUpdateAMD != NULL;
		antiLagOn = false;
		antiLagInputFor = 0;
		common->Printf( "VK: AMD Anti-Lag (VK_AMD_anti_lag) %s\n",
			haveAntiLag ? "available (r_lowLatency)" : "entry point missing - unavailable" );
	}

	// R2: resolve the acceleration-structure entry points and the scratch-alignment limit.
	// If any entry point fails to resolve (broken loader/driver), drop the capability whole -
	// partial RT support is worse than none.
	if ( haveCheckpoints ) {
		pfnCmdSetCheckpointNV = (PFN_vkCmdSetCheckpointNV)vkGetDeviceProcAddr( device, "vkCmdSetCheckpointNV" );
		pfnGetQueueCheckpointDataNV = (PFN_vkGetQueueCheckpointDataNV)vkGetDeviceProcAddr( device, "vkGetQueueCheckpointDataNV" );
		haveCheckpoints = ( pfnCmdSetCheckpointNV != NULL && pfnGetQueueCheckpointDataNV != NULL );
		s_vkCheckpointBackend = haveCheckpoints ? this : NULL;
		common->Printf( "VK: diagnostic checkpoints %s (pass markers in the crash dump when r_vkCrashLogging is on)\n",
			haveCheckpoints ? "available" : "unavailable" );
	}
	if ( havePipelineExecProps ) {
		pfnGetPipelineExecutablePropertiesKHR = (PFN_vkGetPipelineExecutablePropertiesKHR)vkGetDeviceProcAddr( device, "vkGetPipelineExecutablePropertiesKHR" );
		pfnGetPipelineExecutableStatisticsKHR = (PFN_vkGetPipelineExecutableStatisticsKHR)vkGetDeviceProcAddr( device, "vkGetPipelineExecutableStatisticsKHR" );
		havePipelineExecProps = ( pfnGetPipelineExecutablePropertiesKHR != NULL && pfnGetPipelineExecutableStatisticsKHR != NULL );
		common->Printf( "VK: pipeline executable statistics %s (r_vkPipelineStats <shader name> + vid_restart prints registers / spills)\n",
			havePipelineExecProps ? "available" : "unavailable" );
	}
	if ( haveRayQuery ) {
		pfnGetAsBuildSizes = (PFN_vkGetAccelerationStructureBuildSizesKHR)
			vkGetDeviceProcAddr( device, "vkGetAccelerationStructureBuildSizesKHR" );
		pfnCreateAs = (PFN_vkCreateAccelerationStructureKHR)
			vkGetDeviceProcAddr( device, "vkCreateAccelerationStructureKHR" );
		pfnDestroyAs = (PFN_vkDestroyAccelerationStructureKHR)
			vkGetDeviceProcAddr( device, "vkDestroyAccelerationStructureKHR" );
		pfnCmdBuildAs = (PFN_vkCmdBuildAccelerationStructuresKHR)
			vkGetDeviceProcAddr( device, "vkCmdBuildAccelerationStructuresKHR" );
		pfnGetAsDeviceAddress = (PFN_vkGetAccelerationStructureDeviceAddressKHR)
			vkGetDeviceProcAddr( device, "vkGetAccelerationStructureDeviceAddressKHR" );
		if ( !pfnGetAsBuildSizes || !pfnCreateAs || !pfnDestroyAs || !pfnCmdBuildAs || !pfnGetAsDeviceAddress ) {
			common->Warning( "VK: acceleration-structure entry points failed to resolve - ray query disabled" );
			haveRayQuery = false;
		} else {
			VkPhysicalDeviceAccelerationStructurePropertiesKHR asProps = {};
			asProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR;
			VkPhysicalDeviceProperties2 props2 = {};
			props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
			props2.pNext = &asProps;
			vkGetPhysicalDeviceProperties2( physical, &props2 );
			if ( asProps.minAccelerationStructureScratchOffsetAlignment > 0 ) {
				asScratchAlignment = asProps.minAccelerationStructureScratchOffsetAlignment;
			}
		}
	}
	common->Printf( "VK: ray query %s\n", haveRayQuery
		? "available (KHR_acceleration_structure + KHR_ray_query)"
		: "not available - RT features disabled" );
}

// the VMA allocator (BDA + OS memory budget when enabled)
bool VulkanBackend::CreateVma() {
	VmaAllocatorCreateInfo aci = {};
	aci.physicalDevice = physical;
	aci.device = device;
	aci.instance = instance;
	aci.vulkanApiVersion = VK_API_VERSION_1_4;
	// must match the enabled feature + the buffer usage bit (Phase 3.2b BDA); VMA needs this to
	// pass VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT / the alloc flag through to buffer creation.
	if ( haveBufferDeviceAddress ) {
		aci.flags |= VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT;
	}
	// let VMA read the OS-level VRAM budget (VkPhysicalDeviceMemoryBudgetPropertiesEXT) instead of its
	// 80%-of-heap fallback; BeginFrame calls vmaSetCurrentFrameIndex each frame to refresh it
	if ( haveMemoryBudget ) {
		aci.flags |= VMA_ALLOCATOR_CREATE_EXT_MEMORY_BUDGET_BIT;
	}
	if ( !vkCheck( vmaCreateAllocator( &aci, &vma ), "vmaCreateAllocator" ) ) {
		return false;
	}
	common->Printf( "VK: VRAM budget source: %s\n",
		haveMemoryBudget ? "VK_EXT_memory_budget (OS-level free VRAM)" : "VMA heuristic (80%% of heap)" );
	return true;
}

/*
====================
VulkanBackend::CreateDeviceAndVma
====================
*/
bool VulkanBackend::CreateDeviceAndVma() {
	float prio = 1.0f;
	VkDeviceQueueCreateInfo queues[2] = {};
	uint32_t queueCount = 0;

	queues[queueCount].sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
	queues[queueCount].queueFamilyIndex = gfxFamily;
	queues[queueCount].queueCount = 1;
	queues[queueCount].pQueuePriorities = &prio;
	queueCount++;
	if ( presentFamily != gfxFamily ) {
		queues[queueCount] = queues[0];
		queues[queueCount].queueFamilyIndex = presentFamily;
		queueCount++;
	}

	const char *devExts[20] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };	// swapchain + up to 7 optional + 4 for DLSS (docs/dlss.md) + 2 for Reflex + 1 for Anti-Lag
	uint32_t devExtCount = 1;

	devExtProbe_t ext;
	memset( &ext, 0, sizeof( ext ) );
	ProbeDeviceExtensions( ext );
	devFeatureQuery_t q;
	memset( &q, 0, sizeof( q ) );
	QueryDeviceFeatures( ext, q );
	devFeatureEnable_t e;
	memset( &e, 0, sizeof( e ) );
	EnableDeviceFeatures( ext, q, e, devExts, devExtCount );

	VkDeviceCreateInfo dci = {};
	dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
	dci.pNext = &e.enabled13;
	dci.queueCreateInfoCount = queueCount;
	dci.pQueueCreateInfos = queues;
	dci.enabledExtensionCount = devExtCount;
	dci.ppEnabledExtensionNames = devExts;
	dci.pEnabledFeatures = &e.enabled;

	if ( !vkCheck( vkCreateDevice( physical, &dci, NULL, &device ), "vkCreateDevice" ) ) {
		return false;
	}
	vkGetDeviceQueue( device, gfxFamily, 0, &gfxQueue );
	vkGetDeviceQueue( device, presentFamily, 0, &presentQueue );

	ResolveDeviceEntryPoints();

	return CreateVma();
}

/*
====================
VulkanBackend::QueryDrawableSize
====================
*/
void VulkanBackend::QueryDrawableSize( int &w, int &h ) {
	SDL_Window *win = (SDL_Window *)GLimp_GetSDLWindow();
	w = h = 0;
	if ( win == NULL ) {
		return;
	}
#if SDL_VERSION_ATLEAST(3, 0, 0)
	SDL_GetWindowSizeInPixels( win, &w, &h );
#else
	SDL_Vulkan_GetDrawableSize( win, &w, &h );
#endif
}

/*
====================
VulkanBackend::PickPresentMode

r_swapInterval semantics carried over from GL: 1+ = vsync (FIFO, always
available), 0 = off (IMMEDIATE, else MAILBOX, else FIFO), negative = adaptive
(FIFO_RELAXED, else FIFO).
====================
*/
VkPresentModeKHR VulkanBackend::PickPresentMode() {
	uint32_t count = 0;
	vkGetPhysicalDeviceSurfacePresentModesKHR( physical, surface, &count, NULL );
	std::vector<VkPresentModeKHR> modes( count );
	vkGetPhysicalDeviceSurfacePresentModesKHR( physical, surface, &count, modes.data() );

	const int interval = r_swapInterval.GetInteger();
	VkPresentModeKHR want[3];
	int wantCount = 0;
	if ( interval == 0 ) {
		want[wantCount++] = VK_PRESENT_MODE_IMMEDIATE_KHR;
		want[wantCount++] = VK_PRESENT_MODE_MAILBOX_KHR;
	} else if ( interval < 0 ) {
		want[wantCount++] = VK_PRESENT_MODE_FIFO_RELAXED_KHR;
	}
	want[wantCount++] = VK_PRESENT_MODE_FIFO_KHR;		// guaranteed

	for ( int i = 0; i < wantCount; i++ ) {
		for ( uint32_t m = 0; m < count; m++ ) {
			if ( modes[m] == want[i] ) {
				return want[i];
			}
		}
	}
	return VK_PRESENT_MODE_FIFO_KHR;
}

/*
====================
VulkanBackend::CreateSwapchain
====================
*/
bool VulkanBackend::CreateSwapchain() {
	VkSurfaceCapabilitiesKHR caps;
	if ( !vkCheck( vkGetPhysicalDeviceSurfaceCapabilitiesKHR( physical, surface, &caps ),
	               "vkGetPhysicalDeviceSurfaceCapabilitiesKHR" ) ) {
		return false;
	}

	// extent: surface-decided, else the drawable size clamped to the caps
	VkExtent2D extent = caps.currentExtent;
	if ( extent.width == 0xFFFFFFFFu ) {
		int w, h;
		QueryDrawableSize( w, h );
		uint32_t uw = w > 0 ? (uint32_t)w : 0;
		uint32_t uh = h > 0 ? (uint32_t)h : 0;
		extent.width  = uw < caps.minImageExtent.width  ? caps.minImageExtent.width
		              : ( uw > caps.maxImageExtent.width  ? caps.maxImageExtent.width  : uw );
		extent.height = uh < caps.minImageExtent.height ? caps.minImageExtent.height
		              : ( uh > caps.maxImageExtent.height ? caps.maxImageExtent.height : uh );
	}
	if ( extent.width == 0 || extent.height == 0 ) {
		// minimized: nothing to create; BeginFrame skips until we have area
		swapExtent = extent;
		return true;
	}

	// format: prefer BGRA8 UNORM + sRGB colorspace (the LDR pipeline stays
	// non-sRGB-encoded, matching GL's default framebuffer)
	uint32_t fmtCount = 0;
	vkGetPhysicalDeviceSurfaceFormatsKHR( physical, surface, &fmtCount, NULL );
	std::vector<VkSurfaceFormatKHR> formats( fmtCount );
	vkGetPhysicalDeviceSurfaceFormatsKHR( physical, surface, &fmtCount, formats.data() );
	if ( fmtCount == 0 ) {
		common->Warning( "VK: surface reports no formats" );
		return false;			// nothing to pick; formats[0] would be an out-of-bounds read
	}
	VkSurfaceFormatKHR pick = formats[0];
	for ( uint32_t i = 0; i < fmtCount; i++ ) {
		if ( ( formats[i].format == VK_FORMAT_B8G8R8A8_UNORM || formats[i].format == VK_FORMAT_R8G8B8A8_UNORM )
			&& formats[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR ) {
			pick = formats[i];
			break;
		}
	}

	if ( ( caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT ) == 0 ) {
		common->Warning( "VK: surface doesn't support TRANSFER_DST (blit presentation)" );
		return false;
	}

	uint32_t imageCount = caps.minImageCount + 1;
	if ( caps.maxImageCount > 0 && imageCount > caps.maxImageCount ) {
		imageCount = caps.maxImageCount;
	}

	VkPresentModeKHR presentMode = PickPresentMode();
	appliedSwapInterval = r_swapInterval.GetInteger();		// the value this present mode was chosen for

	VkSwapchainCreateInfoKHR sci = {};
	sci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
	sci.surface = surface;
	sci.minImageCount = imageCount;
	sci.imageFormat = pick.format;
	sci.imageColorSpace = pick.colorSpace;
	sci.imageExtent = extent;
	sci.imageArrayLayers = 1;
	sci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
	uint32_t families[2] = { gfxFamily, presentFamily };
	if ( gfxFamily != presentFamily ) {
		sci.imageSharingMode = VK_SHARING_MODE_CONCURRENT;
		sci.queueFamilyIndexCount = 2;
		sci.pQueueFamilyIndices = families;
	} else {
		sci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
	}
	sci.preTransform = caps.currentTransform;
	sci.compositeAlpha = ( caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR )
		? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR : VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
	sci.presentMode = presentMode;
	sci.clipped = VK_TRUE;
	// NVIDIA Reflex (r_lowLatency): the swapchain opts in only while the cvar is on, so off leaves it as before
	// r_lowLatencyStats alone also opts in (markers + timings, sleep mode off) so latency can be read with it off
	appliedLowLatency = r_lowLatency.GetInteger();
	appliedLowLatencyStats = r_lowLatencyStats.GetBool();
	VkSwapchainLatencyCreateInfoNV latencyCi = {};
	latencyCi.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_LATENCY_CREATE_INFO_NV;
	latencyCi.latencyModeEnable = VK_TRUE;
	const bool wantLatency = haveReflex && ( appliedLowLatency > 0 || appliedLowLatencyStats );
	if ( wantLatency ) {
		sci.pNext = &latencyCi;
	}
	VkSwapchainKHR oldChain = swapchain;
	sci.oldSwapchain = oldChain;

	VkSwapchainKHR newChain = VK_NULL_HANDLE;
	if ( !vkCheck( vkCreateSwapchainKHR( device, &sci, NULL, &newChain ), "vkCreateSwapchainKHR" ) ) {
		return false;
	}
	// drop the per-image semaphores of the old chain, then the retired chain
	// itself (retiring via oldSwapchain does not free the handle). The callers
	// have the device idle here (Init / RecreateSwapchain), so this is safe.
	DestroySwapchain( false );
	if ( oldChain != VK_NULL_HANDLE ) {
		vkDestroySwapchainKHR( device, oldChain, NULL );
	}
	swapchain = newChain;
	swapFormat = pick.format;
	swapExtent = extent;
	swapchainLatency = wantLatency;
	reflexMarked = 0;
	reflexSleptFor = 0;
	if ( swapchainLatency ) {
		ApplyReflexSleepMode( true );
	}

	uint32_t actualCount = 0;
	vkGetSwapchainImagesKHR( device, swapchain, &actualCount, NULL );
	swapImages.resize( actualCount );
	vkGetSwapchainImagesKHR( device, swapchain, &actualCount, swapImages.data() );

	releaseSems.resize( actualCount );
	for ( uint32_t i = 0; i < actualCount; i++ ) {
		VkSemaphoreCreateInfo si = {};
		si.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
		if ( !vkCheck( vkCreateSemaphore( device, &si, NULL, &releaseSems[i] ), "vkCreateSemaphore" ) ) {
			return false;
		}
	}

	const char *modeStr =
		presentMode == VK_PRESENT_MODE_IMMEDIATE_KHR ? "IMMEDIATE" :
		presentMode == VK_PRESENT_MODE_MAILBOX_KHR ? "MAILBOX" :
		presentMode == VK_PRESENT_MODE_FIFO_RELAXED_KHR ? "FIFO_RELAXED" : "FIFO";
	common->Printf( "VK: swapchain %ux%u, %u images, %s (r_swapInterval %d)\n",
		extent.width, extent.height, actualCount, modeStr, r_swapInterval.GetInteger() );

	// M6: rebuild the ImGui swapchain targets when ImGui is (or was) up
	if ( imguiPass != VK_NULL_HANDLE && !CreateImGuiTargets() ) {
		return false;
	}
	return true;
}

/*
====================
VulkanBackend::DestroySwapchain
====================
*/
void VulkanBackend::DestroySwapchain( bool destroyHandle ) {
	DestroyImGuiTargets();		// per-swap-image views/framebuffers (pass survives)
	for ( size_t i = 0; i < releaseSems.size(); i++ ) {
		vkDestroySemaphore( device, releaseSems[i], NULL );
	}
	releaseSems.clear();
	swapImages.clear();
	if ( destroyHandle && swapchain != VK_NULL_HANDLE ) {
		vkDestroySwapchainKHR( device, swapchain, NULL );
		swapchain = VK_NULL_HANDLE;
	}
}

/*
====================
VulkanBackend::CreateSceneTargets

The offscreen scene image pair (RGBA8 color + D24/32S8 depth-stencil) at the
swapchain extent, plus the clear/load render pass variants and the framebuffer
(compatible with both variants).
====================
*/
bool VulkanBackend::CreateSceneTargets() {
	DestroySceneTargets();

	if ( swapExtent.width == 0 || swapExtent.height == 0 ) {
		return true;	// minimized; created on first real frame
	}

	// depth-stencil format: D24S8 where supported (NVIDIA), else D32S8 (AMD).
	// Must also support SAMPLED: FSR2 and depth-based effects sample the scene /
	// render-target depth attachment directly through a depth-aspect view (the
	// VK_IMAGE_USAGE_SAMPLED_BIT added to both depth images below), which is only
	// legal for a format advertising VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT.
	const VkFormatFeatureFlags dsNeed = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT
	                                  | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
	sceneDepthFormat = VK_FORMAT_D24_UNORM_S8_UINT;
	VkFormatProperties fp;
	vkGetPhysicalDeviceFormatProperties( physical, sceneDepthFormat, &fp );
	if ( ( fp.optimalTilingFeatures & dsNeed ) != dsNeed ) {
		sceneDepthFormat = VK_FORMAT_D32_SFLOAT_S8_UINT;
	}

	// color image
	VkImageCreateInfo ici = {};
	ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
	ici.imageType = VK_IMAGE_TYPE_2D;
	ici.format = VK_FORMAT_R8G8B8A8_UNORM;
	ici.extent.width = swapExtent.width;
	ici.extent.height = swapExtent.height;
	ici.extent.depth = 1;
	ici.mipLevels = 1;
	ici.arrayLayers = 1;
	ici.samples = VK_SAMPLE_COUNT_1_BIT;
	ici.tiling = VK_IMAGE_TILING_OPTIMAL;
	ici.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
	ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

	VmaAllocationCreateInfo vci = {};
	vci.usage = VMA_MEMORY_USAGE_AUTO;
	if ( !vkCheck( vmaCreateImage( vma, &ici, &vci, &sceneColor, &sceneColorAlloc, NULL ), "vmaCreateImage(scene color)" ) ) {
		return false;
	}

	VkImageViewCreateInfo vwi = {};
	vwi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
	vwi.image = sceneColor;
	vwi.viewType = VK_IMAGE_VIEW_TYPE_2D;
	vwi.format = ici.format;
	vwi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	vwi.subresourceRange.levelCount = 1;
	vwi.subresourceRange.layerCount = 1;
	if ( !vkCheck( vkCreateImageView( device, &vwi, NULL, &sceneColorView ), "vkCreateImageView(scene color)" ) ) {
		return false;
	}

	// depth-stencil image (TRANSFER_SRC: the M5 _currentDepth capture copy;
	// SAMPLED: FSR2 / depth-based effects sample it through a depth-aspect view)
	ici.format = sceneDepthFormat;
	ici.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT
	          | VK_IMAGE_USAGE_SAMPLED_BIT;
	if ( !vkCheck( vmaCreateImage( vma, &ici, &vci, &sceneDepth, &sceneDepthAlloc, NULL ), "vmaCreateImage(scene depth)" ) ) {
		return false;
	}
	vwi.image = sceneDepth;
	vwi.format = sceneDepthFormat;
	vwi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
	if ( !vkCheck( vkCreateImageView( device, &vwi, NULL, &sceneDepthView ), "vkCreateImageView(scene depth)" ) ) {
		return false;
	}

	// render passes: clear-all / load-all / clear-DS-keep-color variants,
	// color always ends TRANSFER_SRC for the present blit
	for ( int variant = 0; variant < 3; variant++ ) {
		const bool isClear = ( variant == 0 );
		const bool clearDS = ( variant == 2 );

		VkAttachmentDescription atts[2] = {};
		atts[0].format = VK_FORMAT_R8G8B8A8_UNORM;
		atts[0].samples = VK_SAMPLE_COUNT_1_BIT;
		atts[0].loadOp = isClear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
		atts[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
		atts[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
		atts[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
		atts[0].initialLayout = isClear ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
		atts[0].finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;

		const bool dsClears = isClear || clearDS;
		atts[1].format = sceneDepthFormat;
		atts[1].samples = VK_SAMPLE_COUNT_1_BIT;
		atts[1].loadOp = dsClears ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
		atts[1].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
		atts[1].stencilLoadOp = dsClears ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
		atts[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;
		atts[1].initialLayout = dsClears ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
		atts[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

		VkAttachmentReference colorRef = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
		VkAttachmentReference depthRef = { 1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };

		VkSubpassDescription sub = {};
		sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
		sub.colorAttachmentCount = 1;
		sub.pColorAttachments = &colorRef;
		sub.pDepthStencilAttachment = &depthRef;

		// prior blit read → attachment writes; attachment writes → next blit read
		VkSubpassDependency deps[2] = {};
		deps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
		deps[0].dstSubpass = 0;
		deps[0].srcStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
		deps[0].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
		deps[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT
		                     | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
		deps[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
		deps[1].srcSubpass = 0;
		deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
		deps[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
		deps[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
		deps[1].dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
		deps[1].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;

		VkRenderPassCreateInfo rpi = {};
		rpi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
		rpi.attachmentCount = 2;
		rpi.pAttachments = atts;
		rpi.subpassCount = 1;
		rpi.pSubpasses = &sub;
		rpi.dependencyCount = 2;
		rpi.pDependencies = deps;

		VkRenderPass *dst = isClear ? &passClear : ( clearDS ? &passClearDS : &passLoad );
		if ( !vkCheck( vkCreateRenderPass( device, &rpi, NULL, dst ), "vkCreateRenderPass" ) ) {
			return false;
		}
	}

	VkImageView views[2] = { sceneColorView, sceneDepthView };
	VkFramebufferCreateInfo fbi = {};
	fbi.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
	fbi.renderPass = passClear;
	fbi.attachmentCount = 2;
	fbi.pAttachments = views;
	fbi.width = swapExtent.width;
	fbi.height = swapExtent.height;
	fbi.layers = 1;
	if ( !vkCheck( vkCreateFramebuffer( device, &fbi, NULL, &sceneFb ), "vkCreateFramebuffer" ) ) {
		return false;
	}

	sceneExtent = swapExtent;
	sceneEverWritten = false;
	common->Printf( "VK: scene target %ux%u RGBA8 + %s\n", swapExtent.width, swapExtent.height,
		sceneDepthFormat == VK_FORMAT_D24_UNORM_S8_UINT ? "D24S8" : "D32S8" );
	return true;
}

/*
====================
VulkanBackend::DestroySceneTargets
====================
*/
void VulkanBackend::DestroySceneTargets() {
	if ( sceneFb )         { vkDestroyFramebuffer( device, sceneFb, NULL ); sceneFb = VK_NULL_HANDLE; }
	if ( passClear )       { vkDestroyRenderPass( device, passClear, NULL ); passClear = VK_NULL_HANDLE; }
	if ( passLoad )        { vkDestroyRenderPass( device, passLoad, NULL ); passLoad = VK_NULL_HANDLE; }
	if ( passClearDS )     { vkDestroyRenderPass( device, passClearDS, NULL ); passClearDS = VK_NULL_HANDLE; }
	if ( sceneColorView )  { vkDestroyImageView( device, sceneColorView, NULL ); sceneColorView = VK_NULL_HANDLE; }
	if ( sceneDepthView )  { vkDestroyImageView( device, sceneDepthView, NULL ); sceneDepthView = VK_NULL_HANDLE; }
	if ( sceneColor )      { vmaDestroyImage( vma, sceneColor, sceneColorAlloc ); sceneColor = VK_NULL_HANDLE; sceneColorAlloc = NULL; }
	// the merged-normal framebuffer binds sceneDepthView when HDR is off; forget the cached depth
	// identity so the next BeginNormalPrepass rebuilds it rather than matching a reused handle value
	// and keeping a framebuffer bound to the destroyed depth view (device is idle at every caller).
	if ( sceneDepth != VK_NULL_HANDLE && sceneDepth == mergeNormalFbDepth ) {
		mergeNormalFbDepth = VK_NULL_HANDLE;
	}
	if ( sceneDepth )      { vmaDestroyImage( vma, sceneDepth, sceneDepthAlloc ); sceneDepth = VK_NULL_HANDLE; sceneDepthAlloc = NULL; }
	sceneExtent.width = sceneExtent.height = 0;
}

/*
====================
VulkanBackend::CreateFrameSlots
====================
*/
bool VulkanBackend::CreateFrameSlots() {
	for ( int i = 0; i < FRAMES_IN_FLIGHT; i++ ) {
		VkCommandPoolCreateInfo pci = {};
		pci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
		pci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
		pci.queueFamilyIndex = gfxFamily;
		if ( !vkCheck( vkCreateCommandPool( device, &pci, NULL, &frames[i].pool ), "vkCreateCommandPool" ) ) {
			return false;
		}
		VkCommandBufferAllocateInfo cai = {};
		cai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
		cai.commandPool = frames[i].pool;
		cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		cai.commandBufferCount = 1;
		if ( !vkCheck( vkAllocateCommandBuffers( device, &cai, &frames[i].cb ), "vkAllocateCommandBuffers" ) ) {
			return false;
		}
		VkFenceCreateInfo fci = {};
		fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
		fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
		if ( !vkCheck( vkCreateFence( device, &fci, NULL, &frames[i].fence ), "vkCreateFence" ) ) {
			return false;
		}
		VkSemaphoreCreateInfo si = {};
		si.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
		if ( !vkCheck( vkCreateSemaphore( device, &si, NULL, &frames[i].acquireSem ), "vkCreateSemaphore" ) ) {
			return false;
		}
	}
	return true;
}

/*
====================
VulkanBackend::DestroyFrameSlots
====================
*/
void VulkanBackend::DestroyFrameSlots() {
	for ( int i = 0; i < FRAMES_IN_FLIGHT; i++ ) {
		if ( frames[i].pool )       { vkDestroyCommandPool( device, frames[i].pool, NULL ); }
		if ( frames[i].fence )      { vkDestroyFence( device, frames[i].fence, NULL ); }
		if ( frames[i].acquireSem ) { vkDestroySemaphore( device, frames[i].acquireSem, NULL ); }
		memset( &frames[i], 0, sizeof( frames[i] ) );
	}
}

/*
====================
VulkanBackend::RecreateSwapchain

Resize / present-mode change / out-of-date. Full stop (device idle) is fine
here: this is a rare event and M-milestone code favors obviously-correct.
====================
*/
bool VulkanBackend::RecreateSwapchain() {
	vkDeviceWaitIdle( device );
	if ( !CreateSwapchain() ) {
		swapchainDirty = true;		// stay dirty so the next frame retries (the acquire path doesn't otherwise)
		return false;
	}
	if ( swapExtent.width != sceneExtent.width || swapExtent.height != sceneExtent.height ) {
		if ( !CreateSceneTargets() ) {
			swapchainDirty = true;
			return false;
		}
	}
	swapchainDirty = false;
	return true;
}

/*
====================
VulkanBackend::FillGlConfig
====================
*/
void VulkanBackend::FillGlConfig() {
	const char *vendor = "unknown";
	switch ( physProps.vendorID ) {
		case 0x10DE: vendor = "NVIDIA"; break;
		case 0x1002: vendor = "AMD"; break;
		case 0x8086: vendor = "Intel"; break;
		case 0x13B5: vendor = "ARM"; break;
		case 0x5143: vendor = "Qualcomm"; break;
		case 0x10005: vendor = "Mesa (lavapipe)"; break;
	}
	idStr::snPrintf( vkVendorStr, sizeof( vkVendorStr ), "%s (0x%04x)", vendor, physProps.vendorID );
	idStr::snPrintf( vkRendererStr, sizeof( vkRendererStr ), "%s", physProps.deviceName );
	idStr::snPrintf( vkVersionStr, sizeof( vkVersionStr ), "Vulkan %u.%u.%u (driver %u.%u.%u)",
		VK_API_VERSION_MAJOR( physProps.apiVersion ), VK_API_VERSION_MINOR( physProps.apiVersion ),
		VK_API_VERSION_PATCH( physProps.apiVersion ),
		VK_API_VERSION_MAJOR( physProps.driverVersion ), VK_API_VERSION_MINOR( physProps.driverVersion ),
		VK_API_VERSION_PATCH( physProps.driverVersion ) );

	glConfig.vendor_string = vkVendorStr;
	glConfig.renderer_string = vkRendererStr;
	glConfig.version_string = vkVersionStr;
	glConfig.maxTextureSize = (int)physProps.limits.maxImageDimension2D;
	glConfig.maxCubeMapSize = (int)physProps.limits.maxImageDimensionCube;
	// Anisotropic filtering: the shared image manager and the settings menu read these GL-named
	// fields to clamp image_anisotropy and to decide whether to offer the slider. On VK they must
	// come from the device (sampler anisotropy is optional), not the never-populated GL defaults —
	// without this the menu greys the slider out ("not supported") and ChangeTextureFilter clamps
	// textureAnisotropy back to 1, so VK samplers never get any anisotropy at all.
	glConfig.anisotropicAvailable = haveAnisotropy;
	glConfig.maxTextureAnisotropy = haveAnisotropy ? physProps.limits.maxSamplerAnisotropy : 1.0f;
	// re-adopt the live anisotropy on the first frame after (re)init instead of forcing a rebuild
	appliedAnisotropy = -1.0f;

	VkPhysicalDeviceMemoryProperties mem;
	vkGetPhysicalDeviceMemoryProperties( physical, &mem );
	VkDeviceSize local = 0;
	for ( uint32_t i = 0; i < mem.memoryHeapCount; i++ ) {
		if ( mem.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT ) {
			local += mem.memoryHeaps[i].size;
		}
	}
	glConfig.vidMemMB = (int)( local / ( 1024 * 1024 ) );
}

/*
====================
VulkanBackend::Init

Runs with the SDL Vulkan window live (R_InitOpenGL), and again after every
vid_restart from a clean Shutdown().
====================
*/
bool VulkanBackend::Init() {
	if ( instance != VK_NULL_HANDLE ) {
		common->Warning( "VK: Init called while already initialized" );
		return true;
	}
	vkValidationErrors = 0;
	// Clear any device-lost latch from a previous session so a vid_restart after a device
	// loss actually recovers (BeginFrame/EndFrame/etc. bail while vkDeviceDead is set).
	vkDeviceDead = false;
	vkCrashDumpWritten = false;
	vkDeviceLostNoticeShown = false;
	{
		std::lock_guard<std::mutex> lock( vkDebugMsgMutex );
		vkDebugMsgHistory.clear();
	}

	if ( !CreateInstance() || !PickPhysicalDevice() || !CreateDeviceAndVma() ) {
		Shutdown();
		return false;
	}
	CreatePipelineCache();		// non-fatal: pipelines still build cold if this fails
	if ( !CreateSwapchain() || !CreateSceneTargets() || !CreateFrameSlots() || !CreateM2Resources() ) {
		Shutdown();
		return false;
	}

	FillGlConfig();

	frameIndex = 0;
	frameOpen = skipFrame = insideScenePass = sceneWritten = false;
	fakePassDepth = 0;
	swapchainDirty = false;

	common->Printf( "VK: backend up - %s, %d MB VRAM, max tex %d\n",
		glConfig.renderer_string, glConfig.vidMemMB, glConfig.maxTextureSize );

	// Register developer console command to force a Vulkan crash-state dump into the save path.
	// Registered here (after successful backend bring-up) so cmdSystem is available.
	cmdSystem->AddCommand( "vk_dump_state", Vk_ForceCrashDump_f, CMD_FL_RENDERER, "Force a Vulkan crash-state dump to dudelog-crash-*.txt (dev)" );
	s_vkMemReportBackend = this;
	cmdSystem->AddCommand( "vkMemReport", Vk_MemReport_f, CMD_FL_RENDERER, "Vulkan memory heaps, the CPU-visible VRAM window (Resizable BAR) and the GPU-read buffers that landed in system RAM" );

	return true;
}

/*
====================
VulkanBackend::Shutdown

Called by RB_RHI_Shutdown() before GLimp destroys the window (vid_restart and
full shutdown), so the surface never outlives the window. Safe on a partial
init (failed bring-up) and when never initialized.
====================
*/
void VulkanBackend::Shutdown() {
	if ( instance == VK_NULL_HANDLE ) {
		return;
	}
	if ( device != VK_NULL_HANDLE ) {
		vkDeviceWaitIdle( device );
		SavePipelineCache();		// persist this session's compiles before teardown
	}
	{	// the session's buffers that went to system RAM (CreateBuffer's warnings), one line for logs and benches
		idStr spilled;
		for ( int u = 0; u < 16; u++ ) {
			if ( u != BU_STORAGE && hostPlacedWarnings[u] > 0 ) {
				spilled += va( "%s%d %s", spilled.Length() ? ", " : "", hostPlacedWarnings[u], Vk_BufferUsageName( (BufferUsage)u ) );
			}
		}
		if ( spilled.Length() ) {
			common->Printf( "VK: this session placed %s buffer(s) in system RAM instead of VRAM (see the warnings above; vkMemReport)\n", spilled.c_str() );
		}
	}

	// FSR2 (R1/C2): the context owns device pipelines/images; free while the device lives
	Fsr2DestroyContext( true );
	DlssDestroy( true );		// DLSS: the feature + output image, before NGX shuts down below

	// NRD (H2b): denoiser pipelines/pools must die before VMA/device too
	NrdDestroy( true );
	RtaoDestroyOutput();		// the H4 RTAO output image rides the same lifetime
	RtgiDestroyOutput();		// H6b: the RT GI denoised-radiance output rides the same lifetime
	RtgiDestroyBounceOutput();	// the separate bounce's pair too (r_rtReStirDIGiSeparate)
	NrdDestroyValidation();		// R0: the NRD validation overlay image too

	// R2: acceleration structures + their backing buffers must die before VMA/device
	DestroyRtScene();

	// M6: ImGui device objects must die before the device. Normally sys_imgui
	// shuts down first (it calls ImGuiShutdown through the glue); this is the
	// safety net for partial-teardown orders.
	ImGuiShutdown();
	if ( imguiPass != VK_NULL_HANDLE ) {
		vkDestroyRenderPass( device, imguiPass, NULL );
		imguiPass = VK_NULL_HANDLE;
		imguiPassFormat = VK_FORMAT_UNDEFINED;
	}

	// Free the frame command buffers (via their pools) BEFORE the buffer/image
	// sweeps. After vkDeviceWaitIdle their GPU work is done, but they're still in
	// the recorded state, holding references to this level's persistent static
	// buffers; the validation layer only releases those on command-buffer *free*
	// (not reset), so destroying the buffers first intermittently trips
	// VUID-vkDestroyBuffer-buffer-00922 on a clean quit. DestroyM2Resources never
	// touches the frame slots, so this reorder is safe.
	DestroyFrameSlots();
	if ( device != VK_NULL_HANDLE ) {
		DestroyM2Resources();
	}
	DestroySceneTargets();
	DestroySwapchain( true );
	if ( diskPipelineCache != VK_NULL_HANDLE ) {
		vkDestroyPipelineCache( device, diskPipelineCache, NULL );
		diskPipelineCache = VK_NULL_HANDLE;
	}
	if ( device )  { ngx.Shutdown( device ); }		// DLSS: NGX lets go of the device before it dies (the core stays loaded)
	if ( device && reflexSem != VK_NULL_HANDLE ) {
		vkDestroySemaphore( device, reflexSem, NULL );
	}
	reflexSem = VK_NULL_HANDLE;
	haveReflex = swapchainLatency = false;
	haveAntiLag = antiLagOn = false;
	antiLagInputFor = 0;
	statsLastId = 0;
	statsFrames = statsPollCount = statsPresents = 0;
	reflexSleptFor = 0;
	reflexMarked = 0;
	dlssAvail = -1;
	dlssSizeKey[2] = -1;
	if ( vma )     { vmaDestroyAllocator( vma ); vma = NULL; }
	if ( device )  { vkDestroyDevice( device, NULL ); device = VK_NULL_HANDLE; }
	if ( messenger ) {
		PFN_vkDestroyDebugUtilsMessengerEXT destroyMessenger =
			(PFN_vkDestroyDebugUtilsMessengerEXT)vkGetInstanceProcAddr( instance, "vkDestroyDebugUtilsMessengerEXT" );
		if ( destroyMessenger ) {
			destroyMessenger( instance, messenger, NULL );
		}
		messenger = VK_NULL_HANDLE;
	}
	if ( surface ) { vkDestroySurfaceKHR( instance, surface, NULL ); surface = VK_NULL_HANDLE; }
	vkDestroyInstance( instance, NULL );
	instance = VK_NULL_HANDLE;

	gfxQueue = presentQueue = VK_NULL_HANDLE;
	physical = VK_NULL_HANDLE;
	frameOpen = skipFrame = insideScenePass = sceneWritten = false;

	if ( s_vkNrdShWritesSuppressed ) {
		common->Printf( "VK: %d known NRD SH-write validation messages not counted this session\n", s_vkNrdShWritesSuppressed );
		s_vkNrdShWritesSuppressed = 0;
	}
	if ( vkValidationErrors ) {
		common->Warning( "VK: session had %d validation errors (%d frames presented)", vkValidationErrors, presentedFrames );
	} else {
		common->Printf( "VK: backend down (validation clean, %d frames presented)\n", presentedFrames );
	}
	presentedFrames = 0;
}

/*
====================
VulkanBackend::GpuTimerReadback

Reads back slot's begin/end timestamp pair (recorded the last time this slot ran,
now guaranteed done by BeginFrame's fence wait — so no WAIT bit, no stall),
converts the tick delta to ms, and prints a running average once per second.
====================
*/
// VK_NV_device_diagnostic_checkpoints: stamp a marker (name on begin, "/name" on end) so a device loss can name
// the pass the GPU was in. Only while r_vkCrashLogging is on and a frame cb is recording.
void VulkanBackend::CheckpointMark( const char *name, bool end ) {
	if ( !haveCheckpoints || !frameOpen || skipFrame || !r_vkCrashLogging.GetBool() ) {
		if ( end && ckptDepth > 0 ) { ckptDepth--; }
		return;
	}
	if ( end ) {
		if ( ckptDepth <= 0 ) { return; }
		name = ckptStack[--ckptDepth];
	}
	char *slot = ckptRing[ckptRingHead];
	ckptRingHead = ( ckptRingHead + 1 ) % CKPT_RING;
	idStr::snPrintf( slot, CKPT_NAME, "%s%s", end ? "/" : "", name ? name : "?" );
	if ( !end && ckptDepth < CKPT_STACK ) { ckptStack[ckptDepth++] = slot + 0; }
	pfnCmdSetCheckpointNV( frames[frameIndex].cb, slot );
}

// Marker into a NON-frame command buffer (the shared sync upload cb: TLAS builds, BLAS refits, texture uploads,
// compute dispatches). These submissions carry no GPU scopes, and a hang inside one surfaces only as the
// NEXT frame submit failing, with no frame markers executed - the marker makes the queue data name it.
void VulkanBackend::CheckpointMarkCb( VkCommandBuffer cb, const char *literal ) {
	if ( !haveCheckpoints || cb == VK_NULL_HANDLE || !r_vkCrashLogging.GetBool() ) {
		return;
	}
	pfnCmdSetCheckpointNV( cb, literal );
}

// device-lost path: the last checkpoint markers the graphics queue reached (one per pipeline stage the
// driver reports, typically TOP_OF_PIPE = last begun, BOTTOM_OF_PIPE = last completed). Printed to the
// console too, so a run without the dump file still shows the culprit pass.
void VulkanBackend::DumpQueueCheckpoints( FILE *f ) {
	if ( !haveCheckpoints || gfxQueue == VK_NULL_HANDLE ) {
		if ( f ) { fprintf( f, "GPU checkpoints: (VK_NV_device_diagnostic_checkpoints unavailable)\n\n" ); }
		return;
	}
	uint32_t count = 0;
	pfnGetQueueCheckpointDataNV( gfxQueue, &count, NULL );
	if ( count > 16 ) { count = 16; }
	VkCheckpointDataNV data[16];
	for ( uint32_t i = 0; i < count; i++ ) { data[i] = {}; data[i].sType = VK_STRUCTURE_TYPE_CHECKPOINT_DATA_NV; }
	pfnGetQueueCheckpointDataNV( gfxQueue, &count, data );
	if ( f ) { fprintf( f, "GPU checkpoints (last pass markers the queue reached; '/x' = end of scope x):\n" ); }
	common->Printf( "VK: GPU checkpoints at device loss (%u):\n", count );
	if ( count == 0 ) {
		if ( f ) { fprintf( f, "  (none recorded - was r_vkCrashLogging on before the frame?)\n" ); }
		common->Printf( "  (none recorded - r_vkCrashLogging must be on BEFORE the frame)\n" );
	}
	for ( uint32_t i = 0; i < count; i++ ) {
		const char *marker = (const char *)data[i].pCheckpointMarker;
		const char *stage = ( data[i].stage == VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT ) ? "TOP_OF_PIPE (last begun)"
			: ( data[i].stage == VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT ) ? "BOTTOM_OF_PIPE (last completed)" : "other stage";
		if ( f ) { fprintf( f, "  %-32s  %s\n", marker ? marker : "(null)", stage ); }
		common->Printf( "  %-32s  %s\n", marker ? marker : "(null)", stage );
	}
	if ( f ) { fprintf( f, "\n" ); }
}

void VulkanBackend::GpuScopeBegin( const char *name ) {
	if ( s_vkScopeDepth < 32 ) {
		s_vkScopeOpen[s_vkScopeDepth] = name;		// for the validation callback (a literal)
	}
	s_vkScopeDepth++;
	CheckpointMark( name, false );
	if ( !gpuScopesActive || !( frameOpen || gpuScopesBeginFrame ) || skipFrame
			|| gpuScopeCount[frameIndex] >= GPU_SCOPE_MAX_PAIRS
			|| gpuScopeDepth[frameIndex] >= GPU_SCOPE_MAX_DEPTH ) {
		return;
	}
	const int pair = gpuScopeCount[frameIndex]++;
	gpuScopeName[frameIndex][pair] = name;
	gpuScopeDepthOf[frameIndex][pair] = (uint8_t)gpuScopeDepth[frameIndex];
	gpuScopeStack[frameIndex][gpuScopeDepth[frameIndex]++] = pair;	// push, so a nested End stamps the right pair
	vkCmdWriteTimestamp( frames[frameIndex].cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, gpuTimerPool, GpuScopeQuery( frameIndex, pair ) );
}

void VulkanBackend::GpuScopeEnd() {
	if ( s_vkScopeDepth > 0 ) {
		s_vkScopeDepth--;
	}
	CheckpointMark( NULL, true );
	if ( gpuScopeDepth[frameIndex] <= 0 ) {
		return;
	}
	const int pair = gpuScopeStack[frameIndex][--gpuScopeDepth[frameIndex]];	// pop the innermost open scope
	vkCmdWriteTimestamp( frames[frameIndex].cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, gpuTimerPool, GpuScopeQuery( frameIndex, pair ) + 1 );
}

void VulkanBackend::GpuTimerReadback( int slot ) {
	if ( !gpuTimerBusy[slot] ) {
		return;
	}
	gpuTimerBusy[slot] = false;
	// named scopes of that frame: add each pair to its name's running total
	static double scopeMs[GPU_SCOPE_MAX_PAIRS];			// r_frameTrace: this frame's scopes, handed over with the frame time
	int traceScopes = 0;
	if ( gpuScopeCount[slot] > 0 ) {
		static uint64_t scopeStamps[2 * GPU_SCOPE_MAX_PAIRS];
		const int n = gpuScopeCount[slot];
		if ( vkGetQueryPoolResults( device, gpuTimerPool, GpuScopeQuery( slot, 0 ), (uint32_t)( 2 * n ),
		         sizeof( uint64_t ) * 2 * n, scopeStamps, sizeof( uint64_t ), VK_QUERY_RESULT_64_BIT ) == VK_SUCCESS ) {
			traceScopes = n;
			for ( int i = 0; i < n; i++ ) {
				const uint64_t d = ( scopeStamps[2 * i + 1] - scopeStamps[2 * i] ) & gpuTimerMask;	// mask the delta, not each stamp, so a counter wrap stays a small positive value
				const double ms = ( (double)d * gpuTimerPeriodNs ) / 1000000.0;
				scopeMs[i] = ms;
				size_t k = 0;
				for ( ; k < gpuScopeAccum.size(); k++ ) {
					if ( gpuScopeAccum[k].name == gpuScopeName[slot][i] || !strcmp( gpuScopeAccum[k].name, gpuScopeName[slot][i] ) ) {
						break;
					}
				}
				if ( k == gpuScopeAccum.size() ) {
					GpuScopeAccum a = { gpuScopeName[slot][i], 0.0, 0, (int)gpuScopeDepthOf[slot][i] };
					gpuScopeAccum.push_back( a );
				}
				gpuScopeAccum[k].ms += ms;
				gpuScopeAccum[k].calls++;
			}
		}
		gpuScopeCount[slot] = 0;
	}
	uint64_t stamps[2] = { 0, 0 };
	if ( vkGetQueryPoolResults( device, gpuTimerPool, 2 * slot, 2,
	         sizeof( stamps ), stamps, sizeof( uint64_t ), VK_QUERY_RESULT_64_BIT ) != VK_SUCCESS ) {
		return;		// VK_NOT_READY not expected post-fence; skip this sample
	}
	uint64_t delta = ( stamps[1] - stamps[0] ) & gpuTimerMask;	// mask the delta, not each stamp (wrap-safe)
	const double frameMs = ( (double)delta * gpuTimerPeriodNs ) / 1000000.0;
	gpuLastFrameMs = frameMs;
	gpuLastSerial++;
	// r_frameTrace: the frame's GPU time and every scope, keyed by the frame that recorded them
	R_FrameTraceGpu( gpuSlotFrame[slot], frameMs, gpuScopeName[slot], gpuScopeDepthOf[slot], scopeMs, traceScopes );
	if ( !r_vkGpuTime.GetBool() ) {
		// benchmark-only sampling (SetGpuTimerRequested): nothing to print
		gpuScopeAccum.clear();
		gpuTimeAccumMs = 0.0;
		gpuTimeSamples = 0;
		return;
	}
	gpuTimeAccumMs += frameMs;
	gpuTimeSamples++;
	unsigned int now = Sys_Milliseconds();
	// r_vkGpuTime 3 averages over a 5-second window instead of 1 second (steadier numbers).
	const unsigned int printInterval = ( r_vkGpuTime.GetInteger() >= 3 ) ? 5000u : 1000u;
	if ( now - gpuTimeLastPrint >= printInterval ) {
		common->Printf( "VK GPU: %.2f ms (%d samples)\n",
		                gpuTimeAccumMs / gpuTimeSamples, gpuTimeSamples );
		for ( size_t k = 0; k < gpuScopeAccum.size(); k++ ) {
			// indent by nesting depth so a coarse stage (e.g. "world") visibly contains its children
			const int indent = 3 + gpuScopeAccum[k].depth * 2;
			common->Printf( "%*s%-22s %6.3f ms  (%.1f calls/frame)\n", indent, "", gpuScopeAccum[k].name,
				gpuScopeAccum[k].ms / gpuTimeSamples, (double)gpuScopeAccum[k].calls / gpuTimeSamples );
		}
		gpuScopeAccum.clear();
		gpuTimeAccumMs = 0.0;
		gpuTimeSamples = 0;
		gpuTimeLastPrint = now;
	}
}

/*
====================
VulkanBackend::ComputeGfxCfgSignature

A hash of the graphics cvars whose change RECONFIGURES GPU resources (resizes targets, toggles a
pass's buffers, builds/tears the RT scene or the FSR2/NRD contexts). BeginFrame drains the device
when this changes so the reconfiguration never races in-flight work. Deliberately excludes purely
uniform knobs (intensities, radii, biases, colours) so dragging those sliders never forces an idle.
====================
*/
uint64_t VulkanBackend::ComputeGfxCfgSignature() const {
	uint64_t h = 1469598103934665603ull;		// FNV-1a basis
	auto mix = [&]( uint32_t v ) { h = ( h ^ v ) * 1099511628211ull; };
	auto mixB = [&]( const idCVar &c ) { mix( c.GetBool() ? 1u : 0u ); };
	auto mixI = [&]( const idCVar &c ) { mix( (uint32_t)c.GetInteger() ); };
	auto mixF = [&]( const idCVar &c ) { mix( (uint32_t)( c.GetFloat() * 1000.0f + 0.5f ) ); };
	// pipeline / pass toggles (each resizes or (de)allocates its targets)
	mixB( r_hdr ); mixB( r_fsr ); mixB( r_dlss ); mixI( r_dlssMode ); mixI( r_dlssPreset ); mixB( r_ssao ); mixB( r_ssr ); mixB( r_shadowMapping );
	mixB( r_volumetrics ); mixB( r_motionVectors ); mixB( r_gpuSkinning );
	// DLSS RR (RR2): swaps the feature + resizes the DI gather to full render res; the debug view allocates the guide MRT
	mixB( r_dlssRR ); mixI( r_dlssRRPreset ); mix( r_dlssRRDebug.GetInteger() > 0 ? 1u : 0u );
	mixB( r_motionBlur );		// forces the velocity prepass + allocates the motion blur targets (its sliders resize nothing)
	mixB( r_postVhs );			// allocates the display-size target the resolve writes for the VHS pass (its sliders resize nothing)
	mixI( r_rhiAA ); mixI( r_shadowMapSize ); mixI( r_shadowMapPointSize );
	mixI( r_shadowMapPointLimit ); mixI( r_shadowMapCacheMB );	// change the cube set / cache budget -> evict + (re)alloc cubes
	// RT scene / RT passes (toggling any builds or tears the TLAS + NRD / RT targets)
	mixB( r_rtgi ); mixB( r_rtao ); mixB( r_rtSunShadows ); mixB( r_rtMovingLights );
	mixB( r_rtAllLights ); mixB( r_rtReflections ); mixB( r_rtgiCheckerboard );
	// ReSTIR DI (docs/rtx-restir-di.md): the pass + its NRD guide MRT, the apply (flips the prepass to the
	// 4-attachment albedo layout), its checkerboard / resolution (resize the gather + NRD) and the debug view
	// (which stands the apply down). dude_rtx 2 flips these through the preset. (The combined-GI mode follows
	// r_rtgi, mixed above.)
	mixB( r_rtReStirDI ); mixB( r_rtReStirDIApply ); mixB( r_rtReStirDICheckerboard );
	mixI( r_rtReStirDIDebug );
	mixI( r_rtFlashBounceRes );					// r_rtFlashBounce: sizes the low-res gather target (rhiFlashLowRT)
	mixB( r_nrdSigma );							// R0: changes the NRD instance's denoiser table (NrdCreate rebuild)
	mixB( r_rtReStirDIGiSeparate );				// adds the separate bounce's RELAX_DIFFUSE_SH to the NRD instance (NrdCreate rebuild)
	// R6: DI is ReLAX-only; the ReLAX pair joins the instance whenever r_rtReStirDI is on (already mixed above)
	mixB( r_rtReStirDIGradient ); mixI( r_rtReStirDIGradientStratum ); mixB( r_rtReStirDISH );	// R1: gradient / confidence / side-copy targets + the SH attachments
	// resolution scales (resize the gather / denoise / reflection / FSR targets)
	mixF( r_renderScale ); mixF( r_rtgiResScale ); mixF( r_rtaoResScale ); mixF( r_ssrResScale ); mixF( r_rtReflResScale );
	mixF( r_rtReStirDIResScale );
	// RT irradiance cache (docs/rtx-irradiance-cache.md): a slot-count change destroys + re-allocates the two cache buffers
	mixI( r_rtgiCacheSlotsLog2 );
	// RT light grid (docs/rtx-light-grid.md): slots / res / cascades change the grid buffer size -> re-allocate
	mixI( r_rtLightGridSlots ); mixI( r_rtLightGridRes ); mixI( r_rtLightGridCascades );
	mixB( r_rtEmissiveLighting ); mixB( r_rtEmissiveBounce ); mixB( r_rtEmissiveTable ); mixI( r_rtEmissiveGridSlots );		// E2: the emitter rows enter / leave the scene-light buffer and the grid with these (idle the device on the flip)
	return h;
}

/*
====================
VulkanBackend::SceneImageHeight

DUDE: the image the scene pass draws into this frame - the frame target (HDR / post
buffer) when one is routed, else the scene image - the height every GL->VK row flip uses.
====================
*/
int VulkanBackend::SceneImageHeight() {
	const RenderTarget *ft = ( frameTarget != 0 ) ? LookupTarget( frameTarget ) : NULL;
	return ( ft != NULL && ft->colorTarget ) ? ft->h : (int)sceneExtent.height;
}

// the frame-boundary GPU drain when a resource-reconfiguring setting or the FSR size changed
void VulkanBackend::BeginFrameIdleRebuild() {
	// --- Graphics-reconfiguration idle-rebuild at the frame boundary (belt-and-suspenders) ---
	// Changing a resource-reconfiguring setting (an FSR render scale, or any feature toggle / resolution
	// scale / shadow size - a preset flip changes a whole batch at once) makes the NEXT frame resize the
	// HDR scene buffer, FSR2's context, NRD, SSR + its history, the RT-shadow-blur targets, the velocity
	// prepass, and build/tear the RT scene. Each step is individually fence-safe, but doing them scattered
	// through the transition frame's passes (some even wait the device idle mid-recording) raced the other
	// frame-in-flight and lost the device "from time to time when changing settings". Here, at the frame
	// boundary before anything records (frameOpen still false), drain the GPU ONCE whenever either the FSR
	// size or the graphics-config signature changed, so none of that reconfiguration races in-flight work.
	// The signature excludes continuous uniform sliders, so dragging an intensity never triggers this; the
	// one-time hitch on a toggle / preset apply is invisible during menu interaction.
	int fsrW = 0, fsrH = 0;
	R_FsrWorldSize( fsrW, fsrH );
	const bool fsrSizeChanged = ( fsrW != fsrAppliedW || fsrH != fsrAppliedH ) && fsrAppliedW != 0;
	const uint64_t sig = ComputeGfxCfgSignature();
	const bool cfgChanged = gfxCfgSigValid && ( sig != gfxCfgSig );
	if ( fsrSizeChanged || cfgChanged ) {
		vkDeviceWaitIdle( device );		// frame boundary: all submitted work done, nothing in flight
	}
	if ( fsrSizeChanged ) {
		Fsr2DestroyContext( true );		// FSR size changed: clean teardown so the mid-frame rebuild + its internal wait-idle are skipped
	}
	if ( dlssFeature != NULL && ( fsrSizeChanged || ( cfgChanged && ( ( !r_dlss.GetBool() && !r_dlssRR.GetBool() ) || DlssFeatureStale() ) ) ) ) {
		DlssDestroy( true );			// DLSS: same idle point (size / mode / model keyed; r_dlss + r_dlssRR off frees its VRAM)
	}
	fsrAppliedW = fsrW;
	fsrAppliedH = fsrH;
	gfxCfgSig = sig;
	gfxCfgSigValid = true;
}

// the one-shot-on-toggle self tests, the BDA zfill variant load and its firing report
void VulkanBackend::BeginFrameSelfTests() {
	// compute-lane self-test (Phase 1): one-shot on the cvar toggle. Runs on the synchronous
	// upload cb (waits idle) — a dev validation path, so gate it to the modified edge.
	if ( r_vkComputeTest.IsModified() ) {
		r_vkComputeTest.ClearModified();
		if ( r_vkComputeTest.GetBool() ) {
			ComputeSelfTest();
		}
	}
	// BDA self-test (Phase 3.2b): same one-shot-on-toggle idiom as the compute test above.
	if ( r_vkBdaTest.IsModified() ) {
		r_vkBdaTest.ClearModified();
		if ( r_vkBdaTest.GetBool() ) {
			BdaSelfTest();
		}
	}
	// ray-query self-test (R2): same one-shot-on-toggle idiom.
	if ( r_rayQueryTest.IsModified() ) {
		r_rayQueryTest.ClearModified();
		if ( r_rayQueryTest.GetBool() ) {
			RayQuerySelfTest();
		}
	}
	// BDA zfill consume (Phase 3.2b): load the manual-vertex-fetch zfill variant on first enable,
	// caching both the flat zfill handle (to identify the draw) and its BDA sibling. If the SPIR-V
	// pair is missing the variant stays 0 and the Draw path falls back to normal zfill.
	if ( r_vkBdaZfill.IsModified() ) {
		r_vkBdaZfill.ClearModified();
		if ( r_vkBdaZfill.GetInteger() != 0 && zfillBdaShaderHandle == 0 ) {
			zfillShaderHandle = LoadShader( "zfill" );
			zfillBdaShaderHandle = LoadShader( "zfill_bda" );		// mode 1
			zfillBatchShaderHandle = LoadShader( "zfill_batch" );	// mode 2
			if ( zfillBdaShaderHandle == 0 || zfillBatchShaderHandle == 0 ) {
				common->Warning( "VK: r_vkBdaZfill needs zfill_bda + zfill_batch .spv (shaders/spv) - some modes disabled" );
			}
		}
	}
	// r_vkBdaZfill firing report (once/sec, gated behind r_vkBdaVerbose so enabling the offload
	// stays silent): confirms the consume path is active. The counters hold the frame that just
	// ended; a non-zero "via device address"/"batched" means live.
	if ( r_vkBdaZfill.GetInteger() != 0 && r_vkBdaVerbose.GetBool() ) {
		unsigned int now = Sys_Milliseconds();
		if ( now - bdaZfillLastPrint >= 1000 ) {
			common->Printf( "VK BDA zfill: %d per-draw via device address, %d batched in %d indirect draws, %d fell back (last frame)\n",
			                bdaZfillDraws, bdaZfillBatched, bdaZfillBatchDraws, bdaZfillFallback );
			bdaZfillLastPrint = now;
		}
	}
	bdaZfillDraws = 0;
	bdaZfillFallback = 0;
	bdaZfillBatched = 0;
	bdaZfillBatchDraws = 0;

	// FSR2 bring-up self-test (R1/C0): one-shot on the cvar toggle.
	if ( r_fsr2Test.IsModified() ) {
		r_fsr2Test.ClearModified();
		if ( r_fsr2Test.GetBool() ) {
			Fsr2SelfTest();
		}
	}

	// DLSS bring-up self-test (docs/dlss.md, D0): one-shot on the cvar toggle.
	if ( r_dlssTest.IsModified() ) {
		r_dlssTest.ClearModified();
		if ( r_dlssTest.GetBool() ) {
			DlssSelfTest();
		}
	}

	// DLSS Ray Reconstruction bring-up self-test (docs/dlss-ray-reconstruction.md, RR0): one-shot on the cvar toggle.
	if ( r_dlssRRTest.IsModified() ) {
		r_dlssRRTest.ClearModified();
		if ( r_dlssRRTest.GetBool() ) {
			DlssRRSelfTest();
		}
	}

	// NRD bring-up self-test (H2b): one-shot on the cvar toggle.
	if ( r_nrdTest.IsModified() ) {
		r_nrdTest.ClearModified();
		if ( r_nrdTest.GetBool() ) {
			NrdSelfTest();
		}
	}

	// MRT/format plumbing self-test (R1/A0): one-shot on the cvar toggle.
	if ( r_mrt3Test.IsModified() ) {
		r_mrt3Test.ClearModified();
		if ( r_mrt3Test.GetBool() ) {
			Mrt3SelfTest();
		}
	}
}

// the swapchain checks (vsync / size) and the image acquire of a presenting frame; false = this frame is skipped (frameOpen set)
bool VulkanBackend::BeginFrameAcquire( FrameSlot &f ) {
	// vsync toggle → new present mode; window size change → new extent. Compare the live cvar against
	// the value the swapchain was built for (not the modified-flag, which core already cleared).
	if ( r_swapInterval.GetInteger() != appliedSwapInterval ) {
		swapchainDirty = true;
	}
	// r_lowLatency: on <-> off needs a swapchain in (or out of) low-latency mode; 1 <-> 2 (boost) only the sleep mode
	// r_lowLatencyStats: the swapchain needs latency mode whenever either is on
	if ( haveReflex && ( r_lowLatency.GetInteger() != appliedLowLatency || r_lowLatencyStats.GetBool() != appliedLowLatencyStats ) ) {
		const bool wantChain = r_lowLatency.GetInteger() > 0 || r_lowLatencyStats.GetBool();
		if ( wantChain != swapchainLatency ) {
			swapchainDirty = true;
		} else {
			appliedLowLatency = r_lowLatency.GetInteger();
			appliedLowLatencyStats = r_lowLatencyStats.GetBool();
			ApplyReflexSleepMode( true );
		}
	}
	int dw, dh;
	QueryDrawableSize( dw, dh );
	if ( (uint32_t)dw != swapExtent.width || (uint32_t)dh != swapExtent.height ) {
		swapchainDirty = true;
	}
	if ( swapchainDirty && !RecreateSwapchain() ) {
		skipFrame = true;
		frameOpen = true;
		return false;
	}
	if ( swapExtent.width == 0 || swapExtent.height == 0 || swapchain == VK_NULL_HANDLE ) {
		skipFrame = true;		// minimized
		frameOpen = true;
		return false;
	}

	// Acquire a swapchain image only for a presenting frame. Acquiring for a capture-only
	// issue would commit EndFrame to a present, which is exactly the GL-divergent flash: GL
	// only swaps in the frontend's RC_SWAP_BUFFERS case.
	VkResult ar = VK_SUCCESS;
	if ( frameWillPresent ) {
		{ frameTraceScope_t ftsAcquire( FTS_WAIT_ACQUIRE );	// r_frameTrace
		ar = vkAcquireNextImageKHR( device, swapchain, UINT64_MAX, f.acquireSem, VK_NULL_HANDLE, &imageIndex ); }
		if ( ar == VK_ERROR_OUT_OF_DATE_KHR ) {
			if ( !RecreateSwapchain() ) {
				skipFrame = true;
				frameOpen = true;
				return false;
			}
			if ( swapExtent.width == 0 || swapExtent.height == 0 || swapchain == VK_NULL_HANDLE ) {
				skipFrame = true;		// minimized during the rebuild: nothing to acquire this frame
				frameOpen = true;
				return false;
			}
			ar = vkAcquireNextImageKHR( device, swapchain, UINT64_MAX, f.acquireSem, VK_NULL_HANDLE, &imageIndex );
		}
		if ( ar == VK_SUBOPTIMAL_KHR ) {
			swapchainDirty = true;			// present this frame, rebuild next
		} else if ( ar != VK_SUCCESS ) {
			vkCheck( ar, "vkAcquireNextImageKHR" );
			skipFrame = true;
			frameOpen = true;
			return false;
		}
	}
	return true;
}

// r_vkGpuTime: last frame's readback for this slot, the query resets and the frame-start stamp
void VulkanBackend::BeginFrameGpuTimer( FrameSlot &f ) {
	// GPU timer (r_vkGpuTime): read back this slot's previous pair before the
	// reset wipes it, then — while active — reset the two queries (must be outside
	// a render pass; the cb has none open yet) and stamp the frame's start.
	gpuTimerActive = false;
	if ( gpuTimerSupported ) {
		GpuTimerReadback( frameIndex );
		gpuScopesActive = false;
		gpuScopeDepth[frameIndex] = 0;
		gpuScopeCount[frameIndex] = 0;
		if ( r_vkGpuTime.GetInteger() >= 2 ) {
			vkCmdResetQueryPool( f.cb, gpuTimerPool, GpuScopeQuery( frameIndex, 0 ), 2 * GPU_SCOPE_MAX_PAIRS );
			gpuScopesActive = true;
		}
		if ( r_vkGpuTime.GetBool() || gpuTimerRequested ) {
			gpuSlotFrame[frameIndex] = R_FrameTraceFrameId();	// r_frameTrace joins this slot's stamps to its frame row
			vkCmdResetQueryPool( f.cb, gpuTimerPool, 2 * frameIndex, 2 );
			vkCmdWriteTimestamp( f.cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, gpuTimerPool, 2 * frameIndex );
			gpuTimerActive = true;
		}
	}
}

// this slot's fence has passed: drain its retired objects, rebuild the anisotropy samplers on a change, reset its rings + pool
void VulkanBackend::BeginFrameRecycleSlot() {
	// M2: this slot's GPU work is fenced off — reset its rings (the
	// StreamGeneration contract) and its per-draw descriptor pool
	DrainRetiredRings( frameIndex );	// buffers replaced by GrowRing last time this slot ran
	DrainRetiredBuffers( false );		// age out static vertex/index blocks freed by the vertexCache
	DrainRetiredImages( frameIndex );	// capture/cinematic images replaced by RetireImage
	DrainPreUploadStaging( frameIndex );	// r_vkTextureUploadAsync: staging of the uploads submitted with this slot's last frame
	DrainRetiredTargets( frameIndex );	// shadow-map targets evicted by the shadow caches
	DrainRetiredAnimAs( false );		// R3.5: age out retired animated-caster BLASes (fence-safe destroy)
	if ( texturePool && !retiredTexSets[frameIndex].empty() ) {
		// texture sets invalidated ~FRAMES_IN_FLIGHT frames ago: this slot's fence
		// has passed, so nothing in flight still references them — free for reuse
		vkFreeDescriptorSets( device, texturePool, (uint32_t)retiredTexSets[frameIndex].size(),
			retiredTexSets[frameIndex].data() );
		retiredTexSets[frameIndex].clear();
	}
	if ( computePool && !retiredComputeSets[frameIndex].empty() ) {
		// per-dispatch compute sets from this slot's previous frame; the fence above
		// guarantees that frame's work is done, so they're safe to free (Phase 1).
		vkFreeDescriptorSets( device, computePool, (uint32_t)retiredComputeSets[frameIndex].size(),
			retiredComputeSets[frameIndex].data() );
		retiredComputeSets[frameIndex].clear();
	}
	if ( !retiredSamplers[frameIndex].empty() ) {
		// anisotropy-rebuild retirees from ~FRAMES_IN_FLIGHT frames ago: this slot's fence has
		// passed and the texture sets that referenced them were freed above, so destroy them now
		for ( size_t i = 0; i < retiredSamplers[frameIndex].size(); i++ ) {
			vkDestroySampler( device, retiredSamplers[frameIndex][i], NULL );
		}
		retiredSamplers[frameIndex].clear();
	}
	// Live anisotropy: image_anisotropy (slider or quality preset) feeds globalImages->textureAnisotropy
	// via ChangeTextureFilter, already reclamped to glConfig.maxTextureAnisotropy. When it moves, rebuild
	// the anisotropic samplers here — no cb is recording yet and this slot is fenced off, so retiring and
	// re-pointing is safe. The first frame after (re)init just adopts the value (see appliedAnisotropy).
	if ( haveAnisotropy && globalImages != NULL ) {
		const float wantAniso = (float)globalImages->textureAnisotropy;
		if ( appliedAnisotropy < 0.0f ) {
			appliedAnisotropy = wantAniso;			// samplers already built with this value
		} else if ( wantAniso != appliedAnisotropy ) {
			RefreshAnisotropySamplers();
			appliedAnisotropy = wantAniso;
		}
	}
	if ( uboRing[frameIndex].size < uboRingTarget ) {
		ResizeUboRing( frameIndex, uboRingTarget );	// this slot's fence has passed: nothing reads its UBO ring or set 0
	}
	uboRing[frameIndex].offset = 0;
	uboRing[frameIndex].demand = 0;
	vertRing[frameIndex].offset = 0;
	idxRing[frameIndex].offset = 0;
	stagingRing[frameIndex].offset = 0;
	indirectRing[frameIndex].offset = 0;
	storageRing[frameIndex].offset = 0;
	streamGen++;
	// refresh VMA's OS-level VRAM budget once per frame (only does work with the EXT budget bit set),
	// so GetDeviceLocalMemory / the auto shadow-cache budget see current free VRAM rather than a value
	// that VMA only re-fetches every ~30 allocations
	if ( haveMemoryBudget ) {
		vmaSetCurrentFrameIndex( vma, (uint32_t)streamGen );
	}
	if ( framePool[frameIndex] ) {
		vkResetDescriptorPool( device, framePool[frameIndex], 0 );
	}
}

// the per-frame monster BLAS + TLAS builds ahead of every draw, behind the barrier against last frame's ray reads
void VulkanBackend::BeginFrameRtBuilds( FrameSlot &f ) {
	// Xid-109 ROOT-CAUSE FIX (workflow rtao-device-lost-hunt, 2026-09-17): a pipeline
	// barrier's FIRST synchronization scope covers all PREVIOUSLY SUBMITTED commands on the
	// queue, so this orders the previous frame's fragment/compute ray-query traversal (and
	// its BDA geo-table reads) BEFORE this frame's in-place AS rebuilds. Without it, the
	// r_rtTlasDirty idle-skip pins rtCurrentAddr to a slot the still-executing previous
	// frame traces while this frame rebuilds that same slot's TLAS / refits the monster
	// BLAS — traversal over a structure being rewritten wedges the channel (NVRM Xid 109
	// CTX SWITCH TIMEOUT). RTAO exposed it by tracing every pixel of every frame; the fix
	// protects every ray consumer. Recorded only on frames that actually build.
	// r_vkGpuTime 2: the per-frame monster BLAS + TLAS builds below, before any draw (2026-11-04: this pre-scene work had no
	// scope - ~1.1 ms of a demo1 frame was outside every pass)
	gpuScopesBeginFrame = true;
	GpuScopeBegin( "rt.frameas" );
	// r_rtBlasAsync: models new since the last frame, built ahead of the TLAS below (and every ray of this frame)
	RecordPendingBlasBuilds( f.cb, false );
	if ( ( rtDynPendingSlot == frameIndex && rtFrameDynBlas[frameIndex] != VK_NULL_HANDLE )
			|| ( rtPendingSlot == frameIndex && rtFrameTlas[frameIndex] != VK_NULL_HANDLE ) ) {
		VkMemoryBarrier preBuild = {};
		preBuild.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
		preBuild.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_SHADER_READ_BIT;
		preBuild.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR | VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR;
		vkCmdPipelineBarrier( f.cb,
			VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
			VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
			0, 1, &preBuild, 0, NULL, 0, NULL );
	}

	// R3 animated casters (monsters): rebuild the slot's combined monster BLAS FIRST, so the
	// TLAS build below reads the current-pose geometry. RecordFrameDynBlasBuild ends with an
	// AS-write->AS-read barrier ordering it against that TLAS build. Fresh slots were primed
	// synchronously in UpdateDynamicGeometry (rtDynPendingSlot -1 there); only steady slots
	// rebuild here. A stale arm for a skipped frame is dropped.
	if ( rtDynPendingSlot == frameIndex && rtFrameDynBlas[frameIndex] != VK_NULL_HANDLE ) {
		RecordFrameDynBlasBuild( f.cb, frameIndex );
		rtDynPendingSlot = -1;
	} else if ( rtDynPendingSlot >= 0 ) {
		rtDynPendingSlot = -1;
	}

	// R3 per-frame TLAS (movers): record the armed instance rebuild AHEAD of every draw
	// (cb open, no render pass yet - the same pre-scene window the skin jobs use), then
	// barrier the AS-build write against the fragment-shader ray reads of the mode-4
	// interaction draws. An armed slot that is not this frame's (a skipped/lost frame)
	// is dropped: its data was never built, so the address falls back to the static TLAS.
	if ( rtPendingSlot == frameIndex && rtFrameTlas[frameIndex] != VK_NULL_HANDLE ) {
		RecordFrameTlasBuild( f.cb, frameIndex );
		rtPendingSlot = -1;
	} else if ( rtPendingSlot >= 0 ) {
		rtPendingSlot = -1;
		rtCurrentAddr = 0;
		rtCurrentGeoAddr = 0;
	}
	GpuScopeEnd();
	gpuScopesBeginFrame = false;
}

/*
====================
VulkanBackend::BeginFrame
====================
*/
void VulkanBackend::BeginFrame( int windowWidth, int windowHeight ) {
	if ( vkDeviceDead ) {
		VK_OnDeadDevice( "BeginFrame" );
		return;
	}
	if ( device == VK_NULL_HANDLE || frameOpen ) {
		return;
	}
	// one-shot from SetFramePresent: a swap-less command list (CaptureRenderToFile) records and
	// submits like any frame but never touches the swapchain — see the acquire below and EndFrame
	frameWillPresent = framePresent;
	framePresent = true;

	// Advance the NVML telemetry ring while the device is alive, so a crash dump can show the
	// clock / P-state / power trajectory leading into a device loss. Cheap and throttled to ~10 Hz;
	// only runs when the HUD or crash logging is on.
	if ( r_vkCrashLogging.GetBool() || r_vkDebugHud.GetBool() ) {
		VkSampleTelemetry();
	}
	FrameSlot &f = frames[frameIndex];
	{ frameTraceScope_t ftsWait( FTS_WAIT_FENCE );	// r_frameTrace
	vkCheck( vkWaitForFences( device, 1, &f.fence, VK_TRUE, UINT64_MAX ), "vkWaitForFences(BeginFrame)" ); }	// a hang here = device lost: name it

	BeginFrameIdleRebuild();

	// FSR2 auto-reactive (R1/D): the opaque snapshot is one-frame data — a new frame
	// invalidates it until Fsr2CaptureOpaque runs again at this frame's translucent split
	fsr2OpaqueValid = false;

	BeginFrameSelfTests();

	if ( !BeginFrameAcquire( f ) ) {
		return;
	}

	vkResetFences( device, 1, &f.fence );
	vkResetCommandPool( device, f.pool, 0 );
	VkCommandBufferBeginInfo bi = {};
	bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
	bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	vkBeginCommandBuffer( f.cb, &bi );

	BeginFrameGpuTimer( f );

	BeginFrameRecycleSlot();

	BeginFrameRtBuilds( f );

	boundPipeline = VK_NULL_HANDLE;
	boundTexKey = TexSetKey{};
	boundTexSet = VK_NULL_HANDLE;
	boundIb = VK_NULL_HANDLE;		// DUDE: the cb was re-begun, its index binding is gone
	bindlessBoundThisCb = false;	// RR4: rebind the bindless set at the first draw of this frame's cb
	dynStateDirty = true;
	depthRangeMin = 0.0f;
	depthRangeMax = 1.0f;
	polyOfsFactor = 0.0f;
	polyOfsUnits = 0.0f;
	vpRect[0] = 0; vpRect[1] = 0; vpRect[2] = (int)swapExtent.width;  vpRect[3] = (int)swapExtent.height;
	scRect[0] = 0; scRect[1] = 0; scRect[2] = (int)swapExtent.width;  scRect[3] = (int)swapExtent.height;

	frameOpen = true;
	skipFrame = false;
	insideScenePass = false;
	sceneWritten = false;
	fakePassDepth = 0;
	insideTargetPass = false;
	curRenderH = (int)swapExtent.height;	// scene extent; target passes override
	curFlipY = true;
	frameTarget = 0;						// SetFrameTarget re-routes each HDR frame from scratch
	curPipelinePass = passClear;
	curPassClass = 0;
	curColorAtt = 1;
}

/*
====================
VulkanBackend::BeginPass

NULL clear = load the existing scene content (except the very first use of a
fresh scene image, where there is nothing to load yet).
====================
*/
void VulkanBackend::BeginPass( const ClearArgs *clear ) {
	if ( vkDeviceDead ) {
		VK_OnDeadDevice( "BeginPass" );
		return;
	}
	if ( !frameOpen || skipFrame || insideScenePass || insideTargetPass ) {
		return;		// never open the scene render pass nested inside an offscreen target pass
	}
	// the scene renders into the swapchain sceneColor by default, or into the
	// active frame target (the HDR RGBA16F buffer) when SetFrameTarget set one.
	RenderTarget *ft = ( frameTarget != 0 ) ? LookupTarget( frameTarget ) : NULL;
	if ( frameTarget != 0 && ( ft == NULL || !ft->colorTarget ) ) {
		ft = NULL;			// stale/invalid handle → fall back to sceneColor
	}
	bool &everWritten = ft ? ft->everWritten : sceneEverWritten;

	// pick the pass variant by which channels the caller wants cleared: a
	// depth/stencil-only clear (world-view begin) must keep the frame's color
	const bool wantColorClear = ( clear != NULL && clear->color ) || !everWritten;
	const bool wantDsClear = ( clear != NULL && ( clear->depth || clear->stencil ) ) || !everWritten;

	VkClearValue cv[5] = {};		// up to 4 color (RTGI albedo) + 1 depth
	const int nColor = ft ? ft->colorCount : 1;
	const bool hasDS = ft ? ft->hasDepth : true;	// sceneColor always carries depth-stencil
	if ( clear != NULL && clear->color ) {
		for ( int c = 0; c < nColor; c++ ) {
			cv[c].color.float32[0] = clear->rgba[0];
			cv[c].color.float32[1] = clear->rgba[1];
			cv[c].color.float32[2] = clear->rgba[2];
			cv[c].color.float32[3] = clear->rgba[3];
		}
	}
	if ( hasDS ) {
		cv[nColor].depthStencil.depth = 1.0f;
		cv[nColor].depthStencil.stencil = clear != NULL ? clear->stencilValue : 0;
	}

	// a frame target without the load/clearDS variants (a color-only target used
	// as a frame target — the frontend doesn't, but stay robust) falls back to clear
	VkRenderPass rpClear = ft ? ft->colorClearPass   : passClear;
	VkRenderPass rpLoad  = ( ft ? ft->colorLoadPass    : passLoad )    ? ( ft ? ft->colorLoadPass : passLoad ) : rpClear;
	VkRenderPass rpClrDS = ( ft ? ft->colorClearDSPass : passClearDS ) ? ( ft ? ft->colorClearDSPass : passClearDS ) : rpClear;

	VkRenderPassBeginInfo rbi = {};
	rbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
	rbi.renderPass = wantColorClear ? rpClear : ( wantDsClear ? rpClrDS : rpLoad );
	rbi.framebuffer = ft ? ft->colorFb : sceneFb;
	rbi.renderArea.extent = ft ? VkExtent2D{ (uint32_t)ft->w, (uint32_t)ft->h } : sceneExtent;
	rbi.clearValueCount = (uint32_t)( nColor + ( hasDS ? 1 : 0 ) );
	rbi.pClearValues = cv;
	vkCmdBeginRenderPass( frames[frameIndex].cb, &rbi, VK_SUBPASS_CONTENTS_INLINE );

	// the pipelines drawn in this pass target its render pass / format class
	curRenderH = ft ? ft->h : (int)sceneExtent.height;
	curFlipY = true;
	curPipelinePass = rpClear;
	curPassClass = ft ? ft->passClass : 0;
	curColorAtt = nColor;

	insideScenePass = true;
	sceneWritten = true;
	everWritten = true;
}

/*
====================
VulkanBackend::EndPass
====================
*/
void VulkanBackend::EndPass() {
	if ( vkDeviceDead ) {
		VK_OnDeadDevice( "EndPass" );
		return;
	}
	if ( insideTargetPass ) {
		// close the offscreen nested pass (shadow map / AA ping). The scene pass
		// resumes on the next Draw (EnsureScenePass → load variant) against the
		// frame target it interrupted; restore that destination's viewport class,
		// exactly like GL3's savedViewport restore.
		vkCmdEndRenderPass( frames[frameIndex].cb );
		insideTargetPass = false;
		RenderTarget *ft = ( frameTarget != 0 ) ? LookupTarget( frameTarget ) : NULL;
		if ( ft && ft->colorTarget ) {
			curRenderH = ft->h;
			curPipelinePass = ft->colorClearPass;
			curPassClass = ft->passClass;
			curColorAtt = ft->colorCount;
		} else {
			curRenderH = (int)sceneExtent.height;
			curPipelinePass = passClear;
			curPassClass = 0;
			curColorAtt = 1;
		}
		curFlipY = true;
		memcpy( vpRect, savedVpRect, sizeof( vpRect ) );
		memcpy( scRect, savedScRect, sizeof( scRect ) );
		dynStateDirty = true;
		return;
	}
	if ( fakePassDepth > 0 ) {
		fakePassDepth--;		// balanced a no-op target pass
		return;
	}
	if ( !insideScenePass ) {
		return;
	}
	vkCmdEndRenderPass( frames[frameIndex].cb );
	insideScenePass = false;
}

/*
====================
VulkanBackend::EndFrame

Blit the scene image onto the acquired swapchain image, submit, present.
====================
*/
void VulkanBackend::EndFrame() {
	if ( !frameOpen ) {
		return;
	}
	if ( vkDeviceDead ) {
		// If the device is dead, gracefully abort EndFrame without issuing any Vulkan calls.
		VK_OnDeadDevice( "EndFrame" );
		// ensure consistent state for the rest of the engine
		frameOpen = false;
		skipFrame = false;
		return;
	}
	frameOpen = false;
	if ( skipFrame ) {
		skipFrame = false;
		SubmitPreUpload( PRE_UPLOAD_WAIT_IDLE );	// r_vkTextureUploadAsync: no frame submit to carry them; rare (minimized / resize)
		return;			// nothing recorded; fence still signaled
	}

	FrameSlot &f = frames[frameIndex];

	if ( !frameWillPresent ) {
		// capture-only issue (no swapchain image acquired): close and submit so the scene
		// image holds the finished content for the readback (ReadPixelsRGB waits on the
		// queue), but never blit or present — GL doesn't swap for these either.
		if ( insideScenePass ) {
			vkCmdEndRenderPass( f.cb );
			insideScenePass = false;
		}
		if ( gpuTimerActive ) {
			vkCmdWriteTimestamp( f.cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, gpuTimerPool, 2 * frameIndex + 1 );
			gpuTimerBusy[frameIndex] = true;
			gpuTimerActive = false;
		}
		vkEndCommandBuffer( f.cb );
		SubmitPreUpload( PRE_UPLOAD_BEFORE_FRAME );		// r_vkTextureUploadAsync: this frame's texture uploads, ahead of it
		VkSubmitInfo si = {};
		si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
		si.commandBufferCount = 1;
		si.pCommandBuffers = &f.cb;
		vkCheck( QueueSubmit( 1, &si, f.fence ), "vkQueueSubmit" );
		frameSubmitSerial++;
		preUploadBlockedSlot = -1;
		imguiDrawData = NULL;
		frameIndex = ( frameIndex + 1 ) % FRAMES_IN_FLIGHT;
		return;
	}

	// every presented frame must be defined, even a draw-less one
	if ( !sceneWritten ) {
		ClearArgs black = {};
		black.color = true;
		black.rgba[3] = 1.0f;
		frameOpen = true;		// BeginPass guards on it
		BeginPass( &black );
		frameOpen = false;
	}
	if ( insideScenePass ) {
		vkCmdEndRenderPass( f.cb );
		insideScenePass = false;
	}

	// swapchain image UNDEFINED → TRANSFER_DST
	VkImageMemoryBarrier toDst = {};
	toDst.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
	toDst.srcAccessMask = 0;
	toDst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	toDst.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	toDst.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	toDst.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	toDst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	toDst.image = swapImages[imageIndex];
	toDst.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	toDst.subresourceRange.levelCount = 1;
	toDst.subresourceRange.layerCount = 1;
	// srcStage must be the stage the submit waits the acquire semaphore at (TRANSFER, see
	// waitStage below): that chains this layout transition AFTER the image is really acquired.
	// TOP_OF_PIPE would leave the transition unordered against the semaphore wait.
	vkCmdPipelineBarrier( f.cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
		0, 0, NULL, 0, NULL, 1, &toDst );

	VkImageBlit blit = {};
	blit.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	blit.srcSubresource.layerCount = 1;
	blit.srcOffsets[1].x = (int32_t)sceneExtent.width;
	blit.srcOffsets[1].y = (int32_t)sceneExtent.height;
	blit.srcOffsets[1].z = 1;
	blit.dstSubresource = blit.srcSubresource;
	blit.dstOffsets[1].x = (int32_t)swapExtent.width;
	blit.dstOffsets[1].y = (int32_t)swapExtent.height;
	blit.dstOffsets[1].z = 1;
	vkCmdBlitImage( f.cb, sceneColor, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
		swapImages[imageIndex], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
		sceneExtent.width == swapExtent.width && sceneExtent.height == swapExtent.height
			? VK_FILTER_NEAREST : VK_FILTER_LINEAR );

	// M6: ImGui draws into the swapchain image after the blit, through a
	// LOAD render pass whose finalLayout is PRESENT (screenshots read the
	// scene image, so the menus stay out of them like on GL). Without draw
	// data, the plain barrier transition to PRESENT stands.
#ifndef IMGUI_DISABLE
	if ( imguiUp && imguiDrawData != NULL && imageIndex < imguiFbs.size()
	     && imguiFbs[imageIndex] != VK_NULL_HANDLE
	     && ((ImDrawData *)imguiDrawData)->TotalVtxCount >= 0 ) {
		VkRenderPassBeginInfo rbi = {};
		rbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
		rbi.renderPass = imguiPass;
		rbi.framebuffer = imguiFbs[imageIndex];
		rbi.renderArea.extent = swapExtent;
		vkCmdBeginRenderPass( f.cb, &rbi, VK_SUBPASS_CONTENTS_INLINE );
		ImGui_ImplVulkan_RenderDrawData( (ImDrawData *)imguiDrawData, f.cb );
		vkCmdEndRenderPass( f.cb );
		imguiDrawData = NULL;
	} else
#endif
	{
		// swapchain image → PRESENT
		VkImageMemoryBarrier toPresent = toDst;
		toPresent.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		toPresent.dstAccessMask = 0;
		toPresent.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		toPresent.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
		vkCmdPipelineBarrier( f.cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
			0, 0, NULL, 0, NULL, 1, &toPresent );
	}
	imguiDrawData = NULL;

	// dev frame dump (r_vkDumpNextFrame): copy the scene image (still
	// TRANSFER_SRC) into a host buffer alongside the present blit
	VkBuffer dumpBuf = VK_NULL_HANDLE;
	VmaAllocation dumpAlloc = NULL;
	byte *dumpMapped = NULL;
	if ( r_vkDumpNextFrame.GetBool() ) {
		VkBufferCreateInfo bci = {};
		bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
		bci.size = (VkDeviceSize)sceneExtent.width * sceneExtent.height * 4;
		bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
		VmaAllocationCreateInfo aci = {};
		aci.usage = VMA_MEMORY_USAGE_AUTO;
		aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
		aci.requiredFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
		VmaAllocationInfo info = {};
		if ( vmaCreateBuffer( vma, &bci, &aci, &dumpBuf, &dumpAlloc, &info ) == VK_SUCCESS ) {
			dumpMapped = (byte *)info.pMappedData;
			VkBufferImageCopy c = {};
			c.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
			c.imageSubresource.layerCount = 1;
			c.imageExtent = { sceneExtent.width, sceneExtent.height, 1 };
			vkCmdCopyImageToBuffer( f.cb, sceneColor, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dumpBuf, 1, &c );
		}
	}

	// GPU timer (r_vkGpuTime): stamp the frame's end just before closing the cb;
	// the pair reads back at this slot's next BeginFrame. BOTTOM_OF_PIPE so the
	// stamp waits for all prior GPU work this frame to finish.
	if ( gpuTimerActive ) {
		vkCmdWriteTimestamp( f.cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, gpuTimerPool, 2 * frameIndex + 1 );
		gpuTimerBusy[frameIndex] = true;
		gpuTimerActive = false;
	}

	vkEndCommandBuffer( f.cb );

	VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_TRANSFER_BIT;
	VkSubmitInfo si = {};
	si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
	si.waitSemaphoreCount = 1;
	si.pWaitSemaphores = &f.acquireSem;
	si.pWaitDstStageMask = &waitStage;
	si.commandBufferCount = 1;
	si.pCommandBuffers = &f.cb;
	si.signalSemaphoreCount = 1;
	si.pSignalSemaphores = &releaseSems[imageIndex];
	SubmitPreUpload( PRE_UPLOAD_BEFORE_FRAME );		// r_vkTextureUploadAsync: this frame's texture uploads, ahead of it
	ReflexMarker( VK_LATENCY_MARKER_RENDERSUBMIT_END_NV );	// r_lowLatency (no-op off)
	// Reflex: tag the frame's submit with its present id, so the driver ties this GPU work to the frame (its
	// prediction and the gpuRenderStart / End timings key on it)
	VkLatencySubmissionPresentIdNV submitPresentId = {};
	if ( swapchainLatency ) {
		submitPresentId.sType = VK_STRUCTURE_TYPE_LATENCY_SUBMISSION_PRESENT_ID_NV;
		submitPresentId.presentID = presentIdNext;
		si.pNext = &submitPresentId;
	}
	vkCheck( QueueSubmit( 1, &si, f.fence ), "vkQueueSubmit" );
	frameSubmitSerial++;
	preUploadBlockedSlot = -1;

	VkPresentInfoKHR pi = {};
	pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
	pi.waitSemaphoreCount = 1;
	pi.pWaitSemaphores = &releaseSems[imageIndex];
	pi.swapchainCount = 1;
	pi.pSwapchains = &swapchain;
	pi.pImageIndices = &imageIndex;
	// r_lowLatency (Reflex): the present carries the id the frame's markers named
	VkPresentIdKHR presentIdInfo = {};
	const uint64_t presentId = presentIdNext;
	// r_lowLatency (Anti-Lag): the PRESENT stage, for the frame whose INPUT stage slept
	if ( antiLagOn && antiLagInputFor == presentIdNext ) {
		AntiLagUpdate( VK_ANTI_LAG_MODE_ON_AMD, VK_ANTI_LAG_STAGE_PRESENT_AMD, true );
	}
	if ( swapchainLatency ) {
		presentIdInfo.sType = VK_STRUCTURE_TYPE_PRESENT_ID_KHR;
		presentIdInfo.swapchainCount = 1;
		presentIdInfo.pPresentIds = &presentId;
		pi.pNext = &presentIdInfo;
		ReflexMarker( VK_LATENCY_MARKER_PRESENT_START_NV );
	}
	VkResult pr;
	{ frameTraceScope_t ftsPresent( FTS_WAIT_PRESENT );	// r_frameTrace
	pr = vkQueuePresentKHR( presentQueue, &pi ); }
	if ( swapchainLatency ) {
		ReflexMarker( VK_LATENCY_MARKER_PRESENT_END_NV );
	}
	presentIdNext++;					// the next frame's markers, Anti-Lag frame index and present id
	reflexMarked = 0;
	if ( swapchainLatency && r_lowLatencyStats.GetBool() ) {
		LowLatencyStatsPoll();
	}
	if ( pr == VK_ERROR_OUT_OF_DATE_KHR || pr == VK_SUBOPTIMAL_KHR ) {
		swapchainDirty = true;
	} else {
		vkCheck( pr, "vkQueuePresentKHR" );
	}
	presentedFrames++;
	HostPlacedSummary();		// buffers that went to system RAM: one line a minute at most

	if ( dumpBuf != VK_NULL_HANDLE ) {
		r_vkDumpNextFrame.SetBool( false );
		{ frameTraceScope_t ftsWait( FTS_WAIT_FENCE );	// r_frameTrace
		vkCheck( vkWaitForFences( device, 1, &f.fence, VK_TRUE, UINT64_MAX ), "vkWaitForFences(EndFrame)" ); }	// a hang here = device lost: name it
		if ( dumpMapped != NULL ) {
			// a Vulkan image is top-to-bottom; flipVertical=false sets the TGA
			// top-down flag (true is for GL's bottom-up readbacks)
			R_WriteTGA( "vkdump.tga", dumpMapped, (int)sceneExtent.width, (int)sceneExtent.height, false );
			common->Printf( "VK: wrote vkdump.tga (%ux%u)\n", sceneExtent.width, sceneExtent.height );
		}
		vmaDestroyBuffer( vma, dumpBuf, dumpAlloc );
	}

	frameIndex = ( frameIndex + 1 ) % FRAMES_IN_FLIGHT;
}

/*
===============================================================================

	M2 — rings, shaders, pipelines, images (docs/vulkan-backend.md)

===============================================================================
*/

// the r_vkGpuTime timestamp query pool (inert when the queue has no valid timestamp bits)
void VulkanBackend::CreateGpuTimerPool() {
	// GPU timer query pool (r_vkGpuTime). Gated on the graphics queue's
	// timestampValidBits; timestampPeriod is ns/tick. If unsupported the cvar just
	// stays inert (like the GL3 timer without the query entry points). Recreated
	// here so it re-arms after vid_restart too.
	uint32_t validBits = 0;
	{
		uint32_t qfCount = 0;
		vkGetPhysicalDeviceQueueFamilyProperties( physical, &qfCount, NULL );
		std::vector<VkQueueFamilyProperties> qfp( qfCount );
		vkGetPhysicalDeviceQueueFamilyProperties( physical, &qfCount, qfp.data() );
		if ( gfxFamily < qfCount ) { validBits = qfp[gfxFamily].timestampValidBits; }
	}
	gpuTimerSupported = physProps.limits.timestampPeriod > 0.0f && validBits > 0;
	if ( gpuTimerSupported ) {
		gpuTimerPeriodNs = (double)physProps.limits.timestampPeriod;
		gpuTimerMask = ( validBits >= 64 ) ? ~0ULL : ( ( 1ULL << validBits ) - 1 );
		VkQueryPoolCreateInfo qpi = {};
		qpi.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
		qpi.queryType = VK_QUERY_TYPE_TIMESTAMP;
		qpi.queryCount = 2 * FRAMES_IN_FLIGHT + 2 * FRAMES_IN_FLIGHT * GPU_SCOPE_MAX_PAIRS;		// begin+end per slot, then the named scopes
		if ( !vkCheck( vkCreateQueryPool( device, &qpi, NULL, &gpuTimerPool ), "vkCreateQueryPool(timer)" ) ) {
			gpuTimerPool = VK_NULL_HANDLE;
			gpuTimerSupported = false;
		}
	}
	for ( int i = 0; i < FRAMES_IN_FLIGHT; i++ ) { gpuTimerBusy[i] = false; }
	gpuTimerActive = false;
}

// the per-slot host-visible rings (UBO, vertex, index, staging, indirect, storage)
bool VulkanBackend::CreateRings() {
	// host-visible persistently-mapped rings, one set per frame slot — the
	// slot's fence wait in BeginFrame guarantees the GPU is done with them
	// before offsets reset (the StreamGeneration contract)
	struct ringSetup_t {
		RingBuf *ring;
		int size;
		VkBufferUsageFlags usage;
	};
	for ( int slot = 0; slot < FRAMES_IN_FLIGHT; slot++ ) {
		const ringSetup_t setups[6] = {
			{ &uboRing[slot],  UBO_RING_SIZE,  VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT },
			{ &vertRing[slot], VERT_RING_SIZE, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT },
			{ &idxRing[slot],  IDX_RING_SIZE,  VK_BUFFER_USAGE_INDEX_BUFFER_BIT },
			{ &stagingRing[slot], STAGING_RING_SIZE, VK_BUFFER_USAGE_TRANSFER_SRC_BIT },
			{ &indirectRing[slot], INDIRECT_RING_SIZE, VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT },
			{ &storageRing[slot], STORAGE_RING_SIZE, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT },
		};
		for ( int i = 0; i < 6; i++ ) {
			VkBufferCreateInfo bci = {};
			bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
			bci.size = (VkDeviceSize)setups[i].size;
			bci.usage = setups[i].usage;
			bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
			VmaAllocationCreateInfo aci = {};
			aci.usage = VMA_MEMORY_USAGE_AUTO;
			aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
			aci.requiredFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
			VmaAllocationInfo info = {};
			if ( !vkCheck( vmaCreateBuffer( vma, &bci, &aci, &setups[i].ring->buffer,
			                                &setups[i].ring->alloc, &info ), "vmaCreateBuffer(ring)" ) ) {
				return false;
			}
			setups[i].ring->mapped = (byte *)info.pMappedData;
			setups[i].ring->size = setups[i].size;
			if ( setups[i].usage == VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT ) {
				// the overflow fallback slice (AllocFromRing): never written by an allocation, must read as zeros
				memset( setups[i].ring->mapped + UboZeroSlice( *setups[i].ring ), 0, MAX_UNIFORM_SLICE );
			}
			setups[i].ring->offset = 0;
			setups[i].ring->usage = setups[i].usage;
			bufferTable.push_back( setups[i].ring->buffer );
			bufferAllocs.push_back( NULL );		// ring-owned; not a persistent buffer
			bufferMapped.push_back( NULL );
			bufferAddr.push_back( 0 );			// ring buffers aren't BDA-addressable
			setups[i].ring->handle = (BufferHandle)bufferTable.size();
		}
	}
	return true;
}

// the graphics descriptor set layouts (set 0 dynamic UBO, set 1 samplers, set 2 bindless when available) and the pipeline layout
bool VulkanBackend::CreateGraphicsLayouts() {
	// tess stages read the same UBO (matrices, tess params, light origin) and,
	// for displacement, the same texture set; fold the bits in only when the
	// device supports tessellation (else the flags reference an unusable stage).
	const VkShaderStageFlags tessStages = haveTessellation
		? ( VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT | VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT )
		: 0;

	// set 0: one dynamic-offset UBO reused for every draw
	{
		VkDescriptorSetLayoutBinding b = {};
		b.binding = 0;
		b.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
		b.descriptorCount = 1;
		b.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT | tessStages;
		VkDescriptorSetLayoutCreateInfo li = {};
		li.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
		li.bindingCount = 1;
		li.pBindings = &b;
		if ( !vkCheck( vkCreateDescriptorSetLayout( device, &li, NULL, &setLayoutUbo ), "vkCreateDescriptorSetLayout(ubo)" ) ) {
			return false;
		}
	}
	// set 1: combined image samplers, units 0-7, shadow cube at 8, SSAO at 9,
	// occlusion map at 10, parallax height map at 11 (interaction declares 9/10/11;
	// dummies bound where a shader doesn't sample them)
	{
		VkDescriptorSetLayoutBinding b[VK_TEX_BINDINGS] = {};
		for ( int i = 0; i < VK_TEX_BINDINGS; i++ ) {
			b[i].binding = (uint32_t)i;
			b[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
			b[i].descriptorCount = 1;
			b[i].stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT | tessStages;
		}
		VkDescriptorSetLayoutCreateInfo li = {};
		li.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
		li.bindingCount = VK_TEX_BINDINGS;
		li.pBindings = b;
		if ( !vkCheck( vkCreateDescriptorSetLayout( device, &li, NULL, &setLayoutTex ), "vkCreateDescriptorSetLayout(tex)" ) ) {
			return false;
		}
	}
	// set 2 (RR4 bindless materials, docs/rtx-reflections.md): a variable-count array of every
	// resident texture (COMBINED_IMAGE_SAMPLER), indexed directly by ImageHandle-1. UPDATE_AFTER_BIND
	// lets CreateTexture/DestroyImage rewrite a slot while earlier frames are still in flight;
	// PARTIALLY_BOUND means only the slots we actually register need hold a valid descriptor. Built
	// only when the device reports descriptor indexing (guaranteed on our 1.4 RT floor); otherwise the
	// pipeLayout stays 2-set and the RT reflection shader keeps its RR3 per-material average colour.
	if ( haveDescriptorIndexing ) {
		bindlessCapacity = 8192;			// >> the ~2k textures a Doom 3 level resides; unwritten slots are free
		VkDescriptorSetLayoutBinding bb = {};
		bb.binding = 0;
		bb.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		bb.descriptorCount = bindlessCapacity;
		bb.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
		VkDescriptorBindingFlags bfl = VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT
			| VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT
			| VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT;
		VkDescriptorSetLayoutBindingFlagsCreateInfo bfi = {};
		bfi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO;
		bfi.bindingCount = 1;
		bfi.pBindingFlags = &bfl;
		VkDescriptorSetLayoutCreateInfo li = {};
		li.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
		li.pNext = &bfi;
		li.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
		li.bindingCount = 1;
		li.pBindings = &bb;
		if ( !vkCheck( vkCreateDescriptorSetLayout( device, &li, NULL, &setLayoutBindless ), "vkCreateDescriptorSetLayout(bindless)" ) ) {
			return false;
		}
		VkDescriptorPoolSize bps = { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, bindlessCapacity };
		VkDescriptorPoolCreateInfo bpci = {};
		bpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
		bpci.flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
		bpci.maxSets = 1;
		bpci.poolSizeCount = 1;
		bpci.pPoolSizes = &bps;
		if ( !vkCheck( vkCreateDescriptorPool( device, &bpci, NULL, &bindlessPool ), "vkCreateDescriptorPool(bindless)" ) ) {
			return false;
		}
		uint32_t varCount = bindlessCapacity;
		VkDescriptorSetVariableDescriptorCountAllocateInfo vci = {};
		vci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_VARIABLE_DESCRIPTOR_COUNT_ALLOCATE_INFO;
		vci.descriptorSetCount = 1;
		vci.pDescriptorCounts = &varCount;
		VkDescriptorSetAllocateInfo bai = {};
		bai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
		bai.pNext = &vci;
		bai.descriptorPool = bindlessPool;
		bai.descriptorSetCount = 1;
		bai.pSetLayouts = &setLayoutBindless;
		if ( !vkCheck( vkAllocateDescriptorSets( device, &bai, &bindlessSet ), "vkAllocateDescriptorSets(bindless)" ) ) {
			return false;
		}
	}
	{
		VkDescriptorSetLayout sets[3] = { setLayoutUbo, setLayoutTex, setLayoutBindless };
		VkPipelineLayoutCreateInfo pli = {};
		pli.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
		pli.setLayoutCount = haveDescriptorIndexing ? 3 : 2;	// RR4: set 2 = bindless textures when present
		pli.pSetLayouts = sets;
		// Phase 3.2b: a small vertex-stage push-constant range carries a buffer_device_address
		// (idDrawVert*) for the BDA manual-vertex-fetch zfill variant (r_vkBdaZfill). Backward-
		// compatible — shaders that declare no push_constant simply never read it (128B floor).
		VkPushConstantRange pcr = {};
		pcr.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
		pcr.offset = 0;
		pcr.size = 16;
		pli.pushConstantRangeCount = 1;
		pli.pPushConstantRanges = &pcr;
		if ( !vkCheck( vkCreatePipelineLayout( device, &pli, NULL, &pipeLayout ), "vkCreatePipelineLayout" ) ) {
			return false;
		}
	}
	return true;
}

// the compute lane's set layout, pipeline layout and per-dispatch pool
bool VulkanBackend::CreateComputeLayout() {
	// compute lane (docs/gpu-offload-plan.md Phase 1): one set of 8 STORAGE_BUFFER bindings
	// (ComputeArgs::storage[]) + a 128-byte push-constant range for params, a dedicated
	// pipeline layout, and a FREE-able pool for per-dispatch sets. All COMPUTE-stage, kept
	// fully independent of the 2-set graphics layout above.
	// DUDE: plus two COMBINED_IMAGE_SAMPLER bindings 8 and 9 (ComputeArgs::images[]); a shader that
	// doesn't declare them leaves them unwritten, as it does unused storage slots.
	{
		VkDescriptorSetLayoutBinding sb[10] = {};
		for ( int i = 0; i < 10; i++ ) {
			sb[i].binding = (uint32_t)i;
			sb[i].descriptorType = ( i < 8 ) ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
			sb[i].descriptorCount = 1;
			sb[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
		}
		VkDescriptorSetLayoutCreateInfo li = {};
		li.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
		li.bindingCount = 10;
		li.pBindings = sb;
		if ( !vkCheck( vkCreateDescriptorSetLayout( device, &li, NULL, &setLayoutCompute ), "vkCreateDescriptorSetLayout(compute)" ) ) {
			return false;
		}
		VkPushConstantRange pcr = {};
		pcr.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
		pcr.offset = 0;
		pcr.size = 128;			// >= the guaranteed maxPushConstantsSize floor
		VkPipelineLayoutCreateInfo pli = {};
		pli.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
		pli.setLayoutCount = 1;
		pli.pSetLayouts = &setLayoutCompute;
		pli.pushConstantRangeCount = 1;
		pli.pPushConstantRanges = &pcr;
		if ( !vkCheck( vkCreatePipelineLayout( device, &pli, NULL, &computePipeLayout ), "vkCreatePipelineLayout(compute)" ) ) {
			return false;
		}
		VkDescriptorPoolSize ps[2] = {
			{ VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, MAX_FRAME_SETS * 8 },
			{ VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, MAX_FRAME_SETS * 2 }		// DUDE: bindings 8-9
		};
		VkDescriptorPoolCreateInfo pci = {};
		pci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
		pci.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
		pci.maxSets = MAX_FRAME_SETS;
		pci.poolSizeCount = 2;
		pci.pPoolSizes = ps;
		if ( !vkCheck( vkCreateDescriptorPool( device, &pci, NULL, &computePool ), "vkCreateDescriptorPool(compute)" ) ) {
			return false;
		}
	}
	return true;
}

// the per-slot set 0 (+ its pool), the persistent texture-set pool and the per-frame fallback pools
bool VulkanBackend::CreateDescriptorPools() {
	// per-slot set 0, pointing at that slot's UBO ring (persistent pool)
	{
		VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, FRAMES_IN_FLIGHT };
		VkDescriptorPoolCreateInfo pci = {};
		pci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
		pci.maxSets = FRAMES_IN_FLIGHT;
		pci.poolSizeCount = 1;
		pci.pPoolSizes = &ps;
		if ( !vkCheck( vkCreateDescriptorPool( device, &pci, NULL, &persistentPool ), "vkCreateDescriptorPool(persistent)" ) ) {
			return false;
		}
		for ( int i = 0; i < FRAMES_IN_FLIGHT; i++ ) {
			VkDescriptorSetAllocateInfo ai = {};
			ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
			ai.descriptorPool = persistentPool;
			ai.descriptorSetCount = 1;
			ai.pSetLayouts = &setLayoutUbo;
			if ( !vkCheck( vkAllocateDescriptorSets( device, &ai, &uboSet[i] ), "vkAllocateDescriptorSets(ubo)" ) ) {
				return false;
			}
			VkDescriptorBufferInfo bi = {};
			bi.buffer = uboRing[i].buffer;
			bi.offset = 0;
			bi.range = MAX_UNIFORM_SLICE;
			VkWriteDescriptorSet w = {};
			w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
			w.dstSet = uboSet[i];
			w.dstBinding = 0;
			w.descriptorCount = 1;
			w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
			w.pBufferInfo = &bi;
			vkUpdateDescriptorSets( device, 1, &w, 0, NULL );
		}
	}
	// persistent texture-set pool: reuse the same descriptor sets across frames
	// for repeated texture combinations, which is the common case and avoids
	// the per-frame allocation churn that otherwise stresses the pool.
	{
		VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, MAX_FRAME_SETS * VK_TEX_BINDINGS * 4 };
		VkDescriptorPoolCreateInfo pci = {};
		pci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
		pci.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
		pci.maxSets = MAX_FRAME_SETS * 4;
		pci.poolSizeCount = 1;
		pci.pPoolSizes = &ps;
		if ( !vkCheck( vkCreateDescriptorPool( device, &pci, NULL, &texturePool ), "vkCreateDescriptorPool(texture)" ) ) {
			return false;
		}
	}
	// per-frame texture-set pools (reset wholesale each BeginFrame) for fallback
	// allocations if the persistent pool is exhausted.
	for ( int i = 0; i < FRAMES_IN_FLIGHT; i++ ) {
		VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, MAX_FRAME_SETS * VK_TEX_BINDINGS };
		VkDescriptorPoolCreateInfo pci = {};
		pci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
		pci.maxSets = MAX_FRAME_SETS;
		pci.poolSizeCount = 1;
		pci.pPoolSizes = &ps;
		if ( !vkCheck( vkCreateDescriptorPool( device, &pci, NULL, &framePool[i] ), "vkCreateDescriptorPool(frame)" ) ) {
			return false;
		}
	}
	return true;
}

// the synchronous upload command buffer + fence and the batched texture upload's own pair
bool VulkanBackend::CreateUploadPlumbing() {
	// synchronous image-upload plumbing (level/menu load time)
	{
		VkCommandPoolCreateInfo pci = {};
		pci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
		pci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT | VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
		pci.queueFamilyIndex = gfxFamily;
		if ( !vkCheck( vkCreateCommandPool( device, &pci, NULL, &uploadPool ), "vkCreateCommandPool(upload)" ) ) {
			return false;
		}
		VkCommandBufferAllocateInfo cai = {};
		cai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
		cai.commandPool = uploadPool;
		cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		cai.commandBufferCount = 1;
		vkAllocateCommandBuffers( device, &cai, &uploadCb );
		VkFenceCreateInfo fci = {};
		fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
		vkCreateFence( device, &fci, NULL, &uploadFence );
		// the batched texture upload's own command buffer + fence (the sync uploads above keep
		// theirs, so a cube map or buffer upload inside an open batch does not reset it)
		vkAllocateCommandBuffers( device, &cai, &batchCb );
		vkCreateFence( device, &fci, NULL, &batchFence );
		batchOpen = false;
	}
	// r_vkTextureUploadAsync: one pre-frame upload pool + cb per frame slot (reset whole when the slot is reused)
	for ( int slot = 0; slot < FRAMES_IN_FLIGHT; slot++ ) {
		VkCommandPoolCreateInfo pci = {};
		pci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
		pci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
		pci.queueFamilyIndex = gfxFamily;
		if ( !vkCheck( vkCreateCommandPool( device, &pci, NULL, &preUploadPool[slot] ), "vkCreateCommandPool(pre-upload)" ) ) {
			preUploadPool[slot] = VK_NULL_HANDLE;
			continue;		// that slot uploads synchronously
		}
		VkCommandBufferAllocateInfo cai = {};
		cai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
		cai.commandPool = preUploadPool[slot];
		cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		cai.commandBufferCount = 1;
		if ( !vkCheck( vkAllocateCommandBuffers( device, &cai, &preUploadCb[slot] ), "vkAllocateCommandBuffers(pre-upload)" ) ) {
			preUploadCb[slot] = VK_NULL_HANDLE;
		}
	}
	preUploadOpen = false;
	preUploadSlot = preUploadBlockedSlot = -1;
	return true;
}

// the dummy images for descriptor slots no draw populates (white, grey, cube, shadow 2D / cube)
bool VulkanBackend::CreateDummyImages() {
	// 1x1 white dummy for descriptor slots no draw populates
	{
		const byte white[4] = { 255, 255, 255, 255 };
		dummyImage = CreateTexture2D( 1, 1, white, TF_NEAREST, TR_REPEAT, false );
		if ( !dummyImage ) {
			common->Warning( "VK: couldn't create the dummy texture" );
			return false;
		}
		// DUDE: signed-height dummy for unit 15 -- (h - 0.5) == 0 => no displacement
		const byte grey[4] = { 128, 128, 128, 255 };
		dummyGrey = CreateTexture2D( 1, 1, grey, TF_NEAREST, TR_REPEAT, false );
		if ( !dummyGrey ) {
			common->Warning( "VK: couldn't create the grey dummy texture" );
			return false;
		}
		// M4: typed dummies for slots the interaction shaders statically use —
		// a white cube (samplerCube fallback) and depth-compare dummies for the
		// sampler2DShadow / samplerCubeShadow units (7/8) until M7 shadow maps
		const void *whiteFaces[6] = { white, white, white, white, white, white };
		dummyCube = CreateTextureCube( 1, whiteFaces, TF_NEAREST, false );
		if ( !dummyCube
		     || !CreateShadowDummy( dummyShadow2D, false )
		     || !CreateShadowDummy( dummyShadowCube, true ) ) {
			common->Warning( "VK: couldn't create the M4 dummy images" );
			return false;
		}
	}
	return true;
}

/*
====================
VulkanBackend::CreateM2Resources
====================
*/
bool VulkanBackend::CreateM2Resources() {
	uboAlign = (int)physProps.limits.minUniformBufferOffsetAlignment;
	if ( uboAlign < 4 ) {
		uboAlign = 256;
	}
	storageAlign = (int)physProps.limits.minStorageBufferOffsetAlignment;	// a power of two (spec), <= 256
	if ( storageAlign < 4 ) {
		storageAlign = 4;
	}

	CreateGpuTimerPool();

	if ( !CreateRings() ) {
		return false;
	}

	if ( !CreateGraphicsLayouts() ) {
		return false;
	}

	if ( !CreateComputeLayout() ) {
		return false;
	}

	if ( !CreateDescriptorPools() ) {
		return false;
	}

	if ( !CreateUploadPlumbing() ) {
		return false;
	}

	if ( !CreateDummyImages() ) {
		return false;
	}

	// shader handles are per-backend: drop any Material IR built against
	// another backend's cache (rebuilt lazily)
	IR_Purge();

	common->Printf( "VK: M2 resources up - rings %d/%d/%d KB x%d slots (ubo align %d), set0 dynamic-UBO + set1 9-sampler layout\n",
	                UBO_RING_SIZE >> 10, VERT_RING_SIZE >> 10, IDX_RING_SIZE >> 10, FRAMES_IN_FLIGHT, uboAlign );
	return true;
}

/*
====================
VulkanBackend::DestroyM2Resources
====================
*/
void VulkanBackend::DestroyM2Resources() {
	// M7 render targets first: this frees the shadow-map images/views and clears
	// their borrowed imageTable slots (live=false) so the imageTable sweep below
	// doesn't double-free them. Device is idle here.
	DestroyAllTargets();

	if ( gpuTimerPool != VK_NULL_HANDLE ) {
		vkDestroyQueryPool( device, gpuTimerPool, NULL );
		gpuTimerPool = VK_NULL_HANDLE;
	}

	DestroyMergeNormal();		// SSAO normal-merge image/pass/fb (before the imageTable sweep)

	for ( auto &kv : pipelineCache ) {
		vkDestroyPipeline( device, kv.second, NULL );
	}
	pipelineCache.clear();
	boundPipeline = VK_NULL_HANDLE;

	// compute pipelines (Phase 1); the map also holds cached VK_NULL_HANDLEs for
	// failed shaders — skip those.
	for ( auto &kv : computePipelineCache ) {
		if ( kv.second ) { vkDestroyPipeline( device, kv.second, NULL ); }
	}
	computePipelineCache.clear();

	for ( size_t i = 0; i < shaderTable.size(); i++ ) {
		if ( shaderTable[i].vert ) { vkDestroyShaderModule( device, shaderTable[i].vert, NULL ); }
		if ( shaderTable[i].frag ) { vkDestroyShaderModule( device, shaderTable[i].frag, NULL ); }
		if ( shaderTable[i].tesc ) { vkDestroyShaderModule( device, shaderTable[i].tesc, NULL ); }
		if ( shaderTable[i].tese ) { vkDestroyShaderModule( device, shaderTable[i].tese, NULL ); }
		if ( shaderTable[i].comp ) { vkDestroyShaderModule( device, shaderTable[i].comp, NULL ); }
	}
	shaderTable.clear();
	shaderNameHash.Clear();

	for ( size_t i = 0; i < imageTable.size(); i++ ) {
		if ( imageTable[i].live ) {
			if ( imageTable[i].view )  { vkDestroyImageView( device, imageTable[i].view, NULL ); }
			if ( imageTable[i].image ) { vmaDestroyImage( vma, imageTable[i].image, imageTable[i].alloc ); }
		}
	}
	imageTable.clear();
	dummyImage = 0;
	dummyCube = 0;
	DestroyShadowDummy( dummyShadow2D );
	DestroyShadowDummy( dummyShadowCube );

	for ( size_t i = 0; i < samplerCache.size(); i++ ) {
		vkDestroySampler( device, samplerCache[i].second, NULL );
	}
	samplerCache.clear();
	for ( size_t i = 0; i < biasedSamplerCache.size(); i++ ) {
		vkDestroySampler( device, biasedSamplerCache[i].second, NULL );
	}
	biasedSamplerCache.clear();
	texMipBias = biasedSamplerLod = 0.0f;
	// device is idle here; drop any anisotropy-rebuild retirees that haven't reached their drain slot
	for ( int fs = 0; fs < FRAMES_IN_FLIGHT; fs++ ) {
		for ( size_t i = 0; i < retiredSamplers[fs].size(); i++ ) {
			vkDestroySampler( device, retiredSamplers[fs][i], NULL );
		}
		retiredSamplers[fs].clear();
	}

	for ( int i = 0; i < FRAMES_IN_FLIGHT; i++ ) {
		if ( framePool[i] ) { vkDestroyDescriptorPool( device, framePool[i], NULL ); framePool[i] = VK_NULL_HANDLE; }
		uboSet[i] = VK_NULL_HANDLE;
	}
	textureSetCache.clear();
	// device is idle here; destroying the pool frees every set, so the pending
	// retire lists just need their now-dangling handles dropped
	for ( int i = 0; i < FRAMES_IN_FLIGHT; i++ ) { retiredTexSets[i].clear(); retiredComputeSets[i].clear(); }
	if ( texturePool ) { vkDestroyDescriptorPool( device, texturePool, NULL ); texturePool = VK_NULL_HANDLE; }
	if ( persistentPool ) { vkDestroyDescriptorPool( device, persistentPool, NULL ); persistentPool = VK_NULL_HANDLE; }
	if ( pipeLayout )     { vkDestroyPipelineLayout( device, pipeLayout, NULL ); pipeLayout = VK_NULL_HANDLE; }
	if ( setLayoutUbo )   { vkDestroyDescriptorSetLayout( device, setLayoutUbo, NULL ); setLayoutUbo = VK_NULL_HANDLE; }
	if ( setLayoutTex )   { vkDestroyDescriptorSetLayout( device, setLayoutTex, NULL ); setLayoutTex = VK_NULL_HANDLE; }
	// RR4 bindless materials: the pool owns bindlessSet, so destroying it frees the set
	if ( bindlessPool )      { vkDestroyDescriptorPool( device, bindlessPool, NULL ); bindlessPool = VK_NULL_HANDLE; bindlessSet = VK_NULL_HANDLE; }
	if ( setLayoutBindless ) { vkDestroyDescriptorSetLayout( device, setLayoutBindless, NULL ); setLayoutBindless = VK_NULL_HANDLE; }
	// compute lane (Phase 1)
	if ( computePool )       { vkDestroyDescriptorPool( device, computePool, NULL ); computePool = VK_NULL_HANDLE; }
	if ( computePipeLayout ) { vkDestroyPipelineLayout( device, computePipeLayout, NULL ); computePipeLayout = VK_NULL_HANDLE; }
	if ( setLayoutCompute )  { vkDestroyDescriptorSetLayout( device, setLayoutCompute, NULL ); setLayoutCompute = VK_NULL_HANDLE; }

	if ( uploadFence ) { vkDestroyFence( device, uploadFence, NULL ); uploadFence = VK_NULL_HANDLE; }
	if ( batchFence )  { vkDestroyFence( device, batchFence, NULL ); batchFence = VK_NULL_HANDLE; }
	for ( size_t i = 0; i < batchStaging.size(); i++ ) { vmaDestroyBuffer( vma, batchStaging[i].first, batchStaging[i].second ); }
	batchStaging.clear();
	batchOpen = false;
	if ( uploadPool )  { vkDestroyCommandPool( device, uploadPool, NULL ); uploadPool = VK_NULL_HANDLE; uploadCb = VK_NULL_HANDLE; batchCb = VK_NULL_HANDLE; }
	// r_vkTextureUploadAsync: an open pre-upload cb is dropped unsubmitted (its images die with this teardown)
	for ( size_t i = 0; i < preUploadPending.size(); i++ ) { vmaDestroyBuffer( vma, preUploadPending[i].first, preUploadPending[i].second ); }
	preUploadPending.clear();
	for ( int slot = 0; slot < FRAMES_IN_FLIGHT; slot++ ) {
		DrainPreUploadStaging( slot );
		if ( preUploadPool[slot] ) { vkDestroyCommandPool( device, preUploadPool[slot], NULL ); }
		preUploadPool[slot] = VK_NULL_HANDLE;
		preUploadCb[slot] = VK_NULL_HANDLE;
	}
	preUploadOpen = false;
	preUploadSlot = preUploadBlockedSlot = -1;
	recentImageFrees.clear();

	DrainRetiredBuffers( true );			// device idle: destroy every retired block now
	for ( int slot = 0; slot < FRAMES_IN_FLIGHT; slot++ ) {
		DrainRetiredRings( slot );		// device is idle here
		DrainRetiredImages( slot );
		RingBuf *rings[6] = { &uboRing[slot], &vertRing[slot], &idxRing[slot], &stagingRing[slot], &indirectRing[slot], &storageRing[slot] };
		for ( int i = 0; i < 6; i++ ) {
			if ( rings[i]->buffer ) {
				vmaDestroyBuffer( vma, rings[i]->buffer, rings[i]->alloc );
			}
			*rings[i] = RingBuf();
		}
	}
	// free any persistent buffers the vertexCache didn't explicitly DestroyBuffer
	// (e.g. engine shutdown, where blocks are abandoned rather than purged). Ring
	// slots have a NULL alloc here — already destroyed above — so they're skipped.
	for ( size_t i = 0; i < bufferAllocs.size(); i++ ) {
		if ( bufferAllocs[i] ) {
			vmaDestroyBuffer( vma, bufferTable[i], bufferAllocs[i] );
		}
	}
	bufferTable.clear();
	bufferAllocs.clear();
	bufferMapped.clear();
	bufferAddr.clear();
	hostPlaced.clear();
	// the mode-2 batch buffers lived in the table just cleared; drop the stale handles so
	// DrawZfillBatch reallocates rather than resolving a reused slot (Phase 3.2b).
	for ( int i = 0; i < FRAMES_IN_FLIGHT; i++ ) {
		batchObjBuf[i] = 0;
		batchCmdBuf[i] = 0;
		batchCapacity[i] = 0;
	}
	freeBufferSlots.clear();
	ringOverflowWarned = false;
	framePoolWarned = false;

	IR_Purge();
}

/*
====================
VulkanBackend::CreatePipelineCache

Create the driver's VkPipelineCache, seeded from the blob written at the last
Shutdown so first-use pipeline compiles are reused across runs. Non-fatal: on
any failure diskPipelineCache stays NULL and pipelines simply build cold (the
VK_NULL_HANDLE path). The Vulkan spec guarantees safe handling of incompatible
initial data, but we header-check vendor/device/UUID first so a GPU or driver
swap starts fresh (and logs it) instead of handing the driver stale bytes.
====================
*/
void VulkanBackend::CreatePipelineCache() {
	diskPipelineCache = VK_NULL_HANDLE;
	if ( device == VK_NULL_HANDLE ) {
		return;
	}

	void *blob = NULL;
	const int blobLen = fileSystem->ReadFile( "vkpipelinecache.bin", &blob, NULL );
	const void *initData = NULL;
	size_t      initSize = 0;
	// VkPipelineCacheHeaderVersionOne = uint32 headerSize, uint32 version,
	// uint32 vendorID, uint32 deviceID, uint8 uuid[VK_UUID_SIZE]
	if ( blob && blobLen >= (int)( 16 + VK_UUID_SIZE ) ) {
		const uint8_t *h = (const uint8_t *)blob;
		uint32_t hdrVer = 0, vendorID = 0, deviceID = 0;
		memcpy( &hdrVer,   h + 4,  4 );
		memcpy( &vendorID, h + 8,  4 );
		memcpy( &deviceID, h + 12, 4 );
		const bool match = hdrVer == VK_PIPELINE_CACHE_HEADER_VERSION_ONE
			&& vendorID == physProps.vendorID
			&& deviceID == physProps.deviceID
			&& memcmp( h + 16, physProps.pipelineCacheUUID, VK_UUID_SIZE ) == 0;
		if ( match ) {
			initData = blob;
			initSize = (size_t)blobLen;
		} else {
			common->Printf( "VK: on-disk pipeline cache is for a different device/driver - starting fresh\n" );
		}
	}

	VkPipelineCacheCreateInfo pci = {};
	pci.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
	pci.initialDataSize = initSize;
	pci.pInitialData = initData;
	if ( !vkCheck( vkCreatePipelineCache( device, &pci, NULL, &diskPipelineCache ), "vkCreatePipelineCache" ) ) {
		diskPipelineCache = VK_NULL_HANDLE;
	} else if ( initSize ) {
		common->Printf( "VK: pipeline cache seeded from disk (%d KB)\n", blobLen / 1024 );
	}
	if ( blob ) {
		fileSystem->FreeFile( blob );		// vkCreatePipelineCache copied the initial data
	}
}

/*
====================
VulkanBackend::SavePipelineCache

Write the driver pipeline cache back to fs_savepath so the next run (and each
vid_restart) reuses this session's compiles. Called with the device idle.
====================
*/
void VulkanBackend::SavePipelineCache() {
	if ( device == VK_NULL_HANDLE || diskPipelineCache == VK_NULL_HANDLE ) {
		return;
	}
	size_t size = 0;
	if ( vkGetPipelineCacheData( device, diskPipelineCache, &size, NULL ) != VK_SUCCESS || size == 0 ) {
		return;
	}
	void *data = R_StaticAlloc( (int)size );
	if ( !data ) {
		return;
	}
	if ( vkGetPipelineCacheData( device, diskPipelineCache, &size, data ) == VK_SUCCESS && size > 0 ) {
		fileSystem->WriteFile( "vkpipelinecache.bin", data, (int)size );
	}
	R_StaticFree( data );
}

/*
====================
VulkanBackend::AllocFromRing
====================
*/
/*
====================
VulkanBackend::GrowRing / DrainRetiredRings

A mid-frame wrap would overwrite data draws recorded earlier this frame still
read on the GPU (observed as scattered "flying triangle" geometry once M4's
shadow volumes pushed a busy view past the vertex ring). Instead the ring
doubles: the live buffer is retired — in-flight draws keep their handle to it —
and destroyed only after this slot's next fence wait. StreamGeneration bumps so
cached stream offsets into the retired buffer aren't reused next frame.
====================
*/
bool VulkanBackend::GrowRing( RingBuf &ring, int minSize ) {
	int newSize = ring.size * 2;
	while ( newSize < minSize ) {
		newSize *= 2;
	}

	VkBufferCreateInfo bci = {};
	bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
	bci.size = (VkDeviceSize)newSize;
	bci.usage = ring.usage;
	bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	VmaAllocationCreateInfo aci = {};
	aci.usage = VMA_MEMORY_USAGE_AUTO;
	aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
	aci.requiredFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
	VkBuffer newBuf = VK_NULL_HANDLE;
	VmaAllocation newAlloc = NULL;
	VmaAllocationInfo info = {};
	if ( !vkCheck( vmaCreateBuffer( vma, &bci, &aci, &newBuf, &newAlloc, &info ), "vmaCreateBuffer(ring grow)" ) ) {
		return false;
	}

	retiredRings[frameIndex].push_back( { ring.handle, ring.buffer, ring.alloc } );

	ring.buffer = newBuf;
	ring.alloc = newAlloc;
	ring.mapped = (byte *)info.pMappedData;
	ring.size = newSize;
	ring.offset = 0;
	bufferTable.push_back( newBuf );
	bufferAllocs.push_back( NULL );		// ring-owned; not a persistent buffer
	bufferMapped.push_back( NULL );
	bufferAddr.push_back( 0 );			// ring buffers aren't BDA-addressable
	ring.handle = (BufferHandle)bufferTable.size();
	streamGen++;
	common->Printf( "VK: geometry ring grew to %d KB (mid-frame overflow)\n", newSize >> 10 );
	return true;
}

void VulkanBackend::DrainRetiredRings( int slot ) {
	for ( size_t i = 0; i < retiredRings[slot].size(); i++ ) {
		const RetiredRing &r = retiredRings[slot][i];
		if ( r.handle >= 1 && r.handle <= (BufferHandle)bufferTable.size() ) {
			bufferTable[r.handle - 1] = VK_NULL_HANDLE;
		}
		vmaDestroyBuffer( vma, r.buffer, r.alloc );
	}
	retiredRings[slot].clear();
}

/*
====================
VulkanBackend::ResizeUboRing

Re-creates one slot's UBO ring at newSize and re-points that slot's set 0 at it. Only called from
BeginFrameRecycleSlot, after the slot's fence wait: no command buffer in flight binds uboSet[slot]
or reads the old buffer, so both are replaced in place (same BufferHandle). On failure the old
ring stays and the target drops back, so the zero-slice fallback keeps covering overflows.
====================
*/
bool VulkanBackend::ResizeUboRing( int slot, int newSize ) {
	RingBuf &ring = uboRing[slot];
	VkBufferCreateInfo bci = {};
	bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
	bci.size = (VkDeviceSize)newSize;
	bci.usage = ring.usage;
	bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	VmaAllocationCreateInfo aci = {};
	aci.usage = VMA_MEMORY_USAGE_AUTO;
	aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
	aci.requiredFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
	VkBuffer newBuf = VK_NULL_HANDLE;
	VmaAllocation newAlloc = NULL;
	VmaAllocationInfo info = {};
	if ( !vkCheck( vmaCreateBuffer( vma, &bci, &aci, &newBuf, &newAlloc, &info ), "vmaCreateBuffer(ubo ring grow)" ) ) {
		uboRingTarget = ring.size;
		return false;
	}
	vmaDestroyBuffer( vma, ring.buffer, ring.alloc );
	ring.buffer = newBuf;
	ring.alloc = newAlloc;
	ring.mapped = (byte *)info.pMappedData;
	ring.size = newSize;
	ring.offset = 0;
	ring.demand = 0;
	memset( ring.mapped + UboZeroSlice( ring ), 0, MAX_UNIFORM_SLICE );
	if ( ring.handle >= 1 && ring.handle <= (BufferHandle)bufferTable.size() ) {
		bufferTable[ring.handle - 1] = newBuf;
	}

	VkDescriptorBufferInfo bi = {};
	bi.buffer = newBuf;
	bi.offset = 0;
	bi.range = MAX_UNIFORM_SLICE;
	VkWriteDescriptorSet w = {};
	w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
	w.dstSet = uboSet[slot];
	w.dstBinding = 0;
	w.descriptorCount = 1;
	w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
	w.pBufferInfo = &bi;
	vkUpdateDescriptorSets( device, 1, &w, 0, NULL );
	common->Printf( "VK: uniform ring (slot %d) grew to %d KB\n", slot, newSize >> 10 );
	return true;
}

int VulkanBackend::AllocFromRing( RingBuf &ring, const void *data, int size, int align,
                                  int wrapReserve, BufferHandle *buffer ) {
	if ( ring.mapped == NULL || size <= 0 ) {
		if ( buffer ) { *buffer = 0; }
		return 0;
	}
	const bool isUbo = ( ring.usage == VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT );
	if ( isUbo ) {
		ring.demand = ( ( ring.demand + align - 1 ) & ~( align - 1 ) ) + size;
	}
	int offset = ( ring.offset + align - 1 ) & ~( align - 1 );
	if ( offset + size > ring.size - wrapReserve ) {
		// geometry rings grow in place (see GrowRing). The UBO ring can't: its dynamic-offset descriptor set is
		// already bound in the recording command buffer. Wrapping it (the old fallback) overwrote slices that
		// draws recorded earlier this frame still read, so those shaders read another program's parameter
		// block - garbage indices / addresses -> MMU fault -> device lost (noclip outside the world with the
		// D3HDP mirror floors, 2026-11-20). Instead the overflowing draw gets the ring's reserved all-zero
		// tail slice (zero MVP = degenerate geometry, zero indices / buffer addresses are in range or gated),
		// so the overflow costs missing surfaces for a frame or two, and every slot grows before its next use.
		if ( isUbo ) {
			if ( size > MAX_UNIFORM_SLICE ) {
				common->FatalError( "VK: uniform block of %d bytes exceeds MAX_UNIFORM_SLICE (%d)", size, MAX_UNIFORM_SLICE );
			}
			int want = ring.size;
			while ( want < ring.demand + 2 * MAX_UNIFORM_SLICE && want < UBO_RING_MAX ) {
				want *= 2;
			}
			if ( want > uboRingTarget ) {
				uboRingTarget = want;
			}
			if ( !ringOverflowWarned ) {
				ringOverflowWarned = true;
				common->Warning( "VK: uniform ring full (%d KB frame) - overflowing draws skipped this frame, ring grows to %d KB",
				                 ring.size >> 10, uboRingTarget >> 10 );
			}
			*buffer = ring.handle;
			return UboZeroSlice( ring );
		}
		if ( GrowRing( ring, size ) ) {
			offset = 0;
		} else {
			if ( !ringOverflowWarned ) {
				ringOverflowWarned = true;
				common->Warning( "VK: ring overflow (%d KB frame) - draws may corrupt until the ring grows", ring.size >> 10 );
			}
			offset = 0;
		}
	}
	memcpy( ring.mapped + offset, data, size );
	ring.offset = offset + size;
	*buffer = ring.handle;
	return offset;
}

int VulkanBackend::AllocUniforms( const void *data, int size, BufferHandle *buffer ) {
	return AllocFromRing( uboRing[frameIndex], data, size, uboAlign, MAX_UNIFORM_SLICE, buffer );
}
int VulkanBackend::AllocVertices( const void *data, int size, BufferHandle *buffer ) {
	return AllocFromRing( vertRing[frameIndex], data, size, 4, 0, buffer );
}
int VulkanBackend::AllocIndices( const void *data, int size, BufferHandle *buffer ) {
	return AllocFromRing( idxRing[frameIndex], data, size, 4, 0, buffer );
}
int VulkanBackend::AllocStorage( const void *data, int size, BufferHandle *buffer ) {
	return AllocFromRing( storageRing[frameIndex], data, size, storageAlign, 0, buffer );
}

/*
====================
VulkanBackend::CreateBuffer

Persistent static geometry buffer (the vertexCache's per-surface vertex/index
blocks). Host-visible + persistently mapped, so the upload is a plain memcpy
with no staging copy or queue submit — thousands of these are created at level
load, and a submit+fence-wait per block would serialize the whole load. On
discrete GPUs this lands in system RAM (or the ReBAR window), which is fine for
D3-sized geometry and still a large win over re-streaming every visible surface
into the ring every frame. Returns 0 on failure; callers fall back to the ring.
====================
*/
BufferHandle VulkanBackend::CreateBuffer( BufferUsage usage, int size, const void *data ) {
	if ( size <= 0 ) {
		return 0;
	}
	VkBufferUsageFlags usageBits;
	switch ( usage ) {
		case BU_INDEX:   usageBits = VK_BUFFER_USAGE_INDEX_BUFFER_BIT;  break;
		case BU_UNIFORM: usageBits = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT; break;
		// compute storage buffer (Phase 1). TRANSFER_SRC/DST let a later device-local
		// variant stage seed/readback; harmless on the host-visible buffer below.
		// INDIRECT lets a compute pass write a VkDrawIndexedIndirectCommand[] here that
		// DrawIndexedIndirect consumes (Phase 3 seed); harmless on the host-visible buffer.
		case BU_STORAGE: usageBits = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT
		                           | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT
		                           | VK_BUFFER_USAGE_TRANSFER_SRC_BIT
		                           | VK_BUFFER_USAGE_TRANSFER_DST_BIT; break;
		// skinning output: compute writes it (STORAGE), the draw passes fetch it as a
		// vertex buffer (VERTEX). TRANSFER bits let CreateBuffer seed the static
		// st/color fields and a later device-local variant stage. (Phase 2.)
		case BU_SKIN:    usageBits = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT
		                           | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT
		                           | VK_BUFFER_USAGE_TRANSFER_SRC_BIT
		                           | VK_BUFFER_USAGE_TRANSFER_DST_BIT; break;
		// GPU-only storage (docs/rtx-irradiance-cache.md C0): compute binding + device address; the TRANSFER bits
		// keep a later staged seed / readback possible. Device-local below, never mapped.
		case BU_STORAGE_DEVICE: usageBits = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT
		                           | VK_BUFFER_USAGE_TRANSFER_SRC_BIT
		                           | VK_BUFFER_USAGE_TRANSFER_DST_BIT; break;
		// CPU-write-only storage (the scene-light rows, the emissive table): device-local + host-visible below when there is such memory
		case BU_STORAGE_UPLOAD: usageBits = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT
		                           | VK_BUFFER_USAGE_TRANSFER_SRC_BIT
		                           | VK_BUFFER_USAGE_TRANSFER_DST_BIT; break;
		default:         usageBits = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT; break;
	}
	// BDA (Phase 3.2b): storage buffers (compute) and persistent vertex/index buffers (the world-static
	// geometry the depth-prepass consume manually fetches, r_vkBdaZfill — the batched path fetches BOTH
	// vertices and indices via device-address pointers) may be dereferenced by a shader pointer. Only
	// legal when the allocator carries the BDA flag (else vmaCreateBuffer fails validation), so gate on
	// the same capability. Ring buffers aren't created here, so they stay address-less and the BDA zfill
	// path falls back for streamed/skinned surfaces.
	if ( ( usage == BU_STORAGE || usage == BU_STORAGE_DEVICE || usage == BU_STORAGE_UPLOAD || usage == BU_VERTEX || usage == BU_INDEX ) && haveBufferDeviceAddress ) {
		usageBits |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
	}
	// R3.5 animated BLAS: the GPU-skinned vertex output (BU_SKIN) and each surface's persistent
	// static index buffer (BU_INDEX) feed a per-entity ray-tracing BLAS by device address, so they
	// need SHADER_DEVICE_ADDRESS (BU_SKIN lacks it above) plus ACCELERATION_STRUCTURE_BUILD_INPUT.
	// RR5 (RT world reflections): the static world's ambient VERTEX cache (BU_VERTEX) also feeds a
	// per-surface world BLAS by device address, so it needs the AS-input bit too. The AS-input usage
	// bit is only legal when VK_KHR_acceleration_structure is enabled, so gate on haveRayQuery (which
	// implies both that extension and buffer_device_address). Inert on non-RT devices; on RT hardware
	// these are extra usage bits with no behavior change until a BLAS actually consumes the buffers.
	if ( haveRayQuery && ( usage == BU_SKIN || usage == BU_INDEX || usage == BU_VERTEX ) ) {
		usageBits |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT
		           | VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;
	}

	VkBufferCreateInfo bci = {};
	bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
	bci.size = (VkDeviceSize)size;
	bci.usage = usageBits;
	bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	VmaAllocationCreateInfo aci = {};
	aci.usage = VMA_MEMORY_USAGE_AUTO;
	if ( usage == BU_STORAGE_DEVICE ) {
		// GPU-only storage (the RT irradiance cache, docs/rtx-irradiance-cache.md): DEVICE-LOCAL and never mapped.
		// 32 MB of fragment-shader atomics + a per-frame compute resolve must not live in host memory across the
		// bus (the host-visible path below lands there on a discrete GPU). No host-access flag, so VMA picks the
		// device heap; the contents are undefined until the owner's clear dispatch; bufferMapped stays NULL, so
		// UpdateBuffer / ReadBuffer are no-ops on it (`data` is ignored - there is no mapping to seed through).
		aci.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
	} else if ( usage == BU_STORAGE_UPLOAD ) {
		// CPU-write-only storage read by the GPU every frame: PREFER DEVICE (VRAM) among the host-visible, coherent types -
		// with resizable BAR that is DEVICE_LOCAL | HOST_VISIBLE, so the CPU's sequential writes go over the bus once and the
		// ray passes read from VRAM; without it VMA falls back to host memory, as BU_STORAGE
		aci.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
		aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
		aci.requiredFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
	} else {
		// storage buffers are read back on the host (ReadBuffer), so hint RANDOM access to keep
		// them in cached memory; everything else is write-only-from-CPU (SEQUENTIAL_WRITE lets the
		// allocator pick write-combined). A wrong hint doesn't break correctness on coherent memory
		// but would make storage read-back pathologically slow on a write-combined heap.
		aci.flags = ( usage == BU_STORAGE ? VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT
		                                  : VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT )
		          | VMA_ALLOCATION_CREATE_MAPPED_BIT;
		aci.requiredFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
	}
	VkBuffer buf = VK_NULL_HANDLE;
	VmaAllocation alloc = NULL;
	VmaAllocationInfo info = {};
	if ( !vkCheck( vmaCreateBuffer( vma, &bci, &aci, &buf, &alloc, &info ), "vmaCreateBuffer(static)" ) ) {
		return 0;
	}
	if ( data && info.pMappedData ) {
		memcpy( info.pMappedData, data, (size_t)size );
	}

	// cache the device address now (BDA, Phase 3.2b): a buffer's address is fixed for its
	// lifetime, and only buffers created with the usage bit above may be queried.
	uint64_t addr = 0;
	if ( usageBits & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT ) {
		VkBufferDeviceAddressInfo bai = {};
		bai.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
		bai.buffer = buf;
		addr = (uint64_t)vkGetBufferDeviceAddress( device, &bai );
	}

	// reuse a slot freed by DestroyBuffer, else grow the table (keeping all
	// parallel vectors in lockstep with bufferTable)
	uint32_t idx;
	if ( !freeBufferSlots.empty() ) {
		idx = freeBufferSlots.back();
		freeBufferSlots.pop_back();
		bufferTable[idx] = buf;
		bufferAllocs[idx] = alloc;
		bufferMapped[idx] = (byte *)info.pMappedData;
		bufferAddr[idx] = addr;
	} else {
		idx = (uint32_t)bufferTable.size();
		bufferTable.push_back( buf );
		bufferAllocs.push_back( alloc );
		bufferMapped.push_back( (byte *)info.pMappedData );
		bufferAddr.push_back( addr );
	}
	bufferCreates[ (int)usage & 15 ]++;
	VkMemoryPropertyFlags memFlags = 0;
	vmaGetAllocationMemoryProperties( vma, alloc, &memFlags );
	if ( !( memFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT ) ) {
		hostPlaced[idx] = { usage, size };
		if ( usage != BU_STORAGE ) {
			WarnHostPlaced( usage, size, __builtin_return_address( 0 ) );
		}
	}
	return (BufferHandle)( idx + 1 );
}

static const char *Vk_BufferUsageName( BufferUsage u ) {
	switch ( u ) {
		case BU_VERTEX:			return "vertex";
		case BU_INDEX:			return "index";
		case BU_UNIFORM:		return "uniform";
		case BU_STORAGE:		return "storage (CPU read-back)";
		case BU_SKIN:			return "skinning output";
		case BU_STORAGE_DEVICE:	return "GPU-only storage";
		case BU_STORAGE_UPLOAD:	return "upload storage";
		default:				return "other";
	}
}

// The CPU-visible VRAM window: the device-local heaps holding a HOST_VISIBLE memory type. Resizable BAR = that window is
// (nearly) the whole VRAM; without it NVIDIA exposes a separate 256 MB heap.
void VulkanBackend::CpuVisibleVram( uint64_t &usedBytes, uint64_t &sizeBytes, bool &resizableBar ) {
	usedBytes = sizeBytes = 0;
	resizableBar = false;
	if ( vma == NULL || physical == VK_NULL_HANDLE ) {
		return;
	}
	VkPhysicalDeviceMemoryProperties mp;
	vkGetPhysicalDeviceMemoryProperties( physical, &mp );
	VmaBudget budgets[VK_MAX_MEMORY_HEAPS];
	vmaGetHeapBudgets( vma, budgets );
	uint64_t largestDevice = 0;
	bool counted[VK_MAX_MEMORY_HEAPS] = {};
	for ( uint32_t h = 0; h < mp.memoryHeapCount; h++ ) {
		if ( mp.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT ) { largestDevice = Max( largestDevice, (uint64_t)mp.memoryHeaps[h].size ); }
	}
	for ( uint32_t t = 0; t < mp.memoryTypeCount; t++ ) {
		const VkMemoryPropertyFlags f = mp.memoryTypes[t].propertyFlags;
		const uint32_t h = mp.memoryTypes[t].heapIndex;
		if ( ( f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT ) && ( f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT ) && !counted[h] ) {
			counted[h] = true;
			usedBytes += budgets[h].usage;
			sizeBytes += mp.memoryHeaps[h].size;
		}
	}
	resizableBar = sizeBytes > 0 && sizeBytes * 10 >= largestDevice * 9;
}

// The first few buffers of a usage that land in system RAM are named one by one (size + creator, for addr2line); the rest
// are summed up by HostPlacedSummary, at most once a minute.
static const int VK_HOST_PLACED_NAMED = 5;
static const unsigned int VK_HOST_PLACED_SUMMARY_MS = 60000;

void VulkanBackend::WarnHostPlaced( BufferUsage usage, int size, void *caller ) {
	int &n = hostPlacedWarnings[ (int)usage & 15 ];
	n++;
	if ( n > VK_HOST_PLACED_NAMED ) {
		return;
	}
	char from[160];
#ifndef _WIN32
	Dl_info di;
	if ( dladdr( caller, &di ) && di.dli_fname ) {
		const char *mod = strrchr( di.dli_fname, '/' ) ? strrchr( di.dli_fname, '/' ) + 1 : di.dli_fname;
		if ( di.dli_sname ) {
			idStr::snPrintf( from, sizeof( from ), "%s %s", mod, di.dli_sname );
		} else {	// a static function: resolve offline with addr2line -f -C -e <binary> 0x<offset>
			idStr::snPrintf( from, sizeof( from ), "%s+0x%llx", mod, (unsigned long long)( (const char *)caller - (const char *)di.dli_fbase ) );
		}
	} else
#endif
	{
		idStr::snPrintf( from, sizeof( from ), "%p", caller );
	}
	uint64_t used, total;
	bool rebar;
	CpuVisibleVram( used, total, rebar );
	common->Warning( "VK: a %s buffer (%d KB, created from %s) is in SYSTEM RAM, not VRAM - the GPU reads it over PCIe. "
		"CPU-visible VRAM: %d of %d MB used (Resizable BAR %s)%s", Vk_BufferUsageName( usage ), Max( size >> 10, 1 ), from,
		(int)( used >> 20 ), (int)( total >> 20 ), rebar ? "on" : "off",
		n == VK_HOST_PLACED_NAMED ? va( " [further %s buffers there are summed up once a minute]", Vk_BufferUsageName( usage ) ) : "" );
}

// EndFrame: one line a minute while GPU-read buffers keep landing in system RAM - how many, and how many buffers of those
// usages were created in the same time (a per-frame churn shows as a creation rate of hundreds a second).
void VulkanBackend::HostPlacedSummary() {
	const unsigned int now = Sys_Milliseconds();
	if ( hostPlacedSummaryMs == 0 ) {
		hostPlacedSummaryMs = now;
		return;
	}
	const unsigned int elapsed = now - hostPlacedSummaryMs;
	if ( elapsed < VK_HOST_PLACED_SUMMARY_MS ) {
		return;
	}
	idStr placed, created;
	for ( int u = 0; u < 16; u++ ) {
		const int p = hostPlacedWarnings[u] - hostPlacedAtSummary[u];
		if ( u == BU_STORAGE || p <= 0 ) {
			continue;
		}
		const int c = bufferCreates[u] - createsAtSummary[u];
		placed += va( "%s%d %s", placed.Length() ? ", " : "", p, Vk_BufferUsageName( (BufferUsage)u ) );
		created += va( "%s%d %s (%.0f/s)", created.Length() ? ", " : "", c, Vk_BufferUsageName( (BufferUsage)u ), c * 1000.0 / elapsed );
	}
	if ( placed.Length() ) {
		uint64_t used, total;
		bool rebar;
		CpuVisibleVram( used, total, rebar );
		common->Warning( "VK: in the last %d s %s buffer(s) went to SYSTEM RAM, not VRAM (created in that time: %s). "
			"CPU-visible VRAM: %d of %d MB used (Resizable BAR %s); vkMemReport lists them", (int)( elapsed / 1000 ), placed.c_str(),
			created.c_str(), (int)( used >> 20 ), (int)( total >> 20 ), rebar ? "on" : "off" );
	}
	hostPlacedSummaryMs = now;
	memcpy( hostPlacedAtSummary, hostPlacedWarnings, sizeof( hostPlacedAtSummary ) );
	memcpy( createsAtSummary, bufferCreates, sizeof( createsAtSummary ) );
}

// vkMemReport: the heaps (VMA usage / budget) and the buffers that live in system RAM right now.
void VulkanBackend::MemReport() {
	if ( vma == NULL || physical == VK_NULL_HANDLE ) {
		common->Printf( "vkMemReport: no Vulkan device\n" );
		return;
	}
	VkPhysicalDeviceMemoryProperties mp;
	vkGetPhysicalDeviceMemoryProperties( physical, &mp );
	VmaBudget budgets[VK_MAX_MEMORY_HEAPS];
	vmaGetHeapBudgets( vma, budgets );
	common->Printf( "Vulkan memory heaps:\n" );
	for ( uint32_t h = 0; h < mp.memoryHeapCount; h++ ) {
		bool hostVisible = false;
		for ( uint32_t t = 0; t < mp.memoryTypeCount; t++ ) {
			if ( mp.memoryTypes[t].heapIndex == h && ( mp.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT ) ) { hostVisible = true; }
		}
		const bool dev = ( mp.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT ) != 0;
		common->Printf( "  heap %u: %-18s %6d MB, %6d MB used by this process, budget %6d MB\n", h,
			dev ? ( hostVisible ? "VRAM, CPU-visible" : "VRAM" ) : "system RAM", (int)( mp.memoryHeaps[h].size >> 20 ),
			(int)( budgets[h].usage >> 20 ), (int)( budgets[h].budget >> 20 ) );
	}
	uint64_t used, total;
	bool rebar;
	CpuVisibleVram( used, total, rebar );
	common->Printf( "  CPU-visible VRAM window: %d of %d MB used - Resizable BAR %s\n", (int)( used >> 20 ), (int)( total >> 20 ), rebar ? "on" : "off" );
	int count[16] = {};
	int64_t bytes[16] = {};
	for ( const auto &kv : hostPlaced ) {
		count[ (int)kv.second.usage & 15 ]++;
		bytes[ (int)kv.second.usage & 15 ] += kv.second.size;
	}
	common->Printf( "Buffers in system RAM now (the GPU reads them over PCIe):\n" );
	bool any = false;
	for ( int u = 0; u < 16; u++ ) {
		if ( count[u] == 0 && hostPlacedWarnings[u] == 0 ) { continue; }
		any = true;
		if ( u == BU_STORAGE ) {
			common->Printf( "  %-24s %5d buffers, %8.2f MB (host memory by design)\n", Vk_BufferUsageName( (BufferUsage)u ), count[u], bytes[u] / ( 1024.0 * 1024.0 ) );
		} else {
			common->Printf( "  %-24s %5d buffers, %8.2f MB  (%d placed there since start)\n", Vk_BufferUsageName( (BufferUsage)u ), count[u],
				bytes[u] / ( 1024.0 * 1024.0 ), hostPlacedWarnings[u] );
		}
	}
	if ( !any ) {
		common->Printf( "  none\n" );
	}
	// buffer churn: CreateBuffer calls since the last vkMemReport (run it twice, some seconds apart, in the scene to measure)
	const unsigned int now = Sys_Milliseconds();
	if ( memReportMs != 0 && now > memReportMs ) {
		const double secs = ( now - memReportMs ) / 1000.0;
		const int frames = Max( presentedFrames - memReportFrames, 0 );	// (presentedFrames restarts with a vid_restart)
		common->Printf( "Buffers created since the last vkMemReport (%.1f s, %d frames):\n", secs, frames );
		bool anyCreated = false;
		for ( int u = 0; u < 16; u++ ) {
			const int c = bufferCreates[u] - createsAtMemReport[u];
			if ( c <= 0 ) { continue; }
			anyCreated = true;
			common->Printf( "  %-24s %7d (%8.1f/s, %6.2f/frame), %d of them in system RAM\n", Vk_BufferUsageName( (BufferUsage)u ), c,
				c / secs, frames > 0 ? (double)c / frames : 0.0, hostPlacedWarnings[u] - hostPlacedAtMemReport[u] );
		}
		if ( !anyCreated ) {
			common->Printf( "  none\n" );
		}
	} else {
		common->Printf( "Buffers created: run vkMemReport again to see how many were created since this report\n" );
	}
	memReportMs = now;
	memReportFrames = presentedFrames;
	memcpy( hostPlacedAtMemReport, hostPlacedWarnings, sizeof( hostPlacedAtMemReport ) );
	memcpy( createsAtMemReport, bufferCreates, sizeof( createsAtMemReport ) );
}

static void Vk_MemReport_f( const idCmdArgs &args ) {
	if ( s_vkMemReportBackend ) {
		s_vkMemReportBackend->MemReport();
	} else {
		common->Printf( "vkMemReport: the Vulkan backend is not running\n" );
	}
}

void VulkanBackend::UpdateBuffer( BufferHandle b, int offset, int size, const void *data ) {
	if ( b < 1 || b > (BufferHandle)bufferMapped.size() || !data || size <= 0 ) {
		return;
	}
	byte *mapped = bufferMapped[b - 1];
	if ( mapped ) {		// persistent (host-visible) buffer; coherent, no flush needed
		memcpy( mapped + offset, data, (size_t)size );
	}
}

void VulkanBackend::DestroyBuffer( BufferHandle b ) {
	if ( b < 1 || b > (BufferHandle)bufferTable.size() ) {
		return;
	}
	uint32_t idx = (uint32_t)( b - 1 );
	hostPlaced.erase( idx );
	if ( bufferAllocs[idx] ) {		// only persistent buffers are ours to destroy
		// defer the vmaDestroy until in-flight frames that may reference it retire
		retiredBuffers.push_back( { bufferTable[idx], bufferAllocs[idx], FRAMES_IN_FLIGHT + 1 } );
		// the slot/handle is free to reuse now: already-recorded command buffers
		// hold the VkBuffer by value, and no new draw references this handle (the
		// vertexCache cleared block->vbo alongside this call).
		bufferTable[idx] = VK_NULL_HANDLE;
		bufferAllocs[idx] = NULL;
		bufferMapped[idx] = NULL;
		bufferAddr[idx] = 0;
		freeBufferSlots.push_back( idx );
	}
}

// Synchronous readback of a buffer (docs/gpu-offload-plan.md Phase 1). Phase-1 storage
// buffers are host-visible+coherent+mapped, so once the GPU is idle the compute writes are
// visible to the mapped pointer and this is a plain memcpy. A device-local storage buffer
// (bufferMapped == NULL) needs a TRANSFER_SRC -> staging -> map copy — that's the Phase-2
// extension; return false here so callers know the fast path wasn't taken. Stalls the GPU
// (vkQueueWaitIdle) — a dev/validation path, never a per-frame call.
bool VulkanBackend::ReadBuffer( BufferHandle b, void *dst, int size ) {
	if ( device == VK_NULL_HANDLE || b < 1 || b > (BufferHandle)bufferMapped.size() || !dst || size <= 0 ) {
		return false;
	}
	byte *mapped = bufferMapped[b - 1];
	if ( !mapped ) {
		return false;		// device-local (no host mapping) — Phase-2 staging readback
	}
	vkQueueWaitIdle( gfxQueue );	// all GPU writes complete + (coherent) visible to the host
	memcpy( dst, mapped, (size_t)size );
	return true;
}

// Called once per BeginFrame (after the slot's fence wait): age every retired
// buffer and destroy those whose TTL has elapsed. `force` (device idle at
// teardown) destroys them all regardless of TTL.
void VulkanBackend::DrainRetiredBuffers( bool force ) {
	for ( size_t i = 0; i < retiredBuffers.size(); ) {
		if ( force || --retiredBuffers[i].ttl <= 0 ) {
			vmaDestroyBuffer( vma, retiredBuffers[i].buffer, retiredBuffers[i].alloc );
			retiredBuffers[i] = retiredBuffers.back();
			retiredBuffers.pop_back();
		} else {
			i++;
		}
	}
}

/*
====================
VulkanBackend::LoadShader

<name> -> shaders/spv/<name>.vert.spv + .frag.spv, via the VFS with the same
build-tree dev fallback the GLSL loader uses (DUDE_SHADER_SPV_DIR).
====================
*/
// generated at build time by shaders/embed_shaders.py (shaders_embedded.cpp)
extern "C" bool Dude_GetEmbeddedShader( const char *name, const unsigned char **data, int *len );

static bool VK_ReadSpv( const char *fileName, std::vector<byte> &out ) {
	void *buf = NULL;
	int len = fileSystem->ReadFile( va( "shaders/spv/%s", fileName ), &buf, NULL );
	if ( len > 0 && buf != NULL ) {
		out.assign( (byte *)buf, (byte *)buf + len );
		fileSystem->FreeFile( buf );
		return true;
	}
#ifdef DUDE_SHADER_SPV_DIR
	FILE *f = fopen( va( "%s/%s", DUDE_SHADER_SPV_DIR, fileName ), "rb" );
	if ( f != NULL ) {
		fseek( f, 0, SEEK_END );
		long sz = ftell( f );
		fseek( f, 0, SEEK_SET );
		if ( sz > 0 ) {
			out.resize( (size_t)sz );
			size_t rd = fread( out.data(), 1, (size_t)sz, f );
			fclose( f );
			return rd == (size_t)sz;
		}
		fclose( f );
	}
#endif

	// embedded table: the always-present fallback so a bare binary renders
	const unsigned char *edata;
	int elen;
	if ( Dude_GetEmbeddedShader( va( "spv/%s", fileName ), &edata, &elen ) ) {
		out.assign( edata, edata + elen );
		return true;
	}
	return false;
}

ShaderHandle VulkanBackend::LoadShader( const char *name ) {
	if ( device == VK_NULL_HANDLE || name == NULL || name[0] == '\0' ) {
		return 0;
	}
	const int found = FindShaderIndex( name );
	if ( found >= 0 ) {
		return shaderTable[found].failed ? 0 : (ShaderHandle)( found + 1 );
	}

	ShaderRec rec;
	rec.name = name;

	std::vector<byte> vertSpv, fragSpv;
	if ( !VK_ReadSpv( va( "%s.vert.spv", name ), vertSpv )
	  || !VK_ReadSpv( va( "%s.frag.spv", name ), fragSpv ) ) {
		common->Warning( "VK shaders: missing SPIR-V pair for '%s' (shaders/spv)", name );
		rec.failed = true;
		AddShaderRec( rec );
		return 0;
	}

	VkShaderModuleCreateInfo mi = {};
	mi.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
	mi.codeSize = vertSpv.size();
	mi.pCode = (const uint32_t *)vertSpv.data();
	bool ok = vkCheck( vkCreateShaderModule( device, &mi, NULL, &rec.vert ), va( "vkCreateShaderModule(%s.vert)", name ) );
	mi.codeSize = fragSpv.size();
	mi.pCode = (const uint32_t *)fragSpv.data();
	ok = ok && vkCheck( vkCreateShaderModule( device, &mi, NULL, &rec.frag ), va( "vkCreateShaderModule(%s.frag)", name ) );

	// optional tessellation pair (DUDE tessellation): a shader gets a tess
	// variant only if BOTH .tesc.spv and .tese.spv exist and the device supports
	// tessellation. Absent = normal vert+frag shader (not an error). If one half
	// is present without the other, treat it as no tess variant.
	if ( ok && haveTessellation ) {
		std::vector<byte> tescSpv, teseSpv;
		if ( VK_ReadSpv( va( "%s.tesc.spv", name ), tescSpv )
		  && VK_ReadSpv( va( "%s.tese.spv", name ), teseSpv ) ) {
			mi.codeSize = tescSpv.size();
			mi.pCode = (const uint32_t *)tescSpv.data();
			bool tok = vkCheck( vkCreateShaderModule( device, &mi, NULL, &rec.tesc ), va( "vkCreateShaderModule(%s.tesc)", name ) );
			mi.codeSize = teseSpv.size();
			mi.pCode = (const uint32_t *)teseSpv.data();
			tok = tok && vkCheck( vkCreateShaderModule( device, &mi, NULL, &rec.tese ), va( "vkCreateShaderModule(%s.tese)", name ) );
			if ( !tok ) {
				if ( rec.tesc ) { vkDestroyShaderModule( device, rec.tesc, NULL ); rec.tesc = VK_NULL_HANDLE; }
				if ( rec.tese ) { vkDestroyShaderModule( device, rec.tese, NULL ); rec.tese = VK_NULL_HANDLE; }
			}
		}
	}

	if ( !ok ) {
		if ( rec.vert ) { vkDestroyShaderModule( device, rec.vert, NULL ); rec.vert = VK_NULL_HANDLE; }
		if ( rec.frag ) { vkDestroyShaderModule( device, rec.frag, NULL ); rec.frag = VK_NULL_HANDLE; }
		rec.failed = true;
	}
	return AddShaderRec( rec );
}

/*
====================
VulkanBackend::CreateShaderFromGlsl

Runtime GLSL->SPIR-V for custom (mod) ARB material stages: arb::ToGlsl emits
backend-neutral GLSL (SAMPLER_BINDING/VARY/UBO_BINDING macros, #include
"arbparams.glsl"), which this compiles for Vulkan exactly the way the offline
compile_spv.py builds the builtins — prepend prelude.vk.glsl, inject
`invariant gl_Position;` for the vertex stage, textually resolve #include,
compile with shaderc (target vulkan1.4). Cached in shaderTable by name so a
material's program is compiled once. Without DUDE_HAVE_SHADERC this returns 0
and the caller degrades the stage (SK_SKIP) — the pre-shaderc behaviour.
====================
*/
#ifdef DUDE_HAVE_SHADERC
// Read a shader source file (prelude / #include target) the same way the GL3
// loader does: VFS "shaders/<file>" first (moddable), then the source tree.
static bool VK_ReadShaderSource( const char *fileName, idStr &out ) {
	void *buf = NULL;
	int len = fileSystem->ReadFile( va( "shaders/%s", fileName ), &buf, NULL );
	if ( len >= 0 && buf ) {
		out.Clear();
		out.Append( (const char *)buf, len );
		fileSystem->FreeFile( buf );
		return true;
	}
#ifdef DUDE_SHADER_SOURCE_DIR
	FILE *f = fopen( va( "%s/%s", DUDE_SHADER_SOURCE_DIR, fileName ), "rb" );
	if ( f ) {
		fseek( f, 0, SEEK_END );
		long size = ftell( f );
		fseek( f, 0, SEEK_SET );
		if ( size > 0 ) {
			char *text = (char *)malloc( size );
			if ( text && fread( text, 1, size, f ) == (size_t)size ) {
				out.Clear();
				out.Append( text, size );
				free( text );
				fclose( f );
				return true;
			}
			free( text );
		}
		fclose( f );
	}
#endif
	// the copy embedded in the binary (embed_shaders.py packs every .glsl too): a release build
	// has no source folder, so the runtime compiler (custom ARB, md5 kernels) reads its prelude
	// and includes from here - the same order as GL3's loader (VFS, dev tree, embedded)
	const unsigned char *edata = NULL;
	int elen = 0;
	if ( Dude_GetEmbeddedShader( fileName, &edata, &elen ) && elen > 0 ) {
		out.Clear();
		out.Append( (const char *)edata, elen );
		return true;
	}
	return false;
}

// Textually resolve #include "file" in an in-memory body, recursively —
// mirrors compile_spv.py's expand_includes and the GL3 loader, so a
// runtime-compiled transpiled program sees the same arbparams.glsl the offline
// builtins do (the driver/shaderc never sees the #include directive itself).
static bool VK_ExpandIncludes( const char *body, idStr &out, int depth ) {
	if ( depth > 8 ) {
		common->Warning( "VK shaderc: #include depth > 8 (cycle?)" );
		return false;
	}
	const char *p = body;
	while ( *p ) {
		const char *nl = strchr( p, '\n' );
		const char *lineEnd = nl ? nl : p + strlen( p );
		const char *s = p;
		while ( s < lineEnd && ( *s == ' ' || *s == '\t' ) ) {
			s++;
		}
		if ( lineEnd - s >= 8 && idStr::Cmpn( s, "#include", 8 ) == 0 ) {
			const char *q1 = (const char *)memchr( s, '"', lineEnd - s );
			const char *q2 = q1 ? (const char *)memchr( q1 + 1, '"', lineEnd - ( q1 + 1 ) ) : NULL;
			if ( !q1 || !q2 ) {
				common->Warning( "VK shaderc: malformed #include" );
				return false;
			}
			idStr inc;
			inc.Append( q1 + 1, (int)( q2 - q1 - 1 ) );
			idStr incText;
			if ( !VK_ReadShaderSource( inc.c_str(), incText ) ) {
				common->Warning( "VK shaderc: couldn't read include shaders/%s", inc.c_str() );
				return false;
			}
			if ( !VK_ExpandIncludes( incText.c_str(), out, depth + 1 ) ) {
				return false;
			}
			out.Append( "\n", 1 );
		} else {
			out.Append( p, (int)( lineEnd - p ) );
			if ( nl ) {
				out.Append( "\n", 1 );
			}
		}
		if ( !nl ) {
			break;
		}
		p = nl + 1;
	}
	return true;
}

static bool VK_CompileGlslToSpv( const char *name, const char *body, shaderc_shader_kind kind, std::vector<uint32_t> &out ) {
	idStr full;
	if ( kind == shaderc_compute_shader ) {
		// Compute units are authored standalone (their own #version, no graphics prelude):
		// prelude.vk.glsl declares vertex/fragment layout bindings + VARY/SAMPLER_BINDING
		// macros and the invariant gl_Position that don't belong in — and won't compile in —
		// a compute stage. Just expand includes on the body directly.
		if ( !VK_ExpandIncludes( body, full, 0 ) ) {
			return false;
		}
	} else {
		idStr prelude;
		if ( !VK_ReadShaderSource( "prelude.vk.glsl", prelude ) ) {
			common->Warning( "VK shaderc: missing shaders/prelude.vk.glsl" );
			return false;
		}
		full = prelude;
		full.Append( "\n", 1 );
		if ( kind == shaderc_vertex_shader ) {
			// multi-pass depth invariance, exactly as compile_spv.py injects it
			full += "invariant gl_Position;\n";
		}
		if ( !VK_ExpandIncludes( body, full, 0 ) ) {
			return false;
		}
	}

	shaderc_compiler_t comp = shaderc_compiler_initialize();
	shaderc_compile_options_t opts = shaderc_compile_options_initialize();
	shaderc_compile_options_set_target_env( opts, shaderc_target_env_vulkan, shaderc_env_version_vulkan_1_4 );
	shaderc_compile_options_set_source_language( opts, shaderc_source_language_glsl );
	shaderc_compilation_result_t res = shaderc_compile_into_spv(
	    comp, full.c_str(), (size_t)full.Length(), kind, name, "main", opts );
	bool ok = shaderc_result_get_compilation_status( res ) == shaderc_compilation_status_success;
	if ( !ok ) {
		common->Warning( "VK shaderc: %s failed:\n%s", name, shaderc_result_get_error_message( res ) );
	} else {
		const uint32_t *code = (const uint32_t *)shaderc_result_get_bytes( res );
		size_t words = shaderc_result_get_length( res ) / sizeof( uint32_t );
		out.assign( code, code + words );
	}
	shaderc_result_release( res );
	shaderc_compile_options_release( opts );
	shaderc_compiler_release( comp );
	return ok;
}
#endif	// DUDE_HAVE_SHADERC

ShaderHandle VulkanBackend::CreateShaderFromGlsl( const char *name, const char *vertSrc, const char *fragSrc ) {
#ifdef DUDE_HAVE_SHADERC
	if ( device == VK_NULL_HANDLE || name == NULL || name[0] == '\0' || vertSrc == NULL || fragSrc == NULL ) {
		return 0;
	}
	const int found = FindShaderIndex( name );
	if ( found >= 0 ) {
		return shaderTable[found].failed ? 0 : (ShaderHandle)( found + 1 );
	}

	ShaderRec rec;
	rec.name = name;

	std::vector<uint32_t> vertSpv, fragSpv;
	if ( !VK_CompileGlslToSpv( name, vertSrc, shaderc_vertex_shader, vertSpv )
	  || !VK_CompileGlslToSpv( name, fragSrc, shaderc_fragment_shader, fragSpv ) ) {
		rec.failed = true;
		AddShaderRec( rec );
		return 0;
	}

	VkShaderModuleCreateInfo mi = {};
	mi.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
	mi.codeSize = vertSpv.size() * sizeof( uint32_t );
	mi.pCode = vertSpv.data();
	bool ok = vkCheck( vkCreateShaderModule( device, &mi, NULL, &rec.vert ), va( "vkCreateShaderModule(%s.vert)", name ) );
	mi.codeSize = fragSpv.size() * sizeof( uint32_t );
	mi.pCode = fragSpv.data();
	ok = ok && vkCheck( vkCreateShaderModule( device, &mi, NULL, &rec.frag ), va( "vkCreateShaderModule(%s.frag)", name ) );
	if ( !ok ) {
		if ( rec.vert ) { vkDestroyShaderModule( device, rec.vert, NULL ); rec.vert = VK_NULL_HANDLE; }
		if ( rec.frag ) { vkDestroyShaderModule( device, rec.frag, NULL ); rec.frag = VK_NULL_HANDLE; }
		rec.failed = true;
	}
	return AddShaderRec( rec );
#else
	(void)name; (void)vertSrc; (void)fragSrc;
	return 0;
#endif
}

// Compile a standalone compute GLSL source into a compute shader module (Phase 1).
// Mirrors CreateShaderFromGlsl but one stage (shaderc_compute_shader) into ShaderRec.comp.
// Cached by name in the same shaderTable (handle = index+1); a compute rec leaves vert/frag
// NULL. Namespace compute names (e.g. "cs_*") so they never collide with a graphics shader.
ShaderHandle VulkanBackend::CreateComputeShader( const char *name, const char *glslSrc ) {
#ifdef DUDE_HAVE_SHADERC
	if ( device == VK_NULL_HANDLE || name == NULL || name[0] == '\0' || glslSrc == NULL ) {
		return 0;
	}
	const int found = FindShaderIndex( name );
	if ( found >= 0 ) {
		return shaderTable[found].failed ? 0 : (ShaderHandle)( found + 1 );
	}

	ShaderRec rec;
	rec.name = name;

	std::vector<uint32_t> compSpv;
	if ( !VK_CompileGlslToSpv( name, glslSrc, shaderc_compute_shader, compSpv ) ) {
		rec.failed = true;
		AddShaderRec( rec );
		return 0;
	}

	VkShaderModuleCreateInfo mi = {};
	mi.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
	mi.codeSize = compSpv.size() * sizeof( uint32_t );
	mi.pCode = compSpv.data();
	if ( !vkCheck( vkCreateShaderModule( device, &mi, NULL, &rec.comp ), va( "vkCreateShaderModule(%s.comp)", name ) ) ) {
		rec.comp = VK_NULL_HANDLE;
		rec.failed = true;
	}
	return AddShaderRec( rec );
#else
	(void)name; (void)glslSrc;
	return 0;
#endif
}

// Build-time compiled compute shader (docs/rtx-irradiance-cache.md C0): shaders/<name>.comp -> spv/<name>.comp.spv
// through VK_ReadSpv (VFS -> build tree -> embedded), exactly like the graphics stages, so the GLSL is validated
// by compile_spv.py when the project builds and no runtime shaderc is involved. Same shaderTable / handle rules as
// CreateComputeShader (a compute rec leaves vert/frag NULL; GetComputePipeline reads .comp).
ShaderHandle VulkanBackend::LoadComputeShader( const char *name ) {
	if ( device == VK_NULL_HANDLE || name == NULL || name[0] == '\0' ) {
		return 0;
	}
	const int found = FindShaderIndex( name );
	if ( found >= 0 ) {
		return shaderTable[found].failed ? 0 : (ShaderHandle)( found + 1 );
	}
	ShaderRec rec;
	rec.name = name;
	std::vector<byte> compSpv;
	if ( !VK_ReadSpv( va( "%s.comp.spv", name ), compSpv ) ) {
		common->Warning( "VK shaders: missing SPIR-V for compute shader '%s' (shaders/spv/%s.comp.spv)", name, name );
		rec.failed = true;
		AddShaderRec( rec );
		return 0;
	}
	VkShaderModuleCreateInfo mi = {};
	mi.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
	mi.codeSize = compSpv.size();
	mi.pCode = (const uint32_t *)compSpv.data();
	if ( !vkCheck( vkCreateShaderModule( device, &mi, NULL, &rec.comp ), va( "vkCreateShaderModule(%s.comp)", name ) ) ) {
		rec.comp = VK_NULL_HANDLE;
		rec.failed = true;
	}
	return AddShaderRec( rec );
}

// r_vkPipelineStats (docs/rtx-irradiance-cache.md G0): does this pipeline's shader name match the readout filter?
static bool VK_PipelineStatsWanted( const char *name ) {
	const char *f = r_vkPipelineStats.GetString();
	if ( f == NULL || f[0] == '\0' || !strcmp( f, "0" ) ) {
		return false;
	}
	if ( !strcmp( f, "*" ) || !strcmp( f, "1" ) ) {
		return true;
	}
	return name != NULL && idStr::FindText( name, f, false ) >= 0;
}

// Build (or fetch from cache) a compute VkPipeline for a compute shader handle. Keyed by
// ShaderHandle in a map separate from the graphics pipelineCache (whose key encodes graphics
// state compute has none of). Caches VK_NULL_HANDLE for a missing/failed compute module so a
// failed shaderc compile isn't retried every dispatch. Reuses diskPipelineCache. (Phase 1.)
VkPipeline VulkanBackend::GetComputePipeline( ShaderHandle shader ) {
	auto it = computePipelineCache.find( shader );
	if ( it != computePipelineCache.end() ) {
		return it->second;
	}
	VkPipeline pipeline = VK_NULL_HANDLE;
	if ( shader >= 1 && shader <= (ShaderHandle)shaderTable.size()
	     && !shaderTable[shader - 1].failed && shaderTable[shader - 1].comp != VK_NULL_HANDLE ) {
		VkPipelineShaderStageCreateInfo stage = {};
		stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
		stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
		stage.module = shaderTable[shader - 1].comp;
		stage.pName = "main";
		VkComputePipelineCreateInfo cpci = {};
		cpci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
		cpci.stage = stage;
		cpci.layout = computePipeLayout;
		const bool statsWanted = havePipelineExecProps && VK_PipelineStatsWanted( shaderTable[shader - 1].name.c_str() );
		cpci.flags = statsWanted ? VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR : 0;
		frameTraceScope_t ftsPipe( FTS_EV_PIPELINE );	// r_frameTrace: a pipeline compiled this frame
		if ( !vkCheck( vkCreateComputePipelines( device, diskPipelineCache, 1, &cpci, NULL, &pipeline ), "vkCreateComputePipelines" ) ) {
			pipeline = VK_NULL_HANDLE;
		}
		if ( statsWanted && pipeline != VK_NULL_HANDLE ) {
			PrintPipelineStats( pipeline, shaderTable[shader - 1].name.c_str() );
		}
	}
	computePipelineCache[shader] = pipeline;		// cache success AND null (don't retry)
	return pipeline;
}

// r_vkPipelineStats (docs/rtx-irradiance-cache.md G0 register-headroom check): print everything the driver reports
// about a pipeline's executables (one per stage) - VK_KHR_pipeline_executable_properties statistics are driver-named
// (NVIDIA: register count / binary size / ...; RADV: VGPRs, SGPRs, spilled VGPRs, code size, ...), so the names are
// printed as given. Only called for pipelines created with the capture bit.
void VulkanBackend::PrintPipelineStats( VkPipeline pipeline, const char *name ) {
	if ( !havePipelineExecProps || pipeline == VK_NULL_HANDLE ) {
		return;
	}
	VkPipelineInfoKHR pi = {};
	pi.sType = VK_STRUCTURE_TYPE_PIPELINE_INFO_KHR;
	pi.pipeline = pipeline;
	uint32_t numExec = 0;
	if ( pfnGetPipelineExecutablePropertiesKHR( device, &pi, &numExec, NULL ) != VK_SUCCESS || numExec == 0 ) {
		common->Printf( "r_vkPipelineStats %s: no executable properties reported\n", name );
		return;
	}
	std::vector<VkPipelineExecutablePropertiesKHR> props( numExec );
	for ( uint32_t e = 0; e < numExec; e++ ) {
		props[e] = {};
		props[e].sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_PROPERTIES_KHR;
	}
	pfnGetPipelineExecutablePropertiesKHR( device, &pi, &numExec, props.data() );
	for ( uint32_t e = 0; e < numExec; e++ ) {
		VkPipelineExecutableInfoKHR ei = {};
		ei.sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_INFO_KHR;
		ei.pipeline = pipeline;
		ei.executableIndex = e;
		uint32_t numStats = 0;
		pfnGetPipelineExecutableStatisticsKHR( device, &ei, &numStats, NULL );
		std::vector<VkPipelineExecutableStatisticKHR> stats( numStats );
		for ( uint32_t s = 0; s < numStats; s++ ) {
			stats[s] = {};
			stats[s].sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_STATISTIC_KHR;
		}
		if ( numStats > 0 ) {
			pfnGetPipelineExecutableStatisticsKHR( device, &ei, &numStats, stats.data() );
		}
		common->Printf( "r_vkPipelineStats %s [%s] (subgroup %u):\n", name, props[e].name, props[e].subgroupSize );
		for ( uint32_t s = 0; s < numStats; s++ ) {
			const VkPipelineExecutableStatisticKHR &st = stats[s];
			switch ( st.format ) {
				case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_BOOL32_KHR:
					common->Printf( "    %-32s = %s\n", st.name, st.value.b32 ? "true" : "false" ); break;
				case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_INT64_KHR:
					common->Printf( "    %-32s = %lld\n", st.name, (long long)st.value.i64 ); break;
				case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_UINT64_KHR:
					common->Printf( "    %-32s = %llu\n", st.name, (unsigned long long)st.value.u64 ); break;
				case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_FLOAT64_KHR:
					common->Printf( "    %-32s = %.3f\n", st.name, st.value.f64 ); break;
				default:
					common->Printf( "    %-32s = ?\n", st.name ); break;
			}
		}
	}
}

// Record a compute dispatch onto cb: bind the pipeline, allocate + write + bind a storage
// descriptor set, push params, vkCmdDispatch. Returns the allocated set so the CALLER reclaims
// it (free after idle for the synchronous self-test; retire behind the frame fence mid-frame).
// VK_NULL_HANDLE = nothing recorded. Barriers are the caller's job (they know the consumer:
// HOST for readback, VERTEX_INPUT for skinning). Must be recorded outside a render pass. (Phase 1.)
VkDescriptorSet VulkanBackend::RecordDispatch( VkCommandBuffer cb, const ComputeArgs &args ) {
	VkPipeline pipeline = GetComputePipeline( args.shader );
	if ( pipeline == VK_NULL_HANDLE ) {
		return VK_NULL_HANDLE;
	}
	VkDescriptorSetAllocateInfo ai = {};
	ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
	ai.descriptorPool = computePool;
	ai.descriptorSetCount = 1;
	ai.pSetLayouts = &setLayoutCompute;
	VkDescriptorSet set = VK_NULL_HANDLE;
	if ( vkAllocateDescriptorSets( device, &ai, &set ) != VK_SUCCESS ) {
		common->Warning( "VK: compute descriptor pool exhausted" );
		return VK_NULL_HANDLE;
	}
	// write only the bound storage buffers (and images); a compute shader statically uses only
	// what it binds, so unbound bindings need no descriptor.
	VkDescriptorBufferInfo bi[8] = {};
	VkDescriptorImageInfo ii[2] = {};
	VkWriteDescriptorSet w[10] = {};
	int n = 0;
	for ( int i = 0; i < 8; i++ ) {
		if ( args.storage[i] < 1 || args.storage[i] > (BufferHandle)bufferTable.size() ) {
			continue;
		}
		bi[n].buffer = bufferTable[args.storage[i] - 1];
		bi[n].offset = (VkDeviceSize)args.storageOffset[i];						// a storage-ring slice (AllocStorage), else 0
		bi[n].range = args.storageRange[i] > 0 ? (VkDeviceSize)args.storageRange[i] : VK_WHOLE_SIZE;
		w[n].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		w[n].dstSet = set;
		w[n].dstBinding = (uint32_t)i;
		w[n].descriptorCount = 1;
		w[n].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		w[n].pBufferInfo = &bi[n];
		n++;
	}
	// DUDE: sampled images, bindings 8-9, each with its own sampler (filter / wrap)
	for ( int i = 0; i < 2; i++ ) {
		const ImageHandle img = args.images[i];
		if ( img < 1 || img > (ImageHandle)imageTable.size() || !imageTable[img - 1].live
				|| imageTable[img - 1].view == VK_NULL_HANDLE || imageTable[img - 1].sampler == VK_NULL_HANDLE ) {
			continue;
		}
		ii[i].sampler = imageTable[img - 1].sampler;
		ii[i].imageView = imageTable[img - 1].view;
		ii[i].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		w[n].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		w[n].dstSet = set;
		w[n].dstBinding = (uint32_t)( 8 + i );
		w[n].descriptorCount = 1;
		w[n].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		w[n].pImageInfo = &ii[i];
		n++;
	}
	if ( n > 0 ) {
		vkUpdateDescriptorSets( device, (uint32_t)n, w, 0, NULL );
	}
	vkCmdBindPipeline( cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline );
	vkCmdBindDescriptorSets( cb, VK_PIPELINE_BIND_POINT_COMPUTE, computePipeLayout, 0, 1, &set, 0, NULL );
	if ( args.pushConstants && args.pushConstantSize > 0 ) {
		uint32_t pcSize = (uint32_t)( args.pushConstantSize > 128 ? 128 : args.pushConstantSize );
		vkCmdPushConstants( cb, computePipeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, pcSize, args.pushConstants );
	}
	vkCmdDispatch( cb, args.groupsX ? args.groupsX : 1, args.groupsY ? args.groupsY : 1, args.groupsZ ? args.groupsZ : 1 );
	return set;
}

void VulkanBackend::Dispatch( const ComputeArgs &args ) {
	if ( device == VK_NULL_HANDLE || computePipeLayout == VK_NULL_HANDLE || !frameOpen || skipFrame ) {
		return;
	}
	// a vkCmdDispatch is illegal inside a render pass; the compute lane records in the
	// pre-scene window on the frame cb. If a scene/target pass is already open, skip
	// (Phase 2 sequences dispatches before the scene pass opens) - unless the caller asked for a
	// MID-SCENE dispatch (ComputeArgs::midScene, the RT irradiance cache resolve between the DI
	// chain's target passes): then the open scene pass is ended here and the next Draw resumes it
	// through EnsureScenePass (load variant), the same contract RtaoDenoise / RunFsr2 use. A target
	// pass mid-recording can never be resumed from here, so that case stays refused.
	if ( insideTargetPass || ( insideScenePass && !args.midScene ) ) {
		static bool warned = false;
		if ( !warned ) { warned = true; common->Warning( "VK: Dispatch() inside a render pass — skipped (record it pre-scene)" ); }
		return;
	}
	VkCommandBuffer cb = frames[frameIndex].cb;
	if ( insideScenePass ) {
		vkCmdEndRenderPass( cb );		// midScene: scene pass resumes on the next Draw (EnsureScenePass)
		insideScenePass = false;
	}
	if ( args.afterFragmentWrites ) {
		// the dispatch reads storage this frame's FRAGMENT shaders wrote (cache accumulation atomics): a
		// render pass's implicit dependencies cover attachments only, so order the buffer writes explicitly
		VkMemoryBarrier pre = {};
		pre.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
		pre.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
		pre.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
		vkCmdPipelineBarrier( cb, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
			VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &pre, 0, NULL, 0, NULL );
	}
	VkDescriptorSet set = RecordDispatch( cb, args );
	if ( set == VK_NULL_HANDLE ) {
		return;
	}
	// make compute writes available to subsequent vertex fetch / shader reads this frame.
	// COMPUTE_SHADER is in the destination set so a following dispatch can consume this one's
	// output (the MD5 skin runs as position pass -> tangent-derive pass over the same buffer).
	// deferBarrier: a batch of independent dispatches (skin/deform flush) writes disjoint
	// buffers, so no barrier is needed between them — the caller emits one PostComputeBarrier()
	// after the batch. Standalone dispatches (default) self-barrier here.
	if ( !args.deferBarrier ) {
		PostComputeBarrier();
	}
	retiredComputeSets[frameIndex].push_back( set );
}

// One compute->consumer barrier for a batch of deferBarrier dispatches (see ComputeArgs).
// Identical masks to the per-dispatch barrier above: SHADER_WRITE -> vertex-attribute /
// index / shader read+write, so the skinned/deformed vertex buffers are visible to the
// draws (and to a following deform dispatch that reads a skin output).
void VulkanBackend::FragmentStorageBarrier() {
	if ( device == VK_NULL_HANDLE || !frameOpen || skipFrame ) {
		return;
	}
	if ( insideTargetPass ) {
		static bool warned = false;
		if ( !warned ) { warned = true; common->Warning( "VK: FragmentStorageBarrier() inside a target pass - skipped (call it between passes)" ); }
		return;
	}
	VkCommandBuffer cb = frames[frameIndex].cb;
	if ( insideScenePass ) {
		vkCmdEndRenderPass( cb );		// suspended like BeginTargetPass does; the next Draw resumes it (EnsureScenePass)
		insideScenePass = false;
	}
	VkMemoryBarrier mb = {};
	mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
	mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
	mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
	vkCmdPipelineBarrier( cb, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 1, &mb, 0, NULL, 0, NULL );
}

void VulkanBackend::PostComputeBarrier() {
	if ( device == VK_NULL_HANDLE || !frameOpen || skipFrame || insideScenePass || insideTargetPass ) {
		return;
	}
	VkCommandBuffer cb = frames[frameIndex].cb;
	VkMemoryBarrier mb = {};
	mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
	mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
	mb.dstAccessMask = VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_INDEX_READ_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
	VkPipelineStageFlags dstStage = VK_PIPELINE_STAGE_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT
		| VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
	// R3.5 animated BLAS: also make the skinned vertex writes visible to an acceleration-structure
	// build/refit that consumes gpuSkinVB as geometry this frame (skin compute -> AS build). The
	// AS-build stage/access flags are only legal when the extension is enabled, so add them solely on
	// RT-capable devices. When no AS build actually reads the skin this frame the widened dst scope is
	// a harmless no-op (nothing waits in that stage). The existing AS-build -> fragment ray-read
	// barrier then carries the skinned geometry into the shadow trace.
	if ( haveRayQuery ) {
		mb.dstAccessMask |= VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR;
		dstStage |= VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
	}
	vkCmdPipelineBarrier( cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, dstStage,
		0, 1, &mb, 0, NULL, 0, NULL );
}

// Synchronous compute dispatch on the dedicated upload cb: record, barrier to HOST, submit,
// wait. Leaves the result visible to a subsequent ReadBuffer. Stalls the GPU — dev/validation
// and load-time only, never per-frame. (Phase 1/2.)
void VulkanBackend::DispatchSync( const ComputeArgs &args ) {
	if ( device == VK_NULL_HANDLE || computePipeLayout == VK_NULL_HANDLE || uploadCb == VK_NULL_HANDLE ) {
		return;
	}
	vkQueueWaitIdle( gfxQueue );
	BeginSyncUpload( "sync:DispatchSync" );
	VkDescriptorSet set = RecordDispatch( uploadCb, args );
	if ( set != VK_NULL_HANDLE ) {
		VkMemoryBarrier mb = {};
		mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
		mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
		mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
		vkCmdPipelineBarrier( uploadCb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
			0, 1, &mb, 0, NULL, 0, NULL );
	}
	EndSyncUpload( "vkWaitForFences(DispatchSync)" );
	if ( set != VK_NULL_HANDLE ) {
		vkFreeDescriptorSets( device, computePool, 1, &set );		// cb done -> safe
	}
}

// r_vkComputeTest: validate the whole compute lane end to end. Seeds a host-visible storage
// buffer with 0..N-1, dispatches a kernel that doubles each element, reads it back and checks
// data[i] == 2*i. Two staged checks isolate a failure: the raw seed round-trip (buffer create +
// ReadBuffer, no compute) then the dispatched result. Synchronous one-shot (dev tool) — records
// on the upload cb and waits idle, so never call it per-frame. (Phase 1.)
void VulkanBackend::ComputeSelfTest() {
	if ( device == VK_NULL_HANDLE || computePipeLayout == VK_NULL_HANDLE || uploadCb == VK_NULL_HANDLE ) {
		common->Printf( "VK compute self-test: unavailable (no compute lane)\n" );
		return;
	}
	static const char *kSrc =
		"#version 450\n"
		"layout(local_size_x = 64) in;\n"
		"layout(std430, binding = 0) buffer B { uint v[]; };\n"
		"layout(push_constant) uniform PC { uint count; } pc;\n"
		"void main() {\n"
		"    uint i = gl_GlobalInvocationID.x;\n"
		"    if ( i < pc.count ) { v[i] = v[i] * 2u; }\n"
		"}\n";
	ShaderHandle sh = CreateComputeShader( "cs_selftest", kSrc );
	if ( sh == 0 ) {
		common->Printf( "VK compute self-test: FAIL (compute shader did not compile)\n" );
		return;
	}
	const int N = 256;
	uint32_t seed[N];
	for ( int i = 0; i < N; i++ ) { seed[i] = (uint32_t)i; }
	BufferHandle buf = CreateBuffer( BU_STORAGE, N * (int)sizeof( uint32_t ), seed );
	if ( buf == 0 ) {
		common->Printf( "VK compute self-test: FAIL (storage buffer alloc)\n" );
		return;
	}

	// check 1: raw seed survives buffer-create + readback (isolates the buffer path from compute)
	uint32_t back[N];
	bool ok = ReadBuffer( buf, back, N * (int)sizeof( uint32_t ) );
	for ( int i = 0; ok && i < N; i++ ) {
		if ( back[i] != (uint32_t)i ) {
			common->Printf( "VK compute self-test: FAIL (seed round-trip at i=%d: %u != %d)\n", i, back[i], i );
			ok = false;
		}
	}
	if ( !ok ) { DestroyBuffer( buf ); return; }

	// check 2: dispatch the doubling kernel, read back, verify data[i] == 2*i
	uint32_t count = (uint32_t)N;
	ComputeArgs ca = {};
	ca.shader = sh;
	ca.storage[0] = buf;
	ca.pushConstants = &count;
	ca.pushConstantSize = (int)sizeof( count );
	ca.groupsX = ( N + 63 ) / 64; ca.groupsY = 1; ca.groupsZ = 1;

	DispatchSync( ca );
	const bool readOk = ReadBuffer( buf, back, N * (int)sizeof( uint32_t ) );
	int firstBad = -1;
	for ( int i = 0; readOk && i < N; i++ ) {
		if ( back[i] != (uint32_t)( 2 * i ) ) { firstBad = i; break; }
	}
	if ( !readOk ) {
		common->Printf( "VK compute self-test: FAIL (readback failed)\n" );
	} else if ( firstBad >= 0 ) {
		// a no-op dispatch (null pipeline) leaves the seed untouched, so it also lands here
		common->Printf( "VK compute self-test: FAIL (result at i=%d: %u != %d)\n", firstBad, back[firstBad], 2 * firstBad );
	} else {
		common->Printf( "VK compute self-test: PASS (%d elements doubled on the GPU)\n", N );
	}
	DestroyBuffer( buf );
}

/*
====================
VulkanBackend::GetBufferDeviceAddress

GPU virtual address of a buffer (Vulkan buffer_device_address). Returns the value
cached at creation (a buffer's address is fixed for its lifetime), or 0 for a buffer
that lacks SHADER_DEVICE_ADDRESS usage (ring slots, non-BDA usages, feature absent) or
an invalid handle. Cached rather than re-queried so this never calls
vkGetBufferDeviceAddress on a buffer without the usage bit (which is invalid).
(Phase 3.2b BDA primitive.)
====================
*/
unsigned long long VulkanBackend::GetBufferDeviceAddress( BufferHandle b ) {
	if ( b < 1 || b > (BufferHandle)bufferAddr.size() ) {
		return 0;
	}
	return (unsigned long long)bufferAddr[b - 1];
}

// r_vkBdaTest: validate the buffer-device-address plumbing that Phase 3.2b needs to draw
// per-surface geometry without one unified vertex buffer. Seeds a storage buffer with 0..N-1,
// queries its GPU address, and dispatches a kernel that reads N uints THROUGH THAT RAW POINTER
// (GL_EXT_buffer_reference, no bound buffer at that binding) and writes the sum to a separate
// bound SSBO. Verifies the sum == N*(N-1)/2. Proves: feature enabled, address query works, and a
// shader can dereference the pointer. Synchronous one-shot (dev tool) — never call per-frame.
void VulkanBackend::BdaSelfTest() {
	if ( device == VK_NULL_HANDLE || computePipeLayout == VK_NULL_HANDLE || uploadCb == VK_NULL_HANDLE ) {
		common->Printf( "VK BDA self-test: unavailable (no compute lane)\n" );
		return;
	}
	if ( !haveBufferDeviceAddress ) {
		common->Printf( "VK BDA self-test: unavailable (device lacks bufferDeviceAddress)\n" );
		return;
	}
	// The source is read via a buffer_reference pointer carried in the push constant (NOT bound to
	// a descriptor); only the output sum is a bound SSBO at binding 0. buffer_reference is itself a
	// 64-bit handle, so the push-constant address needs no separate int64 extension.
	static const char *kSrc =
		"#version 450\n"
		"#extension GL_EXT_buffer_reference : require\n"
		"layout(local_size_x = 64) in;\n"
		"layout(buffer_reference, std430, buffer_reference_align = 4) readonly buffer SrcRef { uint v[]; };\n"
		"layout(std430, binding = 0) buffer Out { uint sum; } outb;\n"
		"layout(push_constant) uniform PC { SrcRef src; uint count; } pc;\n"
		"void main() {\n"
		"    if ( gl_GlobalInvocationID.x != 0u ) { return; }\n"
		"    uint s = 0u;\n"
		"    for ( uint i = 0u; i < pc.count; i++ ) { s += pc.src.v[i]; }\n"
		"    outb.sum = s;\n"
		"}\n";
	ShaderHandle sh = CreateComputeShader( "cs_bdatest", kSrc );
	if ( sh == 0 ) {
		common->Printf( "VK BDA self-test: FAIL (compute shader did not compile)\n" );
		return;
	}

	const int N = 256;
	uint32_t seed[N];
	uint32_t expect = 0;
	for ( int i = 0; i < N; i++ ) { seed[i] = (uint32_t)i; expect += (uint32_t)i; }
	BufferHandle src = CreateBuffer( BU_STORAGE, N * (int)sizeof( uint32_t ), seed );
	BufferHandle out = CreateBuffer( BU_STORAGE, (int)sizeof( uint32_t ), NULL );
	if ( src == 0 || out == 0 ) {
		common->Printf( "VK BDA self-test: FAIL (storage buffer alloc)\n" );
		if ( src ) { DestroyBuffer( src ); }
		if ( out ) { DestroyBuffer( out ); }
		return;
	}

	// check 1: the address query returns non-zero (feature + usage bit + query all wired)
	unsigned long long addr = GetBufferDeviceAddress( src );
	if ( addr == 0 ) {
		common->Printf( "VK BDA self-test: FAIL (GetBufferDeviceAddress returned 0)\n" );
		DestroyBuffer( src );
		DestroyBuffer( out );
		return;
	}

	// check 2: the shader dereferences that pointer, sums, and writes it to the bound out buffer
	struct { unsigned long long addr; uint32_t count; } pc;
	pc.addr = addr;
	pc.count = (uint32_t)N;
	ComputeArgs ca = {};
	ca.shader = sh;
	ca.storage[0] = out;			// binding 0 = the output sum (the source comes via the pointer)
	ca.pushConstants = &pc;
	ca.pushConstantSize = (int)sizeof( pc );
	ca.groupsX = 1; ca.groupsY = 1; ca.groupsZ = 1;
	DispatchSync( ca );

	uint32_t got = 0;
	const bool readOk = ReadBuffer( out, &got, (int)sizeof( got ) );
	if ( !readOk ) {
		common->Printf( "VK BDA self-test: FAIL (readback failed)\n" );
	} else if ( got != expect ) {
		common->Printf( "VK BDA self-test: FAIL (sum via pointer = %u, expected %u)\n", got, expect );
	} else {
		common->Printf( "VK BDA self-test: PASS (GPU summed %d uints through a device-address pointer 0x%llx = %u)\n",
			N, addr, got );
	}
	DestroyBuffer( src );
	DestroyBuffer( out );
}

/*
================================================================================
R2 ray-query acceleration structures (docs/rtx-shadow-roadmap.md)

Synchronous builds on the upload cb (DispatchSync's submit idiom) — load-time and
validation use; the per-frame TLAS rebuild + BLAS refit lanes move onto the frame
command buffer when R3 consumes them. All buffers host-visible (D3-scale AS data
is small); device-local staging is a later perf pass, mirroring the
static-vertex-buffer history.
================================================================================
*/

bool VulkanBackend::SupportsRayQuery() {
	return haveRayQuery && device != VK_NULL_HANDLE && uploadCb != VK_NULL_HANDLE;
}

bool VulkanBackend::CreateRtBuffer( VkBufferUsageFlags usage, VkDeviceSize size, const void *data, RtBuf &rb, bool deviceLocal ) {
	VkBufferCreateInfo bci = {};
	bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
	bci.size = size;
	bci.usage = usage | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;	// BDA works on device-local too
	bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	VmaAllocationCreateInfo aci = {};
	if ( deviceLocal ) {
		// GPU-only (AS storage / build scratch): device-local VRAM, no host mapping. data must be NULL.
		aci.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
	} else {
		// host-written (build inputs / instance / geometry table): host-visible + persistently mapped
		aci.usage = VMA_MEMORY_USAGE_AUTO;
		aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
		aci.requiredFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
	}
	VmaAllocationInfo info = {};
	if ( !vkCheck( vmaCreateBuffer( vma, &bci, &aci, &rb.buf, &rb.alloc, &info ), "vmaCreateBuffer(rt)" ) ) {
		rb.buf = VK_NULL_HANDLE;
		rb.alloc = NULL;
		return false;
	}
	if ( data ) {					// only ever set on host-visible buffers; device-local pMappedData is NULL
		memcpy( info.pMappedData, data, (size_t)size );
	}
	rb.map = info.pMappedData;		// NULL for device-local buffers (not host-mapped)
	VkBufferDeviceAddressInfo bai = {};
	bai.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
	bai.buffer = rb.buf;
	rb.addr = (VkDeviceAddress)vkGetBufferDeviceAddress( device, &bai );
	return true;
}

void VulkanBackend::DestroyRtBuffer( RtBuf &rb ) {
	if ( rb.buf != VK_NULL_HANDLE ) {
		vmaDestroyBuffer( vma, rb.buf, rb.alloc );
	}
	rb.buf = VK_NULL_HANDLE;
	rb.alloc = NULL;
	rb.addr = 0;
	rb.map = NULL;
}

// Size, create and build one AS synchronously; the fence wait doubles as the build->consume
// dependency barrier (a TLAS build reading a BLAS built the same way is already ordered).
bool VulkanBackend::BuildAsSync( VkAccelerationStructureTypeKHR type, const VkAccelerationStructureGeometryKHR &geom,
		uint32_t primCount, RtBuf &asBuf, VkAccelerationStructureKHR &as ) {
	VkAccelerationStructureBuildGeometryInfoKHR bgi = {};
	bgi.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
	bgi.type = type;
	bgi.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
	bgi.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
	bgi.geometryCount = 1;
	bgi.pGeometries = &geom;
	VkAccelerationStructureBuildSizesInfoKHR sizes = {};
	sizes.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;
	pfnGetAsBuildSizes( device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &bgi, &primCount, &sizes );
	if ( !CreateRtBuffer( VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR, sizes.accelerationStructureSize, NULL, asBuf, /*deviceLocal*/true ) ) {
		return false;
	}
	RtBuf scratch;
	if ( !CreateRtBuffer( VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, sizes.buildScratchSize + asScratchAlignment, NULL, scratch, /*deviceLocal*/true ) ) {
		DestroyRtBuffer( asBuf );
		return false;
	}
	VkAccelerationStructureCreateInfoKHR asci = {};
	asci.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR;
	asci.buffer = asBuf.buf;
	asci.size = sizes.accelerationStructureSize;
	asci.type = type;
	if ( !vkCheck( pfnCreateAs( device, &asci, NULL, &as ), "vkCreateAccelerationStructureKHR" ) ) {
		as = VK_NULL_HANDLE;
		DestroyRtBuffer( asBuf );
		DestroyRtBuffer( scratch );
		return false;
	}
	bgi.dstAccelerationStructure = as;
	bgi.scratchData.deviceAddress = ( scratch.addr + asScratchAlignment - 1 ) & ~(VkDeviceAddress)( asScratchAlignment - 1 );
	VkAccelerationStructureBuildRangeInfoKHR range = {};
	range.primitiveCount = primCount;
	const VkAccelerationStructureBuildRangeInfoKHR *pRange = &range;
	vkQueueWaitIdle( gfxQueue );
	BeginSyncUpload( "sync:BuildAsSync" );
	pfnCmdBuildAs( uploadCb, 1, &bgi, &pRange );
	EndSyncUpload( "vkWaitForFences(BuildAsSync)" );
	DestroyRtBuffer( scratch );
	return true;
}

BlasHandle VulkanBackend::CreateBlas( const float *positions, int numVerts, int posStride,
		const int *indexes, int numIndexes ) {
	if ( !SupportsRayQuery() || positions == NULL || indexes == NULL || numVerts <= 0 || numIndexes < 3 ) {
		return 0;
	}
	// stage the inputs; freed right after the synchronous build (the AS holds no reference)
	RtBuf vb, ib;
	if ( !CreateRtBuffer( VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR,
			(VkDeviceSize)numVerts * (VkDeviceSize)posStride, positions, vb ) ) {
		return 0;
	}
	if ( !CreateRtBuffer( VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR,
			(VkDeviceSize)numIndexes * sizeof( int ), indexes, ib ) ) {
		DestroyRtBuffer( vb );
		return 0;
	}
	VkAccelerationStructureGeometryKHR geom = {};
	geom.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
	geom.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
	geom.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
	geom.geometry.triangles.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
	geom.geometry.triangles.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
	geom.geometry.triangles.vertexData.deviceAddress = vb.addr;
	geom.geometry.triangles.vertexStride = (VkDeviceSize)posStride;
	geom.geometry.triangles.maxVertex = (uint32_t)( numVerts - 1 );
	geom.geometry.triangles.indexType = VK_INDEX_TYPE_UINT32;
	geom.geometry.triangles.indexData.deviceAddress = ib.addr;

	RtBlas blas;
	const bool ok = BuildAsSync( VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, geom,
		(uint32_t)( numIndexes / 3 ), blas.buf, blas.as );
	DestroyRtBuffer( vb );
	DestroyRtBuffer( ib );
	if ( !ok ) {
		return 0;
	}
	VkAccelerationStructureDeviceAddressInfoKHR dai = {};
	dai.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR;
	dai.accelerationStructure = blas.as;
	blas.addr = pfnGetAsDeviceAddress( device, &dai );
	// reuse a freed slot if one exists (level-scoped churn), else append
	for ( size_t i = 0; i < rtBlases.size(); i++ ) {
		if ( rtBlases[i].as == VK_NULL_HANDLE ) {
			rtBlases[i] = blas;
			return (BlasHandle)( i + 1 );
		}
	}
	rtBlases.push_back( blas );
	return (BlasHandle)rtBlases.size();
}

// R3.5: an animated BLAS takes one geometry per surface; a Doom 3 character is ~6-10 srfTriangles,
// so a fixed stack cap avoids per-frame heap churn in RefitBlas (the hot path). Well above any real
// model's surface count; CreateBlasFromBuffers/RefitBlas reject a larger set rather than truncate.
static const int MAX_BLAS_GEOMS = 64;

// Fill the Vk triangle-geometry + build-range arrays for a device-buffer-fed BLAS from BlasGeometry[].
// Shared by CreateBlasFromBuffers (BUILD) and RefitBlas (UPDATE) — only the mode/scratch/AS handles
// differ between them, the per-surface geometry description is identical. Caller guarantees
// count <= MAX_BLAS_GEOMS. xyz is the first 3 floats at vertexAddress; indices are 32-bit, surface-local.
static void R_VkFillBlasGeoms( const RHI::BlasGeometry *geoms, int count,
		VkAccelerationStructureGeometryKHR *vkGeoms, VkAccelerationStructureBuildRangeInfoKHR *ranges,
		uint32_t *primCounts ) {
	for ( int i = 0; i < count; i++ ) {
		const RHI::BlasGeometry &g = geoms[i];
		VkAccelerationStructureGeometryKHR &vg = vkGeoms[i];
		memset( &vg, 0, sizeof( vg ) );
		vg.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
		vg.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
		// perforated casters: alpha-tested geometry is NON-opaque so an alpha-testing ray receives
		// its triangles as candidates (BlasGeometry::alphaTest)
		vg.flags = ( g.alphaTest != 0 ) ? 0 : VK_GEOMETRY_OPAQUE_BIT_KHR;
		vg.geometry.triangles.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
		vg.geometry.triangles.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
		vg.geometry.triangles.vertexData.deviceAddress = (VkDeviceAddress)g.vertexAddress;
		vg.geometry.triangles.vertexStride = (VkDeviceSize)g.vertexStride;
		vg.geometry.triangles.maxVertex = g.vertexCount > 0 ? g.vertexCount - 1 : 0;
		vg.geometry.triangles.indexType = VK_INDEX_TYPE_UINT32;
		vg.geometry.triangles.indexData.deviceAddress = (VkDeviceAddress)g.indexAddress;
		memset( &ranges[i], 0, sizeof( ranges[i] ) );
		ranges[i].primitiveCount = g.indexCount / 3;
		primCounts[i] = g.indexCount / 3;
	}
}

// Build one multi-geometry BLAS directly from GPU device buffers (gpuSkinVB + static index buffers),
// synchronously on the upload cb. allowUpdate makes it refit-capable and allocates the persistent
// update-scratch RefitBlas reuses. Rare (first sight / topology change); the per-frame path is RefitBlas.
BlasHandle VulkanBackend::CreateBlasFromBuffers( const BlasGeometry *geoms, int count, bool allowUpdate ) {
	frameTraceScope_t ftsBlas( FTS_EV_BLAS );	// r_frameTrace: a synchronous BLAS build (queue drain + build)
	if ( !SupportsRayQuery() || geoms == NULL || count <= 0 || count > MAX_BLAS_GEOMS ) {
		return 0;
	}
	VkAccelerationStructureGeometryKHR vkGeoms[MAX_BLAS_GEOMS];
	VkAccelerationStructureBuildRangeInfoKHR ranges[MAX_BLAS_GEOMS];
	uint32_t primCounts[MAX_BLAS_GEOMS];
	R_VkFillBlasGeoms( geoms, count, vkGeoms, ranges, primCounts );

	VkBuildAccelerationStructureFlagsKHR flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
	if ( allowUpdate ) {
		flags |= VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR;
	}
	VkAccelerationStructureBuildGeometryInfoKHR bgi = {};
	bgi.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
	bgi.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
	bgi.flags = flags;
	bgi.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
	bgi.geometryCount = (uint32_t)count;
	bgi.pGeometries = vkGeoms;
	VkAccelerationStructureBuildSizesInfoKHR sizes = {};
	sizes.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;
	pfnGetAsBuildSizes( device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &bgi, primCounts, &sizes );

	RtBlas blas;
	if ( !CreateRtBuffer( VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR, sizes.accelerationStructureSize, NULL, blas.buf, /*deviceLocal*/true ) ) {
		return 0;
	}
	RtBuf scratch;
	if ( !CreateRtBuffer( VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, sizes.buildScratchSize + asScratchAlignment, NULL, scratch, /*deviceLocal*/true ) ) {
		DestroyRtBuffer( blas.buf );
		return 0;
	}
	if ( allowUpdate ) {
		// persistent scratch sized for future in-place UPDATE builds (smaller than the build scratch)
		if ( !CreateRtBuffer( VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, sizes.updateScratchSize + asScratchAlignment, NULL, blas.updateScratch, /*deviceLocal*/true ) ) {
			DestroyRtBuffer( blas.buf );
			DestroyRtBuffer( scratch );
			return 0;
		}
		blas.updatable = true;
	}
	VkAccelerationStructureCreateInfoKHR asci = {};
	asci.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR;
	asci.buffer = blas.buf.buf;
	asci.size = sizes.accelerationStructureSize;
	asci.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
	if ( !vkCheck( pfnCreateAs( device, &asci, NULL, &blas.as ), "vkCreateAccelerationStructureKHR(blasFromBuffers)" ) ) {
		blas.as = VK_NULL_HANDLE;
		DestroyRtBuffer( blas.buf );
		DestroyRtBuffer( scratch );
		DestroyRtBuffer( blas.updateScratch );
		return 0;
	}
	bgi.dstAccelerationStructure = blas.as;
	bgi.scratchData.deviceAddress = ( scratch.addr + asScratchAlignment - 1 ) & ~(VkDeviceAddress)( asScratchAlignment - 1 );
	const VkAccelerationStructureBuildRangeInfoKHR *pRange = ranges;
	// r_rtBlasAsync: queue the build (between frames only; a refit-capable BLAS keeps the synchronous build - its
	// inputs are this frame's skinned vertices). Inputs are host-written static buffers: nothing to wait for.
	const bool deferBuild = r_rtBlasAsync.GetBool() && !allowUpdate && !frameOpen;
	if ( !deferBuild ) {
		vkQueueWaitIdle( gfxQueue );
		BeginSyncUpload( "sync:CreateBlasFromBuffers" );
		pfnCmdBuildAs( uploadCb, 1, &bgi, &pRange );
		EndSyncUpload( "vkWaitForFences(CreateBlasFromBuffers)" );
		DestroyRtBuffer( scratch );
	}

	VkAccelerationStructureDeviceAddressInfoKHR dai = {};
	dai.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR;
	dai.accelerationStructure = blas.as;
	blas.addr = pfnGetAsDeviceAddress( device, &dai );
	blas.geoms.assign( geoms, geoms + count );		// RR5: keep descriptors for the geo-table fill in UpdateTlas
	BlasHandle handle = 0;
	for ( size_t i = 0; i < rtBlases.size() && handle == 0; i++ ) {
		if ( rtBlases[i].as == VK_NULL_HANDLE ) {
			rtBlases[i] = blas;
			handle = (BlasHandle)( i + 1 );
		}
	}
	if ( handle == 0 ) {
		rtBlases.push_back( blas );
		handle = (BlasHandle)rtBlases.size();
	}
	if ( deferBuild ) {
		PendingBlasBuild pb;
		pb.blas = handle;
		pb.scratch = scratch;
		pendingBlasBuilds.push_back( pb );
		pendingBlasScratchBytes += sizes.buildScratchSize;
		// a burst (a map's static scene: hundreds of BLASes before its first frame) must not hold every scratch at once:
		// past the cap, build what is queued now on the upload cb (BeginSyncUpload records it), one wait for the lot
		static const VkDeviceSize PENDING_SCRATCH_CAP = 64ull * 1024 * 1024;
		if ( pendingBlasScratchBytes > PENDING_SCRATCH_CAP ) {
			BeginSyncUpload( "sync:PendingBlasBuilds" );
			EndSyncUpload( "vkWaitForFences(PendingBlasBuilds)" );
		}
	}
	return handle;
}

// r_rtBlasAsync: record every queued CreateBlasFromBuffers build on cb, then one barrier making the BLAS writes visible
// to whatever reads them next on this queue (the TLAS build, the ray queries). On the frame cb the scratch retires with
// the fence-safe AS list; on the upload cb it is freed right after EndSyncUpload's fence wait.
void VulkanBackend::RecordPendingBlasBuilds( VkCommandBuffer cb, bool onUploadCb ) {
	if ( pendingBlasBuilds.empty() ) {
		return;
	}
	int recorded = 0;
	for ( size_t i = 0; i < pendingBlasBuilds.size(); i++ ) {
		PendingBlasBuild &pb = pendingBlasBuilds[i];
		if ( pb.blas == 0 || (size_t)pb.blas > rtBlases.size() || rtBlases[pb.blas - 1].as == VK_NULL_HANDLE
				|| rtBlases[pb.blas - 1].geoms.empty() || rtBlases[pb.blas - 1].geoms.size() > (size_t)MAX_BLAS_GEOMS ) {
			DestroyRtBuffer( pb.scratch );		// never recorded: nothing on the GPU uses it
			continue;
		}
		const RtBlas &b = rtBlases[pb.blas - 1];
		VkAccelerationStructureGeometryKHR vkGeoms[MAX_BLAS_GEOMS];
		VkAccelerationStructureBuildRangeInfoKHR ranges[MAX_BLAS_GEOMS];
		uint32_t primCounts[MAX_BLAS_GEOMS];
		R_VkFillBlasGeoms( b.geoms.data(), (int)b.geoms.size(), vkGeoms, ranges, primCounts );
		VkAccelerationStructureBuildGeometryInfoKHR bgi = {};
		bgi.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
		bgi.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
		bgi.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;	// as CreateBlasFromBuffers without allowUpdate
		bgi.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
		bgi.geometryCount = (uint32_t)b.geoms.size();
		bgi.pGeometries = vkGeoms;
		bgi.dstAccelerationStructure = b.as;
		bgi.scratchData.deviceAddress = ( pb.scratch.addr + asScratchAlignment - 1 ) & ~(VkDeviceAddress)( asScratchAlignment - 1 );
		const VkAccelerationStructureBuildRangeInfoKHR *pRange = ranges;
		pfnCmdBuildAs( cb, 1, &bgi, &pRange );
		if ( onUploadCb ) {
			uploadBlasScratch.push_back( pb.scratch );
		} else {
			RetiredAs r;
			r.as = VK_NULL_HANDLE;
			r.buf = RtBuf();
			r.scratch = pb.scratch;
			r.ttl = FRAMES_IN_FLIGHT + 1;
			retiredAnimAs.push_back( r );
		}
		recorded++;
	}
	pendingBlasBuilds.clear();
	pendingBlasScratchBytes = 0;
	if ( recorded > 0 ) {
		VkMemoryBarrier mb = {};
		mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
		mb.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
		mb.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
		vkCmdPipelineBarrier( cb, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
			VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, NULL, 0, NULL );
	}
}

void VulkanBackend::DiscardPendingBlasBuilds( BlasHandle only ) {
	for ( size_t i = 0; i < pendingBlasBuilds.size(); ) {
		if ( only == 0 || pendingBlasBuilds[i].blas == only ) {
			DestroyRtBuffer( pendingBlasBuilds[i].scratch );
			pendingBlasBuilds[i] = pendingBlasBuilds.back();
			pendingBlasBuilds.pop_back();
		} else {
			i++;
		}
	}
	if ( pendingBlasBuilds.empty() ) {
		pendingBlasScratchBytes = 0;
	}
}

// Refit an ALLOW_UPDATE BLAS in place from the same topology's current device buffers (skinning moved
// the vertices; triangle count / index layout fixed). In-frame it records on the frame cb + an
// AS-write -> AS-read barrier so the following TLAS build sees the refit; out of frame (validation) it
// runs synchronously on the upload cb.
void VulkanBackend::RefitBlas( BlasHandle blas, const BlasGeometry *geoms, int count ) {
	if ( !SupportsRayQuery() || blas == 0 || (size_t)blas > rtBlases.size()
		|| geoms == NULL || count <= 0 || count > MAX_BLAS_GEOMS ) {
		return;
	}
	RtBlas &b = rtBlases[blas - 1];
	if ( b.as == VK_NULL_HANDLE || !b.updatable ) {
		return;
	}
	VkAccelerationStructureGeometryKHR vkGeoms[MAX_BLAS_GEOMS];
	VkAccelerationStructureBuildRangeInfoKHR ranges[MAX_BLAS_GEOMS];
	uint32_t primCounts[MAX_BLAS_GEOMS];
	R_VkFillBlasGeoms( geoms, count, vkGeoms, ranges, primCounts );

	VkAccelerationStructureBuildGeometryInfoKHR bgi = {};
	bgi.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
	bgi.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
	// UPDATE build flags must match the original build's flags exactly.
	bgi.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR | VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR;
	bgi.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR;
	bgi.srcAccelerationStructure = b.as;
	bgi.dstAccelerationStructure = b.as;			// in-place refit
	bgi.geometryCount = (uint32_t)count;
	bgi.pGeometries = vkGeoms;
	bgi.scratchData.deviceAddress = ( b.updateScratch.addr + asScratchAlignment - 1 ) & ~(VkDeviceAddress)( asScratchAlignment - 1 );
	const VkAccelerationStructureBuildRangeInfoKHR *pRange = ranges;

	if ( frameOpen && !skipFrame && !insideScenePass && !insideTargetPass ) {
		// hot path: record the refit on the frame cb, ahead of the TLAS build that reads this BLAS.
		VkCommandBuffer cb = frames[frameIndex].cb;
		pfnCmdBuildAs( cb, 1, &bgi, &pRange );
		VkMemoryBarrier mb = {};
		mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
		mb.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
		mb.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
		vkCmdPipelineBarrier( cb, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
			VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, 0, 1, &mb, 0, NULL, 0, NULL );
		return;
	}
	// out of frame (validation): synchronous refit on the upload cb. Stalls; never per-frame.
	vkQueueWaitIdle( gfxQueue );
	BeginSyncUpload( "sync:RefitBlas" );
	pfnCmdBuildAs( uploadCb, 1, &bgi, &pRange );
	EndSyncUpload( "vkWaitForFences(RefitBlas)" );
}

void VulkanBackend::DestroyBlas( BlasHandle blas ) {
	if ( blas == 0 || (size_t)blas > rtBlases.size() ) {
		return;
	}
	DiscardPendingBlasBuilds( blas );		// r_rtBlasAsync: a build never recorded has nothing in flight
	RtBlas &b = rtBlases[blas - 1];
	if ( b.as != VK_NULL_HANDLE ) {
		vkQueueWaitIdle( gfxQueue );
		pfnDestroyAs( device, b.as, NULL );
		b.as = VK_NULL_HANDLE;
	}
	DestroyRtBuffer( b.buf );
	DestroyRtBuffer( b.updateScratch );
	b.updatable = false;
	b.addr = 0;
}

// ---- R3.5 S3: per-entity animated BLAS cache -----------------------------------------------------

VulkanBackend::AnimBlas *VulkanBackend::FindOrAllocAnimBlas( uint32_t key ) {
	for ( size_t i = 0; i < animBlasCache.size(); i++ ) {
		if ( animBlasCache[i].key == key && animBlasCache[i].as != VK_NULL_HANDLE ) {
			return &animBlasCache[i];		// live entry for this entity
		}
	}
	for ( size_t i = 0; i < animBlasCache.size(); i++ ) {
		if ( animBlasCache[i].key == 0 && animBlasCache[i].as == VK_NULL_HANDLE ) {
			animBlasCache[i] = AnimBlas();	// reuse a retired slot
			animBlasCache[i].key = key;
			return &animBlasCache[i];
		}
	}
	animBlasCache.push_back( AnimBlas() );
	animBlasCache.back().key = key;
	return &animBlasCache.back();
}

// Build one refit-capable BLAS for an entity on the frame cb (first sight / topology change). Allocates
// the AS + a persistent scratch sized to max(build,update) so subsequent refits reuse it. Records the
// BUILD on cb (no wait) — it reads this frame's gpuSkinVB, so it must run after the skin flush.
bool VulkanBackend::RecordAnimBlasBuild( AnimBlas &e, const BlasGeometry *geoms, int count, VkCommandBuffer cb ) {
	VkAccelerationStructureGeometryKHR vkGeoms[MAX_BLAS_GEOMS];
	VkAccelerationStructureBuildRangeInfoKHR ranges[MAX_BLAS_GEOMS];
	uint32_t primCounts[MAX_BLAS_GEOMS];
	R_VkFillBlasGeoms( geoms, count, vkGeoms, ranges, primCounts );
	uint32_t totalPrims = 0;
	for ( int i = 0; i < count; i++ ) { totalPrims += primCounts[i]; }

	VkAccelerationStructureBuildGeometryInfoKHR bgi = {};
	bgi.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
	bgi.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
	bgi.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR | VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR;
	bgi.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
	bgi.geometryCount = (uint32_t)count;
	bgi.pGeometries = vkGeoms;
	VkAccelerationStructureBuildSizesInfoKHR sizes = {};
	sizes.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;
	pfnGetAsBuildSizes( device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &bgi, primCounts, &sizes );

	if ( !CreateRtBuffer( VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR, sizes.accelerationStructureSize, NULL, e.buf, /*deviceLocal*/true ) ) {
		return false;
	}
	VkDeviceSize scratchSz = ( sizes.buildScratchSize > sizes.updateScratchSize ? sizes.buildScratchSize : sizes.updateScratchSize )
		+ asScratchAlignment;
	if ( !CreateRtBuffer( VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, scratchSz, NULL, e.scratch, /*deviceLocal*/true ) ) {
		DestroyRtBuffer( e.buf );
		return false;
	}
	VkAccelerationStructureCreateInfoKHR asci = {};
	asci.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR;
	asci.buffer = e.buf.buf;
	asci.size = sizes.accelerationStructureSize;
	asci.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
	if ( !vkCheck( pfnCreateAs( device, &asci, NULL, &e.as ), "vkCreateAccelerationStructureKHR(animBlas)" ) ) {
		e.as = VK_NULL_HANDLE;
		DestroyRtBuffer( e.buf );
		DestroyRtBuffer( e.scratch );
		return false;
	}
	bgi.dstAccelerationStructure = e.as;
	bgi.scratchData.deviceAddress = ( e.scratch.addr + asScratchAlignment - 1 ) & ~(VkDeviceAddress)( asScratchAlignment - 1 );
	const VkAccelerationStructureBuildRangeInfoKHR *pRange = ranges;
	pfnCmdBuildAs( cb, 1, &bgi, &pRange );		// on the frame cb; RefreshAnimBlas emits the batched barrier
	VkAccelerationStructureDeviceAddressInfoKHR dai = {};
	dai.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR;
	dai.accelerationStructure = e.as;
	e.addr = pfnGetAsDeviceAddress( device, &dai );
	e.maxPrims = totalPrims;
	return true;
}

// In-place UPDATE (refit) of an entity's BLAS on the frame cb from its current gpuSkinVB. No per-refit
// barrier — RefreshAnimBlas emits one batched AS-write->AS-read barrier after all builds/refits.
void VulkanBackend::RecordAnimBlasRefit( AnimBlas &e, const BlasGeometry *geoms, int count, VkCommandBuffer cb ) {
	VkAccelerationStructureGeometryKHR vkGeoms[MAX_BLAS_GEOMS];
	VkAccelerationStructureBuildRangeInfoKHR ranges[MAX_BLAS_GEOMS];
	uint32_t primCounts[MAX_BLAS_GEOMS];
	R_VkFillBlasGeoms( geoms, count, vkGeoms, ranges, primCounts );
	VkAccelerationStructureBuildGeometryInfoKHR bgi = {};
	bgi.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
	bgi.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
	bgi.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR | VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR;
	bgi.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR;
	bgi.srcAccelerationStructure = e.as;
	bgi.dstAccelerationStructure = e.as;
	bgi.geometryCount = (uint32_t)count;
	bgi.pGeometries = vkGeoms;
	bgi.scratchData.deviceAddress = ( e.scratch.addr + asScratchAlignment - 1 ) & ~(VkDeviceAddress)( asScratchAlignment - 1 );
	const VkAccelerationStructureBuildRangeInfoKHR *pRange = ranges;
	pfnCmdBuildAs( cb, 1, &bgi, &pRange );
}

// Move an entity's AS + buffers onto the fence-safe deferred-destroy list (a prior in-flight frame may
// still reference it). Drained FRAMES_IN_FLIGHT frames later, once no submitted frame can touch it.
void VulkanBackend::RetireAnimBlas( AnimBlas &e ) {
	if ( e.as != VK_NULL_HANDLE ) {
		RetiredAs r;
		r.as = e.as;
		r.buf = e.buf;
		r.scratch = e.scratch;
		r.ttl = FRAMES_IN_FLIGHT + 1;
		retiredAnimAs.push_back( r );
	}
	e.as = VK_NULL_HANDLE;
	e.addr = 0;
	e.key = 0;
	e.topoSig = 0;
	e.maxPrims = 0;
	e.lastSeenFrame = -1;
	e.buf = RtBuf();			// ownership transferred to the retired entry
	e.scratch = RtBuf();
}

// r_rtAsGrowNoDrain: an outgrown per-frame AS and its buffers go to retiredAnimAs (freed after FRAMES_IN_FLIGHT + 1
// BeginFrames, when every frame that could read them has retired) instead of a queue drain + free; the references are
// cleared, so the caller's own destroy calls that follow are no-ops
void VulkanBackend::RetireFrameAs( VkAccelerationStructureKHR &as, RtBuf &buf, RtBuf &scratch ) {
	if ( as == VK_NULL_HANDLE && buf.buf == VK_NULL_HANDLE && scratch.buf == VK_NULL_HANDLE ) {
		return;
	}
	RetiredAs r;
	r.as = as;
	r.buf = buf;
	r.scratch = scratch;
	r.ttl = FRAMES_IN_FLIGHT + 1;
	retiredAnimAs.push_back( r );
	as = VK_NULL_HANDLE;
	buf = RtBuf();
	scratch = RtBuf();
}

void VulkanBackend::DrainRetiredAnimAs( bool force ) {
	for ( size_t i = 0; i < retiredAnimAs.size(); ) {
		if ( force || --retiredAnimAs[i].ttl <= 0 ) {
			if ( retiredAnimAs[i].as != VK_NULL_HANDLE ) {
				pfnDestroyAs( device, retiredAnimAs[i].as, NULL );
			}
			DestroyRtBuffer( retiredAnimAs[i].buf );
			DestroyRtBuffer( retiredAnimAs[i].scratch );
			retiredAnimAs[i] = retiredAnimAs.back();
			retiredAnimAs.pop_back();
		} else {
			i++;
		}
	}
}

void VulkanBackend::UpdateAnimCasters( const AnimCaster *casters, int count ) {
	animStaged.clear();
	animStagedGeoms.clear();
	if ( !SupportsRayQuery() || casters == NULL || count <= 0 ) {
		return;
	}
	for ( int i = 0; i < count; i++ ) {
		const AnimCaster &c = casters[i];
		if ( c.geoms == NULL || c.geomCount <= 0 || c.geomCount > MAX_BLAS_GEOMS || c.key == 0 ) {
			continue;
		}
		AnimCasterStaged s;
		s.key = c.key;
		s.topoSig = c.topoSig;
		memcpy( s.transform, c.transform, sizeof( s.transform ) );
		s.mask = c.mask;
		s.geomFirst = (int)animStagedGeoms.size();
		s.geomCount = c.geomCount;
		for ( int g = 0; g < c.geomCount; g++ ) {
			animStagedGeoms.push_back( c.geoms[g] );
		}
		animStaged.push_back( s );
	}
}

// grace window before a caster gone from view is retired: covers brief off-screen dips / peeking so a
// re-appearing monster refits its kept BLAS instead of paying a rebuild. Ample; retires stay rare.
static const int ANIM_RETIRE_GRACE = 60;

void VulkanBackend::RefreshAnimBlas() {
	if ( !SupportsRayQuery() || !frameOpen || skipFrame || insideScenePass || insideTargetPass ) {
		// staging is one-shot (see the clear at the end): a skipped frame presents nothing, so
		// drop its staged casters rather than let a later frame consume them
		animStaged.clear();
		animStagedGeoms.clear();
		return;
	}
	if ( animStaged.empty() && animBlasCache.empty() ) {
		return;
	}
	animBlasFrameCounter++;
	animPendInst.clear();
	animPendGeoFirst.clear();
	animPendGeoCount.clear();
	VkCommandBuffer cb = frames[frameIndex].cb;

	// Xid-109 combat-path fix (workflow rtao-device-lost-hunt, 2026-09-17): this is the
	// build path taken when monsters are present — UpdateTlas clears rtPendingSlot and
	// defers to us, so BeginFrame's pre-build barrier does NOT run. The per-entity anim
	// BLASes below are refit IN PLACE and are NOT slot-double-buffered, so a refit here
	// races the PREVIOUS in-flight frame's ray traversal of the same BLAS (and the
	// deferred TLAS build races its traversal of the TLAS) with no ordering: traversal
	// over a structure being rewritten wedges the channel (NVRM Xid 109). A barrier's
	// first sync scope covers all previously-submitted commands on the queue, so this
	// orders the previous frame's fragment/compute ray reads before every build/refit in
	// this function. Emitted once, ahead of all of them (we passed the empty early-out,
	// so there is anim work).
	{
		VkMemoryBarrier preBuild = {};
		preBuild.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
		preBuild.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_SHADER_READ_BIT;
		preBuild.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR | VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR;
		vkCmdPipelineBarrier( cb,
			VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
			VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
			0, 1, &preBuild, 0, NULL, 0, NULL );
	}

	bool anyWrite = false;
	GpuScopeBegin( "rt.animblas.blas" );		// r_vkGpuTime 2: the per-entity builds / refits below (nested in rt.animblas)
	for ( size_t i = 0; i < animStaged.size(); i++ ) {
		const AnimCasterStaged &s = animStaged[i];
		const BlasGeometry *geoms = animStagedGeoms.data() + s.geomFirst;
		AnimBlas *e = FindOrAllocAnimBlas( s.key );
		if ( e->as == VK_NULL_HANDLE || e->topoSig != s.topoSig ) {
			// first sight or topology change (model swap / LOD / gpuSkinVB realloc): (re)build
			if ( e->as != VK_NULL_HANDLE ) {
				RetireAnimBlas( *e );
				e->key = s.key;		// RetireAnimBlas cleared it; this slot is still this entity's
			}
			if ( RecordAnimBlasBuild( *e, geoms, s.geomCount, cb ) ) {
				e->topoSig = s.topoSig;
				animStatBuilds++;
				anyWrite = true;
			} else {
				// build failed (e.as stays NULL): free the slot so it is reclaimable, else neither
				// FindOrAllocAnimBlas loop matches it (key!=0 && as==NULL) and a new slot is appended
				// for this entity every frame while the failure persists -> unbounded cache growth
				e->key = 0;
			}
		} else {
			RecordAnimBlasRefit( *e, geoms, s.geomCount, cb );
			animStatRefits++;
			anyWrite = true;
		}
		e->lastSeenFrame = animBlasFrameCounter;
		// S4: collect this caster's TLAS instance (model-space BLAS + its model->world transform).
		// Copy by value now — e may dangle after the next FindOrAllocAnimBlas grows the cache vector.
		if ( e->as != VK_NULL_HANDLE && e->addr != 0 ) {
			VkAccelerationStructureInstanceKHR vi;
			memset( &vi, 0, sizeof( vi ) );
			memcpy( &vi.transform, s.transform, sizeof( s.transform ) );	// row-major 3x4
			vi.mask = s.mask & 0xFFu;
			vi.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
			vi.accelerationStructureReference = e->addr;
			// instanceCustomIndex (RR0 geo-table base row) is assigned in the append block below, where
			// the running row offset is known; record this caster's geometry slice for the row fill.
			animPendInst.push_back( vi );
			animPendGeoFirst.push_back( (uint32_t)s.geomFirst );
			animPendGeoCount.push_back( (uint32_t)s.geomCount );
		}
	}
	// one batched AS-write -> AS-read barrier for every build/refit above, ordering them before the
	// TLAS build below / any ray read this frame. Disjoint BLASes need no barriers between each other.
	if ( anyWrite ) {
		VkMemoryBarrier mb = {};
		mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
		mb.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
		mb.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
		// dst also FRAGMENT_SHADER: harden the in-place-refit-without-TLAS-rebuild path (should no
		// longer occur now that staged casters force the rebuild, but a refit this frame must never be
		// unordered against a fragment ray read of a BLAS it rewrote)
		vkCmdPipelineBarrier( cb, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
			VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
			0, 1, &mb, 0, NULL, 0, NULL );
	}
	GpuScopeEnd();
	// retire entries not seen this frame beyond the grace window (fence-safe deferred destroy)
	for ( size_t i = 0; i < animBlasCache.size(); i++ ) {
		AnimBlas &e = animBlasCache[i];
		if ( e.key != 0 && e.as != VK_NULL_HANDLE && animBlasFrameCounter - e.lastSeenFrame > ANIM_RETIRE_GRACE ) {
			RetireAnimBlas( e );
			animStatRetires++;
		}
	}
	// S4: UpdateTlas deferred this slot's TLAS build to us. Append one instance per animated caster
	// after the static+mover instances it already wrote, then record the build on the frame cb (reads
	// the just-built/refit BLASes past the barrier above; ends with the AS-build -> fragment ray-read
	// barrier). Always builds when deferred — even with 0 monsters appended — so the slot is never left
	// a frame unbuilt. Host writes here land before EndFrame's submit, so the build sees them.
	if ( rtAnimTlasDeferredSlot == frameIndex ) {
		const int slot = frameIndex;
		if ( rtFrameTlas[slot] != VK_NULL_HANDLE && rtFrameInstBuf[slot].map != NULL ) {
			VkAccelerationStructureInstanceKHR *dst = (VkAccelerationStructureInstanceKHR *)rtFrameInstBuf[slot].map;
			RtGeoDesc *grows = ( rtFrameGeoTable[slot].map != NULL ) ? (RtGeoDesc *)rtFrameGeoTable[slot].map : NULL;
			uint32_t nOut = rtFrameCount[slot];
			uint32_t gRow = rtFrameGeoRows[slot];		// = static rows; monster rows begin here (RR0)
			uint32_t monsterRows = 0;
			for ( size_t i = 0; i < animPendInst.size() && nOut < rtFrameCapacity[slot]; i++ ) {
				// RR0: fill this monster's geometry rows [gRow .. gRow+geomCount) with its gpuSkinVB/index
				// device addresses, and point its instanceCustomIndex at the base row so the reflection
				// shader resolves table[customIndex + geometryIndex] at a hit.
				const uint32_t base = gRow;
				const uint32_t gc = animPendGeoCount[i];
				if ( grows ) {
					for ( uint32_t g = 0; g < gc && base + g < rtFrameGeoCap[slot]; g++ ) {
						const BlasGeometry &bg = animStagedGeoms[animPendGeoFirst[i] + g];
						grows[base + g].vtxAddr = bg.vertexAddress;
						grows[base + g].idxAddr = bg.indexAddress;
						grows[base + g].vtxStride = bg.vertexStride;
						grows[base + g].flags = RT_GEO_MONSTER | ( ( bg.emitIndex & 0xFFFFu ) << 16 );	// RR16g: glow slot in bits 16-31
						grows[base + g].baseColor = bg.baseColor;	// RR3: material average colour
						grows[base + g].texIndex = bg.texIndex;		// RR4: diffuse bindless slot for this surface
					}
				}
				animPendInst[i].instanceCustomIndex = base;
				dst[nOut++] = animPendInst[i];
				gRow += gc;
				monsterRows += gc;
			}
			rtFrameCount[slot] = nOut;
			rtFrameGeoRows[slot] = gRow;
			rtReflStatRows = (int)gRow;
			rtReflStatMonsterRows = (int)monsterRows;
			GpuScopeBegin( "rt.animblas.tlas" );	// r_vkGpuTime 2: the deferred whole-scene TLAS build (nested in rt.animblas)
			RecordFrameTlasBuild( cb, slot );
			GpuScopeEnd();
			rtFrameBuilt[slot] = true;
		}
		rtAnimTlasDeferredSlot = -1;
	}

	// Staging is one-shot: it was consumed above. Clear it so a frame that renders no world view
	// (menu / loading screen / PDA, where the frontend's R_RtStageAnimCasters never runs to re-stage
	// or clear it) cannot re-refit these casters next frame against gpuSkinVB / index buffers a map
	// unload has since DestroyBuffer'd. The animBlasCache itself ages out via the retire loop above.
	animStaged.clear();
	animStagedGeoms.clear();
}

void VulkanBackend::AnimBlasStats( int &builds, int &refits, int &retires, int &live ) {
	builds = animStatBuilds;
	refits = animStatRefits;
	retires = animStatRetires;
	live = 0;
	for ( size_t i = 0; i < animBlasCache.size(); i++ ) {
		if ( animBlasCache[i].as != VK_NULL_HANDLE ) { live++; }
	}
}

// Sum the device-local heaps' VMA usage + budget (same source as the debug HUD VRAM line).
bool VulkanBackend::GetDeviceLocalMemory( uint64_t &usageBytes, uint64_t &budgetBytes ) {
	if ( vma == NULL || physical == VK_NULL_HANDLE ) {
		return false;
	}
	VkPhysicalDeviceMemoryProperties mp;
	vkGetPhysicalDeviceMemoryProperties( physical, &mp );
	VmaBudget budgets[VK_MAX_MEMORY_HEAPS];
	vmaGetHeapBudgets( vma, budgets );
	uint64_t used = 0, budget = 0;
	for ( uint32_t i = 0; i < mp.memoryHeapCount; ++i ) {
		if ( mp.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT ) {
			used   += budgets[i].usage;
			budget += budgets[i].budget;
		}
	}
	if ( budget == 0 ) {
		return false;
	}
	usageBytes = used;
	budgetBytes = budget;
	return true;
}

unsigned long long VulkanBackend::BuildTlas( const RtInstance *instances, int count ) {
	if ( !SupportsRayQuery() || instances == NULL || count <= 0 ) {
		return 0;
	}
	// replace any previous TLAS (synchronous path, so the idle guarantees it isn't in flight)
	if ( rtTlas != VK_NULL_HANDLE ) {
		vkQueueWaitIdle( gfxQueue );
		pfnDestroyAs( device, rtTlas, NULL );
		rtTlas = VK_NULL_HANDLE;
	}
	DestroyRtBuffer( rtTlasBuf );
	rtTlasAddr = 0;
	return BuildTlasInto( instances, count, rtTlas, rtTlasBuf, rtTlasAddr );
}

// Translate RtInstance[] to VK instances (dead BLAS handles drop out), upload, and build ONE TLAS
// synchronously into the caller's target objects. Shared by BuildTlas (persistent scene) and
// BuildStandaloneTlas (throwaway validator TLAS). The caller must have cleared the target first.
unsigned long long VulkanBackend::BuildTlasInto( const RtInstance *instances, int count,
		VkAccelerationStructureKHR &tlas, RtBuf &tlasBuf, VkDeviceAddress &tlasAddr ) {
	std::vector<VkAccelerationStructureInstanceKHR> vkInst( (size_t)count );
	uint32_t live = 0;
	for ( int i = 0; i < count; i++ ) {
		const RtInstance &in = instances[i];
		if ( in.blas == 0 || (size_t)in.blas > rtBlases.size() || rtBlases[in.blas - 1].as == VK_NULL_HANDLE ) {
			continue;
		}
		VkAccelerationStructureInstanceKHR &out = vkInst[live++];
		memset( &out, 0, sizeof( out ) );
		memcpy( &out.transform, in.transform, sizeof( in.transform ) );	// both row-major 3x4
		out.mask = in.mask & 0xFFu;
		// facing cull off: shadow rays must block on geometry seen from either side
		out.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
		out.accelerationStructureReference = rtBlases[in.blas - 1].addr;
	}
	if ( live == 0 ) {
		return 0;
	}
	RtBuf instBuf;
	if ( !CreateRtBuffer( VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR,
			(VkDeviceSize)live * sizeof( VkAccelerationStructureInstanceKHR ), vkInst.data(), instBuf ) ) {
		return 0;
	}
	VkAccelerationStructureGeometryKHR geom = {};
	geom.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
	geom.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
	geom.geometry.instances.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
	geom.geometry.instances.arrayOfPointers = VK_FALSE;
	geom.geometry.instances.data.deviceAddress = instBuf.addr;
	const bool ok = BuildAsSync( VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, geom, live, tlasBuf, tlas );
	DestroyRtBuffer( instBuf );
	if ( !ok ) {
		tlas = VK_NULL_HANDLE;
		return 0;
	}
	VkAccelerationStructureDeviceAddressInfoKHR dai = {};
	dai.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR;
	dai.accelerationStructure = tlas;
	tlasAddr = pfnGetAsDeviceAddress( device, &dai );
	return (unsigned long long)tlasAddr;
}

// Build a throwaway TLAS into dedicated members, WITHOUT touching the persistent rtTlas / per-frame
// slots, so the r_rtAnimBlasTest validator can trace one monster's test BLAS while the live scene
// stays intact. Synchronous; released by DestroyStandaloneTlas.
unsigned long long VulkanBackend::BuildStandaloneTlas( const RtInstance *instances, int count ) {
	if ( !SupportsRayQuery() || instances == NULL || count <= 0 ) {
		return 0;
	}
	DestroyStandaloneTlas();
	return BuildTlasInto( instances, count, rtTestTlas, rtTestTlasBuf, rtTestTlasAddr );
}

void VulkanBackend::DestroyStandaloneTlas() {
	if ( rtTestTlas != VK_NULL_HANDLE ) {
		vkQueueWaitIdle( gfxQueue );
		pfnDestroyAs( device, rtTestTlas, NULL );
		rtTestTlas = VK_NULL_HANDLE;
	}
	DestroyRtBuffer( rtTestTlasBuf );
	rtTestTlasAddr = 0;
}

unsigned long long VulkanBackend::GetTlasAddress() {
	// the per-frame slot when its lane is live, else the synchronous scene
	return (unsigned long long)( rtCurrentAddr ? rtCurrentAddr : rtTlasAddr );
}

unsigned long long VulkanBackend::GetStaticTlasAddress() {
	return (unsigned long long)rtTlasAddr;		// synchronous scene only (no movers/monsters)
}

// Record the armed slot's dynamic (monster) BLAS rebuild + a barrier ordering its writes
// against the TLAS build that reads it (both in the AS-build stage). Shared by BeginFrame
// (async steady state) and the fresh-slot synchronous prime.
void VulkanBackend::RecordFrameDynBlasBuild( VkCommandBuffer cb, int slot ) {
	VkAccelerationStructureGeometryKHR geom = {};
	geom.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
	geom.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
	geom.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
	geom.geometry.triangles.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
	geom.geometry.triangles.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
	geom.geometry.triangles.vertexData.deviceAddress = rtFrameDynVb[slot].addr;
	geom.geometry.triangles.vertexStride = 3 * sizeof( float );
	geom.geometry.triangles.maxVertex = ( rtFrameDynVerts[slot] > 0 ) ? rtFrameDynVerts[slot] - 1 : 0;
	geom.geometry.triangles.indexType = VK_INDEX_TYPE_UINT32;
	geom.geometry.triangles.indexData.deviceAddress = rtFrameDynIb[slot].addr;
	VkAccelerationStructureBuildGeometryInfoKHR bgi = {};
	bgi.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
	bgi.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
	bgi.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
	bgi.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
	bgi.geometryCount = 1;
	bgi.pGeometries = &geom;
	bgi.dstAccelerationStructure = rtFrameDynBlas[slot];
	bgi.scratchData.deviceAddress = ( rtFrameDynScratch[slot].addr + asScratchAlignment - 1 )
		& ~(VkDeviceAddress)( asScratchAlignment - 1 );
	VkAccelerationStructureBuildRangeInfoKHR range = {};
	range.primitiveCount = rtFrameDynTris[slot];
	const VkAccelerationStructureBuildRangeInfoKHR *pRange = &range;
	pfnCmdBuildAs( cb, 1, &bgi, &pRange );
	// the BLAS write must complete before the TLAS build (later on this cb) reads it
	VkMemoryBarrier mb = {};
	mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
	mb.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
	mb.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
	vkCmdPipelineBarrier( cb, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
		VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, 0, 1, &mb, 0, NULL, 0, NULL );
}

// Per-frame animated casters (monsters, R3): rebuild ONE combined world-space triangle BLAS
// into the upcoming frame slot from the soup the frontend supplies (all visible monsters,
// verts already transformed to world space). Mirrors UpdateTlas's slot lifecycle: wait the
// slot fence, (re)create the slot's dyn-BLAS on first use / growth, upload the geometry, then
// prime synchronously on a fresh slot (so a fresh TLAS prime finds it built) or arm the
// frame-cb rebuild for steady state. UpdateTlas (called right after) appends the identity
// instance for it via the rtDynArmedSlot handshake.
void VulkanBackend::UpdateDynamicGeometry( const float *worldPositions, int numVerts,
		const int *indexes, int numIndexes ) {
	if ( !SupportsRayQuery() || worldPositions == NULL || indexes == NULL
		|| numVerts <= 0 || numIndexes < 3 || frameOpen ) {
		return;
	}
	const int slot = frameIndex;
	const uint32_t nv = (uint32_t)numVerts;
	const uint32_t nt = (uint32_t)( numIndexes / 3 );

	{ frameTraceScope_t ftsWait( FTS_WAIT_SLOT );	// r_frameTrace
	vkCheck( vkWaitForFences( device, 1, &frames[slot].fence, VK_TRUE, UINT64_MAX ), "vkWaitForFences(UpdateDynamicGeometry)" ); }	// a hang here = device lost: name it

	// (re)create the slot's dyn-BLAS when absent or outgrown (growth queue-idles; rare)
	if ( rtFrameDynBlas[slot] == VK_NULL_HANDLE || nv > rtFrameDynVertCap[slot] || nt > rtFrameDynTriCap[slot] ) {
		if ( r_rtAsGrowNoDrain.GetBool() ) {
			// the slot's fence is waited, but a still-running previous frame may trace a pinned TLAS (r_rtTlasDirty) that
			// instances this BLAS: retire, don't free (DrainRetiredAnimAs frees it once every frame that could read it is done)
			RetireFrameAs( rtFrameDynBlas[slot], rtFrameDynBlasBuf[slot], rtFrameDynScratch[slot] );
			RetireFrameAs( rtFrameDynBlas[slot], rtFrameDynVb[slot], rtFrameDynIb[slot] );	// (the AS is already NULL: buffers only)
		} else {
			vkQueueWaitIdle( gfxQueue );
		}
		if ( rtFrameDynBlas[slot] != VK_NULL_HANDLE ) {
			pfnDestroyAs( device, rtFrameDynBlas[slot], NULL );
			rtFrameDynBlas[slot] = VK_NULL_HANDLE;
		}
		DestroyRtBuffer( rtFrameDynBlasBuf[slot] );
		DestroyRtBuffer( rtFrameDynVb[slot] );
		DestroyRtBuffer( rtFrameDynIb[slot] );
		DestroyRtBuffer( rtFrameDynScratch[slot] );
		rtFrameDynVertCap[slot] = rtFrameDynTriCap[slot] = 0;
		rtFrameDynAddr[slot] = 0;
		rtFrameDynBuilt[slot] = false;

		const uint32_t vcap = nv + nv / 2 + 64;
		const uint32_t tcap = nt + nt / 2 + 64;
		if ( !CreateRtBuffer( VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR,
				(VkDeviceSize)vcap * 3 * sizeof( float ), NULL, rtFrameDynVb[slot] )
			|| !CreateRtBuffer( VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR,
				(VkDeviceSize)tcap * 3 * sizeof( int ), NULL, rtFrameDynIb[slot] ) ) {
			DestroyRtBuffer( rtFrameDynVb[slot] );
			DestroyRtBuffer( rtFrameDynIb[slot] );
			return;
		}
		// size the AS + scratch for the worst-case tcap so a steady rebuild never needs to grow
		VkAccelerationStructureGeometryKHR sgeom = {};
		sgeom.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
		sgeom.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
		sgeom.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
		sgeom.geometry.triangles.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
		sgeom.geometry.triangles.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
		sgeom.geometry.triangles.vertexStride = 3 * sizeof( float );
		sgeom.geometry.triangles.maxVertex = vcap - 1;
		sgeom.geometry.triangles.indexType = VK_INDEX_TYPE_UINT32;
		VkAccelerationStructureBuildGeometryInfoKHR sbgi = {};
		sbgi.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
		sbgi.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
		sbgi.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
		sbgi.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
		sbgi.geometryCount = 1;
		sbgi.pGeometries = &sgeom;
		VkAccelerationStructureBuildSizesInfoKHR sizes = {};
		sizes.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;
		pfnGetAsBuildSizes( device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &sbgi, &tcap, &sizes );
		if ( !CreateRtBuffer( VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR, sizes.accelerationStructureSize, NULL, rtFrameDynBlasBuf[slot], /*deviceLocal*/true )
			|| !CreateRtBuffer( VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, sizes.buildScratchSize + asScratchAlignment, NULL, rtFrameDynScratch[slot], /*deviceLocal*/true ) ) {
			DestroyRtBuffer( rtFrameDynBlasBuf[slot] );
			DestroyRtBuffer( rtFrameDynVb[slot] );
			DestroyRtBuffer( rtFrameDynIb[slot] );
			DestroyRtBuffer( rtFrameDynScratch[slot] );
			return;
		}
		VkAccelerationStructureCreateInfoKHR asci = {};
		asci.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR;
		asci.buffer = rtFrameDynBlasBuf[slot].buf;
		asci.size = sizes.accelerationStructureSize;
		asci.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
		if ( !vkCheck( pfnCreateAs( device, &asci, NULL, &rtFrameDynBlas[slot] ), "vkCreateAccelerationStructureKHR(dynBlas)" ) ) {
			rtFrameDynBlas[slot] = VK_NULL_HANDLE;
			DestroyRtBuffer( rtFrameDynBlasBuf[slot] );
			DestroyRtBuffer( rtFrameDynVb[slot] );
			DestroyRtBuffer( rtFrameDynIb[slot] );
			DestroyRtBuffer( rtFrameDynScratch[slot] );
			return;
		}
		VkAccelerationStructureDeviceAddressInfoKHR dai = {};
		dai.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR;
		dai.accelerationStructure = rtFrameDynBlas[slot];
		rtFrameDynAddr[slot] = pfnGetAsDeviceAddress( device, &dai );
		rtFrameDynVertCap[slot] = vcap;
		rtFrameDynTriCap[slot] = tcap;
	}

	memcpy( rtFrameDynVb[slot].map, worldPositions, (size_t)nv * 3 * sizeof( float ) );
	memcpy( rtFrameDynIb[slot].map, indexes, (size_t)numIndexes * sizeof( int ) );
	rtFrameDynVerts[slot] = nv;
	rtFrameDynTris[slot] = nt;
	rtDynArmedSlot = slot;			// tell the following UpdateTlas to append the identity instance

	if ( !rtFrameDynBuilt[slot] ) {
		// fresh slot: prime synchronously so a fresh TLAS prime that references this BLAS
		// finds it built (steady-state frames rebuild it on the frame cb instead)
		BeginSyncUpload( "sync:UpdateDynamicGeometry" );
		RecordFrameDynBlasBuild( uploadCb, slot );
		EndSyncUpload( "vkWaitForFences(UpdateDynamicGeometry)" );
		rtFrameDynBuilt[slot] = true;
		rtDynPendingSlot = -1;			// fresh slot already holds this frame's geometry
	} else {
		// steady slot: BeginFrame rebuilds this frame's geometry on the frame cb, AHEAD of the
		// TLAS build that references it (RecordFrameDynBlasBuild ends with the AS-write->read barrier)
		rtDynPendingSlot = slot;
	}
}

// Per-frame TLAS refresh (movers): translate + upload the instances into the upcoming
// frame slot's buffers and arm it; BeginFrame records the actual build. Called from the
// frontend BETWEEN frames (frameOpen false), when frameIndex already names the slot the
// next BeginFrame will use (Present advances it). The slot's fence is waited before its
// buffers are touched - its last GPU use was FRAMES_IN_FLIGHT frames ago, so this is the
// same (normally already-signaled) wait BeginFrame would do anyway, just earlier.
void VulkanBackend::UpdateTlas( const RtInstance *instances, int count ) {
	if ( !SupportsRayQuery() || instances == NULL || count <= 0 || frameOpen ) {
		return;			// mid-frame callers skip a beat; the next frame re-arms
	}
	const int slot = frameIndex;
	// one-shot consume of the dyn-caster arm (set by UpdateDynamicGeometry this frame)
	const bool appendDyn = ( rtDynArmedSlot == slot );
	rtDynArmedSlot = -1;

	// translate to VK instances (same rules as BuildTlas: dead BLAS handles drop out). Reuse the
	// per-frame member scratch — clear() keeps the capacity, so steady-state frames don't malloc/free.
	std::vector<VkAccelerationStructureInstanceKHR> &vkInst = rtInstScratch;
	std::vector<BlasHandle> &instBlas = rtInstBlasScratch;	// RR5: parallel to vkInst — the BLAS behind each instance (0 = none)
	vkInst.clear();
	instBlas.clear();
	vkInst.reserve( (size_t)count + 1 );
	instBlas.reserve( (size_t)count + 1 );
	uint32_t geoBase = 0;								// RR5: running geometry-table row (per-geometry, not per-instance)
	for ( int i = 0; i < count; i++ ) {
		const RtInstance &in = instances[i];
		if ( in.blas == 0 || (size_t)in.blas > rtBlases.size() || rtBlases[in.blas - 1].as == VK_NULL_HANDLE ) {
			continue;
		}
		VkAccelerationStructureInstanceKHR vi;
		memset( &vi, 0, sizeof( vi ) );
		memcpy( &vi.transform, in.transform, sizeof( in.transform ) );
		vi.mask = in.mask & 0xFFu;
		vi.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
		vi.accelerationStructureReference = rtBlases[in.blas - 1].addr;
		// RR0/RR5: instanceCustomIndex is this instance's BASE geometry-table row. A device-buffer-fed BLAS
		// (RR5 world surfaces) contributes one attributed row per geometry; a positions-only BLAS one defer row.
		const uint32_t rows = rtBlases[in.blas - 1].geoms.empty() ? 1u : (uint32_t)rtBlases[in.blas - 1].geoms.size();
		vi.instanceCustomIndex = geoBase;
		geoBase += rows;
		vkInst.push_back( vi );
		instBlas.push_back( in.blas );
	}
	// R3 animated casters: one identity instance for this slot's combined WORLD-space monster
	// BLAS (verts pre-transformed on the CPU, so no per-instance transform). Appended BEFORE the
	// empty check so a monster-only view still builds a TLAS.
	if ( appendDyn && rtFrameDynBlas[slot] != VK_NULL_HANDLE && rtFrameDynTris[slot] > 0 ) {
		VkAccelerationStructureInstanceKHR vi;
		memset( &vi, 0, sizeof( vi ) );
		vi.transform.matrix[0][0] = 1.0f;
		vi.transform.matrix[1][1] = 1.0f;
		vi.transform.matrix[2][2] = 1.0f;
		vi.mask = 0xFFu;
		vi.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
		vi.accelerationStructureReference = rtFrameDynAddr[slot];
		vi.instanceCustomIndex = geoBase;					// RR0: zero-attr defer row (CPU-soup positions only)
		geoBase += 1u;
		vkInst.push_back( vi );
		instBlas.push_back( 0 );							// RR5: no stored descriptors -> defer row
	}
	// R3.5 S4: RefreshAnimBlas will append one instance per staged animated caster to this slot after
	// the skin flush. Reserve capacity for them now and keep going even if the static+mover set is empty
	// (a monster-only view still needs a slot to append into).
	const bool willDefer = !animStaged.empty();
	if ( vkInst.empty() && !willDefer ) {
		return;
	}
	const uint32_t n = (uint32_t)vkInst.size();
	const uint32_t nCap = n + ( willDefer ? (uint32_t)animStaged.size() : 0u );
	// RR0: geometry-table rows = these n instances (1 row each) + every staged monster surface
	// (RefreshAnimBlas appends those rows). Size the table for both.
	uint32_t sumGeom = 0;
	for ( size_t i = 0; i < animStaged.size(); i++ ) { sumGeom += (uint32_t)animStaged[i].geomCount; }
	const uint32_t geoRowsNeeded = geoBase + sumGeom;	// RR5: static rows are now per-geometry, not per-instance

	{ frameTraceScope_t ftsWait( FTS_WAIT_SLOT );	// r_frameTrace
	vkCheck( vkWaitForFences( device, 1, &frames[slot].fence, VK_TRUE, UINT64_MAX ), "vkWaitForFences(UpdateTlas)" ); }	// a hang here = device lost: name it

	// Xid-109 root-cause companion (workflow rtao-device-lost-hunt): with r_rtTlasDirty
	// idle-skipping, the PREVIOUS frame (other slot index) may still be in flight tracing
	// THIS slot's pinned TLAS and reading its instance/geometry buffers via device address.
	// The host memcpys below can't be ordered by pipeline barriers — when this slot's TLAS
	// is the pinned one, drain ALL in-flight fences first. Rare (only the first dirty frame
	// after an idle stretch), so the stall is acceptable.
	if ( rtCurrentAddr != 0 && rtFrameTlas[slot] != VK_NULL_HANDLE && rtCurrentAddr == rtFrameAddr[slot] ) {
		for ( int i = 0; i < FRAMES_IN_FLIGHT; i++ ) {
			{ frameTraceScope_t ftsWait( FTS_WAIT_DRAIN );	// r_frameTrace
			vkCheck( vkWaitForFences( device, 1, &frames[i].fence, VK_TRUE, UINT64_MAX ), "vkWaitForFences(UpdateTlas)" ); }	// a hang here = device lost: name it
		}
	}

	// (re)create the slot's resources when it has none or the (static+animated) count outgrew them.
	// Growth stalls the queue - rare (entity counts are near-constant within a map).
	if ( rtFrameTlas[slot] == VK_NULL_HANDLE || nCap > rtFrameCapacity[slot] ) {
		if ( !r_rtAsGrowNoDrain.GetBool() ) {
			vkQueueWaitIdle( gfxQueue );
		}
		// if this slot's TLAS is the one the current frame points at, forget that address now: any
		// CreateRtBuffer/pfnCreateAs below can fail and return early, and GetTlasAddress must not keep
		// handing out the address of the TLAS we are about to destroy.
		if ( rtFrameTlas[slot] != VK_NULL_HANDLE && rtCurrentAddr == rtFrameAddr[slot] ) {
			rtCurrentAddr = 0;
			rtCurrentGeoAddr = 0;
		}
		if ( r_rtAsGrowNoDrain.GetBool() ) {
			// r_rtAsGrowNoDrain: the slot's fence is waited (every fence when this TLAS is the pinned one, above), so
			// no frame in flight reads it - retired all the same, freed FRAMES_IN_FLIGHT + 1 frames from now
			RetireFrameAs( rtFrameTlas[slot], rtFrameTlasBuf[slot], rtFrameScratch[slot] );
			RetireFrameAs( rtFrameTlas[slot], rtFrameInstBuf[slot], rtFrameScratch[slot] );	// (AS + scratch already moved)
		}
		if ( rtFrameTlas[slot] != VK_NULL_HANDLE ) {
			pfnDestroyAs( device, rtFrameTlas[slot], NULL );
			rtFrameTlas[slot] = VK_NULL_HANDLE;
		}
		DestroyRtBuffer( rtFrameTlasBuf[slot] );
		DestroyRtBuffer( rtFrameInstBuf[slot] );
		DestroyRtBuffer( rtFrameScratch[slot] );
		rtFrameCapacity[slot] = 0;
		rtFrameAddr[slot] = 0;
		rtFrameBuilt[slot] = false;			// fresh object: must prime before anything traverses it

		const uint32_t cap = nCap + nCap / 2 + 16;
		if ( !CreateRtBuffer( VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR,
				(VkDeviceSize)cap * sizeof( VkAccelerationStructureInstanceKHR ), NULL, rtFrameInstBuf[slot] ) ) {
			return;
		}
		VkAccelerationStructureGeometryKHR geom = {};
		geom.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
		geom.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
		geom.geometry.instances.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
		geom.geometry.instances.arrayOfPointers = VK_FALSE;
		VkAccelerationStructureBuildGeometryInfoKHR bgi = {};
		bgi.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
		bgi.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
		bgi.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
		bgi.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
		bgi.geometryCount = 1;
		bgi.pGeometries = &geom;
		VkAccelerationStructureBuildSizesInfoKHR sizes = {};
		sizes.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;
		pfnGetAsBuildSizes( device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &bgi, &cap, &sizes );
		if ( !CreateRtBuffer( VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR, sizes.accelerationStructureSize, NULL, rtFrameTlasBuf[slot], /*deviceLocal*/true )
			|| !CreateRtBuffer( VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, sizes.buildScratchSize + asScratchAlignment, NULL, rtFrameScratch[slot], /*deviceLocal*/true ) ) {
			DestroyRtBuffer( rtFrameTlasBuf[slot] );
			DestroyRtBuffer( rtFrameInstBuf[slot] );
			DestroyRtBuffer( rtFrameScratch[slot] );
			return;
		}
		VkAccelerationStructureCreateInfoKHR asci = {};
		asci.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR;
		asci.buffer = rtFrameTlasBuf[slot].buf;
		asci.size = sizes.accelerationStructureSize;
		asci.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
		if ( !vkCheck( pfnCreateAs( device, &asci, NULL, &rtFrameTlas[slot] ), "vkCreateAccelerationStructureKHR(frame)" ) ) {
			rtFrameTlas[slot] = VK_NULL_HANDLE;
			DestroyRtBuffer( rtFrameTlasBuf[slot] );
			DestroyRtBuffer( rtFrameInstBuf[slot] );
			DestroyRtBuffer( rtFrameScratch[slot] );
			return;
		}
		VkAccelerationStructureDeviceAddressInfoKHR dai = {};
		dai.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR;
		dai.accelerationStructure = rtFrameTlas[slot];
		rtFrameAddr[slot] = pfnGetAsDeviceAddress( device, &dai );
		rtFrameCapacity[slot] = cap;
	}

	if ( n > 0 ) {
		memcpy( rtFrameInstBuf[slot].map, vkInst.data(), (size_t)n * sizeof( VkAccelerationStructureInstanceKHR ) );
	}
	rtFrameCount[slot] = n;
	// RR0: (re)size the geometry table + zero the static/mover/dyn-soup rows (no attributes — SSR and
	// env probes own those pixels). RefreshAnimBlas fills the monster rows [n .. n+sumGeom) after skin.
	EnsureFrameGeoTable( slot, geoRowsNeeded > 0 ? geoRowsNeeded : 1 );
	if ( rtFrameGeoTable[slot].map != NULL ) {
		RtGeoDesc *rows = (RtGeoDesc *)rtFrameGeoTable[slot].map;
		uint32_t base = 0;
		for ( size_t i = 0; i < vkInst.size() && base < geoBase; i++ ) {
			const BlasHandle bh = instBlas[i];
			const std::vector<BlasGeometry> *g = ( bh != 0 ) ? &rtBlases[bh - 1].geoms : NULL;
			if ( g != NULL && !g->empty() ) {
				// RR5: a device-buffer-fed BLAS (world surfaces) — one attributed row per geometry, so a
				// reflection ray resolves table[customIndex + geometryIndex] and fetches st + material.
				for ( size_t k = 0; k < g->size() && base < geoBase; k++ ) {
					const BlasGeometry &bgeo = (*g)[k];
					rows[base].vtxAddr = bgeo.vertexAddress;
					rows[base].idxAddr = bgeo.indexAddress;
					rows[base].vtxStride = bgeo.vertexStride;
					rows[base].flags = RT_GEO_MONSTER;			// bit0 = has attributes -> shade the hit (RR5b)
				if ( bgeo.alphaTest != 0 ) {
					rows[base].flags |= 2u | ( ( bgeo.alphaTest & 0xFFu ) << 8 );	// alpha-tested caster + its reference
				}
					rows[base].flags |= ( bgeo.emitIndex & 0xFFFFu ) << 16;	// RR16g: self-illum glow bindless slot (bits 16-31; 0 = none)
					rows[base].baseColor = bgeo.baseColor;
					rows[base].texIndex = bgeo.texIndex;
					base++;
				}
			} else {
				// positions-only (movers) / dyn-soup: one zero defer row — SSR + env probes own those pixels
				rows[base].vtxAddr = 0; rows[base].idxAddr = 0; rows[base].vtxStride = 0;
				rows[base].flags = 0; rows[base].baseColor = 0; rows[base].texIndex = 0;
				base++;
			}
		}
	}
	rtFrameGeoRows[slot] = geoBase;
	rtReflStatRows = (int)geoBase;		// static rows now; RefreshAnimBlas adds the monster rows + updates
	rtReflStatMonsterRows = 0;
	if ( willDefer ) {
		// R3.5 S4: hand this slot to RefreshAnimBlas (post skin flush) — it appends the animated
		// instances after rtFrameCount[slot] and records the TLAS build on the frame cb, so the TLAS
		// captures the current-frame pose. No sync prime, no BeginFrame arm; RefreshAnimBlas always
		// builds this slot (even with 0 monsters appended), so the slot never goes a frame unbuilt.
		rtAnimTlasDeferredSlot = slot;
		rtPendingSlot = -1;
	} else if ( !rtFrameBuilt[slot] ) {
		// prime a freshly created slot SYNCHRONOUSLY: out-of-band readers (the validator's
		// DispatchSync executes before this frame's cb) must never traverse a never-built
		// TLAS. Once per slot per (re)creation; steady-state frames take the async path.
		BeginSyncUpload( "sync:UpdateTlas" );
		RecordFrameTlasBuild( uploadCb, slot );
		EndSyncUpload( "vkWaitForFences(UpdateTlas)" );
		rtFrameBuilt[slot] = true;
		rtPendingSlot = -1;					// the slot already holds this frame's poses
	} else {
		rtPendingSlot = slot;				// BeginFrame records the rebuild ahead of the draws
	}
	rtCurrentAddr = rtFrameAddr[slot];		// this frame's mode-4 parms read this slot
	rtCurrentGeoAddr = rtFrameGeoTable[slot].addr;	// RR2: geometry table matching this slot's TLAS
}

// RR0: (re)create the slot's RtGeoDesc table when absent or outgrown. Host-visible + device-addressable
// (CreateRtBuffer adds SHADER_DEVICE_ADDRESS) so the reflection shader reads it via buffer_reference.
// Called after the slot's fence wait, so the old table is not in flight when destroyed.
bool VulkanBackend::EnsureFrameGeoTable( int slot, uint32_t rows ) {
	if ( rtFrameGeoTable[slot].buf != VK_NULL_HANDLE && rows <= rtFrameGeoCap[slot] ) {
		return true;
	}
	DestroyRtBuffer( rtFrameGeoTable[slot] );
	rtFrameGeoCap[slot] = 0;
	const uint32_t cap = rows + rows / 2 + 16;
	if ( !CreateRtBuffer( VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, (VkDeviceSize)cap * sizeof( RtGeoDesc ), NULL, rtFrameGeoTable[slot] ) ) {
		return false;
	}
	rtFrameGeoCap[slot] = cap;
	return true;
}

void VulkanBackend::RtReflStats( int &geoRows, int &geoMonsterRows ) {
	geoRows = rtReflStatRows;
	geoMonsterRows = rtReflStatMonsterRows;
}

// Record the armed slot's TLAS rebuild + the barrier ordering it against fragment-shader
// ray reads. Shared by BeginFrame (async lane) and the synchronous slot-priming path.
void VulkanBackend::RecordFrameTlasBuild( VkCommandBuffer cb, int slot ) {
	VkAccelerationStructureGeometryKHR geom = {};
	geom.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
	geom.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
	geom.geometry.instances.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
	geom.geometry.instances.arrayOfPointers = VK_FALSE;
	geom.geometry.instances.data.deviceAddress = rtFrameInstBuf[slot].addr;
	VkAccelerationStructureBuildGeometryInfoKHR bgi = {};
	bgi.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
	bgi.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
	bgi.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
	bgi.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
	bgi.geometryCount = 1;
	bgi.pGeometries = &geom;
	bgi.dstAccelerationStructure = rtFrameTlas[slot];
	bgi.scratchData.deviceAddress = ( rtFrameScratch[slot].addr + asScratchAlignment - 1 )
		& ~(VkDeviceAddress)( asScratchAlignment - 1 );
	VkAccelerationStructureBuildRangeInfoKHR range = {};
	range.primitiveCount = rtFrameCount[slot];
	const VkAccelerationStructureBuildRangeInfoKHR *pRange = &range;
	pfnCmdBuildAs( cb, 1, &bgi, &pRange );
	VkMemoryBarrier mb = {};
	mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
	mb.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
	mb.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR;
	vkCmdPipelineBarrier( cb, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
		VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 1, &mb, 0, NULL, 0, NULL );
}

void VulkanBackend::DestroyRtFrameSlots() {
	for ( int s = 0; s < FRAMES_IN_FLIGHT; s++ ) {
		if ( rtFrameTlas[s] != VK_NULL_HANDLE ) {
			pfnDestroyAs( device, rtFrameTlas[s], NULL );
			rtFrameTlas[s] = VK_NULL_HANDLE;
		}
		DestroyRtBuffer( rtFrameTlasBuf[s] );
		DestroyRtBuffer( rtFrameInstBuf[s] );
		DestroyRtBuffer( rtFrameScratch[s] );
		DestroyRtBuffer( rtFrameGeoTable[s] );		// RR0 per-instance geometry table
		rtFrameCapacity[s] = 0;
		rtFrameCount[s] = 0;
		rtFrameGeoCap[s] = 0;
		rtFrameGeoRows[s] = 0;
		rtFrameAddr[s] = 0;
		rtFrameBuilt[s] = false;
		// R3 animated-caster dyn-BLAS slot
		if ( rtFrameDynBlas[s] != VK_NULL_HANDLE ) {
			pfnDestroyAs( device, rtFrameDynBlas[s], NULL );
			rtFrameDynBlas[s] = VK_NULL_HANDLE;
		}
		DestroyRtBuffer( rtFrameDynBlasBuf[s] );
		DestroyRtBuffer( rtFrameDynVb[s] );
		DestroyRtBuffer( rtFrameDynIb[s] );
		DestroyRtBuffer( rtFrameDynScratch[s] );
		rtFrameDynVertCap[s] = rtFrameDynTriCap[s] = 0;
		rtFrameDynVerts[s] = rtFrameDynTris[s] = 0;
		rtFrameDynAddr[s] = 0;
		rtFrameDynBuilt[s] = false;
	}
	rtPendingSlot = -1;
	rtDynArmedSlot = -1;
	rtDynPendingSlot = -1;
	rtAnimTlasDeferredSlot = -1;
	rtCurrentAddr = 0;
	rtCurrentGeoAddr = 0;
}

void VulkanBackend::DestroyRtScene() {
	if ( device == VK_NULL_HANDLE ) {
		return;
	}
	// Drain the queue before destroying anything an in-flight frame may still trace. The original
	// condition only covered the static TLAS/BLASes, but this also immediately destroys the animated
	// BLAS cache, the retired-AS list and the per-frame TLAS/dyn-BLAS slots -- so wait whenever ANY of
	// those is live too. Still conditional (not an unconditional wait): R_RtWorldUpdate can call this
	// every frame on a map with nothing to trace, where all of these are empty and no stall is paid.
	bool anyRtLive = rtTlas != VK_NULL_HANDLE || !rtBlases.empty()
		|| !animBlasCache.empty() || !retiredAnimAs.empty();
	for ( int s = 0; s < FRAMES_IN_FLIGHT && !anyRtLive; s++ ) {
		if ( rtFrameTlas[s] != VK_NULL_HANDLE || rtFrameDynBlas[s] != VK_NULL_HANDLE ) {
			anyRtLive = true;
		}
	}
	if ( anyRtLive ) {
		vkQueueWaitIdle( gfxQueue );
	}
	if ( rtTlas != VK_NULL_HANDLE ) {
		pfnDestroyAs( device, rtTlas, NULL );
		rtTlas = VK_NULL_HANDLE;
	}
	DestroyRtBuffer( rtTlasBuf );
	rtTlasAddr = 0;
	DestroyStandaloneTlas();		// R3.5 validator TLAS (no-op if none live)
	// R3.5 S3: tear down the per-entity animated BLAS cache (idle already waited above)
	for ( size_t i = 0; i < animBlasCache.size(); i++ ) {
		RetireAnimBlas( animBlasCache[i] );
	}
	animBlasCache.clear();
	animStaged.clear();
	animStagedGeoms.clear();
	DrainRetiredAnimAs( true );		// device is idle -> destroy them all now
	DiscardPendingBlasBuilds( 0 );	// r_rtBlasAsync: queued builds of BLASes destroyed below were never recorded
	for ( size_t i = 0; i < uploadBlasScratch.size(); i++ ) {
		DestroyRtBuffer( uploadBlasScratch[i] );	// a sync upload that never completed its wait (lost device)
	}
	uploadBlasScratch.clear();
	DestroyRtFrameSlots();
	for ( size_t i = 0; i < rtBlases.size(); i++ ) {
		if ( rtBlases[i].as != VK_NULL_HANDLE ) {
			pfnDestroyAs( device, rtBlases[i].as, NULL );
		}
		DestroyRtBuffer( rtBlases[i].buf );
		DestroyRtBuffer( rtBlases[i].updateScratch );	// R3.5 updatable BLAS scratch (no-op if unset)
	}
	rtBlases.clear();
}

// r_rayQueryTest: validate the R2 acceleration-structure foundation end-to-end BEFORE anything
// renders from it (docs/rtx-shadow-roadmap.md; the house validator-first pattern). Builds a BLAS
// over two known triangles (prim 0 spans the ray grid at z=5; prim 1 sits behind it at z=9,
// offset +x so some rays reach it alone), wraps it in a one-instance TLAS, then traces a 16x16
// grid of +Z rays from a compute shader (GL_EXT_ray_query). The TLAS rides into the shader as a
// raw device address in the push constant via the accelerationStructureEXT(uvec2) conversion
// constructor - the same no-descriptor-changes trick the BDA path uses. Every ray's committed
// t + primitive index is diffed against a CPU Moller-Trumbore reference; the grid deliberately
// covers misses, single-triangle hits, and both-triangle rays (closest-hit commit order), and no
// grid ray grazes a triangle edge (no watertightness ambiguity between GPU and CPU). Synchronous
// one-shot (dev tool) - never call per-frame.
void VulkanBackend::RayQuerySelfTest() {
	if ( device == VK_NULL_HANDLE || computePipeLayout == VK_NULL_HANDLE || uploadCb == VK_NULL_HANDLE ) {
		common->Printf( "VK ray-query self-test: unavailable (no compute lane)\n" );
		return;
	}
	if ( !haveRayQuery ) {
		common->Printf( "VK ray-query self-test: unavailable (device lacks KHR_acceleration_structure + KHR_ray_query)\n" );
		return;
	}

	// prim 0: z=5, spans x/y [-2,2]; prim 1: z=9, x shifted +2.5 so x in (2, 2.8125] hits it alone
	static const float kTris[2][3][3] = {
		{ { -2.0f, -2.0f, 5.0f }, { 2.0f, -2.0f, 5.0f }, { 0.0f, 2.0f, 5.0f } },
		{ {  0.5f, -2.0f, 9.0f }, { 4.5f, -2.0f, 9.0f }, { 2.5f, 2.0f, 9.0f } },
	};
	const int GRID = 16;
	const int N = GRID * GRID;

	// two triangles -> one BLAS -> one-instance TLAS, all through the PUBLIC API (CreateBlas /
	// BuildTlas) so this stays the permanent regression test of the exact path real geometry
	// uses. Identity instance transform; indexes 0..5 (two independent triangles).
	static const int kIdx[6] = { 0, 1, 2, 3, 4, 5 };
	const BlasHandle blasHandle = CreateBlas( &kTris[0][0][0], 6, 3 * (int)sizeof( float ), kIdx, 6 );
	if ( blasHandle == 0 ) {
		common->Printf( "VK ray-query self-test: FAIL (CreateBlas)\n" );
		return;
	}
	RtInstance rtInst = {};
	rtInst.transform[0] = 1.0f;		// row-major 3x4 identity
	rtInst.transform[5] = 1.0f;
	rtInst.transform[10] = 1.0f;
	rtInst.blas = blasHandle;
	rtInst.mask = 0xFF;
	const unsigned long long tlasAddr = BuildTlas( &rtInst, 1 );
	if ( tlasAddr == 0 ) {
		common->Printf( "VK ray-query self-test: FAIL (BuildTlas)\n" );
		DestroyRtScene();
		return;
	}

	// trace the grid from compute; results land in a bound SSBO seeded with sentinels so a
	// silently-dead dispatch reads as a mismatch, never a coincidental pass
	static const char *kSrc =
		"#version 460\n"
		"#extension GL_EXT_ray_query : require\n"
		"layout(local_size_x = 64) in;\n"
		"struct Hit { float t; uint prim; };\n"
		"layout(std430, binding = 0) writeonly buffer Out { Hit hits[]; } outb;\n"
		"layout(push_constant) uniform PC { uvec2 tlas; uint count; } pc;\n"
		"void main() {\n"
		"    uint i = gl_GlobalInvocationID.x;\n"
		"    if ( i >= pc.count ) { return; }\n"
		"    float x = -3.0 + 6.0 * ( float( i % 16u ) + 0.5 ) / 16.0;\n"
		"    float y = -3.0 + 6.0 * ( float( i / 16u ) + 0.5 ) / 16.0;\n"
		"    rayQueryEXT rq;\n"
		"    rayQueryInitializeEXT( rq, accelerationStructureEXT( pc.tlas ), gl_RayFlagsOpaqueEXT, 0xFFu,\n"
		"                           vec3( x, y, 0.0 ), 0.001, vec3( 0.0, 0.0, 1.0 ), 100.0 );\n"
		"    while ( rayQueryProceedEXT( rq ) ) { }\n"
		"    if ( rayQueryGetIntersectionTypeEXT( rq, true ) == gl_RayQueryCommittedIntersectionTriangleEXT ) {\n"
		"        outb.hits[i].t = rayQueryGetIntersectionTEXT( rq, true );\n"
		"        outb.hits[i].prim = uint( rayQueryGetIntersectionPrimitiveIndexEXT( rq, true ) );\n"
		"    } else {\n"
		"        outb.hits[i].t = -1.0;\n"
		"        outb.hits[i].prim = 0xFFFFFFFFu;\n"
		"    }\n"
		"}\n";
	ShaderHandle sh = CreateComputeShader( "cs_rayquerytest", kSrc );
	if ( sh == 0 ) {
		common->Printf( "VK ray-query self-test: FAIL (GL_EXT_ray_query compute shader did not compile)\n" );
		DestroyRtScene();
		return;
	}
	struct GpuHit { float t; uint32_t prim; };
	GpuHit seed[N];
	for ( int i = 0; i < N; i++ ) { seed[i].t = -2.0f; seed[i].prim = 0xDEADBEEFu; }
	BufferHandle out = CreateBuffer( BU_STORAGE, N * (int)sizeof( GpuHit ), seed );
	if ( out == 0 ) {
		common->Printf( "VK ray-query self-test: FAIL (result buffer alloc)\n" );
		DestroyRtScene();
		return;
	}
	struct { uint32_t tlasLo, tlasHi, count; } pc;
	pc.tlasLo = (uint32_t)( tlasAddr & 0xFFFFFFFFu );
	pc.tlasHi = (uint32_t)( tlasAddr >> 32 );
	pc.count = (uint32_t)N;
	ComputeArgs ca = {};
	ca.shader = sh;
	ca.storage[0] = out;
	ca.pushConstants = &pc;
	ca.pushConstantSize = (int)sizeof( pc );
	ca.groupsX = ( N + 63 ) / 64; ca.groupsY = 1; ca.groupsZ = 1;
	DispatchSync( ca );

	GpuHit got[N];
	if ( !ReadBuffer( out, got, N * (int)sizeof( GpuHit ) ) ) {
		common->Printf( "VK ray-query self-test: FAIL (readback failed)\n" );
		DestroyBuffer( out );
		DestroyRtScene();
		return;
	}

	// CPU reference: Moller-Trumbore closest-hit over the same grid, same [tmin,tmax] window
	int mismatches = 0, hit0 = 0, hit1 = 0, miss = 0, firstBad = -1;
	for ( int i = 0; i < N; i++ ) {
		const float ox = -3.0f + 6.0f * ( (float)( i % GRID ) + 0.5f ) / (float)GRID;
		const float oy = -3.0f + 6.0f * ( (float)( i / GRID ) + 0.5f ) / (float)GRID;
		float bestT = 1e30f;
		uint32_t bestPrim = 0xFFFFFFFFu;
		for ( int tri = 0; tri < 2; tri++ ) {
			const float *v0 = kTris[tri][0], *v1 = kTris[tri][1], *v2 = kTris[tri][2];
			const float e1[3] = { v1[0]-v0[0], v1[1]-v0[1], v1[2]-v0[2] };
			const float e2[3] = { v2[0]-v0[0], v2[1]-v0[1], v2[2]-v0[2] };
			// dir = (0,0,1): pvec = cross(dir, e2), det = dot(e1, pvec)
			const float pv[3] = { -e2[1], e2[0], 0.0f };
			const float det = e1[0]*pv[0] + e1[1]*pv[1];
			if ( det > -1e-8f && det < 1e-8f ) {
				continue;
			}
			const float inv = 1.0f / det;
			const float tv[3] = { ox - v0[0], oy - v0[1], 0.0f - v0[2] };
			const float u = ( tv[0]*pv[0] + tv[1]*pv[1] ) * inv;
			if ( u < 0.0f || u > 1.0f ) {
				continue;
			}
			const float qv[3] = { tv[1]*e1[2] - tv[2]*e1[1], tv[2]*e1[0] - tv[0]*e1[2], tv[0]*e1[1] - tv[1]*e1[0] };
			const float w = qv[2] * inv;		// dot(dir, qvec), dir = +Z
			if ( w < 0.0f || u + w > 1.0f ) {
				continue;
			}
			const float t = ( e2[0]*qv[0] + e2[1]*qv[1] + e2[2]*qv[2] ) * inv;
			if ( t > 0.001f && t < 100.0f && t < bestT ) {
				bestT = t;
				bestPrim = (uint32_t)tri;
			}
		}
		const bool refHit = bestPrim != 0xFFFFFFFFu;
		if ( refHit ) { if ( bestPrim == 0 ) { hit0++; } else { hit1++; } } else { miss++; }
		const bool gotHit = got[i].prim != 0xFFFFFFFFu && got[i].t >= 0.0f;
		const bool ok = ( refHit == gotHit )
			&& ( !refHit || ( got[i].prim == bestPrim && got[i].t > bestT - 1e-3f && got[i].t < bestT + 1e-3f ) );
		if ( !ok ) {
			mismatches++;
			if ( firstBad < 0 ) {
				firstBad = i;
			}
		}
	}
	if ( mismatches == 0 && hit0 > 0 && hit1 > 0 && miss > 0 ) {
		common->Printf( "VK ray-query self-test: PASS (256 rays match the CPU reference: %d hit prim 0, %d hit prim 1, %d miss)\n",
			hit0, hit1, miss );
	} else if ( mismatches == 0 ) {
		// all rays agree but a coverage class is empty - the scene setup regressed, not the GPU
		common->Printf( "VK ray-query self-test: FAIL (degenerate coverage: %d/%d/%d hit0/hit1/miss - test scene broken)\n",
			hit0, hit1, miss );
	} else {
		const int i = firstBad;
		common->Printf( "VK ray-query self-test: FAIL (%d/%d rays mismatch; first at ray %d: GPU t=%.4f prim=0x%x)\n",
			mismatches, N, i, got[i].t, got[i].prim );
	}
	DestroyBuffer( out );
	DestroyRtScene();
}

/*
====================
NRD denoiser framework (H2b, docs/rtx-nrd.md)

Translation layer for the vendored NVIDIA NRD library (libs/nrd). NRD is graphics-API-free:
it hands back an InstanceDesc describing compute pipelines (embedded SPIR-V), texture pools
and samplers, plus per-frame DispatchDescs; everything GPU-side below is ours. The denoiser
lineup instantiated here matches the roadmap: REBLUR_DIFFUSE_OCCLUSION (H4 RTAO + the H2d
validator signal) and SIGMA_SHADOW (H3 soft shadows).
====================
*/

// stable identifiers for the denoisers in our NRD instance (nrd::Identifier is uint32)
static const nrd::Identifier NRD_ID_REBLUR_AO     = 0;
static const nrd::Identifier NRD_ID_SIGMA_SHADOW  = 1;
static const nrd::Identifier NRD_ID_REBLUR_GI     = 2;	// H6b RT GI: REBLUR_DIFFUSE (radiance+hitdist), docs/rtx-rtgi.md
static const nrd::Identifier NRD_ID_REBLUR_GI_SH  = 3;	// ReSTIR DI SH mode: REBLUR_DIFFUSE_SH (SH0 + SH1), docs/rtx-restir-di.md
static const nrd::Identifier NRD_ID_RELAX_DI      = 4;	// R2: ReSTIR DI on RELAX_DIFFUSE (DI is ReLAX-only since R6), docs/rtx-restir-di.md Plan R2
static const nrd::Identifier NRD_ID_RELAX_DI_SH   = 5;	// R2: RELAX_DIFFUSE_SH
static const nrd::Identifier NRD_ID_RELAX_GI_SH   = 6;	// r_rtReStirDIGiSeparate: the DI gather's bounce on its own RELAX_DIFFUSE_SH (own history)

// nrd::Format -> VkFormat, table-ordered exactly like the enum in NRDDescs.h
static VkFormat NrdFormatToVk( nrd::Format f ) {
	static const VkFormat table[] = {
		VK_FORMAT_R8_UNORM, VK_FORMAT_R8_SNORM, VK_FORMAT_R8_UINT, VK_FORMAT_R8_SINT,
		VK_FORMAT_R8G8_UNORM, VK_FORMAT_R8G8_SNORM, VK_FORMAT_R8G8_UINT, VK_FORMAT_R8G8_SINT,
		VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SNORM, VK_FORMAT_R8G8B8A8_UINT, VK_FORMAT_R8G8B8A8_SINT, VK_FORMAT_R8G8B8A8_SRGB,
		VK_FORMAT_R16_UNORM, VK_FORMAT_R16_SNORM, VK_FORMAT_R16_UINT, VK_FORMAT_R16_SINT, VK_FORMAT_R16_SFLOAT,
		VK_FORMAT_R16G16_UNORM, VK_FORMAT_R16G16_SNORM, VK_FORMAT_R16G16_UINT, VK_FORMAT_R16G16_SINT, VK_FORMAT_R16G16_SFLOAT,
		VK_FORMAT_R16G16B16A16_UNORM, VK_FORMAT_R16G16B16A16_SNORM, VK_FORMAT_R16G16B16A16_UINT, VK_FORMAT_R16G16B16A16_SINT, VK_FORMAT_R16G16B16A16_SFLOAT,
		VK_FORMAT_R32_UINT, VK_FORMAT_R32_SINT, VK_FORMAT_R32_SFLOAT,
		VK_FORMAT_R32G32_UINT, VK_FORMAT_R32G32_SINT, VK_FORMAT_R32G32_SFLOAT,
		VK_FORMAT_R32G32B32_UINT, VK_FORMAT_R32G32B32_SINT, VK_FORMAT_R32G32B32_SFLOAT,
		VK_FORMAT_R32G32B32A32_UINT, VK_FORMAT_R32G32B32A32_SINT, VK_FORMAT_R32G32B32A32_SFLOAT,
		VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_FORMAT_A2B10G10R10_UINT_PACK32,
		VK_FORMAT_B10G11R11_UFLOAT_PACK32, VK_FORMAT_E5B9G9R9_UFLOAT_PACK32,
	};
	const uint32_t i = (uint32_t)f;
	if ( i >= sizeof( table ) / sizeof( table[0] ) ) {
		return VK_FORMAT_UNDEFINED;
	}
	return table[i];
}

// the NRD instance with the denoiser lineup this configuration wants
bool VulkanBackend::NrdCreateInstance( bool wantSigma, bool wantRelax, bool wantGiSep ) {
	// One instance hosts every denoiser; a given frame dispatches exactly ONE ReBLUR variant
	// (RTAO occlusion OR GI diffuse, never both — the r_rtgi swap), so there is no two-denoiser
	// resolution thrash or descriptor-pool conflict. REBLUR_DIFFUSE is the H6b GI denoiser.
	// R0 (docs/rtx-nrd.md N0): SIGMA_SHADOW has had no dispatcher since H3 was abandoned, yet it cost its pipelines + a
	// share of both pools on every (re)create (incl. the idle-rebuild on a settings change). It joins the table only
	// behind r_nrdSigma (the per-light penumbra experiment); its identifier stays reserved.
	nrd::DenoiserDesc denoisers[7];
	uint32_t denoiserCount = 0;
	denoisers[denoiserCount++] = { NRD_ID_REBLUR_AO,    nrd::Denoiser::REBLUR_DIFFUSE_OCCLUSION };
	if ( wantSigma ) {
		denoisers[denoiserCount++] = { NRD_ID_SIGMA_SHADOW, nrd::Denoiser::SIGMA_SHADOW };
	}
	denoisers[denoiserCount++] = { NRD_ID_REBLUR_GI,    nrd::Denoiser::REBLUR_DIFFUSE };
	denoisers[denoiserCount++] = { NRD_ID_REBLUR_GI_SH, nrd::Denoiser::REBLUR_DIFFUSE_SH };		// ReSTIR DI SH mode (one of GI / GI_SH per frame)
	if ( wantRelax ) {
		denoisers[denoiserCount++] = { NRD_ID_RELAX_DI,    nrd::Denoiser::RELAX_DIFFUSE };		// R2 A/B
		denoisers[denoiserCount++] = { NRD_ID_RELAX_DI_SH, nrd::Denoiser::RELAX_DIFFUSE_SH };
		if ( wantGiSep ) {
			// the separate bounce: a second RELAX_DIFFUSE_SH with its OWN permanent pool (= its own history and settings); the
			// transient pool is shared with every other denoiser (they run one after another)
			denoisers[denoiserCount++] = { NRD_ID_RELAX_GI_SH, nrd::Denoiser::RELAX_DIFFUSE_SH };
		}
	}
	nrdSigma = wantSigma;
	nrdRelax = wantRelax;
	nrdGiSep = wantRelax && wantGiSep;
	nrd::InstanceCreationDesc icd = {};		// null callbacks -> NRD's own aligned malloc
	icd.denoisers = denoisers;
	icd.denoisersNum = denoiserCount;
	if ( nrd::CreateInstance( icd, nrdInstance ) != nrd::Result::SUCCESS ) {
		common->Warning( "NRD: CreateInstance failed" );
		nrdInstance = NULL;
		return false;
	}
	return true;
}

// the immutable samplers and the shared constant-buffer + samplers set layout
bool VulkanBackend::NrdCreateSamplers( const nrd::LibraryDesc &lib, const nrd::InstanceDesc &inst ) {
	// immutable samplers (NEAREST_CLAMP / LINEAR_CLAMP today)
	nrdSamplerCount = inst.samplersNum;
	if ( nrdSamplerCount > sizeof( nrdSamplers ) / sizeof( nrdSamplers[0] ) ) {
		common->Warning( "NRD: %u samplers exceed the static slot count", nrdSamplerCount );
		NrdDestroy( false );
		return false;
	}
	for ( uint32_t i = 0; i < nrdSamplerCount; i++ ) {
		const bool linear = inst.samplers[i] == nrd::Sampler::LINEAR_CLAMP;
		VkSamplerCreateInfo si = {};
		si.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
		si.magFilter = si.minFilter = linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
		si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
		si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
		if ( !vkCheck( vkCreateSampler( device, &si, NULL, &nrdSamplers[i] ), "vkCreateSampler(NRD)" ) ) {
			NrdDestroy( false );
			return false;
		}
	}

	// shared CB+samplers set layout (identical for every pipeline; lives in its own
	// register space = its own set). The CB binding exists even for pipelines without
	// constant data — the set layout may declare bindings a shader never uses.
	{
		std::vector<VkDescriptorSetLayoutBinding> bindings;
		VkDescriptorSetLayoutBinding cb = {};
		cb.binding = lib.spirvBindingOffsets.constantBufferOffset + inst.constantBufferRegisterIndex;
		cb.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
		cb.descriptorCount = 1;
		cb.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
		bindings.push_back( cb );
		for ( uint32_t i = 0; i < nrdSamplerCount; i++ ) {
			VkDescriptorSetLayoutBinding b = {};
			b.binding = lib.spirvBindingOffsets.samplerOffset + inst.samplersBaseRegisterIndex + i;
			b.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
			b.descriptorCount = 1;
			b.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
			b.pImmutableSamplers = &nrdSamplers[i];
			bindings.push_back( b );
		}
		VkDescriptorSetLayoutCreateInfo li = {};
		li.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
		li.bindingCount = (uint32_t)bindings.size();
		li.pBindings = bindings.data();
		if ( !vkCheck( vkCreateDescriptorSetLayout( device, &li, NULL, &nrdCbSetLayout ), "vkCreateDescriptorSetLayout(NRD cb)" ) ) {
			NrdDestroy( false );
			return false;
		}
	}
	return true;
}

// one tight resources set layout + pipeline layout + compute pipeline per NRD PipelineDesc
bool VulkanBackend::NrdCreatePipelines( const nrd::LibraryDesc &lib, const nrd::InstanceDesc &inst, uint32_t cbSpace, uint32_t resSpace ) {
	// one tight resources set layout + pipeline per PipelineDesc
	nrdPipes.resize( inst.pipelinesNum );
	for ( uint32_t p = 0; p < inst.pipelinesNum; p++ ) {
		const nrd::PipelineDesc &pd = inst.pipelines[p];
		NrdPipe &pipe = nrdPipes[p];
		pipe.hasConstantData = pd.hasConstantData;

		std::vector<VkDescriptorSetLayoutBinding> bindings;
		// each resource range restarts at register 0 of its own (t / u) space
		for ( uint32_t r = 0; r < pd.resourceRangesNum; r++ ) {
			const nrd::ResourceRangeDesc &range = pd.resourceRanges[r];
			const bool storage = range.descriptorType == nrd::DescriptorType::STORAGE_TEXTURE;
			const uint32_t base = ( storage ? lib.spirvBindingOffsets.storageTextureAndBufferOffset
			                                : lib.spirvBindingOffsets.textureOffset )
				+ inst.resourcesBaseRegisterIndex;
			for ( uint32_t k = 0; k < range.descriptorsNum; k++ ) {
				VkDescriptorSetLayoutBinding b = {};
				b.binding = base + k;
				b.descriptorType = storage ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
				b.descriptorCount = 1;
				b.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
				bindings.push_back( b );
			}
		}

		VkDescriptorSetLayoutCreateInfo li = {};
		li.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
		li.bindingCount = (uint32_t)bindings.size();
		li.pBindings = bindings.data();
		if ( !vkCheck( vkCreateDescriptorSetLayout( device, &li, NULL, &pipe.setLayout ), "vkCreateDescriptorSetLayout(NRD)" ) ) {
			NrdDestroy( false );
			return false;
		}

		// two sets, ordered by the library's space indices (resources 0, CB+samplers 1 as built)
		VkDescriptorSetLayout setLayouts[2];
		setLayouts[resSpace] = pipe.setLayout;
		setLayouts[cbSpace]  = nrdCbSetLayout;
		VkPipelineLayoutCreateInfo pli = {};
		pli.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
		pli.setLayoutCount = 2;
		pli.pSetLayouts = setLayouts;
		if ( !vkCheck( vkCreatePipelineLayout( device, &pli, NULL, &pipe.layout ), "vkCreatePipelineLayout(NRD)" ) ) {
			NrdDestroy( false );
			return false;
		}

		// NRD already resolved the ShaderMake permutation: bytecode is raw SPIR-V
		VkShaderModuleCreateInfo smci = {};
		smci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
		smci.codeSize = (size_t)pd.computeShaderSPIRV.size;
		smci.pCode = (const uint32_t *)pd.computeShaderSPIRV.bytecode;
		VkShaderModule module = VK_NULL_HANDLE;
		if ( !vkCheck( vkCreateShaderModule( device, &smci, NULL, &module ), "vkCreateShaderModule(NRD)" ) ) {
			NrdDestroy( false );
			return false;
		}

		VkComputePipelineCreateInfo cpci = {};
		cpci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
		cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
		cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
		cpci.stage.module = module;
		cpci.stage.pName = inst.shaderEntryPoint;
		cpci.layout = pipe.layout;
		frameTraceScope_t ftsPipe( FTS_EV_PIPELINE );	// r_frameTrace: a pipeline compiled this frame
		const bool ok = vkCheck( vkCreateComputePipelines( device, diskPipelineCache, 1, &cpci, NULL, &pipe.pipeline ),
			"vkCreateComputePipelines(NRD)" );
		vkDestroyShaderModule( device, module, NULL );
		if ( !ok ) {
			NrdDestroy( false );
			return false;
		}
	}
	return true;
}

// the permanent (history) and transient (per-frame scratch) texture pools at this resolution
bool VulkanBackend::NrdCreateTexturePools( const nrd::InstanceDesc &inst, int w, int h ) {
	// texture pools: permanent (history, survives frames) + transient (per-frame scratch)
	auto createPool = [&]( const nrd::TextureDesc *descs, uint32_t count, std::vector<NrdTexture> &out, const char *what ) -> bool {
		out.resize( count );
		for ( uint32_t i = 0; i < count; i++ ) {
			NrdTexture &t = out[i];
			const uint16_t div = descs[i].downsampleFactor > 0 ? descs[i].downsampleFactor : 1;
			t.w = (uint16_t)( ( w + div - 1 ) / div );
			t.h = (uint16_t)( ( h + div - 1 ) / div );
			t.format = NrdFormatToVk( descs[i].format );
			if ( t.format == VK_FORMAT_UNDEFINED ) {
				common->Warning( "NRD: unmapped nrd::Format %u (%s pool %u)", (uint32_t)descs[i].format, what, i );
				return false;
			}
			VkImageCreateInfo ici = {};
			ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
			ici.imageType = VK_IMAGE_TYPE_2D;
			ici.format = t.format;
			ici.extent.width = t.w;
			ici.extent.height = t.h;
			ici.extent.depth = 1;
			ici.mipLevels = 1;
			ici.arrayLayers = 1;
			ici.samples = VK_SAMPLE_COUNT_1_BIT;
			ici.tiling = VK_IMAGE_TILING_OPTIMAL;
			ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
			ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
			VmaAllocationCreateInfo vci = {};
			vci.usage = VMA_MEMORY_USAGE_AUTO;
			if ( !vkCheck( vmaCreateImage( vma, &ici, &vci, &t.image, &t.alloc, NULL ), "vmaCreateImage(NRD pool)" ) ) {
				return false;
			}
			VkImageViewCreateInfo vwi = {};
			vwi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
			vwi.image = t.image;
			vwi.viewType = VK_IMAGE_VIEW_TYPE_2D;
			vwi.format = t.format;
			vwi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
			vwi.subresourceRange.levelCount = 1;
			vwi.subresourceRange.layerCount = 1;
			if ( !vkCheck( vkCreateImageView( device, &vwi, NULL, &t.view ), "vkCreateImageView(NRD pool)" ) ) {
				return false;
			}
		}
		return true;
	};
	if ( !createPool( inst.permanentPool, inst.permanentPoolSize, nrdPermTex, "permanent" )
			|| !createPool( inst.transientPool, inst.transientPoolSize, nrdTransTex, "transient" ) ) {
		NrdDestroy( false );
		return false;
	}
	return true;
}

// the per-dispatch constant ring (one UBO-aligned slice per set, per frame slot)
bool VulkanBackend::NrdCreateConstantRing( const nrd::InstanceDesc &inst ) {
	// per-dispatch constant ring: one UBO-aligned slice per descriptor set, per frame slot
	// (a recorded frame's constants must survive until its fence is waited)
	// sized for NRD_FRAME_PASSES denoise passes on one frame cb (portal-sky + main view)
	nrdCbSets = ( inst.descriptorPoolDesc.setsMaxNum > 0 ? inst.descriptorPoolDesc.setsMaxNum : 64 ) * NRD_FRAME_PASSES;
	const VkDeviceSize uboAlign = physProps.limits.minUniformBufferOffsetAlignment > 0
		? physProps.limits.minUniformBufferOffsetAlignment : 256;
	nrdCbStride = (uint32_t)( ( inst.constantBufferMaxDataSize + uboAlign - 1 ) & ~( uboAlign - 1 ) );
	if ( nrdCbStride > 0 ) {
		VkBufferCreateInfo bci = {};
		bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
		bci.size = (VkDeviceSize)nrdCbStride * nrdCbSets * FRAMES_IN_FLIGHT;
		bci.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
		bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
		VmaAllocationCreateInfo aci = {};
		aci.usage = VMA_MEMORY_USAGE_AUTO;
		aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
		VmaAllocationInfo ai = {};
		if ( !vkCheck( vmaCreateBuffer( vma, &bci, &aci, &nrdCb, &nrdCbAlloc, &ai ), "vmaCreateBuffer(NRD CB)" ) ) {
			NrdDestroy( false );
			return false;
		}
		nrdCbMapped = ai.pMappedData;
	}
	return true;
}

// the per-slot descriptor pools, sized from the instance's limits
bool VulkanBackend::NrdCreateDescriptorPools( const nrd::InstanceDesc &inst ) {
	// descriptor pools sized from the instance's own tight-layout limits (+ the CB/samplers
	// every set may carry) — one pool per frame slot (see the member comment)
	for ( int f = 0; f < FRAMES_IN_FLIGHT; f++ ) {
		VkDescriptorPoolSize sizes[4];
		uint32_t sizeCount = 0;
		sizes[sizeCount++] = { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nrdCbSets };
		sizes[sizeCount++] = { VK_DESCRIPTOR_TYPE_SAMPLER, nrdCbSets * ( nrdSamplerCount > 0 ? nrdSamplerCount : 1 ) };
		// image counts are per-pass totals; scale by NRD_FRAME_PASSES to cover two passes on one slot
		sizes[sizeCount++] = { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, ( inst.descriptorPoolDesc.totalTexturesNum > 0 ? inst.descriptorPoolDesc.totalTexturesNum : 1 ) * NRD_FRAME_PASSES };
		sizes[sizeCount++] = { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, ( inst.descriptorPoolDesc.totalStorageTexturesNum > 0 ? inst.descriptorPoolDesc.totalStorageTexturesNum : 1 ) * NRD_FRAME_PASSES };
		VkDescriptorPoolCreateInfo dpci = {};
		dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
		dpci.maxSets = nrdCbSets * 2;		// each dispatch: one resources set + one CB/samplers set
		dpci.poolSizeCount = sizeCount;
		dpci.pPoolSizes = sizes;
		if ( !vkCheck( vkCreateDescriptorPool( device, &dpci, NULL, &nrdDescPools[f] ), "vkCreateDescriptorPool(NRD)" ) ) {
			NrdDestroy( false );
			return false;
		}
	}
	return true;
}

/*
====================
VulkanBackend::NrdCreate

Builds every VK object the NRD instance describes, at the given render size: one compute
pipeline per PipelineDesc (shader module straight from the embedded SPIR-V — NRD already
resolved the ShaderMake permutation), descriptor-set layouts laid out by the library's
SPIRV register shifts across its two register spaces / sets (resources set: textures t20+,
storage u3+; shared CB+samplers set: CB b2, samplers s0+), the permanent/transient texture
pools (VMA, SAMPLED|STORAGE), the two immutable samplers, a host-visible per-dispatch
constant ring, and a descriptor pool sized from the instance's own limits. No command
recording here.
====================
*/
bool VulkanBackend::NrdCreate( int w, int h ) {
	const bool wantSigma = r_nrdSigma.GetBool();
	const bool wantRelax = r_rtReStirDI.GetBool();		// R6: DI is ReLAX-only, so the ReLAX pair joins the instance whenever DI is on
	// the separate bounce's own RELAX_DIFFUSE_SH - only when the bounce can exist (RT GI on) in SH mode, so the default-on cvar
	// costs no history pool while DI runs without GI (r_rtgi + r_rtReStirDISH are in ComputeGfxCfgSignature: a flip rebuilds)
	const bool wantGiSep = wantRelax && r_rtReStirDIGiSeparate.GetBool() && r_rtgi.GetBool() && r_rtReStirDISH.GetBool();
	if ( nrdInstance != NULL && nrdW == w && nrdH == h && nrdSigma == wantSigma && nrdRelax == wantRelax && nrdGiSep == wantGiSep ) {
		return true;
	}
	NrdDestroy( false );

	if ( !haveComputeDerivatives ) {
		common->Warning( "NRD: device lacks VK_KHR_compute_shader_derivatives (quads) - denoiser disabled" );
		return false;
	}

	if ( !NrdCreateInstance( wantSigma, wantRelax, wantGiSep ) ) {
		return false;
	}

	// the vendored SPIR-V was compiled with these register shifts + encodings and the C++
	// lib's defines must agree (libs/nrd/README-DUDE.md); if this trips, the nrd target's
	// compile definitions drifted from the prebuilt shaders
	const nrd::LibraryDesc &lib = *nrd::GetLibraryDesc();
	if ( lib.spirvBindingOffsets.samplerOffset != 0 || lib.spirvBindingOffsets.textureOffset != 20
			|| lib.spirvBindingOffsets.constantBufferOffset != 2 || lib.spirvBindingOffsets.storageTextureAndBufferOffset != 3
			|| lib.normalEncoding != nrd::NormalEncoding::R10_G10_B10_A2_UNORM ) {
		common->Warning( "NRD: library config mismatch vs vendored shaders (offsets %u/%u/%u/%u, normal enc %u)",
			lib.spirvBindingOffsets.samplerOffset, lib.spirvBindingOffsets.textureOffset,
			lib.spirvBindingOffsets.constantBufferOffset, lib.spirvBindingOffsets.storageTextureAndBufferOffset,
			(uint32_t)lib.normalEncoding );
		NrdDestroy( false );
		return false;
	}

	// NRD's SPIR-V splits its bindings across two register spaces = two descriptor sets:
	// resources (SRV/UAV) in one, the constant buffer + samplers in the other (1/0 as
	// built). Anything beyond two sets means the packaging changed — refuse.
	const nrd::InstanceDesc &inst = *nrd::GetInstanceDesc( *nrdInstance );
	const uint32_t cbSpace  = inst.constantBufferAndSamplersSpaceIndex;
	const uint32_t resSpace = inst.resourcesSpaceIndex;
	if ( cbSpace > 1 || resSpace > 1 || cbSpace == resSpace ) {
		common->Warning( "NRD: unexpected register spaces (cb %u / resources %u)", cbSpace, resSpace );
		NrdDestroy( false );
		return false;
	}

	if ( !NrdCreateSamplers( lib, inst ) ) {
		return false;
	}

	if ( !NrdCreatePipelines( lib, inst, cbSpace, resSpace ) ) {
		return false;
	}

	if ( !NrdCreateTexturePools( inst, w, h ) ) {
		return false;
	}

	if ( !NrdCreateConstantRing( inst ) ) {
		return false;
	}

	if ( !NrdCreateDescriptorPools( inst ) ) {
		return false;
	}

	nrdW = w;
	nrdH = h;
	nrdPoolsReady = false;		// fresh images: first record transitions them to GENERAL
	for ( int f = 0; f < FRAMES_IN_FLIGHT; f++ ) { nrdSlotGen[f] = -1; nrdSlotCursor[f] = 0; }	// fresh pools: force a reset on first record
	for ( int i = 0; i < 7; i++ ) { nrdPrimed[i] = false; }		// fresh (uninitialised) history for every denoiser
	memset( nrdUserViews, 0, sizeof( nrdUserViews ) );
	return true;
}

/*
====================
VulkanBackend::NrdDestroy

Tears down everything NrdCreate built (resize, vid_restart, shutdown). deviceIdle says the
caller already drained the GPU; otherwise wait here so no in-flight frame still uses the
pipelines/pool textures.
====================
*/
void VulkanBackend::NrdDestroy( bool deviceIdle ) {
	if ( nrdInstance == NULL && nrdPipes.empty() && nrdPermTex.empty() && nrdTransTex.empty() ) {
		return;
	}
	if ( !deviceIdle && device != VK_NULL_HANDLE ) {
		vkDeviceWaitIdle( device );
	}
	for ( size_t i = 0; i < nrdPipes.size(); i++ ) {
		if ( nrdPipes[i].pipeline )  { vkDestroyPipeline( device, nrdPipes[i].pipeline, NULL ); }
		if ( nrdPipes[i].layout )    { vkDestroyPipelineLayout( device, nrdPipes[i].layout, NULL ); }
		if ( nrdPipes[i].setLayout ) { vkDestroyDescriptorSetLayout( device, nrdPipes[i].setLayout, NULL ); }
	}
	nrdPipes.clear();
	if ( nrdCbSetLayout ) { vkDestroyDescriptorSetLayout( device, nrdCbSetLayout, NULL ); nrdCbSetLayout = VK_NULL_HANDLE; }
	auto destroyPool = [&]( std::vector<NrdTexture> &pool ) {
		for ( size_t i = 0; i < pool.size(); i++ ) {
			if ( pool[i].view )  { vkDestroyImageView( device, pool[i].view, NULL ); }
			if ( pool[i].image ) { vmaDestroyImage( vma, pool[i].image, pool[i].alloc ); }
		}
		pool.clear();
	};
	destroyPool( nrdPermTex );
	destroyPool( nrdTransTex );
	for ( uint32_t i = 0; i < nrdSamplerCount; i++ ) {
		if ( nrdSamplers[i] ) { vkDestroySampler( device, nrdSamplers[i], NULL ); nrdSamplers[i] = VK_NULL_HANDLE; }
	}
	nrdSamplerCount = 0;
	for ( int f = 0; f < FRAMES_IN_FLIGHT; f++ ) {
		if ( nrdDescPools[f] ) { vkDestroyDescriptorPool( device, nrdDescPools[f], NULL ); nrdDescPools[f] = VK_NULL_HANDLE; }
	}
	if ( nrdCb )       { vmaDestroyBuffer( vma, nrdCb, nrdCbAlloc ); nrdCb = VK_NULL_HANDLE; nrdCbAlloc = VK_NULL_HANDLE; }
	if ( nrdMvScratchView ) { vkDestroyImageView( device, nrdMvScratchView, NULL ); nrdMvScratchView = VK_NULL_HANDLE; }
	if ( nrdMvScratch )     { vmaDestroyImage( vma, nrdMvScratch, nrdMvScratchAlloc ); nrdMvScratch = VK_NULL_HANDLE; nrdMvScratchAlloc = NULL; }
	nrdMvScratchW = nrdMvScratchH = 0;
	nrdCbMapped = NULL;
	nrdCbStride = nrdCbSets = 0;
	if ( nrdInstance ) {
		nrd::DestroyInstance( *nrdInstance );
		nrdInstance = NULL;
	}
	nrdW = nrdH = 0;
	nrdPoolsReady = false;
	for ( int f = 0; f < FRAMES_IN_FLIGHT; f++ ) { nrdSlotGen[f] = -1; nrdSlotCursor[f] = 0; }
	for ( int i = 0; i < 7; i++ ) { nrdPrimed[i] = false; }		// every denoiser (the ReLAX ids 4-6 included)
	memset( nrdUserViews, 0, sizeof( nrdUserViews ) );
}

/*
====================
VulkanBackend::NrdRecordDispatches

Records one frame of denoiser work into the given command buffer: queries NRD for the
ordered dispatch list of the requested denoisers and, per dispatch, copies its constants
into the CB ring, allocates + writes the two descriptor sets (resources / CB+samplers),
binds the pipeline and vkCmdDispatches, with a compute->compute memory barrier after each
so the next dispatch sees the writes. Pool textures live in GENERAL layout for their whole
life (transitioned here on first use after a (re)create); user IN_ / OUT_ images must
already be in GENERAL and registered in nrdUserViews. Resets the descriptor pool at entry,
so at most one recorded frame may be in flight — fine for the self-test and for the
in-frame single-consumer use planned for H3/H4 (revisit with a per-frame pool ring if a
denoiser ever records twice per frame).
====================
*/
bool VulkanBackend::NrdRecordDispatches( VkCommandBuffer cb, const nrd::Identifier *ids, uint32_t idCount ) {
	if ( nrdInstance == NULL ) {
		return false;
	}
	const nrd::InstanceDesc &inst = *nrd::GetInstanceDesc( *nrdInstance );
	const nrd::LibraryDesc &lib = *nrd::GetLibraryDesc();
	const uint32_t cbSpace  = inst.constantBufferAndSamplersSpaceIndex;
	const uint32_t resSpace = inst.resourcesSpaceIndex;

	const nrd::DispatchDesc *dispatches = NULL;
	uint32_t dispatchCount = 0;
	if ( nrd::GetComputeDispatches( *nrdInstance, ids, idCount, dispatches, dispatchCount ) != nrd::Result::SUCCESS ) {
		common->Warning( "NRD: GetComputeDispatches failed" );
		return false;
	}
	if ( dispatchCount == 0 ) {
		return true;
	}

	// first record after a (re)create: move every pool image to GENERAL for good
	if ( !nrdPoolsReady ) {
		std::vector<VkImageMemoryBarrier> barriers;
		auto add = [&]( std::vector<NrdTexture> &pool ) {
			for ( size_t i = 0; i < pool.size(); i++ ) {
				VkImageMemoryBarrier b = {};
				b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
				b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
				b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
				b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
				b.image = pool[i].image;
				b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
				b.subresourceRange.levelCount = 1;
				b.subresourceRange.layerCount = 1;
				b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
				barriers.push_back( b );
			}
		};
		add( nrdPermTex );
		add( nrdTransTex );
		if ( !barriers.empty() ) {
			vkCmdPipelineBarrier( cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
				0, 0, NULL, 0, NULL, (uint32_t)barriers.size(), barriers.data() );
		}
		nrdPoolsReady = true;
	}

	// Reset this slot's pool + CB ring ONCE per frame, not per call: the slot's fence was waited in
	// BeginFrame, so the previous frame's sets/constants are free, but a SECOND call this frame (a
	// portal-sky view + the main view) must keep the first call's sets and constants intact and append
	// after them. Keyed on streamGen (bumped once per BeginFrame); the self-test forces a reset each
	// iteration by zeroing nrdSlotGen before the call (it submit-and-waits between iterations).
	VkDescriptorPool descPool = nrdDescPools[frameIndex];
	const uint32_t cbBase = (uint32_t)frameIndex * nrdCbSets * nrdCbStride;
	if ( nrdSlotGen[frameIndex] != streamGen ) {
		vkResetDescriptorPool( device, descPool, 0 );
		nrdSlotCursor[frameIndex] = 0;
		nrdSlotGen[frameIndex] = streamGen;
	}
	if ( nrdSlotCursor[frameIndex] + dispatchCount > nrdCbSets ) {
		common->Warning( "NRD: %u dispatches would overflow this slot's %u-set ring (cursor %u) - denoise skipped",
			dispatchCount, nrdCbSets, nrdSlotCursor[frameIndex] );
		return false;
	}

	uint32_t cbCursor = nrdSlotCursor[frameIndex];
	for ( uint32_t d = 0; d < dispatchCount; d++ ) {
		const nrd::DispatchDesc &dd = dispatches[d];
		const NrdPipe &pipe = nrdPipes[dd.pipelineIndex];

		// constants into this dispatch's ring slice
		uint32_t cbOffset = 0;
		if ( dd.constantBufferDataSize > 0 && nrdCbMapped != NULL ) {
			cbOffset = cbBase + cbCursor * nrdCbStride;
			memcpy( (byte *)nrdCbMapped + cbOffset, dd.constantBufferData, dd.constantBufferDataSize );
			cbCursor++;
		}

		// the two sets for this dispatch
		VkDescriptorSetLayout layouts[2];
		layouts[0] = pipe.setLayout;
		layouts[1] = nrdCbSetLayout;
		VkDescriptorSet sets[2] = { VK_NULL_HANDLE, VK_NULL_HANDLE };
		VkDescriptorSetAllocateInfo ai = {};
		ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
		ai.descriptorPool = descPool;
		ai.descriptorSetCount = 2;
		ai.pSetLayouts = layouts;
		if ( !vkCheck( vkAllocateDescriptorSets( device, &ai, sets ), "vkAllocateDescriptorSets(NRD)" ) ) {
			return false;
		}

		// resources, in range order (textures then storage as declared); each range's
		// bindings restart at its own register offset. Reuse member scratch (clear keeps capacity) so
		// each dispatch doesn't malloc/free two vectors; reserve still covers this dispatch, so the
		// &imageInfos.back() pointers taken below stay valid (no reallocation before the write).
		std::vector<VkWriteDescriptorSet> &writes = nrdWriteScratch;
		std::vector<VkDescriptorImageInfo> &imageInfos = nrdImageInfoScratch;
		writes.clear();
		imageInfos.clear();
		imageInfos.reserve( dd.resourcesNum );
		writes.reserve( dd.resourcesNum + 1 );
		uint32_t texIdx = 0, storIdx = 0;
		for ( uint32_t r = 0; r < dd.resourcesNum; r++ ) {
			const nrd::ResourceDesc &res = dd.resources[r];
			VkImageView view = VK_NULL_HANDLE;
			if ( res.type == nrd::ResourceType::PERMANENT_POOL ) {
				view = nrdPermTex[res.indexInPool].view;
			} else if ( res.type == nrd::ResourceType::TRANSIENT_POOL ) {
				view = nrdTransTex[res.indexInPool].view;
			} else {
				view = nrdUserViews[(uint32_t)res.type];
			}
			if ( view == VK_NULL_HANDLE ) {
				common->Warning( "NRD: no image registered for resource type %u (dispatch '%s')",
					(uint32_t)res.type, dd.name ? dd.name : "?" );
				return false;
			}
			const bool storage = res.descriptorType == nrd::DescriptorType::STORAGE_TEXTURE;
			VkDescriptorImageInfo ii = {};
			ii.imageView = view;
			ii.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
			imageInfos.push_back( ii );
			VkWriteDescriptorSet wr = {};
			wr.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
			wr.dstSet = sets[0];
			wr.dstBinding = ( storage ? lib.spirvBindingOffsets.storageTextureAndBufferOffset + storIdx++
			                          : lib.spirvBindingOffsets.textureOffset + texIdx++ )
				+ inst.resourcesBaseRegisterIndex;
			wr.descriptorCount = 1;
			wr.descriptorType = storage ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
			wr.pImageInfo = &imageInfos.back();
			writes.push_back( wr );
		}
		VkDescriptorBufferInfo bi = {};
		if ( pipe.hasConstantData && nrdCb != VK_NULL_HANDLE ) {
			bi.buffer = nrdCb;
			bi.offset = cbOffset;
			bi.range = nrdCbStride;
			VkWriteDescriptorSet wr = {};
			wr.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
			wr.dstSet = sets[1];
			wr.dstBinding = lib.spirvBindingOffsets.constantBufferOffset + inst.constantBufferRegisterIndex;
			wr.descriptorCount = 1;
			wr.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
			wr.pBufferInfo = &bi;
			writes.push_back( wr );
		}
		vkUpdateDescriptorSets( device, (uint32_t)writes.size(), writes.data(), 0, NULL );

		VkDescriptorSet bound[2];
		bound[resSpace] = sets[0];
		bound[cbSpace]  = sets[1];
		// r_vkGpuTime 4: one scope per NRD dispatch (its pass name, a static literal of the NRD library), nested in the
		// caller's denoise scope - which of the denoiser's ~10 passes a spike or a cost lives in
		const bool scopeEach = gpuScopesActive && r_vkGpuTime.GetInteger() >= 4 && dd.name != NULL;
		if ( scopeEach ) {
			GpuScopeBegin( dd.name );
		}
		vkCmdBindPipeline( cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe.pipeline );
		vkCmdBindDescriptorSets( cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe.layout, 0, 2, bound, 0, NULL );
		vkCmdDispatch( cb, dd.gridWidth, dd.gridHeight, 1 );

		// the next dispatch reads what this one wrote (simple + correct; batch later if
		// the denoiser ever shows up in r_vkGpuTime)
		VkMemoryBarrier mb = {};
		mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
		mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
		mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
		vkCmdPipelineBarrier( cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
			0, 1, &mb, 0, NULL, 0, NULL );
		if ( scopeEach ) {
			GpuScopeEnd();
		}
	}
	nrdSlotCursor[frameIndex] = cbCursor;		// a later call this frame appends after these dispatches
	return true;
}

/*
====================
VulkanBackend::RtaoEnsureOutput / RtaoDestroyOutput / RtaoDenoise

H4c (docs/rtx-rtao.md): run the NRD REBLUR_DIFFUSE_OCCLUSION instance over the caller's
guide inputs + noisy rays, on the FRAME command buffer, between render passes. The output
is a backend-owned R16F storage image (NRD writes UAVs) that lives in GENERAL layout for
its whole life and is sampled by the resolve/debug passes via its ImageRec handle. Input
render targets rest in SHADER_READ_ONLY between passes; they are transitioned to GENERAL
around the denoiser (NRD's descriptors are written with GENERAL) and back after, so every
other consumer keeps its layout assumptions.
====================
*/
// RTGI only: a storage RG16F scratch that NRD's REBLUR_DIFFUSE uses as IN_MV (it reads the
// motion vectors AND overwrites them in the temporal-stabilization pass). Copied from the
// game's read-only velocity buffer each denoise, so NRD never touches the velocity FSR2 reads.
bool VulkanBackend::NrdEnsureMvScratch( int w, int h ) {
	if ( nrdMvScratch != VK_NULL_HANDLE && nrdMvScratchW == w && nrdMvScratchH == h ) {
		return true;
	}
	if ( nrdMvScratchView )  { vkDestroyImageView( device, nrdMvScratchView, NULL ); nrdMvScratchView = VK_NULL_HANDLE; }
	if ( nrdMvScratch )      { vmaDestroyImage( vma, nrdMvScratch, nrdMvScratchAlloc ); nrdMvScratch = VK_NULL_HANDLE; nrdMvScratchAlloc = NULL; }

	VkImageCreateInfo ici = {};
	ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
	ici.imageType = VK_IMAGE_TYPE_2D;
	ici.format = VK_FORMAT_R16G16_SFLOAT;		// matches the RG16F velocity attachment (copy source)
	ici.extent = { (uint32_t)w, (uint32_t)h, 1 };
	ici.mipLevels = 1;
	ici.arrayLayers = 1;
	ici.samples = VK_SAMPLE_COUNT_1_BIT;
	ici.tiling = VK_IMAGE_TILING_OPTIMAL;
	ici.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
	ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	VmaAllocationCreateInfo aci = {};
	aci.usage = VMA_MEMORY_USAGE_AUTO;
	if ( !vkCheck( vmaCreateImage( vma, &ici, &aci, &nrdMvScratch, &nrdMvScratchAlloc, NULL ), "vmaCreateImage(NRD mv scratch)" ) ) {
		nrdMvScratch = VK_NULL_HANDLE; nrdMvScratchAlloc = NULL;
		return false;
	}
	VkImageViewCreateInfo vwi = {};
	vwi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
	vwi.image = nrdMvScratch;
	vwi.viewType = VK_IMAGE_VIEW_TYPE_2D;
	vwi.format = VK_FORMAT_R16G16_SFLOAT;
	vwi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	vwi.subresourceRange.levelCount = 1;
	vwi.subresourceRange.layerCount = 1;
	if ( !vkCheck( vkCreateImageView( device, &vwi, NULL, &nrdMvScratchView ), "vkCreateImageView(NRD mv scratch)" ) ) {
		vmaDestroyImage( vma, nrdMvScratch, nrdMvScratchAlloc );
		nrdMvScratch = VK_NULL_HANDLE; nrdMvScratchAlloc = NULL;
		return false;
	}
	nrdMvScratchW = w;
	nrdMvScratchH = h;
	return true;
}

/*
====================
VulkanBackend::StorageImageCreate / StorageImageDrain / StorageImageDestroy

DUDE: the lifecycle shared by the backend-owned STORAGE images a denoiser writes and the passes sample (the
RTAO and RTGI outputs, NRD's validation overlay): a 2D single-mip STORAGE|SAMPLED image, its view and a slot
in the merge sample table, registered with the standard SHADER_READ_ONLY resting layout - the fullscreen-draw
descriptor path hardcodes it, so a denoiser transitions GENERAL only around its own storage writes and parks
the image back afterwards. Create leaves the half-made image to the caller's Destroy on a view failure.
Destroying while a frame records: the image may still be bound to this slot's command buffer (a resize /
scale change mid-view; the resolve, debug and history-confidence passes sampled it earlier this frame) and
vkDeviceWaitIdle does NOT drain a still-recording command buffer, so destroying it now would invalidate the
buffer (the "VkImage was destroyed" validation cascade). It goes to the slot's retire list instead, freed
after its fence in BeginFrame - the contract DestroyImage/RetireImage use for mid-frame image destruction.
Between frames (shutdown/vid_restart) Drain waits for the device once and Destroy frees immediately. The
sample slot is released; the caller invalidates the cached texture sets once after all its images are gone.
====================
*/
bool VulkanBackend::StorageImageCreate( storageImage_t &si, VkFormat format, int w, int h, const char *tag ) {
	VkImageCreateInfo ici = {};
	ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
	ici.imageType = VK_IMAGE_TYPE_2D;
	ici.format = format;
	ici.extent = { (uint32_t)w, (uint32_t)h, 1 };
	ici.mipLevels = 1;
	ici.arrayLayers = 1;
	ici.samples = VK_SAMPLE_COUNT_1_BIT;
	ici.tiling = VK_IMAGE_TILING_OPTIMAL;
	ici.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;	// TRANSFER_DST: the creation clear
	ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	VmaAllocationCreateInfo aci = {};
	aci.usage = VMA_MEMORY_USAGE_AUTO;
	if ( !vkCheck( vmaCreateImage( vma, &ici, &aci, &si.image, &si.alloc, NULL ), va( "vmaCreateImage(%s)", tag ) ) ) {
		si.image = VK_NULL_HANDLE;
		return false;
	}
	InitColorImage( &si.image, 1, 1, tag );		// zeroed, resting in SHADER_READ_ONLY (its sample slot's layout)
	VkImageViewCreateInfo vwi = {};
	vwi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
	vwi.image = si.image;
	vwi.viewType = VK_IMAGE_VIEW_TYPE_2D;
	vwi.format = format;
	vwi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	vwi.subresourceRange.levelCount = 1;
	vwi.subresourceRange.layerCount = 1;
	if ( !vkCheck( vkCreateImageView( device, &vwi, NULL, &si.view ), va( "vkCreateImageView(%s)", tag ) ) ) {
		return false;		// the caller's Destroy frees the image
	}
	si.sample = RegisterMergeSampleImage( si.image, si.view, w, h );
	return true;
}

void VulkanBackend::StorageImageDrain() {
	if ( !( frameOpen && !skipFrame ) && device != VK_NULL_HANDLE ) {
		vkDeviceWaitIdle( device );
	}
}

void VulkanBackend::StorageImageDestroy( storageImage_t &si ) {
	if ( frameOpen && !skipFrame ) {
		if ( si.image != VK_NULL_HANDLE || si.view != VK_NULL_HANDLE ) {
			retiredImages[frameIndex].push_back( { si.image, si.alloc, si.view } );	// freed after this slot's fence
		}
	} else {
		if ( si.view )  { vkDestroyImageView( device, si.view, NULL ); }
		if ( si.image ) { vmaDestroyImage( vma, si.image, si.alloc ); }
	}
	si.view = VK_NULL_HANDLE;
	si.image = VK_NULL_HANDLE;
	si.alloc = NULL;
	if ( si.sample >= 1 && si.sample <= (ImageHandle)imageTable.size() ) {
		imageTable[si.sample - 1].live = false;
	}
	si.sample = 0;
}

bool VulkanBackend::RtaoEnsureOutput( int w, int h ) {
	if ( rtaoOut.image != VK_NULL_HANDLE && rtaoOutW == w && rtaoOutH == h ) {
		return true;
	}
	RtaoDestroyOutput();
	if ( !StorageImageCreate( rtaoOut, VK_FORMAT_R16_SFLOAT, w, h, "RTAO out" ) ) {
		RtaoDestroyOutput();
		return false;
	}
	rtaoOutW = w;
	rtaoOutH = h;
	rtaoOutReady = false;
	return true;
}

void VulkanBackend::RtaoDestroyOutput() {
	if ( rtaoOut.image == VK_NULL_HANDLE && rtaoOut.view == VK_NULL_HANDLE ) {
		return;
	}
	StorageImageDrain();
	StorageImageDestroy( rtaoOut );
	InvalidateTextureSets();	// cached descriptor sets referencing the freed handle are stale
	rtaoOutW = rtaoOutH = 0;
	rtaoOutReady = false;
}

// H6b RT GI (docs/rtx-rtgi.md): the denoised GI radiance output - mirrors RtaoEnsureOutput but RGBA16F
// (radiance .rgb + occlusion .w), the format REBLUR_DIFFUSE's OUT_DIFF_RADIANCE_HITDIST writes.
bool VulkanBackend::RtgiEnsureOutput( int w, int h ) {
	if ( rtgiOut.image != VK_NULL_HANDLE && rtgiOutW == w && rtgiOutH == h ) {
		return true;
	}
	RtgiDestroyOutput();
	// SH mode's second output (OUT_DIFF_SH1): same description, same lifecycle; always created so a
	// GI / DI(SH) swap never resizes mid-view
	if ( !StorageImageCreate( rtgiOut, VK_FORMAT_R16G16B16A16_SFLOAT, w, h, "RTGI out" )
	     || !StorageImageCreate( rtgiOutSh1, VK_FORMAT_R16G16B16A16_SFLOAT, w, h, "RTGI out SH1" ) ) {
		RtgiDestroyOutput();
		return false;
	}
	rtgiOutW = w;
	rtgiOutH = h;
	rtgiOutReady = false;
	return true;
}

// r_rtReStirDIGiSeparate: the separate bounce's denoised SH0 / SH1 pair (OUT_DIFF_SH0 / SH1 of NRD_ID_RELAX_GI_SH), the rtgiOut
// description; created only when a channel-1 denoise asks, so the off path allocates nothing
bool VulkanBackend::RtgiEnsureBounceOutput( int w, int h ) {
	if ( rtgiBncOut.image != VK_NULL_HANDLE && rtgiBncOutW == w && rtgiBncOutH == h ) {
		return true;
	}
	RtgiDestroyBounceOutput();
	if ( !StorageImageCreate( rtgiBncOut, VK_FORMAT_R16G16B16A16_SFLOAT, w, h, "DI bounce out" )
	     || !StorageImageCreate( rtgiBncOutSh1, VK_FORMAT_R16G16B16A16_SFLOAT, w, h, "DI bounce out SH1" ) ) {
		RtgiDestroyBounceOutput();
		return false;
	}
	rtgiBncOutW = w;
	rtgiBncOutH = h;
	rtgiBncOutReady = false;
	return true;
}

void VulkanBackend::RtgiDestroyBounceOutput() {
	if ( rtgiBncOut.image == VK_NULL_HANDLE && rtgiBncOut.view == VK_NULL_HANDLE
	     && rtgiBncOutSh1.image == VK_NULL_HANDLE && rtgiBncOutSh1.view == VK_NULL_HANDLE ) {
		return;
	}
	StorageImageDrain();
	StorageImageDestroy( rtgiBncOut );
	StorageImageDestroy( rtgiBncOutSh1 );
	InvalidateTextureSets();
	rtgiBncOutW = rtgiBncOutH = 0;
	rtgiBncOutReady = false;
}

void VulkanBackend::RtgiDestroyOutput() {
	if ( rtgiOut.image == VK_NULL_HANDLE && rtgiOut.view == VK_NULL_HANDLE ) {
		return;
	}
	StorageImageDrain();
	StorageImageDestroy( rtgiOut );
	StorageImageDestroy( rtgiOutSh1 );
	InvalidateTextureSets();
	rtgiOutW = rtgiOutH = 0;
	rtgiOutReady = false;
}

/*
====================
VulkanBackend::NrdEnsureValidation / NrdDestroyValidation

R0 (docs/rtx-restir-di.md Plan R0): the RGBA8 image NRD's validation pass renders into (OUT_VALIDATION,
"RGBA8 or higher") when CommonSettings::enableValidation is set. Created on demand at the asking denoise's
resolution and re-created on a size change; sampled by the debug overlay through the merge image table.
Same mid-frame destroy contract as the RTGI output (retire list while a frame records).
====================
*/
bool VulkanBackend::NrdEnsureValidation( int w, int h ) {
	if ( nrdValid.image != VK_NULL_HANDLE && nrdValidW == w && nrdValidH == h ) {
		return true;
	}
	NrdDestroyValidation();
	if ( !StorageImageCreate( nrdValid, VK_FORMAT_R8G8B8A8_UNORM, w, h, "NRD validation" ) ) {
		NrdDestroyValidation();
		return false;
	}
	nrdValidW = w;
	nrdValidH = h;
	nrdValidReady = false;
	return true;
}

void VulkanBackend::NrdDestroyValidation() {
	if ( nrdValid.image == VK_NULL_HANDLE && nrdValid.view == VK_NULL_HANDLE ) {
		return;
	}
	StorageImageDrain();
	StorageImageDestroy( nrdValid );
	InvalidateTextureSets();
	nrdValidW = nrdValidH = 0;
	nrdValidReady = false;
}

// RtaoDenoise bring-up observability: every failure branch says WHY once (the caller's debug overlay silently falls back to
// the raw rays, which masks a dead denoiser). File scope so the stage helpers share the once-only state.
static int s_rtaoDenoiseWarned = 0;
#define RTAO_FAIL( bit, msg ) { if ( !( s_rtaoDenoiseWarned & ( 1 << bit ) ) ) { s_rtaoDenoiseWarned |= 1 << bit; common->Warning( "RTAO denoise: %s", msg ); } return false; }

// the NRD common (frame) settings; decides c.validation
bool VulkanBackend::RtaoDenoiseCommonSettings( const rhi::RtaoDenoiseArgs &a, rtaoDenoiseCtx_t &c ) {
	const bool haveConf = c.haveConf;
	const bool haveMix = c.haveMix;
	const nrd::Identifier denId = c.denId;
	// frame settings
	nrd::CommonSettings cs = {};
	memcpy( cs.viewToClipMatrix,      a.viewToClip,      sizeof( cs.viewToClipMatrix ) );
	memcpy( cs.viewToClipMatrixPrev,  a.viewToClipPrev,  sizeof( cs.viewToClipMatrixPrev ) );
	memcpy( cs.worldToViewMatrix,     a.worldToView,     sizeof( cs.worldToViewMatrix ) );
	memcpy( cs.worldToViewMatrixPrev, a.worldToViewPrev, sizeof( cs.worldToViewMatrixPrev ) );
	cs.motionVectorScale[0] = a.mvScaleX;
	cs.motionVectorScale[1] = a.mvScaleY;
	cs.motionVectorScale[2] = 0.0f;					// 2D screen-space motion
	cs.cameraJitter[0] = a.jitterX;
	cs.cameraJitter[1] = a.jitterY;
	cs.cameraJitterPrev[0] = a.jitterPrevX;
	cs.cameraJitterPrev[1] = a.jitterPrevY;
	cs.resourceSize[0] = cs.resourceSizePrev[0] = cs.rectSize[0] = cs.rectSizePrev[0] = (uint16_t)a.w;
	cs.resourceSize[1] = cs.resourceSizePrev[1] = cs.rectSize[1] = cs.rectSizePrev[1] = (uint16_t)a.h;
	cs.denoisingRange = a.denoisingRange;
	cs.frameIndex = a.frameIndex;
	// force a history clear on an explicit reset OR the first run of this denoiser since (re)create --
	// its pool history is uninitialised until then (2.6)
	cs.accumulationMode = ( a.reset || !nrdPrimed[denId] ) ? nrd::AccumulationMode::CLEAR_AND_RESTART : nrd::AccumulationMode::CONTINUE;
	cs.isMotionVectorInWorldSpace = false;
	if ( a.disocclusionThreshold > 0.0f ) { cs.disocclusionThreshold = a.disocclusionThreshold; }	// R0 diagnostic knob
	cs.isHistoryConfidenceAvailable = haveConf;			// H6f: feed IN_DIFF_CONFIDENCE (GI edge-ghosting antilag)
	cs.isDisocclusionThresholdMixAvailable = haveMix;	// R1: forced history resets where the gradient saw a big exact change
	if ( haveMix ) {
		// NRD validates the alternate as > 0 (InstanceImpl.cpp: a 0 here asserted - SIGABRT shortly after a load in a debug
		// build - and a release build rejects the settings). 1e-20 passes and still fails every tap: at mix 1 the shader's
		// lerp( threshold, 1e-20, 1 ) rounds to ~0 in fp32, saturate( ~0 * slope ) * frustumSize - NRD_EPS (1e-6) < 0, so no
		// reprojection tap passes -> the pixel is disoccluded. Where the mix is 0 the regular threshold applies unchanged.
		cs.disocclusionThresholdAlternate = 1e-20f;
	}
	// R0: NRD's own validation overlay (OUT_VALIDATION) on request - the debug view that shows accumulated frames /
	// history resets / antilag per pixel, so a lag problem is SEEN instead of inferred from the lit result
	c.validation = a.validation && NrdEnsureValidation( a.w, a.h );
	cs.enableValidation = c.validation;
	if ( nrd::SetCommonSettings( *nrdInstance, cs ) != nrd::Result::SUCCESS ) {
		RTAO_FAIL( 4, "nrd::SetCommonSettings rejected the frame settings" );
	}
	return true;
}

// the ReLAX settings (ReSTIR DI)
bool VulkanBackend::RtaoDenoiseRelaxSettings( const rhi::RtaoDenoiseArgs &a, const rtaoDenoiseCtx_t &c ) {
	const bool haveConf = c.haveConf;
	const nrd::Identifier denId = c.denId;
	// R2 (docs/rtx-restir-di.md Plan R2): RELAX_DIFFUSE(_SH). Starting point = RTX Remix's direct-light preset + the RTXDI
	// sample's edge stopping; the caller's cvars carry the values. Linear radiance + RAW hit distance in (the gather
	// switches its encoding), output linear (SH0 YCoCg in SH mode - RELAX_BackEnd_UnpackSh). History length comes back in .w.
	nrd::RelaxSettings xs = {};
	if ( a.maxAccumFrames > 0 ) { xs.diffuseMaxAccumulatedFrameNum = (uint32_t)Min( a.maxAccumFrames, 63 ); }
	if ( a.fastFrames > 0 )     { xs.diffuseMaxFastAccumulatedFrameNum = (uint32_t)a.fastFrames; }
	if ( xs.diffuseMaxFastAccumulatedFrameNum >= xs.diffuseMaxAccumulatedFrameNum && xs.diffuseMaxAccumulatedFrameNum > 1 ) {
		xs.diffuseMaxFastAccumulatedFrameNum = xs.diffuseMaxAccumulatedFrameNum - 1;
	}
	if ( a.fastClampSigma > 0.0f ) { xs.fastHistoryClampingSigmaScale = a.fastClampSigma; }
	if ( a.historyFixFrameNum > 0 ) {
		uint32_t hf = (uint32_t)Min( a.historyFixFrameNum, 3 );		// RELAX: [0; 3] and < fast history
		const uint32_t fastCap = ( xs.diffuseMaxFastAccumulatedFrameNum > 0 ) ? xs.diffuseMaxFastAccumulatedFrameNum - 1 : 0;
		if ( hf > fastCap ) { hf = fastCap; }
		xs.historyFixFrameNum = hf;
	}
	xs.diffusePrepassBlurRadius = Max( a.relaxPrepass, 0.0f );
	if ( a.relaxPhiLuminance > 0.0f ) { xs.diffusePhiLuminance = a.relaxPhiLuminance; }
	if ( a.relaxAtrous >= 2 )        { xs.atrousIterationNum = (uint32_t)Min( a.relaxAtrous, 8 ); }
	if ( a.relaxVarianceHistory >= 0 ) { xs.spatialVarianceEstimationHistoryThreshold = (uint32_t)a.relaxVarianceHistory; }
	if ( haveConf && a.relaxConfRelax > 0.0f ) {
		xs.confidenceDrivenRelaxationMultiplier          = a.relaxConfRelax;	// Remix direct: 0.7 / 1.4 / 0.6
		xs.confidenceDrivenLuminanceEdgeStoppingRelaxation = 1.4f;
		xs.confidenceDrivenNormalEdgeStoppingRelaxation    = 0.6f;
	}
	xs.enableAntiFirefly = a.relaxAntiFirefly;
	if ( a.edgeStopScale > 0.0f ) { xs.lobeAngleFraction *= a.edgeStopScale; }
	if ( a.antilagOff ) {
		xs.antilagSettings.accelerationAmount = 0.0f;			// no history acceleration, no reset: inert
		xs.antilagSettings.resetAmount = 0.0f;
	}
	if ( a.checkerboard > 0 ) {
		xs.checkerboardMode = ( a.checkerboard == 1 ) ? nrd::CheckerboardMode::BLACK : nrd::CheckerboardMode::WHITE;
	}
	if ( nrd::SetDenoiserSettings( *nrdInstance, denId, &xs ) != nrd::Result::SUCCESS ) {
		RTAO_FAIL( 5, "nrd::SetDenoiserSettings rejected the ReLAX settings" );
	}
	return true;
}

// the ReBLUR settings (RTAO occlusion / RTGI diffuse)
bool VulkanBackend::RtaoDenoiseReblurSettings( const rhi::RtaoDenoiseArgs &a, const rtaoDenoiseCtx_t &c ) {
	const nrd::Identifier denId = c.denId;
	nrd::ReblurSettings rs = {};
	rs.hitDistanceParameters.A = a.hitDistA;		// MUST mirror rtao_ray.frag's normalization
	rs.hitDistanceParameters.B = a.hitDistB;
	rs.enableAntiFirefly = true;
	// History length (r_rtaoHistory / r_rtgiHistory / r_rtReStirDIHistory, or their *Ms companions converted by the
	// caller): cap ReBLUR's accumulation window. The ONE lever that trades noise ("frying pixels" at short history)
	// against how long a switched-off light / a stale bounce / a moved occluder lingers (~this many frames).
	// 0 = NRD's own default is kept.
	if ( a.maxAccumFrames > 0 ) {
		uint32_t hist = (uint32_t)a.maxAccumFrames;
		if ( hist > 63 ) { hist = 63; }
		rs.maxAccumulatedFrameNum = hist;
	}
	// R0 (docs/rtx-restir-di.md Plan R0 / rtx-nrd.md N0): the lag knobs, generic for RTAO / RTGI / DI. Each caller's
	// cvar defaults to today's effective value (fast 6, clamp 2.0, stabilized = history, antilag on), so at defaults
	// this block is byte-identical to the pre-R0 behaviour; the knobs exist for the measured A/Bs the plan lists.
	// Aggressive antilag / fast-history clamping was once tried on RTGI's 1-spp half-res signal and made it DIM /
	// flicker while strafing - that is why these are knobs with today's values, not new defaults.
	if ( a.fastFrames > 0 ) { rs.maxFastAccumulatedFrameNum = (uint32_t)a.fastFrames; }
	if ( rs.maxFastAccumulatedFrameNum > rs.maxAccumulatedFrameNum ) { rs.maxFastAccumulatedFrameNum = rs.maxAccumulatedFrameNum; }	// fast history must be <= main
	if ( a.fastClampSigma > 0.0f ) { rs.fastHistoryClampingSigmaScale = a.fastClampSigma; }
	if ( a.stabilizedFrames > 0 )      { rs.maxStabilizedFrameNum = (uint32_t)a.stabilizedFrames; }	// NRD clamps to main itself
	else if ( a.stabilizedFrames < 0 ) { rs.maxStabilizedFrameNum = 0; }								// stabilization pass off
	if ( a.antilagOff ) {
		// "smaller values increase sensitivity": huge sigma scale + sensitivity = the luminance delta is swamped by the
		// local variance and never fires. NRD: "Initial integration should be done with disabled antilag".
		rs.antilagSettings.luminanceSigmaScale  = 1000.0f;
		rs.antilagSettings.luminanceSensitivity = 1000.0f;
	}
	if ( a.giMode && a.returnHistoryLength ) {
		rs.returnHistoryLengthInsteadOfOcclusion = true;	// .w = accumulated frames (RTGI / DI never read the AO there)
	}
	// Spatial-cleanup overrides (ReSTIR DI sets them to fight the 1-spp noise NRD leaves on fine detail + moving
	// silhouettes; RTGI / RTAO pass 0 = NRD default). Generic since R0 so any consumer may tune them.
	if ( a.prepassBlurRadius > 0.0f ) { rs.diffusePrepassBlurRadius = a.prepassBlurRadius; }
	if ( a.maxBlurRadius     > 0.0f ) { rs.maxBlurRadius = a.maxBlurRadius; }
	if ( a.historyFixFrameNum > 0 ) {
		uint32_t hf = (uint32_t)a.historyFixFrameNum;
		const uint32_t fastCap = ( rs.maxFastAccumulatedFrameNum > 0 ) ? rs.maxFastAccumulatedFrameNum - 1 : 0;
		if ( hf > fastCap ) { hf = fastCap; }		// NRD: historyFixFrameNum must be < maxFastAccumulatedFrameNum
		rs.historyFixFrameNum = hf;
	}
	if ( a.edgeStopScale > 0.0f ) {					// relax normal/plane rejection so detail edges blur more (grate-noise lever)
		rs.lobeAngleFraction *= a.edgeStopScale;
		rs.planeDistanceSensitivity *= a.edgeStopScale;
	}
	if ( a.giMode && a.checkerboard > 0 ) {
		// H6g: NRD reconstructs the full-res diffuse from the horizontal checkerboard packed in rayRT's left
		// half. Mode = orientation of even frames; the caller alternates BLACK/WHITE by frame parity.
		rs.checkerboardMode = ( a.checkerboard == 1 ) ? nrd::CheckerboardMode::BLACK : nrd::CheckerboardMode::WHITE;
	}
	if ( nrd::SetDenoiserSettings( *nrdInstance, denId, &rs ) != nrd::Result::SUCCESS ) {
		RTAO_FAIL( 5, "nrd::SetDenoiserSettings rejected the ReBLUR settings" );
	}
	return true;
}

// the user (non-pool) resource views NrdRecordDispatches binds
void VulkanBackend::RtaoDenoiseBindViews( const rhi::RtaoDenoiseArgs &a, const rtaoDenoiseCtx_t &c ) {
	RenderTarget *ray = c.ray;
	RenderTarget *vz = c.vz;
	RenderTarget *norm = c.norm;
	ImageRec &vel = *c.vel;
	ImageRec *conf = c.conf;
	ImageRec *mix = c.mix;
	const int vzAtt = c.vzAtt;
	const int nmAtt = c.nmAtt;
	const bool haveConf = c.haveConf;
	const bool haveMix = c.haveMix;
	const bool shMode = c.shMode;
	const bool validation = c.validation;
	const bool mvScratch = c.mvScratch;
	VkImageView outView = c.outView;
	auto targetView = []( RenderTarget *t, int att ) {
		return t->colorSampleView[att] != VK_NULL_HANDLE ? t->colorSampleView[att] : t->colorView[att];
	};
	nrdUserViews[(uint32_t)nrd::ResourceType::IN_MV]               = mvScratch ? nrdMvScratchView : vel.view;
	nrdUserViews[(uint32_t)nrd::ResourceType::IN_NORMAL_ROUGHNESS] = targetView( norm, nmAtt );
	nrdUserViews[(uint32_t)nrd::ResourceType::IN_VIEWZ]            = targetView( vz, vzAtt );
	if ( haveConf ) {
		nrdUserViews[(uint32_t)nrd::ResourceType::IN_DIFF_CONFIDENCE] = conf->view;	// H6f
	}
	if ( haveMix ) {
		nrdUserViews[(uint32_t)nrd::ResourceType::IN_DISOCCLUSION_THRESHOLD_MIX] = mix->view;	// R1 forced resets
	}
	if ( validation ) {
		nrdUserViews[(uint32_t)nrd::ResourceType::OUT_VALIDATION] = nrdValid.view;		// R0 debug overlay
	}
	if ( shMode ) {
		nrdUserViews[(uint32_t)nrd::ResourceType::IN_DIFF_SH0]  = targetView( ray, 0 );		// RGBA16F YCoCg radiance + hitdist
		nrdUserViews[(uint32_t)nrd::ResourceType::IN_DIFF_SH1]  = targetView( ray, a.shAtt );	// RGBA32F direction * luminance (+ the row id in .w)
		nrdUserViews[(uint32_t)nrd::ResourceType::OUT_DIFF_SH0] = outView;
		nrdUserViews[(uint32_t)nrd::ResourceType::OUT_DIFF_SH1] = c.outSh1View;
	} else if ( a.giMode ) {
		nrdUserViews[(uint32_t)nrd::ResourceType::IN_DIFF_RADIANCE_HITDIST]  = targetView( ray, 0 );	// RGBA16F radiance+hitdist
		nrdUserViews[(uint32_t)nrd::ResourceType::OUT_DIFF_RADIANCE_HITDIST] = outView;
	} else {
		nrdUserViews[(uint32_t)nrd::ResourceType::IN_DIFF_HITDIST]  = targetView( ray, 0 );
		nrdUserViews[(uint32_t)nrd::ResourceType::OUT_DIFF_HITDIST] = outView;
	}
}

// RTGI / DI: copy the read-only velocity into NRD's writable scratch
void VulkanBackend::RtaoDenoiseStageVelocity( VkCommandBuffer cb, const rtaoDenoiseCtx_t &c ) {
	ImageRec &vel = *c.vel;
	const bool mvScratch = c.mvScratch;
	// RTGI: stage the read-only velocity into the writable NRD scratch (NRD reads it, then its
	// temporal-stabilization pass overwrites it). The copy rewrites every texel, so the scratch's
	// prior contents are discarded (UNDEFINED); it ends in GENERAL for NRD, velocity back in
	// SHADER_READ_ONLY so FSR2 still samples the untouched motion vectors later in the frame.
	if ( mvScratch ) {
		VkImageMemoryBarrier cpre[2] = {};
		cpre[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		cpre[0].oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		cpre[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
		cpre[0].srcQueueFamilyIndex = cpre[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		cpre[0].image = vel.image;
		cpre[0].subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
		cpre[0].srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
		cpre[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
		cpre[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		cpre[1].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;			// whole image overwritten by the copy
		cpre[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		cpre[1].srcQueueFamilyIndex = cpre[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		cpre[1].image = nrdMvScratch;
		cpre[1].subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
		cpre[1].srcAccessMask = 0;
		cpre[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		vkCmdPipelineBarrier( cb, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
			VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 2, cpre );

		VkImageCopy cp = {};
		cp.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
		cp.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
		cp.extent = { (uint32_t)vel.width, (uint32_t)vel.height, 1 };
		vkCmdCopyImage( cb, vel.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
			nrdMvScratch, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp );

		VkImageMemoryBarrier cpost[2] = {};
		cpost[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		cpost[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
		cpost[0].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		cpost[0].srcQueueFamilyIndex = cpost[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		cpost[0].image = vel.image;
		cpost[0].subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
		cpost[0].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
		cpost[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
		cpost[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		cpost[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		cpost[1].newLayout = VK_IMAGE_LAYOUT_GENERAL;			// NRD reads + writes it in GENERAL
		cpost[1].srcQueueFamilyIndex = cpost[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		cpost[1].image = nrdMvScratch;
		cpost[1].subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
		cpost[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		cpost[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
		vkCmdPipelineBarrier( cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
			VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
			0, 0, NULL, 0, NULL, 2, cpost );
	}
}

// inputs to GENERAL, the output's first-use / WAR barrier
void VulkanBackend::RtaoDenoisePreBarriers( VkCommandBuffer cb, const rhi::RtaoDenoiseArgs &a, const rtaoDenoiseCtx_t &c ) {
	RenderTarget *ray = c.ray;
	RenderTarget *vz = c.vz;
	RenderTarget *norm = c.norm;
	ImageRec &vel = *c.vel;
	ImageRec *conf = c.conf;
	ImageRec *mix = c.mix;
	const int vzAtt = c.vzAtt;
	const int nmAtt = c.nmAtt;
	const bool haveConf = c.haveConf;
	const bool haveMix = c.haveMix;
	const bool shMode = c.shMode;
	const bool validation = c.validation;
	const bool mvScratch = c.mvScratch;
	VkImage outImg = c.outImg;
	bool &outReady = *c.outReady;
	// inputs: SHADER_READ_ONLY -> GENERAL (NRD's descriptors are written with GENERAL);
	// output: first use UNDEFINED -> GENERAL, then a WAR barrier vs last frame's sampling
	VkImageMemoryBarrier pre[10] = {};		// + SH1 input / output in SH mode, + the validation overlay
	uint32_t preCount = 0;
	auto addPre = [&]( VkImage img, VkImageLayout oldL ) {
		VkImageMemoryBarrier &b = pre[preCount++];
		b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		b.oldLayout = oldL;
		b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
		b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		b.image = img;
		b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		b.subresourceRange.levelCount = 1;
		b.subresourceRange.layerCount = 1;
		b.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
		b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
	};
	addPre( ray->colorImage[0],  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL );
	addPre( vz->colorImage[vzAtt],   VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL );
	addPre( norm->colorImage[nmAtt], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL );
	if ( !mvScratch ) { addPre( vel.image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL ); }	// scratch path handled velocity via the copy above
	if ( haveConf ) { addPre( conf->image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL ); }	// H6f
	if ( haveMix )  { addPre( mix->image,  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL ); }	// R1
	addPre( outImg,              outReady ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED );
	if ( shMode ) {
		addPre( ray->colorImage[a.shAtt], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL );
		addPre( c.outSh1Img,               outReady ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED );
	}
	if ( validation ) {
		addPre( nrdValid.image, nrdValidReady ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED );
		nrdValidReady = true;
	}
	vkCmdPipelineBarrier( cb,
		VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
		VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
		0, 0, NULL, 0, NULL, preCount, pre );
	outReady = true;
}

// output to fragment sampling, inputs back to SHADER_READ_ONLY
void VulkanBackend::RtaoDenoisePostBarriers( VkCommandBuffer cb, const rhi::RtaoDenoiseArgs &a, const rtaoDenoiseCtx_t &c ) {
	RenderTarget *ray = c.ray;
	RenderTarget *vz = c.vz;
	RenderTarget *norm = c.norm;
	ImageRec &vel = *c.vel;
	ImageRec *conf = c.conf;
	ImageRec *mix = c.mix;
	const int vzAtt = c.vzAtt;
	const int nmAtt = c.nmAtt;
	const bool haveConf = c.haveConf;
	const bool haveMix = c.haveMix;
	const bool shMode = c.shMode;
	const bool validation = c.validation;
	const bool mvScratch = c.mvScratch;
	VkImage outImg = c.outImg;
	// output -> fragment sampling; inputs back to SHADER_READ_ONLY for their other consumers
	VkImageMemoryBarrier post[10] = {};		// + SH1 input / output in SH mode, + the validation overlay
	uint32_t postCount = 0;
	auto addPost = [&]( VkImage img, VkImageLayout newL ) {
		VkImageMemoryBarrier &b = post[postCount++];
		b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		b.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
		b.newLayout = newL;
		b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		b.image = img;
		b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		b.subresourceRange.levelCount = 1;
		b.subresourceRange.layerCount = 1;
		b.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
		b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
	};
	addPost( ray->colorImage[0],  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL );
	addPost( vz->colorImage[vzAtt],   VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL );
	addPost( norm->colorImage[nmAtt], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL );
	if ( !mvScratch ) { addPost( vel.image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL ); }	// scratch path left velocity in SHADER_READ_ONLY
	addPost( outImg,              VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL );
	if ( haveMix )  { addPost( mix->image,  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL ); }	// back for next frame's mix pass
	if ( haveConf ) { addPost( conf->image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL ); }	// else it stays GENERAL and next frame's
																						// confidence pass samples / targets it wrongly (validation 09600)
	if ( shMode ) {
		addPost( ray->colorImage[a.shAtt], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL );
		addPost( c.outSh1Img,               VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL );
	}
	if ( validation ) { addPost( nrdValid.image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL ); }
	// dst includes COMPUTE: FSR2 consumes the velocity image (and could consume others)
	// from compute later in the frame
	vkCmdPipelineBarrier( cb,
		VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
		VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
		0, 0, NULL, 0, NULL, postCount, post );
}

bool VulkanBackend::RtaoDenoise( const rhi::RtaoDenoiseArgs &a ) {
	if ( !frameOpen || skipFrame || device == VK_NULL_HANDLE ) {
		return false;
	}
	if ( !haveComputeDerivatives ) {
		RTAO_FAIL( 0, "device lacks compute-shader derivatives (quads)" );
	}
	if ( !NrdCreate( a.w, a.h ) ) {
		RTAO_FAIL( 1, "NrdCreate failed (see warnings above)" );
	}
	if ( !( a.giMode ? RtgiEnsureOutput( a.w, a.h ) : RtaoEnsureOutput( a.w, a.h ) ) ) {
		RTAO_FAIL( 2, "output image creation failed" );
	}
	// channel 1 = the DI gather's SEPARATE bounce (r_rtReStirDIGiSeparate): its own RELAX_DIFFUSE_SH + its own output pair. Needs
	// the instance built with it (the gfx signature rebuilds on the flip) and SH mode; anything else declines (the caller's
	// apply then adds nothing for the bounce this frame - never the other channel's image)
	const bool bounceCh = ( a.channel == 1 );
	if ( bounceCh ) {
		if ( !a.giMode || !a.shMode || a.denoiser != 1 || !nrdRelax || !nrdGiSep ) {
			RTAO_FAIL( 10, "separate bounce denoise needs DI's ReLAX SH instance with r_rtReStirDIGiSeparate (rebuild pending?)" );
		}
		if ( !RtgiEnsureBounceOutput( a.w, a.h ) ) {
			RTAO_FAIL( 11, "separate bounce output creation failed" );
		}
	}

	// resolve the caller's images (color attachment 0 of each single-color target)
	RenderTarget *ray  = LookupTarget( a.rayRT );
	RenderTarget *vz   = LookupTarget( a.viewzRT );
	RenderTarget *norm = LookupTarget( a.normalRT );
	if ( ray == NULL || vz == NULL || norm == NULL
			|| a.velImage < 1 || a.velImage > (ImageHandle)imageTable.size()
			|| !imageTable[a.velImage - 1].live ) {
		RTAO_FAIL( 3, "input target/velocity lookup failed" );
	}
	ImageRec &vel = imageTable[a.velImage - 1];
	// H6f: optional per-pixel history confidence (GI path only). Present only when the caller ran the
	// confidence pass this frame (needs a prior denoised frame to reproject) — otherwise NRD antilag only.
	const bool haveConf = a.giMode && a.confImage >= 1 && a.confImage <= (ImageHandle)imageTable.size()
		&& imageTable[a.confImage - 1].live;
	ImageRec *conf = haveConf ? &imageTable[a.confImage - 1] : NULL;
	// ReSTIR DI R1: optional per-pixel forced history reset (IN_DISOCCLUSION_THRESHOLD_MIX, ReLAX only - its temporal pass
	// mixes the disocclusion threshold toward a ZERO alternate where the mix is 1, so every reprojection tap fails there)
	const bool haveMix = a.giMode && a.denoiser == 1 && nrdRelax && a.disoccMixImage >= 1
		&& a.disoccMixImage <= (ImageHandle)imageTable.size() && imageTable[a.disoccMixImage - 1].live;
	ImageRec *mix = haveMix ? &imageTable[a.disoccMixImage - 1] : NULL;
	// the guides may live in attachments 1/2 of the ray target itself (CreateRenderTargetRtaoMrt)
	const int vzAtt = a.viewzAtt, nmAtt = a.normalAtt;
	if ( vzAtt < 0 || vzAtt >= vz->colorCount || nmAtt < 0 || nmAtt >= norm->colorCount ) {
		RTAO_FAIL( 9, "guide attachment index out of range" );
	}

	// H6b (docs/rtx-rtgi.md): giMode swaps the output image + denoiser id + the DIFF resource enums so the
	// single NRD instance denoises GI radiance this frame instead of RTAO occlusion. RTAO (giMode false)
	// is byte-identical below.
	VkImage      outImg   = bounceCh ? rtgiBncOut.image : ( a.giMode ? rtgiOut.image : rtaoOut.image );
	VkImageView  outView  = bounceCh ? rtgiBncOut.view  : ( a.giMode ? rtgiOut.view  : rtaoOut.view );
	bool        &outReady = bounceCh ? rtgiBncOutReady : ( a.giMode ? rtgiOutReady : rtaoOutReady );
	const storageImage_t &outSh1 = bounceCh ? rtgiBncOutSh1 : rtgiOutSh1;
	const bool shMode = a.giMode && a.shMode && outSh1.view != VK_NULL_HANDLE;
	// R2: the ReLAX family on request (and only if the instance was created with it - a flip rebuilds via the gfx signature)
	const bool relax = a.giMode && a.denoiser == 1 && nrdRelax;
	const nrd::Identifier denId = bounceCh ? NRD_ID_RELAX_GI_SH
	                            : a.giMode ? ( relax ? ( shMode ? NRD_ID_RELAX_DI_SH : NRD_ID_RELAX_DI )
	                                                : ( shMode ? NRD_ID_REBLUR_GI_SH : NRD_ID_REBLUR_GI ) ) : NRD_ID_REBLUR_AO;

	rtaoDenoiseCtx_t c;
	c.ray = ray;	c.vz = vz;	c.norm = norm;	c.vel = &vel;	c.conf = conf;	c.mix = mix;
	c.vzAtt = vzAtt;	c.nmAtt = nmAtt;	c.haveConf = haveConf;	c.haveMix = haveMix;
	c.shMode = shMode;	c.relax = relax;	c.validation = false;	c.mvScratch = false;	// the settings / the views below decide
	c.outImg = outImg;	c.outView = outView;	c.outReady = &outReady;	c.denId = denId;
	c.outSh1Img = outSh1.image;	c.outSh1View = outSh1.view;
	if ( !RtaoDenoiseCommonSettings( a, c ) ) {
		return false;
	}
	if ( relax ) {
		if ( !RtaoDenoiseRelaxSettings( a, c ) ) {
			return false;
		}
	} else {
		if ( !RtaoDenoiseReblurSettings( a, c ) ) {
			return false;
		}
	}

	memset( nrdUserViews, 0, sizeof( nrdUserViews ) );
	// RTGI's REBLUR_DIFFUSE overwrites IN_MV (temporal-stabilization pass), so it needs a
	// WRITABLE copy — feed a storage scratch (filled from velocity below). RTAO never writes
	// IN_MV, so it binds the read-only velocity view directly. Fall back to that view too if
	// the scratch can't be allocated (keeps RTGI working, with the storage-usage validation warning).
	const bool mvScratch = a.giMode && NrdEnsureMvScratch( vel.width, vel.height );
	c.mvScratch = mvScratch;
	RtaoDenoiseBindViews( a, c );

	VkCommandBuffer cb = frames[frameIndex].cb;
	if ( insideScenePass ) {
		vkCmdEndRenderPass( cb );					// dispatches are illegal inside a render pass
		insideScenePass = false;
	}
	if ( insideTargetPass ) {
		// a target pass mid-recording can't be resumed from here (same rule as Dispatch());
		// callers sequence RtaoDenoise between EndPass and the next pass, so this is a
		// defensive bail — GTAO takes over the view
		RTAO_FAIL( 8, "called inside a target pass — recorded nothing" );
	}

	RtaoDenoiseStageVelocity( cb, c );

	RtaoDenoisePreBarriers( cb, a, c );

	const bool recorded = NrdRecordDispatches( cb, &denId, 1 );
	if ( recorded ) {
		nrdPrimed[denId] = true;		// this denoiser's history is now initialised
	}
	if ( recorded && !( s_rtaoDenoiseWarned & ( 1 << 7 ) ) ) {
		s_rtaoDenoiseWarned |= 1 << 7;
		common->Printf( "%s: NRD %s denoise active (%dx%d)\n", a.giMode ? "RTGI/DI" : "RTAO", relax ? "ReLAX" : "ReBLUR", a.w, a.h );
	}
	// on record failure we still fall through to the restore barriers below — the inputs
	// were already transitioned to GENERAL and MUST go back to SHADER_READ_ONLY, or every
	// later consumer (FSR2, SSR, the GTAO fallback itself) samples them in the wrong layout
	#undef RTAO_FAIL

	RtaoDenoisePostBarriers( cb, a, c );
	return recorded;
}

// float16 decode for the validator readback (handles zero/denorm/inf/nan)
static float NrdHalfToFloat( uint16_t h ) {
	const uint32_t sign = ( h >> 15 ) & 1;
	const uint32_t exp  = ( h >> 10 ) & 0x1F;
	const uint32_t man  = h & 0x3FF;
	uint32_t bits;
	if ( exp == 0 ) {
		if ( man == 0 ) {
			bits = sign << 31;								// +-0
		} else {
			// denormal: normalize
			uint32_t e = 127 - 15 + 1, m = man;
			while ( ( m & 0x400 ) == 0 ) { m <<= 1; e--; }
			bits = ( sign << 31 ) | ( e << 23 ) | ( ( m & 0x3FF ) << 13 );
		}
	} else if ( exp == 31 ) {
		bits = ( sign << 31 ) | 0x7F800000 | ( man << 13 );	// inf / nan
	} else {
		bits = ( sign << 31 ) | ( ( exp - 15 + 127 ) << 23 ) | ( man << 13 );
	}
	float f;
	memcpy( &f, &bits, sizeof( f ) );
	return f;
}

/*
====================
VulkanBackend::NrdSelfTest

r_nrdTest (H2b + H2d, docs/rtx-nrd.md): full validation of the NRD integration. Builds the
context at a small test resolution, then denoises a SYNTHETIC noisy signal end to end on
the GPU: a flat camera-facing plane (constant viewZ + constant packed normal), zero motion,
and a per-pixel Bernoulli 0/1 hit-distance signal re-rolled every frame (mean 0.5,
variance 0.25). Runs N frames of REBLUR_DIFFUSE_OCCLUSION through NrdRecordDispatches (one-shot
submit + wait per frame, dev-only), reads the output back and asserts: no NaN/Inf, the
spatial variance collapsed (temporal+spatial accumulation working), and the mean stayed
near the signal's. Prints PASS/FAIL; tears everything down. Mirrors r_fsr2Test in spirit.
====================
*/
void VulkanBackend::NrdSelfTest() {
	if ( device == VK_NULL_HANDLE || uploadCb == VK_NULL_HANDLE ) {
		common->Printf( "NRD self-test: unavailable (no VK device)\n" );
		return;
	}
	const nrd::LibraryDesc &lib = *nrd::GetLibraryDesc();
	common->Printf( "NRD self-test: library v%u.%u.%u, compute derivatives %s\n",
		lib.versionMajor, lib.versionMinor, lib.versionBuild,
		haveComputeDerivatives ? "available" : "MISSING" );

	const int W = 256, H = 256;			// small fixed size: fast, readback-friendly
	const int FRAMES = 16;
	if ( !NrdCreate( W, H ) ) {
		common->Printf( "NRD self-test: FAIL - NrdCreate (see warnings above)\n" );
		return;
	}
	common->Printf( "NRD self-test: context %ux%u - %u pipelines, %u+%u pool textures, CB %u B x %u\n",
		W, H, (uint32_t)nrdPipes.size(), (uint32_t)nrdPermTex.size(), (uint32_t)nrdTransTex.size(),
		nrdCbStride, nrdCbSets );

	// ---- synthetic user resources (all kept in GENERAL layout for their whole life) ----
	struct TestImage {
		VkImage image = VK_NULL_HANDLE;
		VmaAllocation alloc = VK_NULL_HANDLE;
		VkImageView view = VK_NULL_HANDLE;
	};
	TestImage imgMv, imgNormal, imgViewZ, imgNoise, imgOut;
	VkBuffer stageBuf = VK_NULL_HANDLE, readBuf = VK_NULL_HANDLE;
	VmaAllocation stageAlloc = VK_NULL_HANDLE, readAlloc = VK_NULL_HANDLE;
	void *stageMap = NULL, *readMap = NULL;
	bool ok = true;

	auto makeImage = [&]( TestImage &t, VkFormat fmt ) {
		if ( !ok ) { return; }
		VkImageCreateInfo ici = {};
		ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
		ici.imageType = VK_IMAGE_TYPE_2D;
		ici.format = fmt;
		ici.extent = { (uint32_t)W, (uint32_t)H, 1 };
		ici.mipLevels = 1;
		ici.arrayLayers = 1;
		ici.samples = VK_SAMPLE_COUNT_1_BIT;
		ici.tiling = VK_IMAGE_TILING_OPTIMAL;
		ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT
			| VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
		ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		VmaAllocationCreateInfo vci = {};
		vci.usage = VMA_MEMORY_USAGE_AUTO;
		if ( !vkCheck( vmaCreateImage( vma, &ici, &vci, &t.image, &t.alloc, NULL ), "vmaCreateImage(NRD test)" ) ) {
			ok = false;
			return;
		}
		VkImageViewCreateInfo vwi = {};
		vwi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
		vwi.image = t.image;
		vwi.viewType = VK_IMAGE_VIEW_TYPE_2D;
		vwi.format = fmt;
		vwi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		vwi.subresourceRange.levelCount = 1;
		vwi.subresourceRange.layerCount = 1;
		if ( !vkCheck( vkCreateImageView( device, &vwi, NULL, &t.view ), "vkCreateImageView(NRD test)" ) ) {
			ok = false;
		}
	};
	makeImage( imgMv,     VK_FORMAT_R16G16B16A16_SFLOAT );		// zero motion
	makeImage( imgNormal, VK_FORMAT_A2B10G10R10_UNORM_PACK32 );	// flat camera-facing plane
	makeImage( imgViewZ,  VK_FORMAT_R32_SFLOAT );				// constant depth
	makeImage( imgNoise,  VK_FORMAT_R16_SFLOAT );				// the noisy signal
	makeImage( imgOut,    VK_FORMAT_R16_SFLOAT );				// denoised result

	const VkDeviceSize signalBytes = (VkDeviceSize)W * H * 2;	// R16F
	auto makeBuffer = [&]( VkBuffer &buf, VmaAllocation &alloc, void **map, VkBufferUsageFlags usage ) {
		if ( !ok ) { return; }
		VkBufferCreateInfo bci = {};
		bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
		bci.size = signalBytes;
		bci.usage = usage;
		VmaAllocationCreateInfo aci = {};
		aci.usage = VMA_MEMORY_USAGE_AUTO;
		aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
		VmaAllocationInfo info = {};
		if ( !vkCheck( vmaCreateBuffer( vma, &bci, &aci, &buf, &alloc, &info ), "vmaCreateBuffer(NRD test)" ) ) {
			ok = false;
			return;
		}
		*map = info.pMappedData;
	};
	makeBuffer( stageBuf, stageAlloc, &stageMap, VK_BUFFER_USAGE_TRANSFER_SRC_BIT );
	makeBuffer( readBuf,  readAlloc,  &readMap,  VK_BUFFER_USAGE_TRANSFER_DST_BIT );

	auto cleanup = [&]() {
		vkQueueWaitIdle( gfxQueue );
		TestImage *imgs[] = { &imgMv, &imgNormal, &imgViewZ, &imgNoise, &imgOut };
		for ( int i = 0; i < 5; i++ ) {
			if ( imgs[i]->view )  { vkDestroyImageView( device, imgs[i]->view, NULL ); }
			if ( imgs[i]->image ) { vmaDestroyImage( vma, imgs[i]->image, imgs[i]->alloc ); }
		}
		if ( stageBuf ) { vmaDestroyBuffer( vma, stageBuf, stageAlloc ); }
		if ( readBuf )  { vmaDestroyBuffer( vma, readBuf, readAlloc ); }
		NrdDestroy( false );
	};
	if ( !ok ) {
		common->Printf( "NRD self-test: FAIL - test resource creation\n" );
		cleanup();
		return;
	}

	// register the user resources with the recorder
	nrdUserViews[(uint32_t)nrd::ResourceType::IN_MV]               = imgMv.view;
	nrdUserViews[(uint32_t)nrd::ResourceType::IN_NORMAL_ROUGHNESS] = imgNormal.view;
	nrdUserViews[(uint32_t)nrd::ResourceType::IN_VIEWZ]            = imgViewZ.view;
	nrdUserViews[(uint32_t)nrd::ResourceType::IN_DIFF_HITDIST]     = imgNoise.view;
	nrdUserViews[(uint32_t)nrd::ResourceType::OUT_DIFF_HITDIST]    = imgOut.view;

	// one-shot init: user images -> GENERAL, then constant clears for the static planes
	{
		vkQueueWaitIdle( gfxQueue );
		BeginSyncUpload( "sync:NrdSelfTest" );
		VkImageMemoryBarrier barriers[5] = {};
		VkImage images[5] = { imgMv.image, imgNormal.image, imgViewZ.image, imgNoise.image, imgOut.image };
		for ( int i = 0; i < 5; i++ ) {
			barriers[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
			barriers[i].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
			barriers[i].newLayout = VK_IMAGE_LAYOUT_GENERAL;
			barriers[i].srcQueueFamilyIndex = barriers[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			barriers[i].image = images[i];
			barriers[i].subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
			barriers[i].subresourceRange.levelCount = 1;
			barriers[i].subresourceRange.layerCount = 1;
			barriers[i].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		}
		vkCmdPipelineBarrier( uploadCb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
			0, 0, NULL, 0, NULL, 5, barriers );
		VkImageSubresourceRange range = {};
		range.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		range.levelCount = 1;
		range.layerCount = 1;
		VkClearColorValue cv = {};
		vkCmdClearColorImage( uploadCb, imgMv.image, VK_IMAGE_LAYOUT_GENERAL, &cv, 1, &range );	// no motion
		// flat camera-facing plane: oct(0,0,1) packs to (0.5, 0.5); roughness 0.5; material 0
		cv.float32[0] = 0.5f; cv.float32[1] = 0.5f; cv.float32[2] = 0.5f; cv.float32[3] = 0.0f;
		vkCmdClearColorImage( uploadCb, imgNormal.image, VK_IMAGE_LAYOUT_GENERAL, &cv, 1, &range );
		VkClearColorValue cz = {};
		cz.float32[0] = 100.0f;																	// constant view depth
		vkCmdClearColorImage( uploadCb, imgViewZ.image, VK_IMAGE_LAYOUT_GENERAL, &cz, 1, &range );
		VkClearColorValue co = {};
		vkCmdClearColorImage( uploadCb, imgOut.image, VK_IMAGE_LAYOUT_GENERAL, &co, 1, &range );
		VkMemoryBarrier mb = {};
		mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
		mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
		vkCmdPipelineBarrier( uploadCb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
			0, 1, &mb, 0, NULL, 0, NULL );
		EndSyncUpload( "vkWaitForFences(NrdSelfTest)" );
	}

	// camera for a plausible frame: RH infinite-far perspective (fov 90, near 0.1),
	// clip depth = z/w as NRD expects; identity world-to-view; zero motion/jitter
	nrd::CommonSettings cs = {};
	cs.viewToClipMatrix[0] = 1.0f;
	cs.viewToClipMatrix[5] = 1.0f;
	cs.viewToClipMatrix[11] = -1.0f;
	cs.viewToClipMatrix[14] = 0.1f;
	memcpy( cs.viewToClipMatrixPrev, cs.viewToClipMatrix, sizeof( cs.viewToClipMatrix ) );
	for ( int i = 0; i < 4; i++ ) {
		cs.worldToViewMatrix[i * 5] = cs.worldToViewMatrixPrev[i * 5] = 1.0f;
	}
	cs.resourceSize[0] = cs.resourceSizePrev[0] = cs.rectSize[0] = cs.rectSizePrev[0] = (uint16_t)W;
	cs.resourceSize[1] = cs.resourceSizePrev[1] = cs.rectSize[1] = cs.rectSizePrev[1] = (uint16_t)H;

	nrd::ReblurSettings reblur = {};
	if ( nrd::SetDenoiserSettings( *nrdInstance, NRD_ID_REBLUR_AO, &reblur ) != nrd::Result::SUCCESS ) {
		common->Printf( "NRD self-test: FAIL - SetDenoiserSettings rejected\n" );
		cleanup();
		return;
	}

	// ---- the frame loop: fresh Bernoulli noise every frame -> denoise -> (last frame) read back ----
	uint32_t rng = 0x12345678;
	const nrd::Identifier reblurId = NRD_ID_REBLUR_AO;
	for ( int f = 0; f < FRAMES && ok; f++ ) {
		// re-roll the noise: independent 0/1 realizations, mean 0.5, variance 0.25
		uint16_t *noise = (uint16_t *)stageMap;
		for ( int i = 0; i < W * H; i++ ) {
			rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
			noise[i] = ( rng & 1 ) ? 0x3C00 : 0x0000;		// 1.0h : 0.0h
		}

		cs.frameIndex = (uint32_t)f;
		cs.accumulationMode = ( f == 0 ) ? nrd::AccumulationMode::CLEAR_AND_RESTART : nrd::AccumulationMode::CONTINUE;
		if ( nrd::SetCommonSettings( *nrdInstance, cs ) != nrd::Result::SUCCESS ) {
			common->Printf( "NRD self-test: FAIL - SetCommonSettings rejected (frame %d)\n", f );
			ok = false;
			break;
		}

		vkQueueWaitIdle( gfxQueue );
		BeginSyncUpload( "sync:NrdSelfTest" );

		// upload this frame's noise into IN_DIFF_HITDIST
		VkBufferImageCopy copy = {};
		copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		copy.imageSubresource.layerCount = 1;
		copy.imageExtent = { (uint32_t)W, (uint32_t)H, 1 };
		vkCmdCopyBufferToImage( uploadCb, stageBuf, imgNoise.image, VK_IMAGE_LAYOUT_GENERAL, 1, &copy );
		VkMemoryBarrier mb = {};
		mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
		mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
		vkCmdPipelineBarrier( uploadCb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
			0, 1, &mb, 0, NULL, 0, NULL );

		// each self-test iteration is its own submit-and-wait, so force the once-per-frame pool/ring
		// reset (streamGen does not advance here — no BeginFrame between iterations)
		nrdSlotGen[frameIndex] = -1;
		if ( !NrdRecordDispatches( uploadCb, &reblurId, 1 ) ) {
			common->Printf( "NRD self-test: FAIL - NrdRecordDispatches (frame %d)\n", f );
			vkEndCommandBuffer( uploadCb );
			ok = false;
			break;
		}

		if ( f == FRAMES - 1 ) {
			// read the denoised output back
			mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
			mb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
			vkCmdPipelineBarrier( uploadCb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
				0, 1, &mb, 0, NULL, 0, NULL );
			vkCmdCopyImageToBuffer( uploadCb, imgOut.image, VK_IMAGE_LAYOUT_GENERAL, readBuf, 1, &copy );
			mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
			mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
			vkCmdPipelineBarrier( uploadCb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
				0, 1, &mb, 0, NULL, 0, NULL );
		}

		EndSyncUpload( "vkWaitForFences(NrdSelfTest)" );
	}

	if ( !ok ) {
		cleanup();
		return;
	}

	// ---- asserts: no NaN/Inf, variance collapsed vs the 0.25 input, mean preserved ----
	const uint16_t *out = (const uint16_t *)readMap;
	double sum = 0.0, sumSq = 0.0;
	int nanCount = 0;
	const int N = W * H;
	for ( int i = 0; i < N; i++ ) {
		const float v = NrdHalfToFloat( out[i] );
		if ( v != v || v > 1e30f || v < -1e30f ) {
			nanCount++;
			continue;
		}
		sum += v;
		sumSq += (double)v * v;
	}
	const double mean = sum / N;
	const double variance = sumSq / N - mean * mean;

	const bool passNan  = nanCount == 0;
	const bool passVar  = variance < 0.02;					// input variance 0.25 -> >12x reduction
	const bool passMean = mean > 0.3 && mean < 0.7;			// signal mean 0.5 preserved
	if ( passNan && passVar && passMean ) {
		common->Printf( "NRD self-test: PASS - %d frames denoised: mean %.3f (signal 0.5), variance %.5f (input 0.25), no NaN\n",
			FRAMES, mean, variance );
	} else {
		common->Printf( "NRD self-test: FAIL - mean %.3f (want 0.3..0.7), variance %.5f (want < 0.02), %d NaN/Inf texels\n",
			mean, variance, nanCount );
	}

	cleanup();
}

/*
====================
VulkanBackend::Fsr2SelfTest

r_fsr2Test: bring-up validation for the vendored FidelityFX FSR2 Vulkan backend (R1/C0,
docs/fsr-temporal-pipeline.md). Sizes the FSR2 scratch, builds its VK interface against our
real physical/logical device, creates an FSR2 context in Native-AA config (render == display,
no dispatch), then tears it down. Proves the vendored MIT library links and initialises its
compute pipelines on this GPU. No rendering effect; a dev/CI path gated to the cvar edge.
====================
*/
void VulkanBackend::Fsr2SelfTest() {
	if ( physical == VK_NULL_HANDLE || device == VK_NULL_HANDLE ) {
		common->Printf( "FSR2 self-test: unavailable (no VK device)\n" );
		return;
	}

	const size_t scratchSize = ffxFsr2GetScratchMemorySizeVK( physical );
	if ( scratchSize == 0 ) {
		common->Warning( "FSR2 self-test: ffxFsr2GetScratchMemorySizeVK returned 0" );
		return;
	}

	void *scratch = malloc( scratchSize );
	FfxFsr2Context *ctx = (FfxFsr2Context *)malloc( sizeof( FfxFsr2Context ) );
	if ( scratch == NULL || ctx == NULL ) {
		common->Warning( "FSR2 self-test: out of memory (scratch %zu B)", scratchSize );
		free( scratch );
		free( ctx );
		return;
	}

	FfxFsr2ContextDescription desc = {};
	FfxErrorCode err = ffxFsr2GetInterfaceVK( &desc.callbacks, scratch, scratchSize, physical, vkGetDeviceProcAddr );
	if ( err != FFX_OK ) {
		common->Warning( "FSR2 self-test: ffxFsr2GetInterfaceVK FAILED (code %d)", (int)err );
		free( scratch );
		free( ctx );
		return;
	}

	desc.device = ffxGetDeviceVK( device );
	desc.maxRenderSize.width  = desc.displaySize.width  = (uint32_t)glConfig.vidWidth;
	desc.maxRenderSize.height = desc.displaySize.height = (uint32_t)glConfig.vidHeight;
	// Native-AA config (matches the intended R1 usage): HDR pre-tonemap input, non-reversed-z
	// infinite-far depth, auto-exposure. No dispatch is issued here.
	desc.flags = FFX_FSR2_ENABLE_HIGH_DYNAMIC_RANGE | FFX_FSR2_ENABLE_DEPTH_INFINITE | FFX_FSR2_ENABLE_AUTO_EXPOSURE;
	desc.fpMessage = NULL;

	err = ffxFsr2ContextCreate( ctx, &desc );
	if ( err != FFX_OK ) {
		common->Warning( "FSR2 self-test: ffxFsr2ContextCreate FAILED (code %d)", (int)err );
		free( scratch );
		free( ctx );
		return;
	}

	common->Printf( "FSR2 self-test: PASS - context created (Native-AA %ux%u, scratch %zu KB)\n",
		desc.displaySize.width, desc.displaySize.height, scratchSize / 1024 );

	ffxFsr2ContextDestroy( ctx );		// scratch must outlive the context; free after destroy
	free( scratch );
	free( ctx );
}

/*
====================
VulkanBackend::DlssSelfTest

DLSS bring-up (docs/dlss.md, D0): the driver's NGX runtime starts on this device, Super Resolution
reports available (the player's libnvidia-ngx-dlss.so.* next to the executable), the recommended
render sizes for the window, and one feature per preset is created and released. No rendering effect.
====================
*/
void VulkanBackend::DlssSelfTest() {
	if ( physical == VK_NULL_HANDLE || device == VK_NULL_HANDLE ) {
		common->Printf( "DLSS self-test: unavailable (no VK device)\n" );
		return;
	}
	if ( !ngx.CoreLoaded() ) {
		common->Printf( "DLSS self-test: FAIL - the NVIDIA driver's NGX runtime (" NGX_CORE_LIBRARY_NAME ") is not installed\n" );
		return;
	}
	if ( !ngx.DeviceReady() ) {
		common->Printf( "DLSS self-test: FAIL - the device was created without the NGX extensions (not an NVIDIA GPU, or the driver lacks one)\n" );
		return;
	}
	if ( !ngx.Init( instance, physical, device ) ) {
		common->Printf( "DLSS self-test: FAIL - NGX init (see the line above)\n" );
		return;
	}
	int initResult = 0;
	if ( !ngx.SuperResolutionAvailable( &initResult ) ) {
		common->Printf( "DLSS self-test: FAIL - Super Resolution not available (init result 0x%08x). Place " NGX_DLSS_LIBRARY_NAME " next to the dude executable\n", (unsigned)initResult );
		return;
	}
	const unsigned outW = (unsigned)glConfig.vidWidth, outH = (unsigned)glConfig.vidHeight;
	common->Printf( "DLSS self-test: Super Resolution available; recommended render sizes for %ux%u:\n", outW, outH );
	struct mode_t { dudeNgx::QualityMode mode; const char *name; };
	static const mode_t modes[] = {
		{ dudeNgx::QUALITY_DLAA, "DLAA" },
		{ dudeNgx::QUALITY_QUALITY, "Quality" },
		{ dudeNgx::QUALITY_BALANCED, "Balanced" },
		{ dudeNgx::QUALITY_PERFORMANCE, "Performance" },
		{ dudeNgx::QUALITY_ULTRA_PERFORMANCE, "Ultra Performance" },
	};
	unsigned rw[5], rh[5];
	for ( int i = 0; i < 5; i++ ) {
		const bool ok = ngx.OptimalRenderSize( outW, outH, modes[i].mode, &rw[i], &rh[i] );
		common->Printf( "  %-17s %ux%u (%.1f%%)%s\n", modes[i].name, rw[i], rh[i], outW ? 100.0f * rw[i] / outW : 0.0f, ok ? "" : " (no recommendation)" );
	}

	struct try_t { int mode; dudeNgx::SrPreset preset; const char *name; };
	static const try_t tries[] = {
		{ 1, dudeNgx::SR_PRESET_K, "K (Quality)" },
		{ 3, dudeNgx::SR_PRESET_M, "M (Performance)" },
		{ 4, dudeNgx::SR_PRESET_L, "L (Ultra Performance)" },
	};
	const int flags = dudeNgx::FLAG_HDR_INPUT | dudeNgx::FLAG_LOW_RES_MOTION_VECTORS | dudeNgx::FLAG_AUTO_EXPOSURE;
	int passed = 0;
	for ( int t = 0; t < 3; t++ ) {
		const try_t &tr = tries[t];
		BeginSyncUpload( "sync:DlssSelfTest" );
		dudeNgx::Result r = 0;
		dudeNgx::FeatureHandle *h = ngx.CreateSuperResolution( device, uploadCb, rw[tr.mode], rh[tr.mode], outW, outH,
			modes[tr.mode].mode, tr.preset, flags, &r );
		const bool submitted = EndSyncUpload( "DLSS self-test" );
		common->Printf( "  preset %-22s %ux%u -> %ux%u: %s (0x%08x)\n", tr.name, rw[tr.mode], rh[tr.mode], outW, outH,
			( h && submitted ) ? "created" : "FAILED", (unsigned)r );
		if ( h ) {
			ngx.Release( h );
			if ( submitted ) {
				passed++;
			}
		}
	}
	common->Printf( "DLSS self-test: %s - %d of 3 Super Resolution features created and released\n", passed == 3 ? "PASS" : "FAIL", passed );
}

/*
====================
VulkanBackend::Fsr2EnsureContext / Fsr2DestroyContext / RunFsr2

The FSR2 Native-AA runtime (R1/C2, docs/fsr-temporal-pipeline.md). The context holds
FSR2's temporal history (internal upscaled color / lock / depth pyramids), so it
persists across frames and is only recreated when the scene-target size changes.
The output image is a same-size RGBA16F storage image; after the dispatch it is
copied back over the scene target's color attachment 0, so the rest of the frame
(eye adaptation, bloom, HUD composite, tonemap resolve) consumes the resolved scene
with the frame structure unchanged (the render-scale reorder is deferred to the
upscaling phase — Native-AA makes copy-back exact).
====================
*/
void VulkanBackend::Fsr2DestroyContext( bool deviceIdle ) {
	if ( fsr2Ctx != NULL ) {
		if ( !deviceIdle && device != VK_NULL_HANDLE ) {
			vkDeviceWaitIdle( device );		// context teardown frees pipelines the GPU may still use
		}
		ffxFsr2ContextDestroy( fsr2Ctx );
		free( fsr2Ctx );
		fsr2Ctx = NULL;
	}
	if ( fsr2Scratch != NULL ) {
		free( fsr2Scratch );
		fsr2Scratch = NULL;
	}
	// On a mid-frame resize (Fsr2EnsureContext runs inside RunFsr2), fsr2Opaque was already
	// written THIS frame by Fsr2CaptureOpaque and is bound to this slot's command buffer;
	// vkDeviceWaitIdle above drains submitted work but NOT the recording command buffer, so
	// destroying these images inline would invalidate it. Defer to this slot's retire list
	// (freed after its fence in BeginFrame), the same contract as DestroyImage/RetireImage.
	// Between frames (error paths, vid_restart, shutdown) frameOpen is false and the waitIdle
	// path above makes immediate destruction safe.
	if ( frameOpen && !skipFrame ) {
		if ( fsr2Out || fsr2OutView )           { retiredImages[frameIndex].push_back( { fsr2Out, fsr2OutAlloc, fsr2OutView } ); }
		if ( fsr2Opaque || fsr2OpaqueView )     { retiredImages[frameIndex].push_back( { fsr2Opaque, fsr2OpaqueAlloc, fsr2OpaqueView } ); }
		if ( fsr2Reactive || fsr2ReactiveView ) { retiredImages[frameIndex].push_back( { fsr2Reactive, fsr2ReactiveAlloc, fsr2ReactiveView } ); }
		if ( fsr2DepthView )                    { retiredImages[frameIndex].push_back( { VK_NULL_HANDLE, NULL, fsr2DepthView } ); }
		fsr2OutView = VK_NULL_HANDLE; fsr2Out = VK_NULL_HANDLE; fsr2OutAlloc = NULL;
		fsr2DepthView = VK_NULL_HANDLE;
		fsr2OpaqueView = VK_NULL_HANDLE; fsr2Opaque = VK_NULL_HANDLE; fsr2OpaqueAlloc = NULL;
		fsr2ReactiveView = VK_NULL_HANDLE; fsr2Reactive = VK_NULL_HANDLE; fsr2ReactiveAlloc = NULL;
	} else {
		if ( fsr2OutView != VK_NULL_HANDLE ) { vkDestroyImageView( device, fsr2OutView, NULL ); fsr2OutView = VK_NULL_HANDLE; }
		if ( fsr2Out != VK_NULL_HANDLE )     { vmaDestroyImage( vma, fsr2Out, fsr2OutAlloc ); fsr2Out = VK_NULL_HANDLE; fsr2OutAlloc = NULL; }
		if ( fsr2DepthView != VK_NULL_HANDLE ) { vkDestroyImageView( device, fsr2DepthView, NULL ); fsr2DepthView = VK_NULL_HANDLE; }
		if ( fsr2OpaqueView != VK_NULL_HANDLE ) { vkDestroyImageView( device, fsr2OpaqueView, NULL ); fsr2OpaqueView = VK_NULL_HANDLE; }
		if ( fsr2Opaque != VK_NULL_HANDLE )     { vmaDestroyImage( vma, fsr2Opaque, fsr2OpaqueAlloc ); fsr2Opaque = VK_NULL_HANDLE; fsr2OpaqueAlloc = NULL; }
		if ( fsr2ReactiveView != VK_NULL_HANDLE ) { vkDestroyImageView( device, fsr2ReactiveView, NULL ); fsr2ReactiveView = VK_NULL_HANDLE; }
		if ( fsr2Reactive != VK_NULL_HANDLE )     { vmaDestroyImage( vma, fsr2Reactive, fsr2ReactiveAlloc ); fsr2Reactive = VK_NULL_HANDLE; fsr2ReactiveAlloc = NULL; }
	}
	fsr2DepthSrc = VK_NULL_HANDLE;
	fsr2W = fsr2H = 0;
	fsr2DispW = fsr2DispH = 0;
	fsr2OpaqueW = fsr2OpaqueH = 0;
	fsr2OutWritten = false;
	fsr2OpaqueWritten = false;
	fsr2OpaqueValid = false;
	fsr2ReactiveWritten = false;
	fsr2FirstDispatch = true;
}

bool VulkanBackend::Fsr2EnsureContext( int rw, int rh, int dw, int dh ) {
	if ( fsr2Ctx != NULL && fsr2W == rw && fsr2H == rh && fsr2DispW == dw && fsr2DispH == dh ) {
		return true;
	}
	Fsr2DestroyContext( false );		// size changed (or first use): full rebuild

	const size_t scratchSize = ffxFsr2GetScratchMemorySizeVK( physical );
	if ( scratchSize == 0 ) {
		return false;
	}
	fsr2Scratch = malloc( scratchSize );
	fsr2Ctx = (FfxFsr2Context *)malloc( sizeof( FfxFsr2Context ) );
	if ( fsr2Scratch == NULL || fsr2Ctx == NULL ) {
		// fsr2Ctx is raw malloc here (ffxFsr2ContextCreate hasn't run), so Fsr2DestroyContext must NOT
		// ffxFsr2ContextDestroy it -- free + null it first so that call is skipped; it then frees scratch
		free( fsr2Ctx );
		fsr2Ctx = NULL;
		Fsr2DestroyContext( true );
		return false;
	}

	FfxFsr2ContextDescription desc = {};
	FfxErrorCode err = ffxFsr2GetInterfaceVK( &desc.callbacks, fsr2Scratch, scratchSize, physical, vkGetDeviceProcAddr );
	if ( err != FFX_OK ) {
		common->Warning( "FSR2: ffxFsr2GetInterfaceVK failed (code %d)", (int)err );
		// still a raw malloc (context not created yet): free + null so Fsr2DestroyContext skips the
		// ffxFsr2ContextDestroy on an uninitialised context and just releases scratch
		free( fsr2Ctx );
		fsr2Ctx = NULL;
		Fsr2DestroyContext( true );
		return false;
	}
	desc.device = ffxGetDeviceVK( device );
	// sub-native (r_renderScale): render < display; the context is rebuilt on any size change, so
	// maxRenderSize is exactly the render size (no headroom to size internal buffers for)
	desc.maxRenderSize.width = (uint32_t)rw;
	desc.maxRenderSize.height = (uint32_t)rh;
	desc.displaySize.width = (uint32_t)dw;
	desc.displaySize.height = (uint32_t)dh;
	// Plan-verified flags: un-tonemapped linear HDR input, D3's far-plane-at-infinity
	// non-reversed depth, FSR2's own auto-exposure (the engine's eye adaptation runs
	// AFTER the resolve and is unaffected). NO jitter-cancellation flag: A2 already
	// subtracts the jitter from the velocity buffer.
	desc.flags = FFX_FSR2_ENABLE_HIGH_DYNAMIC_RANGE | FFX_FSR2_ENABLE_DEPTH_INFINITE | FFX_FSR2_ENABLE_AUTO_EXPOSURE;
	err = ffxFsr2ContextCreate( fsr2Ctx, &desc );
	if ( err != FFX_OK ) {
		common->Warning( "FSR2: ffxFsr2ContextCreate failed (code %d)", (int)err );
		Fsr2DestroyContext( true );
		return false;
	}

	// display-res output UAV (the one external write FSR2 makes) + its copy source role
	VkImageCreateInfo ici = {};
	ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
	ici.imageType = VK_IMAGE_TYPE_2D;
	ici.format = VK_FORMAT_R16G16B16A16_SFLOAT;
	ici.extent = { (uint32_t)dw, (uint32_t)dh, 1 };		// the output is DISPLAY size
	ici.mipLevels = 1;
	ici.arrayLayers = 1;
	ici.samples = VK_SAMPLE_COUNT_1_BIT;
	ici.tiling = VK_IMAGE_TILING_OPTIMAL;
	ici.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
	ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	VmaAllocationCreateInfo aci = {};
	aci.usage = VMA_MEMORY_USAGE_AUTO;
	if ( !vkCheck( vmaCreateImage( vma, &ici, &aci, &fsr2Out, &fsr2OutAlloc, NULL ), "vmaCreateImage(FSR2 output)" ) ) {
		Fsr2DestroyContext( true );
		return false;
	}
	VkImageViewCreateInfo vwi = {};
	vwi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
	vwi.image = fsr2Out;
	vwi.viewType = VK_IMAGE_VIEW_TYPE_2D;
	vwi.format = VK_FORMAT_R16G16B16A16_SFLOAT;
	vwi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	vwi.subresourceRange.levelCount = 1;
	vwi.subresourceRange.layerCount = 1;
	if ( !vkCheck( vkCreateImageView( device, &vwi, NULL, &fsr2OutView ), "vkCreateImageView(FSR2 output)" ) ) {
		Fsr2DestroyContext( true );
		return false;
	}

	// R8 reactive mask (R1/D): written by FSR2's autogen pass (UAV), read by the dispatch.
	// Created with the context so it always matches the render size; its absence simply
	// disables the reactive path (RunFsr2 guards on it).
	ici.format = VK_FORMAT_R8_UNORM;
	ici.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
	ici.extent = { (uint32_t)rw, (uint32_t)rh, 1 };		// the reactive mask is a RENDER-size input
	if ( !vkCheck( vmaCreateImage( vma, &ici, &aci, &fsr2Reactive, &fsr2ReactiveAlloc, NULL ), "vmaCreateImage(FSR2 reactive)" ) ) {
		Fsr2DestroyContext( true );
		return false;
	}
	vwi.image = fsr2Reactive;
	vwi.format = VK_FORMAT_R8_UNORM;
	if ( !vkCheck( vkCreateImageView( device, &vwi, NULL, &fsr2ReactiveView ), "vkCreateImageView(FSR2 reactive)" ) ) {
		Fsr2DestroyContext( true );
		return false;
	}
	fsr2ReactiveWritten = false;

	fsr2W = rw;
	fsr2H = rh;
	fsr2DispW = dw;
	fsr2DispH = dh;
	fsr2OutWritten = false;
	fsr2FirstDispatch = true;
	if ( rw == dw && rh == dh ) {
		common->Printf( "FSR2: context created (Native-AA %dx%d, scratch %zu KB)\n", rw, rh, scratchSize / 1024 );
	} else {
		common->Printf( "FSR2: context created (render %dx%d -> display %dx%d, %.0f%%, scratch %zu KB)\n",
			rw, rh, dw, dh, 100.0f * (float)rw / (float)dw, scratchSize / 1024 );
	}
	return true;
}

/*
====================
VulkanBackend::Fsr2CaptureOpaque

R1/D: snapshot the scene color at the opaque/translucent split as the auto-reactive
mask's "opaque only" input. A straight vkCmdCopyImage in storage orientation — the
M5 CopyFramebufferToImage capture is y-FLIPPED (GL bottom-up) and would row-mismatch
the reactive comparison. Suspends the scene pass exactly like BeginTargetPass.
====================
*/
void VulkanBackend::Fsr2CaptureOpaque( RenderTargetHandle sceneRT ) {
	if ( device == VK_NULL_HANDLE || !frameOpen || skipFrame ) {
		return;
	}
	RenderTarget *scene = LookupTarget( sceneRT );
	if ( scene == NULL || !scene->colorTarget || scene->colorFormat[0] != VK_FORMAT_R16G16B16A16_SFLOAT ) {
		return;
	}

	// (re)create the snapshot image on first use / size change; sized to the scene target,
	// independent of the FSR2 context (the capture happens mid-view, before RunFsr2 may
	// have created the context on the first frame)
	if ( fsr2Opaque == VK_NULL_HANDLE || fsr2OpaqueW != scene->w || fsr2OpaqueH != scene->h ) {
		if ( fsr2OpaqueView != VK_NULL_HANDLE || fsr2Opaque != VK_NULL_HANDLE ) {
			retiredImages[frameIndex].push_back( { fsr2Opaque, fsr2OpaqueAlloc, fsr2OpaqueView } );
			fsr2Opaque = VK_NULL_HANDLE; fsr2OpaqueAlloc = NULL; fsr2OpaqueView = VK_NULL_HANDLE;
		}
		VkImageCreateInfo ici = {};
		ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
		ici.imageType = VK_IMAGE_TYPE_2D;
		ici.format = VK_FORMAT_R16G16B16A16_SFLOAT;
		ici.extent = { (uint32_t)scene->w, (uint32_t)scene->h, 1 };
		ici.mipLevels = 1;
		ici.arrayLayers = 1;
		ici.samples = VK_SAMPLE_COUNT_1_BIT;
		ici.tiling = VK_IMAGE_TILING_OPTIMAL;
		ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
		ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		VmaAllocationCreateInfo aci = {};
		aci.usage = VMA_MEMORY_USAGE_AUTO;
		if ( !vkCheck( vmaCreateImage( vma, &ici, &aci, &fsr2Opaque, &fsr2OpaqueAlloc, NULL ), "vmaCreateImage(FSR2 opaque)" ) ) {
			fsr2Opaque = VK_NULL_HANDLE;
			return;
		}
		VkImageViewCreateInfo vwi = {};
		vwi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
		vwi.image = fsr2Opaque;
		vwi.viewType = VK_IMAGE_VIEW_TYPE_2D;
		vwi.format = VK_FORMAT_R16G16B16A16_SFLOAT;
		vwi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		vwi.subresourceRange.levelCount = 1;
		vwi.subresourceRange.layerCount = 1;
		if ( !vkCheck( vkCreateImageView( device, &vwi, NULL, &fsr2OpaqueView ), "vkCreateImageView(FSR2 opaque)" ) ) {
			vmaDestroyImage( vma, fsr2Opaque, fsr2OpaqueAlloc );
			fsr2Opaque = VK_NULL_HANDLE; fsr2OpaqueAlloc = NULL;
			return;
		}
		fsr2OpaqueW = scene->w;
		fsr2OpaqueH = scene->h;
		fsr2OpaqueWritten = false;
	}

	VkCommandBuffer cb = frames[frameIndex].cb;
	if ( insideScenePass ) {
		vkCmdEndRenderPass( cb );		// scene pass resumes on the next Draw (EnsureScenePass)
		insideScenePass = false;
	}
	if ( insideTargetPass ) {
		return;		// mid-target-pass capture would corrupt the pass; caller error
	}

	// scene color SHADER_READ_ONLY -> TRANSFER_SRC, snapshot -> TRANSFER_DST
	VkImageMemoryBarrier pre[2] = {};
	pre[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
	pre[0].srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
	pre[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
	pre[0].oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	pre[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
	pre[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	pre[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	pre[0].image = scene->colorImage[0];
	pre[0].subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	pre[0].subresourceRange.levelCount = 1;
	pre[0].subresourceRange.layerCount = 1;
	pre[1] = pre[0];
	pre[1].srcAccessMask = fsr2OpaqueWritten ? VK_ACCESS_SHADER_READ_BIT : 0;
	pre[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	pre[1].oldLayout = fsr2OpaqueWritten ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
	pre[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	pre[1].image = fsr2Opaque;
	vkCmdPipelineBarrier( cb,
		VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT
			| VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
		VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 2, pre );

	VkImageCopy region = {};
	region.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	region.srcSubresource.layerCount = 1;
	region.dstSubresource = region.srcSubresource;
	region.extent = { (uint32_t)scene->w, (uint32_t)scene->h, 1 };
	vkCmdCopyImage( cb, scene->colorImage[0], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
		fsr2Opaque, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region );

	// both back to SHADER_READ_ONLY (the between-pass resting layout / the SRV state the
	// reactive autogen pass declares)
	VkImageMemoryBarrier post[2] = {};
	post[0] = pre[0];
	post[0].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
	post[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
	post[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
	post[0].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	post[1] = pre[1];
	post[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	post[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
	post[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	post[1].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	vkCmdPipelineBarrier( cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
		VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT
			| VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
		0, 0, NULL, 0, NULL, 2, post );

	fsr2OpaqueWritten = true;
	fsr2OpaqueValid = true;
}

// the scene, velocity and output targets of this dispatch (+ the FSR2 context at their sizes); false = nothing to do
bool VulkanBackend::UpscaleResolveInputs( const TemporalUpscaleArgs &args, fsr2Inputs_t &in ) {
	RenderTarget *scene = LookupTarget( args.sceneRT );
	// velocity source: the standalone 3-MRT target's attachment 2, or the merged prepass's
	// velocity attachment when the merge carried it this view (same RG16F contract; the
	// merged handle is a pseudo-handle with no targetTable entry, so LookupTarget can't see it)
	VkImage velImage = VK_NULL_HANDLE;
	VkImageView velView = VK_NULL_HANDLE;
	int velW = 0, velH = 0;
	if ( args.velocityRT != 0 && args.velocityRT == mergeNormalTarget && mergeNormalVel ) {
		velImage = mergeVelImage;
		velView = mergeVelView;
		velW = mergeNormalW;
		velH = mergeNormalH;
	} else {
		RenderTarget *vel = LookupTarget( args.velocityRT );
		if ( vel != NULL && vel->colorCount >= 3 && vel->colorFormat[2] == VK_FORMAT_R16G16_SFLOAT ) {
			velImage = vel->colorImage[2];
			velView = vel->colorSampleView[2] != VK_NULL_HANDLE ? vel->colorSampleView[2] : vel->colorView[2];
			velW = vel->w;
			velH = vel->h;
		}
	}
	if ( scene == NULL || !scene->colorTarget || !scene->hasDepth
	     || scene->colorFormat[0] != VK_FORMAT_R16G16B16A16_SFLOAT
	     || velImage == VK_NULL_HANDLE || velW != scene->w || velH != scene->h ) {
		return false;
	}
	// sub-native: the upscaled output goes to the caller's display-size composite; without one
	// it is copied back over the scene (Native-AA, render == display) exactly as before
	RenderTarget *out = ( args.outputRT != 0 ) ? LookupTarget( args.outputRT ) : NULL;
	if ( args.outputRT != 0 && ( out == NULL || !out->colorTarget
	                             || out->colorFormat[0] != VK_FORMAT_R16G16B16A16_SFLOAT
	                             || out->w < scene->w || out->h < scene->h ) ) {
		return false;
	}
	const uint32_t dw = out ? (uint32_t)out->w : (uint32_t)scene->w;
	const uint32_t dh = out ? (uint32_t)out->h : (uint32_t)scene->h;
	in.scene = scene;	in.out = out;	in.velImage = velImage;	in.velView = velView;	in.dw = dw;	in.dh = dh;
	return true;
}

bool VulkanBackend::Fsr2ResolveInputs( const TemporalUpscaleArgs &args, fsr2Inputs_t &in ) {
	return UpscaleResolveInputs( args, in ) && Fsr2EnsureContext( in.scene->w, in.scene->h, (int)in.dw, (int)in.dh );
}

// the depth-only-aspect sampled view of the scene target's depth-stencil image
bool VulkanBackend::Fsr2EnsureDepthView( const RenderTarget *scene ) {
	// depth-only-aspect sampled view of the scene target's combined depth-stencil image,
	// rebuilt when the target reallocs (dsImage changes); the old view is retired on the
	// frame-slot fence like every mid-frame image teardown
	if ( fsr2DepthView == VK_NULL_HANDLE || fsr2DepthSrc != scene->dsImage ) {
		if ( fsr2DepthView != VK_NULL_HANDLE ) {
			retiredImages[frameIndex].push_back( { VK_NULL_HANDLE, NULL, fsr2DepthView } );
			fsr2DepthView = VK_NULL_HANDLE;
		}
		VkImageViewCreateInfo dvi = {};
		dvi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
		dvi.image = scene->dsImage;
		dvi.viewType = VK_IMAGE_VIEW_TYPE_2D;
		dvi.format = sceneDepthFormat;
		dvi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
		dvi.subresourceRange.levelCount = 1;
		dvi.subresourceRange.layerCount = 1;
		if ( !vkCheck( vkCreateImageView( device, &dvi, NULL, &fsr2DepthView ), "vkCreateImageView(FSR2 depth)" ) ) {
			return false;
		}
		fsr2DepthSrc = scene->dsImage;
	}
	return true;
}

// the pre-dispatch layouts: depth to sampled, the output to GENERAL (pre[0] is the depth barrier the failure path reuses)
void VulkanBackend::UpscalePreBarriers( VkCommandBuffer cb, const RenderTarget *scene, VkImage outImage, bool outWritten, VkImageMemoryBarrier pre[2] ) {
	// Pre-dispatch layouts. Color + velocity attachments already rest in
	// SHADER_READ_ONLY between passes (their render passes' finalLayout), which is
	// exactly FFX_RESOURCE_STATE_COMPUTE_READ's layout — declared as such below, so
	// FSR2's own barriers on them are same-layout no-ops. Depth sits in
	// DEPTH_STENCIL_ATTACHMENT_OPTIMAL and must round-trip; the output enters as a
	// discardable UAV (UNDEFINED on first use / TRANSFER_SRC after a copy-back).
	memset( pre, 0, sizeof( VkImageMemoryBarrier ) * 2 );
	pre[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
	pre[0].srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
	pre[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
	pre[0].oldLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
	pre[0].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	pre[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	pre[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	pre[0].image = scene->dsImage;
	pre[0].subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
	pre[0].subresourceRange.levelCount = 1;
	pre[0].subresourceRange.layerCount = 1;
	pre[1] = pre[0];
	pre[1].srcAccessMask = outWritten ? VK_ACCESS_TRANSFER_READ_BIT : 0;
	pre[1].dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
	pre[1].oldLayout = outWritten ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
	pre[1].newLayout = VK_IMAGE_LAYOUT_GENERAL;
	pre[1].image = outImage;
	pre[1].subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	vkCmdPipelineBarrier( cb,
		VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
		VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, NULL, 0, NULL, 2, pre );
}

// R1/D auto-reactive: the reactive mask from opaque-vs-final, fed to the dispatch when it generates
void VulkanBackend::Fsr2GenerateReactive( VkCommandBuffer cb, const TemporalUpscaleArgs &args, FfxFsr2DispatchDescription &dd, uint32_t w, uint32_t h ) {
	// R1/D auto-reactive: generate the reactive mask from opaque-vs-final before the main
	// dispatch. Where translucent/additive content diverges from the opaque snapshot
	// (particles, muzzle flashes, GUI screens), FSR2 trusts history less — killing ghost
	// trails at the cost of accumulation there. Skipped unless this frame captured the
	// opaque snapshot (Fsr2CaptureOpaque) and the caller enabled it (reactiveScale >= 0).
	if ( args.reactiveScale >= 0.0f && fsr2OpaqueValid
	     && fsr2Opaque != VK_NULL_HANDLE && fsr2Reactive != VK_NULL_HANDLE
	     && fsr2OpaqueW == (int)w && fsr2OpaqueH == (int)h ) {
		VkImageMemoryBarrier rb = {};
		rb.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		rb.srcAccessMask = fsr2ReactiveWritten ? VK_ACCESS_SHADER_READ_BIT : 0;
		rb.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
		rb.oldLayout = fsr2ReactiveWritten ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
		rb.newLayout = VK_IMAGE_LAYOUT_GENERAL;
		rb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		rb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		rb.image = fsr2Reactive;
		rb.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		rb.subresourceRange.levelCount = 1;
		rb.subresourceRange.layerCount = 1;
		vkCmdPipelineBarrier( cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
			VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &rb );

		FfxFsr2GenerateReactiveDescription gr = {};
		gr.commandList = dd.commandList;
		gr.colorOpaqueOnly = ffxGetTextureResourceVK( fsr2Ctx, fsr2Opaque, fsr2OpaqueView,
			w, h, VK_FORMAT_R16G16B16A16_SFLOAT, L"FSR2_OpaqueOnly", FFX_RESOURCE_STATE_COMPUTE_READ );
		gr.colorPreUpscale = dd.color;
		gr.outReactive = ffxGetTextureResourceVK( fsr2Ctx, fsr2Reactive, fsr2ReactiveView,
			w, h, VK_FORMAT_R8_UNORM, L"FSR2_Reactive", FFX_RESOURCE_STATE_UNORDERED_ACCESS );
		gr.renderSize.width = w;
		gr.renderSize.height = h;
		gr.scale = args.reactiveScale;
		// AMD reference defaults: binary mask (threshold 0.2 -> 0.9) over the per-channel
		// max delta, compared in tonemapped space so HDR fireballs don't saturate the test
		gr.cutoffThreshold = 0.2f;
		gr.binaryValue = 0.9f;
		gr.flags = FFX_FSR2_AUTOREACTIVEFLAGS_APPLY_TONEMAP
		         | FFX_FSR2_AUTOREACTIVEFLAGS_APPLY_THRESHOLD
		         | FFX_FSR2_AUTOREACTIVEFLAGS_USE_COMPONENTS_MAX;
		const FfxErrorCode grErr = ffxFsr2ContextGenerateReactiveMask( fsr2Ctx, &gr );
		if ( grErr == FFX_OK ) {
			// dispatch reads it as an SRV; declared UAV so FSR2's own barrier does the transition
			dd.reactive = ffxGetTextureResourceVK( fsr2Ctx, fsr2Reactive, fsr2ReactiveView,
				w, h, VK_FORMAT_R8_UNORM, L"FSR2_Reactive", FFX_RESOURCE_STATE_UNORDERED_ACCESS );
			fsr2ReactiveWritten = true;		// FSR2 leaves it SHADER_READ_ONLY after the SRV barrier
		} else {
			// mask generation failed: the rb barrier already moved fsr2Reactive to GENERAL, so the
			// written-flag must not claim SHADER_READ_ONLY next frame (the mask is regenerated anyway)
			fsr2ReactiveWritten = false;
		}
	}
}

// the dispatch's scalar parameters: motion-vector scale, jitter, sharpening, timing, camera
void VulkanBackend::Fsr2DispatchParms( const TemporalUpscaleArgs &args, FfxFsr2DispatchDescription &dd, uint32_t w, uint32_t h ) const {
	// Motion-vector scale, derived in the plan (docs/fsr-temporal-pipeline.md C2) and
	// verified against the vendored shaders: A2 stores (currUV - prevUV) in +Y-up UV;
	// FSR2 wants (prevUV - currUV) in top-left +Y-down UV, in PIXELS. Reversing the
	// direction negates both axes; the Y-up -> Y-down flip negates Y again, so X gets
	// -renderW and Y's two negations cancel to +renderH.
	dd.motionVectorScale.x = -(float)w;
	dd.motionVectorScale.y = (float)h;
	// Jitter: FSR2's fJitter is the CONTENT's displacement in storage pixels (top-left,
	// +y down): the accumulate pass samples the jittered input at fHrUv + fJitter/Size
	// (ffx_fsr2_accumulate.h). The engine shifts the frustum WINDOW by +jitter
	// (tr_main.cpp xmin/xmax += j), and with GL-style z_eye NEGATIVE in front the
	// (r+l)/w term flips sign after the perspective divide — so the content moves
	// OPPOSITE the applied jitter: -jx columns, and -jy in NDC+y-up = +jy rows under
	// the negative-viewport flip (row 0 = top). Hence {-jx, +jy}. (Empirically gated:
	// the inverted sign showed as micro-boiling on a static scene, 2026-08-18.)
	dd.jitterOffset.x = -args.jitterX;
	dd.jitterOffset.y = args.jitterY;
	dd.renderSize.width = w;
	dd.renderSize.height = h;
	dd.enableSharpening = args.sharpness >= 0.0f;
	dd.sharpness = args.sharpness >= 0.0f ? args.sharpness : 0.0f;
	dd.frameTimeDelta = args.frameTimeMs;
	dd.preExposure = 1.0f;
	dd.reset = args.reset || fsr2FirstDispatch;
	dd.cameraNear = args.zNear;
	dd.cameraFar = 100000.0f;					// unused with FFX_FSR2_ENABLE_DEPTH_INFINITE
	dd.cameraFovAngleVertical = args.fovYRadians;
	dd.viewSpaceToMetersFactor = 0.0254f;		// 1 Doom unit ~= 1 inch
}

// a failed dispatch: depth back to attachment layout, the written-flags cleared
void VulkanBackend::Fsr2DispatchFailed( VkCommandBuffer cb, const VkImageMemoryBarrier &depthPre, FfxErrorCode err ) {
	UpscaleDepthBack( cb, depthPre );
	common->Warning( "FSR2: dispatch failed (code %d)", (int)err );
	// fsr2Out is in GENERAL (its pre-barrier ran) and the reactive mask's layout is now
	// indeterminate; both are fully overwritten each frame, so clear the written-flags and let next
	// frame's pre-barriers start from UNDEFINED rather than a layout that no longer matches.
	fsr2OutWritten = false;
	fsr2ReactiveWritten = false;
}

// a failed upscale: depth back to attachment layout for the rest of the frame
void VulkanBackend::UpscaleDepthBack( VkCommandBuffer cb, const VkImageMemoryBarrier &depthPre ) {
	VkImageMemoryBarrier depthBack = depthPre;
	depthBack.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
	depthBack.dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
	depthBack.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	depthBack.newLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
	vkCmdPipelineBarrier( cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
		VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
		0, 0, NULL, 0, NULL, 1, &depthBack );
}

// the resolved image into the composite (sub-native) or back over the scene (Native-AA), depth back to attachment layout
void VulkanBackend::UpscaleCopyOut( VkCommandBuffer cb, const RenderTarget *scene, const RenderTarget *out, uint32_t dw, uint32_t dh, VkImage src, bool &srcWritten ) {
	// Copy the resolved image into the display-size composite (sub-native), or back over the
	// scene color (Native-AA: same size/format), and return depth to attachment layout. FSR2
	// leaves the output in GENERAL (UNORDERED_ACCESS was its last use) and the sampled inputs
	// in SHADER_READ_ONLY. The composite's previous contents are irrelevant (the copy covers
	// the whole image), so it transitions from UNDEFINED whatever it held.
	const VkImage dstImage = out ? out->colorImage[0] : scene->colorImage[0];
	VkImageMemoryBarrier toCopy[2] = {};
	toCopy[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
	toCopy[0].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
	toCopy[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
	toCopy[0].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
	toCopy[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
	toCopy[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	toCopy[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	toCopy[0].image = src;
	toCopy[0].subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	toCopy[0].subresourceRange.levelCount = 1;
	toCopy[0].subresourceRange.layerCount = 1;
	toCopy[1] = toCopy[0];
	toCopy[1].srcAccessMask = out ? 0 : VK_ACCESS_SHADER_READ_BIT;
	toCopy[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	toCopy[1].oldLayout = out ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	toCopy[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	toCopy[1].image = dstImage;
	vkCmdPipelineBarrier( cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
		0, 0, NULL, 0, NULL, 2, toCopy );

	VkImageCopy region = {};
	region.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	region.srcSubresource.layerCount = 1;
	region.dstSubresource = region.srcSubresource;
	region.extent = { dw, dh, 1 };
	vkCmdCopyImage( cb, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
		dstImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region );
	srcWritten = true;		// next frame's pre-barrier: TRANSFER_SRC -> GENERAL
	// NOTE: do NOT mark out->everWritten here. It looks right (the copy defines the composite, so
	// the next BeginPass could LOAD instead of clear and avoid a one-frame black flash when the
	// composite is first created), but under a portal-sky map two full-screen views run through this
	// same FSR2/composite path in one frame, and forcing a LOAD there leaves the sky view standing in
	// for the world ("only sky, geometry gone" with r_fsr on). The flash it would have fixed is a
	// single frame on composite (re)creation (everWritten persists across frames otherwise), which is
	// not worth the portal-sky regression. Leave the clear/load decision to BeginPass as before.

	VkImageMemoryBarrier post[3] = {};
	post[0] = toCopy[1];
	post[0].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	post[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
	post[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	post[0].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;	// the between-pass resting layout
	post[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
	post[1].srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
	post[1].dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
	post[1].oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	post[1].newLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
	post[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	post[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	post[1].image = scene->dsImage;
	post[1].subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
	post[1].subresourceRange.levelCount = 1;
	post[1].subresourceRange.layerCount = 1;
	uint32_t numPost = 2;
	if ( out != NULL && out->hasDepth && out->dsImage != VK_NULL_HANDLE ) {
		// the composite becomes the frame target from here on and the resumed frame pass LOADS
		// its depth-stencil, so it must rest in attachment layout; its contents are irrelevant
		// (nothing after the upscale depth-tests against the scene), so transition from UNDEFINED
		post[2] = post[1];
		post[2].srcAccessMask = 0;
		post[2].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		post[2].image = out->dsImage;
		numPost = 3;
	}
	vkCmdPipelineBarrier( cb,
		VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
		VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT
			| VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
		0, 0, NULL, 0, NULL, numPost, post );
}

bool VulkanBackend::RunTemporalUpscale( const TemporalUpscaleArgs &args ) {
	if ( args.upscaler == TU_FSR2 ) {
		return RunFsr2( args );
	}
	if ( args.upscaler == TU_DLSS ) {
		return RunDlss( args );
	}
	return false;
}

bool VulkanBackend::RunFsr2( const TemporalUpscaleArgs &args ) {
	if ( device == VK_NULL_HANDLE || !frameOpen || skipFrame ) {
		return false;
	}
	if ( !haveSeparateDepthStencilLayouts ) {
		// the vendored FSR2 VK backend barriers the sampled depth with a depth-only
		// aspect, which a combined depth-stencil image only allows with this feature
		if ( !fsr2WarnedNoFeature ) {
			common->Warning( "FSR2: device lacks separateDepthStencilLayouts - r_fsr unavailable" );
			fsr2WarnedNoFeature = true;
		}
		return false;
	}
	fsr2Inputs_t in;
	if ( !Fsr2ResolveInputs( args, in ) ) {
		return false;
	}
	RenderTarget *scene = in.scene;
	RenderTarget *out = in.out;
	const VkImage velImage = in.velImage;
	const VkImageView velView = in.velView;
	const uint32_t dw = in.dw, dh = in.dh;

	if ( !Fsr2EnsureDepthView( scene ) ) {
		return false;
	}

	VkCommandBuffer cb = frames[frameIndex].cb;
	// FSR2 records compute; close any open render pass (the scene pass resumes on the
	// next Draw through EnsureScenePass, same contract as BeginTargetPass)
	if ( insideScenePass ) {
		vkCmdEndRenderPass( cb );
		insideScenePass = false;
	}
	if ( insideTargetPass ) {
		return false;		// caller error: mid-target-pass dispatch would corrupt the pass
	}

	const uint32_t w = (uint32_t)scene->w, h = (uint32_t)scene->h;

	VkImageMemoryBarrier pre[2];
	UpscalePreBarriers( cb, scene, fsr2Out, fsr2OutWritten, pre );

	FfxFsr2DispatchDescription dd = {};
	dd.commandList = ffxGetCommandListVK( cb );
	dd.color = ffxGetTextureResourceVK( fsr2Ctx, scene->colorImage[0], scene->colorSampleView[0] != VK_NULL_HANDLE ? scene->colorSampleView[0] : scene->colorView[0],
		w, h, scene->colorFormat[0], L"FSR2_Color", FFX_RESOURCE_STATE_COMPUTE_READ );
	dd.depth = ffxGetTextureResourceVK( fsr2Ctx, scene->dsImage, fsr2DepthView,
		w, h, sceneDepthFormat, L"FSR2_Depth", FFX_RESOURCE_STATE_COMPUTE_READ );
	dd.motionVectors = ffxGetTextureResourceVK( fsr2Ctx, velImage, velView,
		w, h, VK_FORMAT_R16G16_SFLOAT, L"FSR2_MotionVectors", FFX_RESOURCE_STATE_COMPUTE_READ );
	dd.output = ffxGetTextureResourceVK( fsr2Ctx, fsr2Out, fsr2OutView,
		dw, dh, VK_FORMAT_R16G16B16A16_SFLOAT, L"FSR2_Output", FFX_RESOURCE_STATE_UNORDERED_ACCESS );
	// exposure/transparencyAndComposition stay null (AUTO_EXPOSURE; hand-authored T&C mask
	// is the potential V2 of increment D)

	Fsr2GenerateReactive( cb, args, dd, w, h );

	Fsr2DispatchParms( args, dd, w, h );

	const FfxErrorCode err = ffxFsr2ContextDispatch( fsr2Ctx, &dd );
	fsr2FirstDispatch = false;
	if ( err != FFX_OK ) {
		Fsr2DispatchFailed( cb, pre[0], err );
		return false;
	}

	UpscaleCopyOut( cb, scene, out, dw, dh, fsr2Out, fsr2OutWritten );

	return true;
}

/*
====================
VulkanBackend::DlssAvailable / DlssEnsureFeature / DlssDestroy / RunDlss

DLSS Super Resolution (docs/dlss.md D2): the same render-size inputs as RunFsr2 - the
HDR scene color, the depth-only view of its depth, the RG16F velocity - resolved by the
driver's NGX runtime into a display-size storage image that is then copied out exactly
like FSR2's (UpscaleCopyOut). D2 runs at native size (DLAA). The feature holds DLSS's
history and is recreated only when the render or display size changes.
====================
*/
bool VulkanBackend::DlssAvailable() {
	if ( dlssAvail < 0 ) {
		if ( device == VK_NULL_HANDLE || physical == VK_NULL_HANDLE ) {
			return false;		// asked before the device exists: answer again later
		}
		dlssAvail = 0;
		if ( !haveSeparateDepthStencilLayouts ) {
			common->Printf( "DLSS: unavailable (the device lacks separateDepthStencilLayouts) - r_dlss falls back to r_fsr\n" );
		} else if ( ngx.Init( instance, physical, device ) ) {
			int initResult = 0;
			if ( ngx.SuperResolutionAvailable( &initResult ) ) {
				dlssAvail = 1;
				common->Printf( "DLSS: Super Resolution ready (r_dlssPreset 0 = %s on this GPU)\n",
					DlssResolvedPreset() == dudeNgx::SR_PRESET_K ? "K for every mode (RTX 20/30)" : "the library's default per mode (RTX 40 and newer)" );
			} else {
				common->Printf( "DLSS: Super Resolution unavailable (init result 0x%08x) - NVIDIA's " NGX_DLSS_LIBRARY_NAME " is not next to the dude executable (dlssDownload fetches it); r_dlss falls back to r_fsr except where Ray Reconstruction runs (r_dlssRR on the Path Tracing tier)\n", (unsigned)initResult );
			}
		} else {
			common->Printf( "DLSS: r_dlss falls back to r_fsr\n" );
		}
	}
	return dlssAvail == 1;
}

// r_dlssMode -> the driver's quality value (0 DLAA, 1 Quality, 2 Balanced, 3 Performance, 4 Ultra Performance,
// 5 Custom). Custom is a Quality feature at the r_renderScale size: the driver takes any render size in Quality's
// range (probe 2026-12-14: 1280x720..2560x1440 at 1440p, a 1920x1080 feature creates fine). There is no fixed
// mode in between: the API's "Ultra Quality" value is unsupported (no recommended size, creation refused).
static const int DLSS_MODE_CUSTOM = 5;
static dudeNgx::QualityMode DlssQualityForMode( int mode ) {
	static const dudeNgx::QualityMode modes[6] = {
		dudeNgx::QUALITY_DLAA, dudeNgx::QUALITY_QUALITY, dudeNgx::QUALITY_BALANCED,
		dudeNgx::QUALITY_PERFORMANCE, dudeNgx::QUALITY_ULTRA_PERFORMANCE, dudeNgx::QUALITY_QUALITY
	};
	return modes[ idMath::ClampInt( 0, 5, mode ) ];
}

static const char *DlssModeName( int mode ) {
	static const char *names[6] = { "DLAA", "Quality", "Balanced", "Performance", "Ultra Performance", "Custom" };
	return names[ idMath::ClampInt( 0, 5, mode ) ];
}

dudeNgx::SrPreset VulkanBackend::DlssResolvedPreset() const {
	switch ( r_dlssPreset.GetInteger() ) {
		case 1: return dudeNgx::SR_PRESET_K;
		case 2: return dudeNgx::SR_PRESET_L;
		case 3: return dudeNgx::SR_PRESET_M;
		default: break;
	}
	// auto. NVIDIA's guide: the second-generation models (L, M - the library's defaults for Ultra Performance /
	// Performance) run best on RTX 40 and newer; on RTX 20/30 they cost about twice K. NVIDIA PCI device ids
	// from 0x2600 up are Ada (AD10x) and newer; Turing (0x1Exx-0x21xx) and Ampere (0x22xx-0x25xx) sit below.
	const bool rtx40OrNewer = physProps.vendorID == 0x10DE && physProps.deviceID >= 0x2600;
	return rtx40OrNewer ? dudeNgx::SR_PRESET_DEFAULT : dudeNgx::SR_PRESET_K;
}

bool VulkanBackend::DlssFeatureStale() const {
	if ( dlssFeature == NULL ) {
		return false;
	}
	const int preset = dlssIsRR ? (int)RrResolvedPreset() : (int)DlssResolvedPreset();
	return dlssQuality != (int)DlssQualityForMode( r_dlssMode.GetInteger() ) || dlssPreset != preset
		|| dlssIsRR != r_dlssRR.GetBool();		// RR2: r_dlssRR flipped (RunDlss would swap it mid-frame otherwise)
}

dudeNgx::RrPreset VulkanBackend::RrResolvedPreset() const {
	switch ( r_dlssRRPreset.GetInteger() ) {
		case 1: return dudeNgx::RR_PRESET_D;
		case 2: return dudeNgx::RR_PRESET_E;
		case 3: return dudeNgx::RR_PRESET_F;
		default: return dudeNgx::RR_PRESET_DEFAULT;
	}
}

// The NGX runtime started on this device but Super Resolution did not report available: on a device NGX accepts,
// that is the missing model library (docs/dlss.md, "Downloading the library"). The same separateDepthStencilLayouts
// gate as DlssAvailable, so a device DLSS could never run on is not offered the download.
bool VulkanBackend::DlssLibraryMissing() {
	if ( device == VK_NULL_HANDLE || !haveSeparateDepthStencilLayouts ) {
		return false;
	}
	return !DlssAvailable() && ngx.Initialized();
}

// After DUDE placed the model library: release any feature, shut NGX down and let the next DlssAvailable /
// RayReconstructionAvailable start it again, which makes the driver look for feature libraries afresh. The core
// stays loaded and the device keeps the extensions NGX needs, so only the per-device state resets.
bool VulkanBackend::DlssRescan() {
	if ( device == VK_NULL_HANDLE ) {
		return true;
	}
	if ( frameOpen ) {
		return false;		// mid-frame: the caller retries between frames
	}
	vkDeviceWaitIdle( device );
	DlssDestroy( true );
	const bool ready = ngx.DeviceReady();
	ngx.Shutdown( device );
	ngx.SetDeviceReady( ready );
	dlssAvail = -1;
	rrAvail = -1;
	dlssSizeKey[2] = -1;
	return true;
}

// Ray Reconstruction is the driver's built-in library (no player file). It rides the DLSS path (r_dlss: render size, jitter,
// motion vectors, resolve) but not the Super Resolution library: without that library, R_TemporalUpscaler still picks DLSS
// on the frames RR runs (docs/dlss-ray-reconstruction.md, "RR without the SR library")
bool VulkanBackend::RayReconstructionAvailable() {
	if ( rrAvail < 0 ) {
		if ( device == VK_NULL_HANDLE || physical == VK_NULL_HANDLE ) {
			return false;		// asked before the device exists: answer again later
		}
		DlssAvailable();		// starts NGX once (and reports Super Resolution's state)
		rrAvail = 0;
		int initResult = 0;
		if ( !haveSeparateDepthStencilLayouts || !ngx.Init( instance, physical, device ) ) {
			common->Printf( "DLSS Ray Reconstruction: unavailable (no DLSS runtime on this device, see above)\n" );
		} else if ( ngx.RayReconstructionAvailable( &initResult ) ) {
			rrAvail = 1;
			common->Printf( "DLSS Ray Reconstruction: ready (the driver's built-in library)\n" );
		} else {
			common->Printf( "DLSS Ray Reconstruction: unavailable (init result 0x%08x) - r_dlssRR stays off\n", (unsigned)initResult );
		}
	}
	return rrAvail == 1;
}

bool VulkanBackend::DlssRenderSize( int displayW, int displayH, int mode, int &w, int &h ) {
	w = displayW;
	h = displayH;
	if ( mode <= 0 ) {
		return true;		// DLAA: the display size
	}
	// Super Resolution's size table; without the SR library, Ray Reconstruction's own (the frames RR runs, R_TemporalUpscaler)
	const int table = ( dlssAvail == 1 ) ? 0 : ( rrAvail == 1 ) ? 1 : -1;
	if ( table < 0 ) {
		return false;
	}
	const float scale = idMath::ClampFloat( 0.5f, 1.0f, r_renderScale.GetFloat() );
	const int scaleKey = ( mode == DLSS_MODE_CUSTOM ) ? (int)( scale * 1000.0f + 0.5f ) : 0;
	if ( dlssSizeKey[0] != displayW || dlssSizeKey[1] != displayH || dlssSizeKey[2] != mode || dlssSizeKey[3] != scaleKey
	     || dlssSizeKey[4] != table ) {
		unsigned rw = 0, rh = 0, minW = 0, minH = 0;
		const bool sized = ( table == 0 )
			? ngx.OptimalRenderSize( (unsigned)displayW, (unsigned)displayH, DlssQualityForMode( mode ), &rw, &rh, &minW, &minH )
			: ngx.RayReconstructionRenderSize( (unsigned)displayW, (unsigned)displayH, DlssQualityForMode( mode ), &rw, &rh, &minW, &minH );
		if ( !sized ) {
			return false;	// no recommendation: asked again next frame
		}
		if ( mode == DLSS_MODE_CUSTOM ) {
			// r_renderScale, rounded as FSR2 rounds it, kept inside the sizes the Quality feature accepts
			rw = (unsigned)idMath::ClampInt( (int)minW, displayW, (int)floorf( (float)displayW * scale + 0.5f ) );
			rh = (unsigned)idMath::ClampInt( (int)minH, displayH, (int)floorf( (float)displayH * scale + 0.5f ) );
		}
		dlssSizeKey[0] = displayW;	dlssSizeKey[1] = displayH;	dlssSizeKey[2] = mode;	dlssSizeKey[3] = scaleKey;	dlssSizeKey[4] = table;
		dlssSizeW = (int)rw;		dlssSizeH = (int)rh;
	}
	w = dlssSizeW;
	h = dlssSizeH;
	return true;
}

bool VulkanBackend::DlssEnsureFeature( VkCommandBuffer cb, uint32_t rw, uint32_t rh, uint32_t dw, uint32_t dh, bool rr ) {
	const int mode = r_dlssMode.GetInteger();
	const dudeNgx::QualityMode quality = DlssQualityForMode( mode );
	const dudeNgx::SrPreset preset = DlssResolvedPreset();
	const dudeNgx::RrPreset rrPreset = RrResolvedPreset();
	const int presetValue = rr ? (int)rrPreset : (int)preset;
	if ( dlssFeature != NULL && dlssRW == rw && dlssRH == rh && dlssDW == dw && dlssDH == dh
	     && dlssQuality == (int)quality && dlssPreset == presetValue && dlssIsRR == rr ) {
		return true;
	}
	DlssDestroy( false );		// size / mode / model / SR <-> RR changed (or first use)

	const int flags = dudeNgx::FLAG_HDR_INPUT | dudeNgx::FLAG_LOW_RES_MOTION_VECTORS | dudeNgx::FLAG_AUTO_EXPOSURE;
	dudeNgx::Result r = 0;
	if ( rr ) {
		// RR2 (docs/dlss-ray-reconstruction.md): depth-buffer depth like SR, roughness packed in the guide normals' w
		dlssFeature = ngx.CreateRayReconstruction( device, cb, rw, rh, dw, dh, quality, rrPreset, flags, true, true, &r );
		if ( dlssFeature == NULL ) {
			// no retry every frame: r_dlssRR falls back to Super Resolution (or, without its library, r_fsr) from the next frame
			common->Warning( "DLSS: creating Ray Reconstruction %ux%u -> %ux%u failed (0x%08x) - r_dlssRR falls back to Super Resolution or r_fsr", rw, rh, dw, dh, (unsigned)r );
			rrAvail = 0;
			return false;
		}
		static const char *rrNames[] = { "D", "E", "F" };
		common->Printf( "DLSS Ray Reconstruction: %s %ux%u -> %ux%u, model %s\n", DlssModeName( mode ), rw, rh, dw, dh,
			rrPreset == dudeNgx::RR_PRESET_DEFAULT ? "- (the library's default)" : rrNames[ rrPreset - dudeNgx::RR_PRESET_D ] );
	} else {
		dlssFeature = ngx.CreateSuperResolution( device, cb, rw, rh, dw, dh, quality, preset, flags, &r );
		if ( dlssFeature == NULL ) {
			// no retry every frame: the selector falls back to r_fsr from the next frame
			common->Warning( "DLSS: creating Super Resolution %ux%u -> %ux%u failed (0x%08x) - r_dlss falls back to r_fsr", rw, rh, dw, dh, (unsigned)r );
			dlssAvail = 0;
			return false;
		}
		static const char presetNames[] = "KLM";
		common->Printf( "DLSS: %s %ux%u -> %ux%u, model %c%s\n", DlssModeName( mode ), rw, rh, dw, dh,
			preset == dudeNgx::SR_PRESET_DEFAULT ? '-' : presetNames[ preset - dudeNgx::SR_PRESET_K ],
			preset == dudeNgx::SR_PRESET_DEFAULT ? " (the library's default for the mode)" : "" );
	}

	// display-size output the driver writes (storage) + its copy source role, like fsr2Out
	VkImageCreateInfo ici = {};
	ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
	ici.imageType = VK_IMAGE_TYPE_2D;
	ici.format = VK_FORMAT_R16G16B16A16_SFLOAT;
	ici.extent = { dw, dh, 1 };
	ici.mipLevels = 1;
	ici.arrayLayers = 1;
	ici.samples = VK_SAMPLE_COUNT_1_BIT;
	ici.tiling = VK_IMAGE_TILING_OPTIMAL;
	ici.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
	ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	VmaAllocationCreateInfo aci = {};
	aci.usage = VMA_MEMORY_USAGE_AUTO;
	if ( !vkCheck( vmaCreateImage( vma, &ici, &aci, &dlssOut, &dlssOutAlloc, NULL ), "vmaCreateImage(DLSS output)" ) ) {
		DlssDestroy( false );
		return false;
	}
	VkImageViewCreateInfo vwi = {};
	vwi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
	vwi.image = dlssOut;
	vwi.viewType = VK_IMAGE_VIEW_TYPE_2D;
	vwi.format = VK_FORMAT_R16G16B16A16_SFLOAT;
	vwi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	vwi.subresourceRange.levelCount = 1;
	vwi.subresourceRange.layerCount = 1;
	if ( !vkCheck( vkCreateImageView( device, &vwi, NULL, &dlssOutView ), "vkCreateImageView(DLSS output)" ) ) {
		DlssDestroy( false );
		return false;
	}
	dlssRW = rw;	dlssRH = rh;	dlssDW = dw;	dlssDH = dh;
	dlssQuality = (int)quality;	dlssPreset = presetValue;	dlssIsRR = rr;
	dlssOutWritten = false;
	dlssFirstEval = true;
	return true;
}

void VulkanBackend::DlssDestroy( bool deviceIdle ) {
	if ( dlssFeature != NULL ) {
		if ( !deviceIdle && device != VK_NULL_HANDLE ) {
			vkDeviceWaitIdle( device );		// the feature's history / pipelines may still be in use by in-flight frames
		}
		ngx.Release( dlssFeature );
		dlssFeature = NULL;
	}
	// mid-frame (a size change inside RunDlss): retire on the slot fence like fsr2Out; between frames destroy now
	if ( frameOpen && !skipFrame ) {
		if ( dlssOut || dlssOutView ) { retiredImages[frameIndex].push_back( { dlssOut, dlssOutAlloc, dlssOutView } ); }
		dlssOutView = VK_NULL_HANDLE; dlssOut = VK_NULL_HANDLE; dlssOutAlloc = NULL;
	} else {
		if ( dlssOutView != VK_NULL_HANDLE ) { vkDestroyImageView( device, dlssOutView, NULL ); dlssOutView = VK_NULL_HANDLE; }
		if ( dlssOut != VK_NULL_HANDLE )     { vmaDestroyImage( vma, dlssOut, dlssOutAlloc ); dlssOut = VK_NULL_HANDLE; dlssOutAlloc = NULL; }
	}
	dlssRW = dlssRH = dlssDW = dlssDH = 0;
	dlssQuality = dlssPreset = -1;
	dlssIsRR = false;
	dlssOutWritten = false;
	dlssFirstEval = true;
}

static dudeNgx::Resource DlssImage( VkImageView view, VkImage image, VkImageAspectFlags aspect, VkFormat format, uint32_t w, uint32_t h, bool readWrite ) {
	dudeNgx::Resource res;
	memset( &res, 0, sizeof( res ) );
	res.type = 0;		// image view
	res.r.image.view = view;
	res.r.image.image = image;
	res.r.image.range.aspectMask = aspect;
	res.r.image.range.levelCount = 1;
	res.r.image.range.layerCount = 1;
	res.r.image.format = format;
	res.r.image.width = w;
	res.r.image.height = h;
	res.readWrite = readWrite;
	return res;
}

/*
====================
VulkanBackend::DlssRRSelfTest

r_dlssRRTest (docs/dlss-ray-reconstruction.md, RR0): DLSS Ray Reconstruction from the NVIDIA driver's built-in
library, inside the engine process. NGX init, RR availability, the recommended render sizes, one feature created and
released per model preset (D, E, F, the library default), then an end-to-end validator in the spirit of r_nrdTest: a
flat camera-facing plane (constant albedo, normal, roughness, depth, no motion) whose lighting is per-pixel Bernoulli
0/1 noise re-rolled every frame (mean 0.5, variance 0.25), run through RR at DLAA for a number of frames, the output
read back. PASS = no NaN/Inf, the variance far below the input's and the mean near 0.5. No rendering effect.
====================
*/
void VulkanBackend::DlssRRSelfTest() {
	if ( physical == VK_NULL_HANDLE || device == VK_NULL_HANDLE || uploadCb == VK_NULL_HANDLE ) {
		common->Printf( "DLSS RR self-test: unavailable (no VK device)\n" );
		return;
	}
	if ( !ngx.CoreLoaded() ) {
		common->Printf( "DLSS RR self-test: FAIL - the NVIDIA driver's NGX runtime (" NGX_CORE_LIBRARY_NAME ") is not installed\n" );
		return;
	}
	if ( !ngx.DeviceReady() ) {
		common->Printf( "DLSS RR self-test: FAIL - the device was created without the NGX extensions (not an NVIDIA GPU, or the driver lacks one)\n" );
		return;
	}
	if ( !ngx.Init( instance, physical, device ) ) {
		common->Printf( "DLSS RR self-test: FAIL - NGX init (see the line above)\n" );
		return;
	}
	int initResult = 0;
	if ( !ngx.RayReconstructionAvailable( &initResult ) ) {
		common->Printf( "DLSS RR self-test: FAIL - Ray Reconstruction not available (init result 0x%08x). It is built into NVIDIA driver 620 and newer (" NGX_RR_LIBRARY_NAME ")\n", (unsigned)initResult );
		return;
	}

	// ---- the recommended render sizes for this window ----
	const unsigned outW = (unsigned)glConfig.vidWidth, outH = (unsigned)glConfig.vidHeight;
	common->Printf( "DLSS RR self-test: Ray Reconstruction available; recommended render sizes for %ux%u:\n", outW, outH );
	struct mode_t { dudeNgx::QualityMode mode; const char *name; };
	static const mode_t modes[] = {
		{ dudeNgx::QUALITY_DLAA, "DLAA" },
		{ dudeNgx::QUALITY_QUALITY, "Quality" },
		{ dudeNgx::QUALITY_BALANCED, "Balanced" },
		{ dudeNgx::QUALITY_PERFORMANCE, "Performance" },
		{ dudeNgx::QUALITY_ULTRA_PERFORMANCE, "Ultra Performance" },
	};
	unsigned rw[5], rh[5];
	for ( int i = 0; i < 5; i++ ) {
		const bool ok = ngx.RayReconstructionRenderSize( outW, outH, modes[i].mode, &rw[i], &rh[i] );
		common->Printf( "  %-17s %ux%u (%.1f%%)%s\n", modes[i].name, rw[i], rh[i], outW ? 100.0f * rw[i] / outW : 0.0f, ok ? "" : " (no recommendation)" );
	}

	// ---- one feature per preset, created and released (Quality size, depth-buffer depth like the game will use) ----
	struct try_t { dudeNgx::RrPreset preset; const char *name; };
	static const try_t tries[] = {
		{ dudeNgx::RR_PRESET_D, "D (transformer)" },
		{ dudeNgx::RR_PRESET_E, "E (transformer)" },
		{ dudeNgx::RR_PRESET_F, "F (RR 2)" },
		{ dudeNgx::RR_PRESET_DEFAULT, "default" },
	};
	const int numTries = (int)( sizeof( tries ) / sizeof( tries[0] ) );
	const int flags = dudeNgx::FLAG_HDR_INPUT | dudeNgx::FLAG_LOW_RES_MOTION_VECTORS | dudeNgx::FLAG_AUTO_EXPOSURE;
	int created = 0;
	for ( int t = 0; t < numTries; t++ ) {
		BeginSyncUpload( "sync:DlssRRSelfTest" );
		dudeNgx::Result r = 0;
		dudeNgx::FeatureHandle *h = ngx.CreateRayReconstruction( device, uploadCb, rw[1], rh[1], outW, outH,
			dudeNgx::QUALITY_QUALITY, tries[t].preset, flags, true, false, &r );
		const bool submitted = EndSyncUpload( "DLSS RR self-test" );
		common->Printf( "  preset %-16s %ux%u -> %ux%u: %s (0x%08x)\n", tries[t].name, rw[1], rh[1], outW, outH,
			( h && submitted ) ? "created" : "FAILED", (unsigned)r );
		if ( h ) {
			ngx.Release( h );
			if ( submitted ) {
				created++;
			}
		}
	}

	// ---- the validator: synthetic guides + noisy lighting -> RR (DLAA) for FRAMES frames -> read back ----
	const int W = 256, H = 256;
	const int FRAMES = 32;
	struct TestImage {
		VkImage image = VK_NULL_HANDLE;
		VmaAllocation alloc = VK_NULL_HANDLE;
		VkImageView view = VK_NULL_HANDLE;
		VkFormat format = VK_FORMAT_UNDEFINED;
		VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
	};
	TestImage imgColor, imgDiff, imgSpec, imgNormal, imgRough, imgMv, imgDepth, imgOut;
	VkBuffer stageBuf = VK_NULL_HANDLE, readBuf = VK_NULL_HANDLE;
	VmaAllocation stageAlloc = VK_NULL_HANDLE, readAlloc = VK_NULL_HANDLE;
	void *stageMap = NULL, *readMap = NULL;
	dudeNgx::FeatureHandle *feature = NULL;
	bool ok = true;

	auto makeImage = [&]( TestImage &t, VkFormat fmt, VkImageUsageFlags usage, VkImageAspectFlags aspect ) {
		if ( !ok ) { return; }
		t.format = fmt;
		t.aspect = aspect;
		VkImageCreateInfo ici = {};
		ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
		ici.imageType = VK_IMAGE_TYPE_2D;
		ici.format = fmt;
		ici.extent = { (uint32_t)W, (uint32_t)H, 1 };
		ici.mipLevels = 1;
		ici.arrayLayers = 1;
		ici.samples = VK_SAMPLE_COUNT_1_BIT;
		ici.tiling = VK_IMAGE_TILING_OPTIMAL;
		ici.usage = usage;
		ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		VmaAllocationCreateInfo vci = {};
		vci.usage = VMA_MEMORY_USAGE_AUTO;
		if ( !vkCheck( vmaCreateImage( vma, &ici, &vci, &t.image, &t.alloc, NULL ), "vmaCreateImage(DLSS RR test)" ) ) {
			ok = false;
			return;
		}
		VkImageViewCreateInfo vwi = {};
		vwi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
		vwi.image = t.image;
		vwi.viewType = VK_IMAGE_VIEW_TYPE_2D;
		vwi.format = fmt;
		vwi.subresourceRange.aspectMask = aspect;
		vwi.subresourceRange.levelCount = 1;
		vwi.subresourceRange.layerCount = 1;
		if ( !vkCheck( vkCreateImageView( device, &vwi, NULL, &t.view ), "vkCreateImageView(DLSS RR test)" ) ) {
			ok = false;
		}
	};
	const VkImageUsageFlags inUsage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
	makeImage( imgColor,  VK_FORMAT_R16G16B16A16_SFLOAT, inUsage, VK_IMAGE_ASPECT_COLOR_BIT );	// the noisy lighting
	makeImage( imgDiff,   VK_FORMAT_R8G8B8A8_UNORM,      inUsage, VK_IMAGE_ASPECT_COLOR_BIT );	// white
	makeImage( imgSpec,   VK_FORMAT_R8G8B8A8_UNORM,      inUsage, VK_IMAGE_ASPECT_COLOR_BIT );	// dielectric 0.04
	makeImage( imgNormal, VK_FORMAT_R16G16B16A16_SFLOAT, inUsage, VK_IMAGE_ASPECT_COLOR_BIT );	// +Z, facing the camera
	makeImage( imgRough,  VK_FORMAT_R16_SFLOAT,          inUsage, VK_IMAGE_ASPECT_COLOR_BIT );	// 0.5
	makeImage( imgMv,     VK_FORMAT_R16G16_SFLOAT,       inUsage, VK_IMAGE_ASPECT_COLOR_BIT );	// no motion
	makeImage( imgDepth,  VK_FORMAT_D32_SFLOAT,          inUsage, VK_IMAGE_ASPECT_DEPTH_BIT );	// constant
	makeImage( imgOut,    VK_FORMAT_R16G16B16A16_SFLOAT,
		VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT );

	const VkDeviceSize texBytes = (VkDeviceSize)W * H * 8;		// RGBA16F
	auto makeBuffer = [&]( VkBuffer &buf, VmaAllocation &alloc, void **map, VkBufferUsageFlags usage ) {
		if ( !ok ) { return; }
		VkBufferCreateInfo bci = {};
		bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
		bci.size = texBytes;
		bci.usage = usage;
		VmaAllocationCreateInfo aci = {};
		aci.usage = VMA_MEMORY_USAGE_AUTO;
		aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
		VmaAllocationInfo info = {};
		if ( !vkCheck( vmaCreateBuffer( vma, &bci, &aci, &buf, &alloc, &info ), "vmaCreateBuffer(DLSS RR test)" ) ) {
			ok = false;
			return;
		}
		*map = info.pMappedData;
	};
	makeBuffer( stageBuf, stageAlloc, &stageMap, VK_BUFFER_USAGE_TRANSFER_SRC_BIT );
	makeBuffer( readBuf,  readAlloc,  &readMap,  VK_BUFFER_USAGE_TRANSFER_DST_BIT );

	TestImage *all[] = { &imgColor, &imgDiff, &imgSpec, &imgNormal, &imgRough, &imgMv, &imgDepth, &imgOut };
	const int numImages = (int)( sizeof( all ) / sizeof( all[0] ) );
	auto cleanup = [&]() {
		vkQueueWaitIdle( gfxQueue );
		if ( feature ) { ngx.Release( feature ); feature = NULL; }
		for ( int i = 0; i < numImages; i++ ) {
			if ( all[i]->view )  { vkDestroyImageView( device, all[i]->view, NULL ); }
			if ( all[i]->image ) { vmaDestroyImage( vma, all[i]->image, all[i]->alloc ); }
		}
		if ( stageBuf ) { vmaDestroyBuffer( vma, stageBuf, stageAlloc ); }
		if ( readBuf )  { vmaDestroyBuffer( vma, readBuf, readAlloc ); }
	};
	if ( !ok ) {
		common->Printf( "DLSS RR self-test: FAIL - test resource creation\n" );
		cleanup();
		return;
	}

	auto imageBarrier = [&]( const TestImage &t, VkImageLayout from, VkImageLayout to, VkAccessFlags srcAccess, VkAccessFlags dstAccess,
			VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage ) {
		VkImageMemoryBarrier b = {};
		b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		b.oldLayout = from;
		b.newLayout = to;
		b.srcAccessMask = srcAccess;
		b.dstAccessMask = dstAccess;
		b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		b.image = t.image;
		b.subresourceRange.aspectMask = t.aspect;
		b.subresourceRange.levelCount = 1;
		b.subresourceRange.layerCount = 1;
		vkCmdPipelineBarrier( uploadCb, srcStage, dstStage, 0, 0, NULL, 0, NULL, 1, &b );
	};

	// one-shot init: constant guides cleared and left in SHADER_READ_ONLY, the output in GENERAL, the DLAA feature created
	{
		vkQueueWaitIdle( gfxQueue );
		BeginSyncUpload( "sync:DlssRRSelfTest" );
		for ( int i = 0; i < numImages - 1; i++ ) {
			imageBarrier( *all[i], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
				VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT );
		}
		imageBarrier( imgOut, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0, VK_ACCESS_SHADER_WRITE_BIT,
			VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT );
		VkImageSubresourceRange range = {};
		range.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		range.levelCount = 1;
		range.layerCount = 1;
		auto clear = [&]( const TestImage &t, float r, float g, float b, float a ) {
			VkClearColorValue cv = {};
			cv.float32[0] = r; cv.float32[1] = g; cv.float32[2] = b; cv.float32[3] = a;
			vkCmdClearColorImage( uploadCb, t.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cv, 1, &range );
		};
		clear( imgDiff, 1.0f, 1.0f, 1.0f, 1.0f );
		clear( imgSpec, 0.04f, 0.04f, 0.04f, 1.0f );
		clear( imgNormal, 0.0f, 0.0f, 1.0f, 0.0f );
		clear( imgRough, 0.5f, 0.0f, 0.0f, 0.0f );
		clear( imgMv, 0.0f, 0.0f, 0.0f, 0.0f );
		VkClearDepthStencilValue dv = {};
		dv.depth = 0.5f;
		VkImageSubresourceRange drange = range;
		drange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
		vkCmdClearDepthStencilImage( uploadCb, imgDepth.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &dv, 1, &drange );
		for ( int i = 1; i < numImages - 1; i++ ) {		// every guide but the per-frame color
			imageBarrier( *all[i], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
				VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT );
		}
		dudeNgx::Result r = 0;
		feature = ngx.CreateRayReconstruction( device, uploadCb, W, H, W, H, dudeNgx::QUALITY_DLAA, dudeNgx::RR_PRESET_DEFAULT,
			flags, true, false, &r );
		if ( !EndSyncUpload( "DLSS RR self-test" ) || feature == NULL ) {
			common->Printf( "DLSS RR self-test: FAIL - the %dx%d DLAA validator feature (0x%08x)\n", W, H, (unsigned)r );
			cleanup();
			return;
		}
	}

	dudeNgx::Resource rColor  = DlssImage( imgColor.view,  imgColor.image,  VK_IMAGE_ASPECT_COLOR_BIT, imgColor.format,  W, H, false );
	dudeNgx::Resource rDiff   = DlssImage( imgDiff.view,   imgDiff.image,   VK_IMAGE_ASPECT_COLOR_BIT, imgDiff.format,   W, H, false );
	dudeNgx::Resource rSpec   = DlssImage( imgSpec.view,   imgSpec.image,   VK_IMAGE_ASPECT_COLOR_BIT, imgSpec.format,   W, H, false );
	dudeNgx::Resource rNormal = DlssImage( imgNormal.view, imgNormal.image, VK_IMAGE_ASPECT_COLOR_BIT, imgNormal.format, W, H, false );
	dudeNgx::Resource rRough  = DlssImage( imgRough.view,  imgRough.image,  VK_IMAGE_ASPECT_COLOR_BIT, imgRough.format,  W, H, false );
	dudeNgx::Resource rMv     = DlssImage( imgMv.view,     imgMv.image,     VK_IMAGE_ASPECT_COLOR_BIT, imgMv.format,     W, H, false );
	dudeNgx::Resource rDepth  = DlssImage( imgDepth.view,  imgDepth.image,  VK_IMAGE_ASPECT_DEPTH_BIT, imgDepth.format,  W, H, false );
	dudeNgx::Resource rOut    = DlssImage( imgOut.view,    imgOut.image,    VK_IMAGE_ASPECT_COLOR_BIT, imgOut.format,    W, H, true );

	// a plausible camera: identity world-to-view, an infinite-far perspective (fov 90, near 0.1). The matrix convention
	// the driver expects is pinned down in RR1, where the real camera feeds it; a flat test plane does not depend on it.
	float worldToView[16] = {}, viewToClip[16] = {};
	for ( int i = 0; i < 4; i++ ) {
		worldToView[i * 5] = 1.0f;
	}
	viewToClip[0] = 1.0f;
	viewToClip[5] = 1.0f;
	viewToClip[11] = -1.0f;
	viewToClip[14] = 0.1f;

	uint32_t rng = 0x12345678;
	dudeNgx::Result evalResult = 0;
	for ( int f = 0; f < FRAMES && ok; f++ ) {
		// re-roll the lighting: independent grey 0/1 realizations, mean 0.5, variance 0.25
		uint16_t *px = (uint16_t *)stageMap;
		for ( int i = 0; i < W * H; i++ ) {
			rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
			const uint16_t v = ( rng & 1 ) ? 0x3C00 : 0x0000;		// 1.0h : 0.0h
			px[i * 4 + 0] = px[i * 4 + 1] = px[i * 4 + 2] = v;
			px[i * 4 + 3] = 0x3C00;
		}

		vkQueueWaitIdle( gfxQueue );
		BeginSyncUpload( "sync:DlssRRSelfTest" );
		if ( f > 0 ) {
			imageBarrier( imgColor, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
				VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT );
		}
		VkBufferImageCopy copy = {};
		copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		copy.imageSubresource.layerCount = 1;
		copy.imageExtent = { (uint32_t)W, (uint32_t)H, 1 };
		vkCmdCopyBufferToImage( uploadCb, stageBuf, imgColor.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy );
		imageBarrier( imgColor, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
			VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT );

		dudeNgx::RrEvaluate e;
		memset( &e, 0, sizeof( e ) );
		e.color = &rColor;
		e.diffuseAlbedo = &rDiff;
		e.specularAlbedo = &rSpec;
		e.normals = &rNormal;
		e.roughness = &rRough;
		e.depth = &rDepth;
		e.motionVectors = &rMv;
		e.specularHitDistance = NULL;
		e.output = &rOut;
		e.worldToView = worldToView;
		e.viewToClip = viewToClip;
		e.mvScaleX = 1.0f;
		e.mvScaleY = 1.0f;
		e.renderW = W;
		e.renderH = H;
		e.frameTimeMs = 16.7f;
		e.reset = ( f == 0 );
		evalResult = ngx.EvaluateRayReconstruction( uploadCb, feature, e );
		if ( dudeNgx::Failed( evalResult ) || evalResult == 0 ) {
			common->Printf( "DLSS RR self-test: FAIL - evaluate (frame %d, 0x%08x)\n", f, (unsigned)evalResult );
			ok = false;
		}

		if ( ok && f == FRAMES - 1 ) {
			imageBarrier( imgOut, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
				VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT );
			vkCmdCopyImageToBuffer( uploadCb, imgOut.image, VK_IMAGE_LAYOUT_GENERAL, readBuf, 1, &copy );
			VkMemoryBarrier mb = {};
			mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
			mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
			mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
			vkCmdPipelineBarrier( uploadCb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL );
		}
		if ( !EndSyncUpload( "DLSS RR self-test" ) ) {
			common->Printf( "DLSS RR self-test: FAIL - submit (frame %d)\n", f );
			ok = false;
		}
	}
	if ( !ok ) {
		cleanup();
		return;
	}

	// ---- asserts: no NaN/Inf, the noise gone, the mean kept (the red channel; the signal is grey) ----
	const uint16_t *out = (const uint16_t *)readMap;
	double sum = 0.0, sumSq = 0.0;
	int nanCount = 0;
	const int N = W * H;
	for ( int i = 0; i < N; i++ ) {
		const float v = NrdHalfToFloat( out[i * 4] );
		if ( v != v || v > 1e30f || v < -1e30f ) {
			nanCount++;
			continue;
		}
		sum += v;
		sumSq += (double)v * v;
	}
	const int valid = N - nanCount;
	const double mean = valid > 0 ? sum / valid : 0.0;
	const double variance = valid > 0 ? sumSq / valid - mean * mean : 0.0;
	const bool passNan  = nanCount == 0;
	const bool passVar  = variance < 0.05;				// input variance 0.25 -> at least 5x lower
	const bool passMean = mean > 0.3 && mean < 0.7;		// the signal's 0.5 kept (auto-exposure may shift it a little)
	common->Printf( "DLSS RR self-test: validator %dx%d DLAA, %d frames: mean %.3f (signal 0.5), variance %.5f (input 0.25), %d NaN/Inf\n",
		W, H, FRAMES, mean, variance, nanCount );
	const bool pass = passNan && passVar && passMean && created == numTries;
	common->Printf( "DLSS RR self-test: %s - %d of %d Ray Reconstruction features created and released; validator %s\n",
		pass ? "PASS" : "FAIL", created, numTries, ( passNan && passVar && passMean ) ? "denoised the noise" : "did NOT denoise as expected" );

	cleanup();
}

bool VulkanBackend::RunDlss( const TemporalUpscaleArgs &args ) {
	if ( device == VK_NULL_HANDLE || !frameOpen || skipFrame || ( dlssAvail != 1 && rrAvail != 1 ) ) {
		return false;
	}
	fsr2Inputs_t in;
	if ( !UpscaleResolveInputs( args, in ) ) {
		return false;
	}
	RenderTarget *scene = in.scene;
	if ( !Fsr2EnsureDepthView( scene ) ) {		// the shared depth-only sampled view
		return false;
	}

	VkCommandBuffer cb = frames[frameIndex].cb;
	// NGX records compute; close any open render pass (resumed on the next Draw, as for FSR2)
	if ( insideScenePass ) {
		vkCmdEndRenderPass( cb );
		insideScenePass = false;
	}
	if ( insideTargetPass ) {
		return false;
	}

	const uint32_t w = (uint32_t)scene->w, h = (uint32_t)scene->h;
	// RR2: Ray Reconstruction when the caller built this frame's guides (r_dlssRR on the Path Tracing tier) at the render size
	RenderTarget *guides = ( args.rrGuideRT != 0 && rrAvail == 1 ) ? LookupTarget( args.rrGuideRT ) : NULL;
	if ( guides != NULL && ( guides->colorCount < 4 || guides->w != scene->w || guides->h != scene->h ) ) {
		guides = NULL;
	}
	const bool rr = guides != NULL;
	if ( !rr && dlssAvail != 1 ) {
		// Ray Reconstruction alone (no SR library) but this view built no guides: R_TemporalUpscaler picks DLSS only on
		// RR frames, so this is a transient (a cvar flipped mid-frame); the frame goes un-upscaled, the next one re-selects
		static int warned = 0;
		if ( !warned++ ) {
			common->DPrintf( "DLSS: a frame without Ray Reconstruction guides and no Super Resolution library - not upscaled\n" );
		}
		return false;
	}
	if ( !DlssEnsureFeature( cb, w, h, in.dw, in.dh, rr ) ) {
		return false;
	}

	VkImageMemoryBarrier pre[2];
	UpscalePreBarriers( cb, scene, dlssOut, dlssOutWritten, pre );

	dudeNgx::Resource color = DlssImage( scene->colorSampleView[0] != VK_NULL_HANDLE ? scene->colorSampleView[0] : scene->colorView[0],
		scene->colorImage[0], VK_IMAGE_ASPECT_COLOR_BIT, scene->colorFormat[0], w, h, false );
	dudeNgx::Resource depth = DlssImage( fsr2DepthView, scene->dsImage, VK_IMAGE_ASPECT_DEPTH_BIT, sceneDepthFormat, w, h, false );
	dudeNgx::Resource mv = DlssImage( in.velView, in.velImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_FORMAT_R16G16_SFLOAT, w, h, false );
	dudeNgx::Resource output = DlssImage( dlssOutView, dlssOut, VK_IMAGE_ASPECT_COLOR_BIT, VK_FORMAT_R16G16B16A16_SFLOAT, in.dw, in.dh, true );

	// The motion vectors and jitter use FSR2's derivation (Fsr2DispatchParms): DLSS takes the same
	// (prev - curr) motion in top-left +Y-down pixels and the same content jitter displacement in
	// render pixels (user-verified 2026-12-13: no boil on a static scene, no smear on a fast pan).
	dudeNgx::Result r = 0;
	if ( rr ) {
		// RR2: the guides rest in SHADER_READ_ONLY after their pass, like the scene colour here. Roughness is packed in the
		// normals' w (the feature was created so); the same image is handed as the roughness input too
		auto guide = [&]( int i ) {
			return DlssImage( guides->colorSampleView[i] != VK_NULL_HANDLE ? guides->colorSampleView[i] : guides->colorView[i],
				guides->colorImage[i], VK_IMAGE_ASPECT_COLOR_BIT, guides->colorFormat[i], w, h, false );
		};
		dudeNgx::Resource diffuse = guide( 0 ), normals = guide( 2 ), specular = guide( 3 );
		dudeNgx::RrEvaluate e;
		memset( &e, 0, sizeof( e ) );
		e.color = &color;
		e.depth = &depth;
		e.motionVectors = &mv;
		e.output = &output;
		e.diffuseAlbedo = &diffuse;
		e.specularAlbedo = &specular;
		e.normals = &normals;
		e.roughness = &normals;
		e.specularHitDistance = NULL;			// optional; the reflection trace stores none (docs/dlss-ray-reconstruction.md)
		e.worldToView = args.worldToView;		// the engine's column-major float[16] = row-major, row-vector (RR2 checks this)
		e.viewToClip = args.viewToClip;
		e.jitterX = -args.jitterX;				// the same jitter + motion-vector convention as Super Resolution
		e.jitterY = args.jitterY;
		e.mvScaleX = -(float)w;
		e.mvScaleY = (float)h;
		e.renderW = w;
		e.renderH = h;
		e.frameTimeMs = args.frameTimeMs;
		e.reset = args.reset || dlssFirstEval;
		r = ngx.EvaluateRayReconstruction( cb, dlssFeature, e );
	} else {
		dudeNgx::SrEvaluate e;
		memset( &e, 0, sizeof( e ) );
		e.color = &color;
		e.depth = &depth;
		e.motionVectors = &mv;
		e.output = &output;
		e.jitterX = -args.jitterX;
		e.jitterY = args.jitterY;
		e.mvScaleX = -(float)w;
		e.mvScaleY = (float)h;
		e.renderW = w;
		e.renderH = h;
		e.frameTimeMs = args.frameTimeMs;
		e.reset = args.reset || dlssFirstEval;
		r = ngx.EvaluateSuperResolution( cb, dlssFeature, e );
	}
	dlssFirstEval = false;

	// NGX bound its own pipelines / descriptors / push constants in this command buffer: forget
	// every binding the draw path caches so the resumed scene pass rebinds from scratch
	boundPipeline = VK_NULL_HANDLE;
	boundTexKey = TexSetKey{};
	boundTexSet = VK_NULL_HANDLE;
	boundIb = VK_NULL_HANDLE;
	bindlessBoundThisCb = false;
	dynStateDirty = true;

	if ( dudeNgx::Failed( r ) || r == 0 ) {
		UpscaleDepthBack( cb, pre[0] );
		dlssOutWritten = false;		// the output sits in GENERAL now; next pre-barrier starts from UNDEFINED
		if ( rr ) {
			common->Warning( "DLSS: Ray Reconstruction evaluate failed (0x%08x) - r_dlssRR falls back to Super Resolution", (unsigned)r );
			rrAvail = 0;
		} else {
			common->Warning( "DLSS: evaluate failed (0x%08x) - r_dlss falls back to r_fsr", (unsigned)r );
			dlssAvail = 0;
		}
		return false;
	}

	UpscaleCopyOut( cb, scene, in.out, in.dw, in.dh, dlssOut, dlssOutWritten );
	return true;
}

/*
====================
VulkanBackend::Mrt3SelfTest

r_mrt3Test: MRT/format plumbing validation for the R1 motion-vector work (A0,
docs/fsr-temporal-pipeline.md). Creates the 3-attachment velocity gbuffer layout
(RGBA8 normal @0 + RGBA8 SSR @1 + RG16F velocity @2 + depth) through the normal target
lifecycle, then destroys it. Proves RG16F is an accepted color-attachment format on this
driver and that the distinct 3-MRT pass class (8) builds a valid render pass + framebuffer
without aliasing class 6 (the shipping 2-attachment SSR normal prepass). No velocity is
emitted and the frontend is untouched; with r_mrt3Test 0 no 3-MRT target is ever created.
====================
*/
void VulkanBackend::Mrt3SelfTest() {
	if ( device == VK_NULL_HANDLE ) {
		common->Printf( "VK MRT3 self-test: unavailable (no VK device)\n" );
		return;
	}

	RenderTargetHandle rt = CreateRenderTargetColorDepth( IF_RGBA8, 256, 256, 3 );
	if ( rt == 0 ) {
		common->Warning( "VK MRT3 self-test: FAIL - 3-MRT RG16F target creation failed (driver may reject RG16F as a color attachment)" );
		return;
	}

	RenderTarget *t = LookupTarget( rt );
	common->Printf( "VK MRT3 self-test: PASS - 3-MRT target (RGBA8 + RGBA8 + RG16F + depth, passClass %u) created\n",
		t ? (unsigned)t->passClass : 0 );

	DestroyRenderTarget( rt );			// full teardown (VK objects + imageTable slots)
}

/*
====================
VulkanBackend::GetSampler

Sampler from the engine's textureFilter_t/textureRepeat_t. The GL path's
per-texture filter knobs (image_filter etc.) collapse to their defaults here.
====================
*/
// (filter, repeat, mips) packed into the samplerCache key. RefreshAnisotropySamplers decodes it
// with the inverse shifts to find the TF_DEFAULT entries, so keep the two in step.
static inline unsigned int VkSamplerCacheKey( int textureFilter, int textureRepeat, bool hasMips ) {
	return ( (unsigned int)textureFilter << 8 )
	     | ( (unsigned int)textureRepeat << 1 )
	     | ( hasMips ? 1u : 0u );
}

VkSampler VulkanBackend::BuildSampler( int textureFilter, int textureRepeat, bool hasMips ) {
	return BuildSampler( textureFilter, textureRepeat, hasMips, 0.0f );
}

VkSampler VulkanBackend::BuildSampler( int textureFilter, int textureRepeat, bool hasMips, float lodBias ) {
	VkSamplerCreateInfo si = {};
	si.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
	if ( lodBias != 0.0f ) {	// r_upscaleMipBias twins only; every other sampler keeps 0
		const float lim = physProps.limits.maxSamplerLodBias;
		si.mipLodBias = idMath::ClampFloat( -lim, lim, lodBias );
	}
	switch ( textureFilter ) {
	case TF_NEAREST:
		si.magFilter = si.minFilter = VK_FILTER_NEAREST;
		si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
		si.maxLod = 0.0f;
		break;
	case TF_LINEAR:
		si.magFilter = si.minFilter = VK_FILTER_LINEAR;
		// NEAREST mip mode: an explicit textureLod picks the nearest discrete level
		// (matches GL's GL_LINEAR_MIPMAP_NEAREST for the SSAO depth mip). maxLod stays
		// 0 for non-mipped RTs; the mipped depth chain needs the whole range unclamped.
		si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
		si.maxLod = hasMips ? VK_LOD_CLAMP_NONE : 0.0f;
		break;
	default:	// TF_DEFAULT: trilinear + anisotropy when the device has it
		si.magFilter = si.minFilter = VK_FILTER_LINEAR;
		si.mipmapMode = hasMips ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
		si.maxLod = hasMips ? VK_LOD_CLAMP_NONE : 0.0f;
		if ( haveAnisotropy && hasMips ) {
			si.anisotropyEnable = VK_TRUE;
			float aniso = (float)globalImages->textureAnisotropy;
			if ( aniso < 1.0f ) { aniso = 1.0f; }
			if ( aniso > physProps.limits.maxSamplerAnisotropy ) { aniso = physProps.limits.maxSamplerAnisotropy; }
			si.maxAnisotropy = aniso;
		}
		break;
	}
	switch ( textureRepeat ) {
	case TR_CLAMP:
		si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
		break;
	case TR_CLAMP_TO_BORDER:
	case TR_CLAMP_TO_ZERO:
	case TR_CLAMP_TO_ZERO_ALPHA:
		si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
		si.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
		break;
	default:	// TR_REPEAT
		si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
		break;
	}

	VkSampler sampler = VK_NULL_HANDLE;
	if ( !vkCheck( vkCreateSampler( device, &si, NULL, &sampler ), "vkCreateSampler" ) ) {
		return VK_NULL_HANDLE;
	}
	return sampler;
}

VkSampler VulkanBackend::GetSampler( int textureFilter, int textureRepeat, bool hasMips ) {
	const unsigned int key = VkSamplerCacheKey( textureFilter, textureRepeat, hasMips );
	for ( size_t i = 0; i < samplerCache.size(); i++ ) {
		if ( samplerCache[i].first == key ) {
			return samplerCache[i].second;
		}
	}

	VkSampler sampler = BuildSampler( textureFilter, textureRepeat, hasMips );
	if ( sampler == VK_NULL_HANDLE ) {
		return VK_NULL_HANDLE;
	}
	samplerCache.push_back( std::make_pair( key, sampler ) );
	return sampler;
}

/*
====================
VulkanBackend::LowLatencyFrameStart / LowLatencyRenderStart / ReflexMarker / ApplyReflexSleepMode

NVIDIA Reflex through VK_NV_low_latency2 (r_lowLatency, docs/low-latency.md). When the GPU is the bottleneck the
CPU otherwise reads input and builds a frame that then waits for the GPU; vkLatencySleepNV instead holds the CPU at
the top of the frame - before input is read - until the driver predicts the GPU will be ready, so the frame reaches
it with fresh input. idCommonLocal::Frame calls LowLatencyFrameStart first thing (sleep + SIMULATION_START +
INPUT_SAMPLE), the render frontend's BeginFrame calls LowLatencyRenderStart (SIMULATION_END + RENDERSUBMIT_START),
EndFrame stamps RENDERSUBMIT_END before the submit and PRESENT_START / END around the present, whose VkPresentIdKHR
carries the id every marker of the frame named. All of it is a no-op unless the swapchain was created in
low-latency mode (r_lowLatency on + a driver with the extension).
AMD Anti-Lag (VK_AMD_anti_lag) shares the hooks: LowLatencyFrameStart sends vkAntiLagUpdateAMD's INPUT stage (the
driver sleeps inside the call) and EndFrame its PRESENT stage, both with presentIdNext as the frame index; mode OFF
is sent once when r_lowLatency goes off. No swapchain opt-in, present id or semaphore is involved.
====================
*/
void VulkanBackend::ApplyReflexSleepMode( bool announce ) {
	if ( !swapchainLatency || swapchain == VK_NULL_HANDLE ) {
		return;
	}
	const bool on = appliedLowLatency > 0;	// off with only r_lowLatencyStats: markers + timings, no sleep
	VkLatencySleepModeInfoNV mode = {};
	mode.sType = VK_STRUCTURE_TYPE_LATENCY_SLEEP_MODE_INFO_NV;
	mode.lowLatencyMode = on ? VK_TRUE : VK_FALSE;
	mode.lowLatencyBoost = ( on && appliedLowLatency >= 2 ) ? VK_TRUE : VK_FALSE;	// 2: keep the GPU clocks up as well
	const VkResult r = pfnSetLatencySleepModeNV( device, swapchain, &mode );
	if ( announce || r != VK_SUCCESS ) {
		common->Printf( "VK: NVIDIA Reflex %s%s%s\n", on ? "low latency on" : "markers only (r_lowLatencyStats, low latency off)",
			mode.lowLatencyBoost ? " + boost" : "", r == VK_SUCCESS ? "" : " - the driver refused the sleep mode" );
	}
}

/*
====================
VulkanBackend::LowLatencyStatsPoll

r_lowLatencyStats: vkGetLatencyTimingsNV keeps the driver's timings for the last 64 presents. Read after every 16th
present (64 reports cover >= 0.4 s even at 160 fps), add the reports newer than the last one counted, and print the
averages once a second. Per frame, from the markers and the driver's own GPU stamps:
  latency = input sampled -> GPU finished the frame (excludes the present queue + scan-out, which vsync adds to)
  sim     = SIMULATION_START -> END (the game tick)
  render  = RENDERSUBMIT_START -> END (the render frontend + backend recording on the CPU)
  queued  = submit -> GPU starts the frame
  gpu     = GPU start -> end: the driver's span, semaphore waits included, so it can exceed the frame interval
The fps is presents per second over the print window. No driver-side frame cap: measured at com_maxFPS 70 (2026-12-14),
minimumIntervalUs gave the same latency as the engine limiter, which already sleeps right before the next input.
====================
*/
void VulkanBackend::LowLatencyStatsPoll() {
	if ( pfnGetLatencyTimingsNV == NULL ) {
		return;
	}
	if ( statsPresents++ == 0 ) {
		statsWindowMs = Sys_Milliseconds();	// N presents span N - 1 frame intervals
	}
	if ( ++statsPollCount < 16 ) {
		return;
	}
	statsPollCount = 0;
	VkLatencyTimingsFrameReportNV reports[64];
	for ( int i = 0; i < 64; i++ ) {
		reports[i] = {};
		reports[i].sType = VK_STRUCTURE_TYPE_LATENCY_TIMINGS_FRAME_REPORT_NV;
	}
	VkGetLatencyMarkerInfoNV info = {};
	info.sType = VK_STRUCTURE_TYPE_GET_LATENCY_MARKER_INFO_NV;
	info.timingCount = 64;
	info.pTimings = reports;
	pfnGetLatencyTimingsNV( device, swapchain, &info );
	const uint32_t n = info.timingCount < 64 ? info.timingCount : 64;
	uint64_t newest = statsLastId;
	for ( uint32_t i = 0; i < n; i++ ) {
		const VkLatencyTimingsFrameReportNV &t = reports[i];
		if ( t.presentID <= statsLastId || t.inputSampleTimeUs == 0 || t.gpuRenderEndTimeUs < t.inputSampleTimeUs
				|| t.gpuRenderStartTimeUs == 0 || t.gpuRenderEndTimeUs < t.gpuRenderStartTimeUs ) {
			continue;					// already counted, or a frame the driver has no complete record of
		}
		if ( t.presentID > newest ) {
			newest = t.presentID;
		}
		statsSum[0] += (double)( t.gpuRenderEndTimeUs - t.inputSampleTimeUs );
		statsSum[1] += t.simEndTimeUs > t.simStartTimeUs ? (double)( t.simEndTimeUs - t.simStartTimeUs ) : 0.0;
		statsSum[2] += t.renderSubmitEndTimeUs > t.renderSubmitStartTimeUs ? (double)( t.renderSubmitEndTimeUs - t.renderSubmitStartTimeUs ) : 0.0;
		statsSum[3] += t.gpuRenderStartTimeUs > t.renderSubmitEndTimeUs ? (double)( t.gpuRenderStartTimeUs - t.renderSubmitEndTimeUs ) : 0.0;
		statsSum[4] += (double)( t.gpuRenderEndTimeUs - t.gpuRenderStartTimeUs );
		statsFrames++;
	}
	statsLastId = newest;
	const int now = Sys_Milliseconds();
	if ( now - statsLastPrintMs < 1000 ) {
		return;
	}
	statsLastPrintMs = now;
	if ( statsFrames > 0 ) {
		const double k = 1.0 / ( 1000.0 * statsFrames );		// us sums -> ms averages
		const int windowMs = now - statsWindowMs;
		const double fps = ( windowMs > 0 && statsPresents > 1 ) ? ( statsPresents - 1 ) * 1000.0 / windowMs : 0.0;
		common->Printf( "latency %.1f ms (input -> GPU done) | sim %.1f  render %.1f  queued %.1f  gpu %.1f ms | %.0f fps, %s\n",
			statsSum[0] * k, statsSum[1] * k, statsSum[2] * k, statsSum[3] * k, statsSum[4] * k, fps,
			appliedLowLatency > 0 ? ( appliedLowLatency >= 2 ? "Reflex on + boost" : "Reflex on" ) : "Reflex off" );
	} else {
		common->Printf( "latency: no complete frame reports from the driver yet\n" );
	}
	for ( int i = 0; i < 5; i++ ) {
		statsSum[i] = 0.0;
	}
	statsFrames = 0;
	statsPresents = 0;
}

void VulkanBackend::ReflexMarker( VkLatencyMarkerNV marker ) {
	if ( !swapchainLatency || swapchain == VK_NULL_HANDLE || (int)marker >= 32 ) {
		return;
	}
	const unsigned int bit = 1u << (unsigned int)marker;
	if ( reflexMarked & bit ) {
		return;							// once per present (a loading screen draws several frontends per present)
	}
	reflexMarked |= bit;
	VkSetLatencyMarkerInfoNV mi = {};
	mi.sType = VK_STRUCTURE_TYPE_SET_LATENCY_MARKER_INFO_NV;
	mi.presentID = presentIdNext;
	mi.marker = marker;
	pfnSetLatencyMarkerNV( device, swapchain, &mi );
}

void VulkanBackend::AntiLagUpdate( VkAntiLagModeAMD mode, VkAntiLagStageAMD stage, bool withStage ) {
	VkAntiLagPresentationInfoAMD info = {};
	info.sType = VK_STRUCTURE_TYPE_ANTI_LAG_PRESENTATION_INFO_AMD;
	info.stage = stage;
	info.frameIndex = presentIdNext;
	VkAntiLagDataAMD data = {};
	data.sType = VK_STRUCTURE_TYPE_ANTI_LAG_DATA_AMD;
	data.mode = mode;
	data.maxFPS = 0;						// no driver cap: com_maxFPS / the VRR cap stay in the engine limiter
	data.pPresentationInfo = withStage ? &info : NULL;
	pfnAntiLagUpdateAMD( device, &data );
}

void VulkanBackend::LowLatencyFrameStart() {
	if ( device == VK_NULL_HANDLE ) {
		return;
	}
	// AMD Anti-Lag: no swapchain opt-in; the mode follows r_lowLatency at each frame start (2 = 1, no boost)
	if ( haveAntiLag ) {
		const bool want = r_lowLatency.GetInteger() > 0;
		if ( want != antiLagOn ) {
			antiLagOn = want;
			if ( !want ) {
				AntiLagUpdate( VK_ANTI_LAG_MODE_OFF_AMD, VK_ANTI_LAG_STAGE_INPUT_AMD, false );
			}
			common->Printf( "VK: AMD Anti-Lag %s\n", want ? "on" : "off" );
		}
		if ( antiLagOn && antiLagInputFor != presentIdNext && swapchain != VK_NULL_HANDLE ) {
			antiLagInputFor = presentIdNext;	// one INPUT stage per present
			AntiLagUpdate( VK_ANTI_LAG_MODE_ON_AMD, VK_ANTI_LAG_STAGE_INPUT_AMD, true );	// sleeps here
		}
	}
	if ( !swapchainLatency || swapchain == VK_NULL_HANDLE ) {
		return;
	}
	if ( reflexSleptFor != presentIdNext ) {	// one sleep per present: a frame that presented nothing doesn't sleep again
		reflexSleptFor = presentIdNext;
		VkLatencySleepInfoNV si = {};
		si.sType = VK_STRUCTURE_TYPE_LATENCY_SLEEP_INFO_NV;
		si.signalSemaphore = reflexSem;
		si.value = ++reflexSemValue;
		if ( pfnLatencySleepNV( device, swapchain, &si ) == VK_SUCCESS ) {
			// the call returns at once; the driver signals the semaphore when the frame should start. Capped at
			// 100 ms so a driver that never signals can't stall the game (the next sleep uses a higher value).
			VkSemaphoreWaitInfo wi = {};
			wi.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO;
			wi.semaphoreCount = 1;
			wi.pSemaphores = &reflexSem;
			wi.pValues = &si.value;
			vkWaitSemaphores( device, &wi, 100ull * 1000ull * 1000ull );
		}
	}
	ReflexMarker( VK_LATENCY_MARKER_SIMULATION_START_NV );
	ReflexMarker( VK_LATENCY_MARKER_INPUT_SAMPLE_NV );
}

void VulkanBackend::LowLatencyRenderStart() {
	ReflexMarker( VK_LATENCY_MARKER_SIMULATION_END_NV );
	ReflexMarker( VK_LATENCY_MARKER_RENDERSUBMIT_START_NV );
}

/*
====================
VulkanBackend::SetTextureMipBias / BiasedSampler / DropBiasedSamplers

r_upscaleMipBias (docs/upscale-mip-bias.md). RB_RHI_DrawView sets the view's bias before its draws
and 0 after, so only the world of the view a temporal upscaler resolves is biased. While it is
non-zero, the per-draw texture sets swap each material sampler (TF_DEFAULT + mips: the engine's
material images; render targets are TF_LINEAR / TF_NEAREST and never biased) for its twin built
with mipLodBias, and the set is cached under TexSetKey.biased. The twins exist for one bias value
at a time: a new value retires them and the texture-set cache (sets hold sampler handles) for a
fence-safe destroy in BeginFrame, the same slot-cycle rule as the anisotropy rebuild. Bias 0 never
touches a sampler or a key, so with the option off every set is bit-identical to before.
====================
*/
void VulkanBackend::SetTextureMipBias( float bias ) {
	if ( device == VK_NULL_HANDLE ) {
		return;
	}
	texMipBias = bias;
	if ( bias != 0.0f && bias != biasedSamplerLod ) {
		DropBiasedSamplers();
		biasedSamplerLod = bias;
	}
}

void VulkanBackend::DropBiasedSamplers() {
	if ( biasedSamplerCache.empty() ) {
		return;
	}
	for ( size_t i = 0; i < biasedSamplerCache.size(); i++ ) {
		retiredSamplers[frameIndex].push_back( biasedSamplerCache[i].second );
	}
	biasedSamplerCache.clear();
	InvalidateTextureSets();	// cached sets (biased ones included) hold the retired handles
}

VkSampler VulkanBackend::BiasedSampler( VkSampler base ) {
	if ( base == VK_NULL_HANDLE || biasedSamplerLod == 0.0f ) {
		return base;
	}
	for ( size_t i = 0; i < samplerCache.size(); i++ ) {
		if ( samplerCache[i].second != base ) {
			continue;
		}
		const unsigned int key = samplerCache[i].first;
		if ( (int)( key >> 8 ) != TF_DEFAULT || ( key & 1u ) == 0 ) {
			return base;							// not a mipped material sampler
		}
		for ( size_t j = 0; j < biasedSamplerCache.size(); j++ ) {
			if ( biasedSamplerCache[j].first == key ) {
				return biasedSamplerCache[j].second;
			}
		}
		const int repeat = (int)( ( key >> 1 ) & 0x7Fu );	// inverse of VkSamplerCacheKey
		VkSampler twin = BuildSampler( TF_DEFAULT, repeat, true, biasedSamplerLod );
		if ( twin == VK_NULL_HANDLE ) {
			return base;
		}
		biasedSamplerCache.push_back( std::make_pair( key, twin ) );
		return twin;
	}
	return base;									// shadow-compare / dummy samplers
}

/*
====================
VulkanBackend::RefreshAnisotropySamplers

Live image_anisotropy change: only TF_DEFAULT samplers carry anisotropy, so recreate just those
in place with the new globalImages->textureAnisotropy. The old handles are retired for a fence-safe
destroy and remapped old->new, so every live texture record and its bindless slot (the two things
that borrow a cache sampler) is re-pointed at the fresh sampler, then the per-frame texture sets are
invalidated so they get rewritten. Called from BeginFrame at a fenced-off, no-cb-recording point.
====================
*/
void VulkanBackend::RefreshAnisotropySamplers() {
	if ( device == VK_NULL_HANDLE || !haveAnisotropy ) {
		return;
	}

	std::vector<std::pair<VkSampler, VkSampler> > remap;	// old -> new, TF_DEFAULT entries only
	for ( size_t i = 0; i < samplerCache.size(); i++ ) {
		const unsigned int key = samplerCache[i].first;
		if ( (int)( key >> 8 ) != TF_DEFAULT ) {
			continue;								// TF_LINEAR/TF_NEAREST RT samplers are anisotropy-independent
		}
		const int  repeat = (int)( ( key >> 1 ) & 0x7Fu );	// inverse of VkSamplerCacheKey
		const bool mips   = ( key & 1u ) != 0;
		VkSampler oldS = samplerCache[i].second;
		VkSampler newS = BuildSampler( TF_DEFAULT, repeat, mips );	// reads the new textureAnisotropy
		if ( newS == VK_NULL_HANDLE ) {
			continue;								// keep the old sampler rather than break its bindings
		}
		samplerCache[i].second = newS;				// the cache now hands out the rebuilt sampler
		retiredSamplers[frameIndex].push_back( oldS );
		remap.push_back( std::make_pair( oldS, newS ) );
	}
	if ( remap.empty() ) {
		return;
	}
	DropBiasedSamplers();	// the mip-biased twins carry the old anisotropy too; rebuilt on demand

	// Re-point every live record that borrowed a retired sampler and refresh its bindless slot
	// (SyncBindlessSlot is UPDATE_AFTER_BIND-safe). Records on non-cache samplers (shadow-compare,
	// dummies) never match the remap and are left alone.
	for ( size_t i = 0; i < imageTable.size(); i++ ) {
		ImageRec &rec = imageTable[i];
		if ( !rec.live || rec.sampler == VK_NULL_HANDLE ) {
			continue;
		}
		for ( size_t r = 0; r < remap.size(); r++ ) {
			if ( rec.sampler == remap[r].first ) {
				rec.sampler = remap[r].second;
				SyncBindlessSlot( (ImageHandle)( i + 1 ) );
				break;
			}
		}
	}

	// the cached per-frame texture descriptor sets still hold the old rec.sampler handles
	InvalidateTextureSets();
}

/*
====================
VulkanBackend::CreateTexture2D

RGBA8 upload with a CPU-built mip chain (R_MipMap, the same filter the GL
path uses), through a staging buffer and a blocking submit — image loads
happen at init/level load, not mid-frame.
====================
*/
ImageHandle VulkanBackend::CreateTexture2D( int w, int h, const void *pixels,
                                            int textureFilter, int textureRepeat, bool allowMips,
                                            bool singleChannel ) {
	if ( device == VK_NULL_HANDLE || w <= 0 || h <= 0 || pixels == NULL || uploadCb == VK_NULL_HANDLE ) {
		return 0;
	}

	// build the RGBA8 mip chain on the calling thread (level 0 borrows the caller's
	// pixels), then hand it to the shared uploader
	std::vector<PrebuiltMip> levels;
	std::vector<byte *> owned;		// R_MipMap results to free
	levels.push_back( { pixels, w, h } );
	if ( allowMips ) {
		const bool preserveBorder = ( textureRepeat == TR_CLAMP_TO_ZERO );
		const byte *src = (const byte *)pixels;
		int lw = w, lh = h;
		while ( lw > 1 || lh > 1 ) {
			byte *shrunk = R_MipMap( src, lw, lh, preserveBorder );
			lw = lw > 1 ? lw >> 1 : 1;
			lh = lh > 1 ? lh >> 1 : 1;
			owned.push_back( shrunk );
			levels.push_back( { shrunk, lw, lh } );
			src = shrunk;
		}
	}

	ImageHandle handle = UploadTexture2DLevels( w, h, levels.data(), (int)levels.size(),
		textureFilter, textureRepeat, singleChannel );

	for ( size_t i = 0; i < owned.size(); i++ ) { R_StaticFree( owned[i] ); }
	return handle;
}

/*
====================
VulkanBackend::CreateTexture2DPrebuilt

DUDE parallel image load: the RGBA8 mip chain was built on a worker thread; just
upload it here on the main thread (GPU submit is not thread-safe — one shared
uploadCb/uploadFence). The worker owns and frees the level buffers.
====================
*/
ImageHandle VulkanBackend::CreateTexture2DPrebuilt( int w, int h, const PrebuiltMip *levels,
                                                    int numLevels, int textureFilter,
                                                    int textureRepeat, bool singleChannel ) {
	return UploadTexture2DLevels( w, h, levels, numLevels, textureFilter, textureRepeat, singleChannel );
}

/*
====================
VulkanBackend::BeginSyncUpload / EndSyncUpload

The synchronous upload-cb bracket (DUDE, structural pass): the twelve load-time and validation
paths that record on uploadCb, submit it and wait shared these two blocks line for line. Begin
resets and begins the cb and names the submission for VK_NV_device_diagnostic_checkpoints; End
ends it, submits on uploadFence and waits - guarded, since a failed submit (OOM) never signals
the fence and an unguarded wait would hang. Returns whether the submission completed. Stalls
the GPU: never per-frame.
====================
*/
/*
====================
VulkanBackend::InitColorImage

DUDE: every colour target and storage image is created in the UNDEFINED layout and registered as a
sampleable ImageRec resting in SHADER_READ_ONLY. Until its first write nothing moved it there, so a
draw that bound it before that write - a history or denoiser buffer on the first frame after a
resize, a partial vid_restart or the RT scene rebuild - was one validation error per recreation
("expects SHADER_READ_ONLY, current layout is UNDEFINED"), and read whatever memory the image got.
Clear the new image to zero and leave it in SHADER_READ_ONLY on the sync upload command buffer:
one submit at creation (resizes and first use only), a legal layout for any pass that samples it
early, zeros instead of garbage for a history's first frame. A later transition that names
UNDEFINED as the old layout stays legal (the contents are discardable then anyway).
====================
*/
void VulkanBackend::InitColorImage( VkImage *images, int count, uint32_t mipLevels, const char *tag ) {
	if ( device == VK_NULL_HANDLE || uploadCb == VK_NULL_HANDLE || count <= 0 ) {
		return;
	}
	BeginSyncUpload( "sync:InitColorImage" );
	VkImageSubresourceRange range = {};
	range.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	range.levelCount = mipLevels;
	range.layerCount = 1;
	const VkClearColorValue zero = {};
	for ( int i = 0; i < count; i++ ) {
		if ( images[i] == VK_NULL_HANDLE ) {
			continue;
		}
		VkImageMemoryBarrier b = {};
		b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		b.srcAccessMask = 0;
		b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		b.image = images[i];
		b.subresourceRange = range;
		vkCmdPipelineBarrier( uploadCb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b );
		vkCmdClearColorImage( uploadCb, images[i], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &range );
		b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
		b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		vkCmdPipelineBarrier( uploadCb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b );
	}
	EndSyncUpload( va( "vkWaitForFences(init %s)", tag ) );
}

// r_vkTextureUploadAsync: the pre-frame upload cb of the slot the next frame submit uses, begun on first use. NULL = upload
// synchronously (no pool, or this slot's cb was already submitted early this frame and may still be running).
VkCommandBuffer VulkanBackend::OpenPreUpload() {
	if ( preUploadOpen ) {
		return preUploadCb[preUploadSlot];
	}
	const int slot = frameIndex;
	if ( vkDeviceDead || preUploadCb[slot] == VK_NULL_HANDLE || slot == preUploadBlockedSlot ) {
		return VK_NULL_HANDLE;		// (a dead device's EndFrame leaves the fence reset with nothing submitted: never wait on it)
	}
	if ( !frameOpen || skipFrame ) {
		// between frames the slot's fence is still the one of its last submitted frame (BeginFrame resets it only after
		// waiting): that frame - and the pre-upload cb submitted ahead of it - must be done before the pool is reset.
		// Recording, BeginFrame already waited it (and freed that cb's staging).
		if ( vkWaitForFences( device, 1, &frames[slot].fence, VK_TRUE, UINT64_MAX ) != VK_SUCCESS ) {
			return VK_NULL_HANDLE;
		}
		DrainPreUploadStaging( slot );
	}
	vkResetCommandPool( device, preUploadPool[slot], 0 );
	VkCommandBufferBeginInfo bi = {};
	bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
	bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	if ( !vkCheck( vkBeginCommandBuffer( preUploadCb[slot], &bi ), "vkBeginCommandBuffer(pre-upload)" ) ) {
		return VK_NULL_HANDLE;
	}
	CheckpointMarkCb( preUploadCb[slot], "pre-frame texture uploads" );
	preUploadOpen = true;
	preUploadSlot = slot;
	return preUploadCb[slot];
}

// Submit the open pre-frame upload cb (no fence of its own). BEFORE_FRAME: the frame cb follows at once and its fence covers
// both. EARLY: ahead of a synchronous submit or an idle-path free; the slot's pool stays untouched until the next frame
// submit. WAIT_IDLE: no frame submit follows (a skipped frame): wait here and free the staging now.
void VulkanBackend::SubmitPreUpload( preUploadSubmit_t mode ) {
	if ( !preUploadOpen ) {
		return;
	}
	const int slot = preUploadSlot;
	VkCommandBuffer cb = preUploadCb[slot];
	preUploadOpen = false;
	preUploadSlot = -1;
	vkEndCommandBuffer( cb );
	VkSubmitInfo si = {};
	si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
	si.commandBufferCount = 1;
	si.pCommandBuffers = &cb;
	const bool ok = vkCheck( QueueSubmit( 1, &si, VK_NULL_HANDLE ), "vkQueueSubmit(pre-frame texture uploads)" );
	if ( mode == PRE_UPLOAD_WAIT_IDLE && ok ) {
		vkQueueWaitIdle( gfxQueue );
		for ( size_t i = 0; i < preUploadPending.size(); i++ ) { vmaDestroyBuffer( vma, preUploadPending[i].first, preUploadPending[i].second ); }
	} else {
		preUploadStaging[slot].insert( preUploadStaging[slot].end(), preUploadPending.begin(), preUploadPending.end() );
	}
	preUploadPending.clear();
	if ( mode != PRE_UPLOAD_BEFORE_FRAME ) {
		preUploadBlockedSlot = slot;
	}
}

void VulkanBackend::DrainPreUploadStaging( int slot ) {
	for ( size_t i = 0; i < preUploadStaging[slot].size(); i++ ) {
		vmaDestroyBuffer( vma, preUploadStaging[slot][i].first, preUploadStaging[slot][i].second );
	}
	preUploadStaging[slot].clear();
}

void VulkanBackend::BeginSyncUpload( const char *checkpoint ) {
	SubmitPreUpload( PRE_UPLOAD_EARLY );	// r_vkTextureUploadAsync: anything synchronous may read those textures: they go first
	vkResetCommandBuffer( uploadCb, 0 );
	VkCommandBufferBeginInfo bi = {};
	bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
	bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	vkBeginCommandBuffer( uploadCb, &bi );
	CheckpointMarkCb( uploadCb, checkpoint );
	// r_rtBlasAsync: a synchronous submit may build a TLAS (the static scene, a fresh slot's prime): queued BLASes first
	RecordPendingBlasBuilds( uploadCb, true );
}

bool VulkanBackend::EndSyncUpload( const char *waitName ) {
	vkEndCommandBuffer( uploadCb );
	VkSubmitInfo si = {};
	si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
	si.commandBufferCount = 1;
	si.pCommandBuffers = &uploadCb;
	vkResetFences( device, 1, &uploadFence );
	if ( !vkCheck( QueueSubmit( 1, &si, uploadFence ), "vkQueueSubmit(sync upload)" ) ) {
		return false;		// (uploadBlasScratch stays: a failed submit means a lost device, freed at teardown)
	}
	bool ok;
	{ frameTraceScope_t ftsWait( FTS_WAIT_SYNC );	// r_frameTrace
	ok = vkCheck( vkWaitForFences( device, 1, &uploadFence, VK_TRUE, UINT64_MAX ), waitName ); }	// a hang here = device lost: the name says where
	if ( ok ) {
		for ( size_t i = 0; i < uploadBlasScratch.size(); i++ ) {
			DestroyRtBuffer( uploadBlasScratch[i] );
		}
		uploadBlasScratch.clear();
	}
	return ok;
}

/*
====================
VulkanBackend::BeginTextureUploadBatch / SubmitTextureUploadBatch / EndTextureUploadBatch

DUDE parallel image load: between Begin and End, UploadTexture2DLevels records each
texture's barriers and copies into batchCb and parks its staging buffer, instead of a
submit + fence wait per image. Submit ends the command buffer, submits it once, waits,
frees the staging buffers and begins a fresh one (UploadTexture2DLevels calls it when
the staging in flight would pass BATCH_STAGING_LIMIT); End does the same and closes the
batch. The image objects, views, samplers and bindless slots are created immediately;
their contents land at the submit, and nothing samples them before the End (load time,
between frames).
====================
*/
void VulkanBackend::BeginTextureUploadBatch( void ) {
	if ( device == VK_NULL_HANDLE || batchCb == VK_NULL_HANDLE ) {
		return;
	}
	if ( batchOpen ) {
		SubmitTextureUploadBatch();		// a batch left open (an error unwound past its End): submit it, then start over
		vkEndCommandBuffer( batchCb );
		batchOpen = false;
	}
	vkResetCommandBuffer( batchCb, 0 );
	VkCommandBufferBeginInfo bi = {};
	bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
	bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	vkBeginCommandBuffer( batchCb, &bi );
	CheckpointMarkCb( batchCb, "sync:TextureUploadBatch" );
	batchImages = 0;
	batchStagingBytes = 0;
	batchOpen = true;
}

void VulkanBackend::SubmitTextureUploadBatch( void ) {
	vkEndCommandBuffer( batchCb );
	if ( batchImages ) {
		VkSubmitInfo si = {};
		si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
		si.commandBufferCount = 1;
		si.pCommandBuffers = &batchCb;
		vkResetFences( device, 1, &batchFence );
		// guard the wait: if the submit failed (e.g. OOM) the fence never signals, so an unguarded wait would hang
		if ( vkCheck( QueueSubmit( 1, &si, batchFence ), "vkQueueSubmit(texture upload batch)" ) ) {
			{ frameTraceScope_t ftsWait( FTS_WAIT_SYNC );	// r_frameTrace
			vkCheck( vkWaitForFences( device, 1, &batchFence, VK_TRUE, UINT64_MAX ), "vkWaitForFences(TextureUploadBatch)" ); }	// a hang here = device lost: name it
		}
	}
	for ( size_t i = 0; i < batchStaging.size(); i++ ) {
		vmaDestroyBuffer( vma, batchStaging[i].first, batchStaging[i].second );
	}
	batchStaging.clear();
	batchImages = 0;
	batchStagingBytes = 0;
	// a fresh command buffer for whatever the batch records next
	vkResetCommandBuffer( batchCb, 0 );
	VkCommandBufferBeginInfo bi = {};
	bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
	bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	vkBeginCommandBuffer( batchCb, &bi );
	CheckpointMarkCb( batchCb, "sync:TextureUploadBatch" );
}

void VulkanBackend::EndTextureUploadBatch( void ) {
	if ( !batchOpen ) {
		return;
	}
	SubmitTextureUploadBatch();
	vkEndCommandBuffer( batchCb );		// the fresh one Submit began: nothing recorded, never submitted
	batchOpen = false;
}

/*
====================
VulkanBackend::UploadTexture2DLevels

RGBA8 levels (CreateTexture2D / CreateTexture2DPrebuilt) into an R8G8B8A8 image, or, with
singleChannel, only each texel's red byte into an R8 image (TD_MONO: baked AO maps). Does
not own the level buffers (the caller frees them once this returns).
====================
*/
ImageHandle VulkanBackend::UploadTexture2DLevels( int w, int h, const PrebuiltMip *inLevels,
                                                  int numLevels, int textureFilter,
                                                  int textureRepeat, bool singleChannel ) {
	if ( device == VK_NULL_HANDLE || w <= 0 || h <= 0 || numLevels < 1 || inLevels == NULL
			|| inLevels[0].data == NULL || uploadCb == VK_NULL_HANDLE ) {
		return 0;
	}
	const int texelBytes = singleChannel ? 1 : 4;
	std::vector<uploadLevel_t> levels;
	levels.reserve( numLevels );
	for ( int i = 0; i < numLevels; i++ ) {
		levels.push_back( { (const byte *)inLevels[i].data, inLevels[i].w, inLevels[i].h,
			(VkDeviceSize)inLevels[i].w * inLevels[i].h * texelBytes } );
	}
	return UploadTexture2DImpl( w, h, singleChannel ? VK_FORMAT_R8_UNORM : VK_FORMAT_R8G8B8A8_UNORM, levels,
		singleChannel, textureFilter, textureRepeat );
}

/*
====================
VulkanBackend::CreateTexture2DCompressed

DUDE precompressed .dds on Vulkan: the block levels go up as they are, into an image of
the matching BC format (the textureCompressionBC feature, haveBC). The engine's DDS reader
already filtered the file to these formats.
====================
*/
ImageHandle VulkanBackend::CreateTexture2DCompressed( int w, int h, CompressedFormat format, const CompressedMip *inLevels,
                                                      int numLevels, int textureFilter, int textureRepeat ) {
	if ( !haveBC || device == VK_NULL_HANDLE || w <= 0 || h <= 0 || numLevels < 1 || inLevels == NULL
			|| inLevels[0].data == NULL || uploadCb == VK_NULL_HANDLE ) {
		return 0;
	}
	VkFormat vkFormat;
	switch ( format ) {
		case CF_BC1_RGB:	vkFormat = VK_FORMAT_BC1_RGB_UNORM_BLOCK; break;
		case CF_BC1_RGBA:	vkFormat = VK_FORMAT_BC1_RGBA_UNORM_BLOCK; break;
		case CF_BC2:		vkFormat = VK_FORMAT_BC2_UNORM_BLOCK; break;
		case CF_BC3:		vkFormat = VK_FORMAT_BC3_UNORM_BLOCK; break;
		case CF_BC7:		vkFormat = VK_FORMAT_BC7_UNORM_BLOCK; break;
		default:			return 0;
	}
	std::vector<uploadLevel_t> levels;
	levels.reserve( numLevels );
	for ( int i = 0; i < numLevels; i++ ) {
		levels.push_back( { (const byte *)inLevels[i].data, inLevels[i].w, inLevels[i].h, (VkDeviceSize)inLevels[i].bytes } );
	}
	return UploadTexture2DImpl( w, h, vkFormat, levels, false, textureFilter, textureRepeat );
}

/*
====================
VulkanBackend::UploadTexture2DImpl

Shared GPU upload for the texture creates above: stage the supplied levels (each level's
bytes as given, or with packRed only the red byte of every RGBA8 texel) and copy them into a
new sampled image of the given format with a blocking submit, or into the open texture
upload batch. Does not own the level buffers (the caller frees them once this returns).
====================
*/
ImageHandle VulkanBackend::UploadTexture2DImpl( int w, int h, VkFormat format, const std::vector<uploadLevel_t> &levels,
                                                bool packRed, int textureFilter, int textureRepeat ) {
	std::vector<byte *> owned;		// nothing is owned here; the callers free their level buffers

	VkDeviceSize total = 0;
	for ( size_t i = 0; i < levels.size(); i++ ) {
		total += levels[i].bytes;
	}

	// staging buffer
	VkBuffer staging = VK_NULL_HANDLE;
	VmaAllocation stagingAlloc = NULL;
	{
		VkBufferCreateInfo bci = {};
		bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
		bci.size = total;
		bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
		VmaAllocationCreateInfo aci = {};
		aci.usage = VMA_MEMORY_USAGE_AUTO;
		aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
		aci.requiredFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
		VmaAllocationInfo info = {};
		if ( !vkCheck( vmaCreateBuffer( vma, &bci, &aci, &staging, &stagingAlloc, &info ), "vmaCreateBuffer(staging)" ) ) {
			for ( size_t i = 0; i < owned.size(); i++ ) { R_StaticFree( owned[i] ); }
			return 0;
		}
		byte *dst = (byte *)info.pMappedData;
		for ( size_t i = 0; i < levels.size(); i++ ) {
			if ( packRed ) {
				const size_t texels = (size_t)levels[i].w * levels[i].h;
				const byte *src = levels[i].data;
				for ( size_t t = 0; t < texels; t++ ) {
					dst[t] = src[t * 4];
				}
			} else {
				memcpy( dst, levels[i].data, (size_t)levels[i].bytes );
			}
			dst += levels[i].bytes;
		}
	}
	for ( size_t i = 0; i < owned.size(); i++ ) { R_StaticFree( owned[i] ); }

	// the image
	VkImage image = VK_NULL_HANDLE;
	VmaAllocation alloc = NULL;
	{
		VkImageCreateInfo ici = {};
		ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
		ici.imageType = VK_IMAGE_TYPE_2D;
		ici.format = format;
		ici.extent = { (uint32_t)w, (uint32_t)h, 1 };
		ici.mipLevels = (uint32_t)levels.size();
		ici.arrayLayers = 1;
		ici.samples = VK_SAMPLE_COUNT_1_BIT;
		ici.tiling = VK_IMAGE_TILING_OPTIMAL;
		ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
		ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		VmaAllocationCreateInfo aci = {};
		aci.usage = VMA_MEMORY_USAGE_AUTO;
		if ( !vkCheck( vmaCreateImage( vma, &ici, &aci, &image, &alloc, NULL ), "vmaCreateImage(texture)" ) ) {
			vmaDestroyBuffer( vma, staging, stagingAlloc );
			return 0;
		}
	}

	// record + submit the upload, wait for it (load-time only) - or, inside a texture upload
	// batch, record it into the batch's command buffer and let EndTextureUploadBatch submit
	// the whole chunk at once (DUDE: the level load and the live reload)
	bool async = false;		// r_vkTextureUploadAsync: recorded on this slot's pre-frame upload cb
	{
		VkCommandBuffer cb = uploadCb;
		if ( batchOpen ) {
			if ( batchImages && batchStagingBytes + total > BATCH_STAGING_LIMIT ) {
				SubmitTextureUploadBatch();		// bound the staging in flight; the batch stays open
			}
			cb = batchCb;
		} else {
			VkCommandBuffer pre = r_vkTextureUploadAsync.GetBool() ? OpenPreUpload() : VK_NULL_HANDLE;
			if ( pre != VK_NULL_HANDLE ) {
				cb = pre;
				async = true;
			} else {
				BeginSyncUpload( "sync:UploadTexture2DLevels" );
			}
		}

		VkImageMemoryBarrier toDst = {};
		toDst.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		toDst.srcAccessMask = 0;
		toDst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		toDst.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		toDst.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		toDst.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		toDst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		toDst.image = image;
		toDst.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		toDst.subresourceRange.levelCount = (uint32_t)levels.size();
		toDst.subresourceRange.layerCount = 1;
		vkCmdPipelineBarrier( cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
			0, 0, NULL, 0, NULL, 1, &toDst );

		VkDeviceSize bufOfs = 0;
		for ( size_t i = 0; i < levels.size(); i++ ) {
			VkBufferImageCopy c = {};
			c.bufferOffset = bufOfs;
			c.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
			c.imageSubresource.mipLevel = (uint32_t)i;
			c.imageSubresource.layerCount = 1;
			c.imageExtent = { (uint32_t)levels[i].w, (uint32_t)levels[i].h, 1 };
			vkCmdCopyBufferToImage( cb, staging, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c );
			bufOfs += levels[i].bytes;
		}

		VkImageMemoryBarrier toRead = toDst;
		toRead.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		toRead.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
		toRead.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		toRead.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		// async: no fence wait follows, so the barrier itself must reach every later reader on the queue (compute and
		// ray-query passes sample textures too, not only fragment shaders)
		vkCmdPipelineBarrier( cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
			async ? VK_PIPELINE_STAGE_ALL_COMMANDS_BIT : VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
			0, 0, NULL, 0, NULL, 1, &toRead );

		if ( async ) {
			preUploadPending.push_back( std::make_pair( staging, stagingAlloc ) );	// freed after the slot's frame fence
			staging = VK_NULL_HANDLE;
		} else if ( batchOpen ) {
			// the batch owns the staging buffer until its submit has completed
			batchStaging.push_back( std::make_pair( staging, stagingAlloc ) );
			batchStagingBytes += total;
			batchImages++;
			staging = VK_NULL_HANDLE;
		} else {
			EndSyncUpload( "vkWaitForFences(UploadTexture2DLevels)" );
		}
	}
	if ( staging != VK_NULL_HANDLE ) {
		vmaDestroyBuffer( vma, staging, stagingAlloc );
	}

	ImageRec rec;
	rec.image = image;
	rec.alloc = alloc;
	{
		VkImageViewCreateInfo vi = {};
		vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
		vi.image = image;
		vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
		vi.format = format;
		vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		vi.subresourceRange.levelCount = (uint32_t)levels.size();
		vi.subresourceRange.layerCount = 1;
		if ( !vkCheck( vkCreateImageView( device, &vi, NULL, &rec.view ), "vkCreateImageView(texture)" ) ) {
			if ( async ) {
				SubmitPreUpload( PRE_UPLOAD_WAIT_IDLE );	// the unsubmitted pre-upload copies into it: finish that first (OOM path)
			}
			vmaDestroyImage( vma, image, alloc );
			return 0;
		}
	}
	rec.sampler = GetSampler( textureFilter, textureRepeat, levels.size() > 1 );
	rec.live = true;
	rec.width = w;
	rec.height = h;

	// reuse a freed slot when one exists. r_vkTextureUploadAsync: not one freed while a still-running frame may sample it
	// through the bindless array - its descriptor is rewritten below, and nothing waited for those frames (the sync path's
	// fence wait did)
	if ( async ) {
		for ( size_t k = 0; k < recentImageFrees.size(); ) {
			if ( recentImageFrees[k].second + (uint32_t)FRAMES_IN_FLIGHT + 1u <= frameSubmitSerial ) {
				recentImageFrees[k] = recentImageFrees.back();
				recentImageFrees.pop_back();
			} else {
				k++;
			}
		}
	}
	ImageHandle handle = 0;
	for ( size_t i = 0; i < imageTable.size(); i++ ) {
		if ( !imageTable[i].live ) {
			bool recent = false;
			for ( size_t k = 0; async && k < recentImageFrees.size() && !recent; k++ ) {
				recent = ( recentImageFrees[k].first == (uint32_t)i );
			}
			if ( recent ) {
				continue;
			}
			imageTable[i] = rec;
			handle = (ImageHandle)( i + 1 );
			break;
		}
	}
	if ( handle == 0 ) {
		imageTable.push_back( rec );
		handle = (ImageHandle)imageTable.size();
	}
	SyncBindlessSlot( handle );		// RR4: register this texture in the bindless array (slot = handle-1)
	return handle;
}

// RR4 bindless materials (docs/rtx-reflections.md): point bindless slot (h-1) at handle h's view+sampler,
// or the 1x1 dummy when the handle is dead / out of range. UPDATE_AFTER_BIND makes the write legal even
// while the set is bound in an in-flight frame — ssr_rt only samples slots for currently-resident diffuse
// textures, never one being retired. No-op without descriptor indexing or before the bindless set exists.
void VulkanBackend::SyncBindlessSlot( ImageHandle h ) {
	if ( bindlessSet == VK_NULL_HANDLE || h < 1 ) {
		return;
	}
	const uint32_t slot = (uint32_t)( h - 1 );
	if ( slot >= bindlessCapacity ) {
		return;		// beyond the array; the shader's texIndex fetch guards on this and falls back to baseColor
	}
	VkDescriptorImageInfo ii = {};
	const ImageRec &rec = imageTable[h - 1];
	if ( rec.live && rec.view != VK_NULL_HANDLE && rec.sampler != VK_NULL_HANDLE ) {
		ii.sampler = rec.sampler;
		ii.imageView = rec.view;
	} else if ( dummyImage != 0 && dummyImage <= (ImageHandle)imageTable.size() ) {
		const ImageRec &d = imageTable[dummyImage - 1];
		ii.sampler = d.sampler;
		ii.imageView = d.view;
	} else {
		return;		// nothing valid to bind yet (very early init); slot stays partially-bound
	}
	ii.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	VkWriteDescriptorSet w = {};
	w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
	w.dstSet = bindlessSet;
	w.dstBinding = 0;
	w.dstArrayElement = slot;
	w.descriptorCount = 1;
	w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
	w.pImageInfo = &ii;
	vkUpdateDescriptorSets( device, 1, &w, 0, NULL );
}

// The base level extent CreateTexture2D / the prebuilt upload recorded - the view's level 0, so exactly what a shader's
// textureSize( slot, 0 ) returns (the scene-light buffer carries it for rt_light_tex.glsl's cookie LOD).
bool VulkanBackend::GetImageSize( ImageHandle h, int &w, int &hgt ) {
	if ( h < 1 || h > (ImageHandle)imageTable.size() || !imageTable[h - 1].live ) {
		return false;
	}
	w = imageTable[h - 1].width;
	hgt = imageTable[h - 1].height;
	return w > 0 && hgt > 0;
}

/*
====================
VulkanBackend::DestroyImage
====================
*/
void VulkanBackend::DestroyImage( ImageHandle h ) {
	if ( device == VK_NULL_HANDLE || h < 1 || h > (ImageHandle)imageTable.size() || !imageTable[h - 1].live ) {
		return;
	}
	// idImage::GenerateImage destroys then recreates dynamically-updated 2D images
	// (scratch GUIs, video, menu logos) and can do so either between frames (front
	// end reload) or mid-frame (a recording command buffer has already bound a
	// descriptor set sampling this view). The two cases need different lifetimes:
	//
	//   * no frame open  -> vkDeviceWaitIdle waits every in-flight submission, so
	//     the objects are safe to free immediately.
	//   * frame open      -> vkDeviceWaitIdle does NOT wait for the still-recording
	//     command buffer, so freeing the view here would pull it out from under a
	//     live set and the GPU would sample a dead view on submit (VK_ERROR_DEVICE_
	//     LOST). Defer to this slot's retire list (freed after its fence, once no
	//     in-flight cb can reference it) exactly like RetireImage.
	//
	// (Deferring unconditionally is wrong between frames: EndFrame has already
	// advanced frameIndex, so the retire list would drain on the wrong slot's
	// fence, before the just-submitted frame that used the view has completed.)
	ImageRec &rec = imageTable[h - 1];
	if ( r_vkTextureUploadAsync.GetBool() ) {
		// r_vkTextureUploadAsync: slot ageing (off, nothing reads the list; a later switch-on finds every old slot aged anyway)
		for ( size_t k = 0; k < recentImageFrees.size(); ) {
			if ( recentImageFrees[k].second + (uint32_t)FRAMES_IN_FLIGHT + 1u <= frameSubmitSerial ) {
				recentImageFrees[k] = recentImageFrees.back();
				recentImageFrees.pop_back();
			} else {
				k++;
			}
		}
		recentImageFrees.push_back( std::make_pair( (uint32_t)( h - 1 ), frameSubmitSerial ) );
	}
	// defer only when a command buffer is actually recording (frameOpen && !skipFrame). A skipped
	// frame never began a cb, and frameIndex will not advance, so deferring to this slot's retire list
	// would drain on the wrong fence; the waitIdle path below is always safe instead.
	if ( frameOpen && !skipFrame ) {
		retiredImages[frameIndex].push_back( { rec.image, rec.alloc, rec.view } );
	} else {
		// DUDE: nothing submitted since the last wait = nothing in flight that could read the
		// image, so a run of destroys (a reload purging the resident textures) waits once
		SubmitPreUpload( PRE_UPLOAD_EARLY );	// r_vkTextureUploadAsync: an unsubmitted upload may write this image: submit, then the wait covers it
		if ( !deviceIdle ) {
			vkDeviceWaitIdle( device );
			deviceIdle = true;
		}
		if ( rec.view )  { vkDestroyImageView( device, rec.view, NULL ); }
		if ( rec.image ) { vmaDestroyImage( vma, rec.image, rec.alloc ); }
	}
	rec = ImageRec();
	SyncBindlessSlot( h );		// RR4: the freed slot shows the dummy until reused
	// drop the cached texture sets keyed on handle h: they are now stale, and reusing the
	// slot would otherwise sample the wrong texture
	InvalidateTextureSetsFor( &h, 1 );
}

/*
====================
VulkanBackend::RetireImage / DrainRetiredImages

Mid-frame image destruction (capture/cinematic size changes): the slot is
freed immediately, the Vulkan objects wait for this frame slot's fence —
descriptor sets recorded earlier this frame still reference the old view.
====================
*/
void VulkanBackend::RetireImage( ImageHandle h ) {
	// Historically this was an "always defer" variant, but unconditional deferral is wrong between
	// frames and on a skipped frame (it drains on the wrong fence). DestroyImage now defers exactly
	// when a command buffer is recording (frameOpen && !skipFrame) and waitIdle-frees otherwise, which
	// is correct for every caller, so RetireImage is just that — matching the RHI base-class default.
	DestroyImage( h );
}

void VulkanBackend::DrainRetiredImages( int slot ) {
	for ( size_t i = 0; i < retiredImages[slot].size(); i++ ) {
		const RetiredImage &r = retiredImages[slot][i];
		if ( r.view )  { vkDestroyImageView( device, r.view, NULL ); }
		if ( r.image ) { vmaDestroyImage( vma, r.image, r.alloc ); }
	}
	retiredImages[slot].clear();
}

/*
====================
VulkanBackend::InvalidateTextureSets

Drop the whole cross-frame texture-set cache. Called whenever an ImageHandle is
retired (RetireImage) or a render target is destroyed (DestroyRenderTarget) —
either recycles an imageTable slot, so any cached set that references it is now
stale. The sets can't be freed here (this runs mid-frame; they may still be
bound in this and the other in-flight command buffers), so they are queued on
this slot's retire list and freed once its fence has passed, in BeginFrame.

Coarse but correct, and never worse than the shipped baseline (which rebuilt
every set every frame): on frames with no retirement the cache survives intact.
====================
*/
void VulkanBackend::InvalidateTextureSets() {
	if ( textureSetCache.empty() ) {
		return;
	}
	for ( auto &kv : textureSetCache ) {
		retiredTexSets[frameIndex].push_back( kv.second );
	}
	textureSetCache.clear();
	// a retired set may be the one the last-bound fast path is holding; drop it
	boundTexKey = TexSetKey{};
	boundTexSet = VK_NULL_HANDLE;
}

/*
====================
VulkanBackend::InvalidateTextureSetsFor

The selective form, for a freed image or render target: retires only the cached sets that bind
one of the freed handles and keeps the rest. The shadow caches evict mid-frame, and dropping the
whole cache on every eviction rebuilt every later draw's set; several evictions in one frame
(walking or noclipping into a lit area) stacked the retired generations in the slot's retire
list until texturePool ran dry ("descriptor pool exhausted", lit draws dropped) and hitched.
A set that binds none of the freed handles stays valid: its views are all still live.
====================
*/
void VulkanBackend::InvalidateTextureSetsFor( const ImageHandle *handles, int count ) {
	auto usesFreed = [handles, count]( const TexSetKey &key ) {
		for ( int b = 0; b < VK_TEX_BINDINGS; b++ ) {
			if ( key.h[b] == 0 ) {
				continue;
			}
			for ( int i = 0; i < count; i++ ) {
				if ( key.h[b] == handles[i] ) {
					return true;
				}
			}
		}
		return false;
	};
	for ( auto it = textureSetCache.begin(); it != textureSetCache.end(); ) {
		if ( usesFreed( it->first ) ) {
			retiredTexSets[frameIndex].push_back( it->second );
			it = textureSetCache.erase( it );
		} else {
			++it;
		}
	}
	if ( boundTexSet != VK_NULL_HANDLE && usesFreed( boundTexKey ) ) {
		boundTexKey = TexSetKey{};
		boundTexSet = VK_NULL_HANDLE;
	}
}

/*
====================
VulkanBackend::CreateCaptureImage

Sampleable copy target for the M5 screen captures: RGBA8 (linear/clamp — the
filtering GL sets after every capture), RGBA16F when hdrFloat (an HDR frame's
_currentRender, so refraction samples the un-clamped float scene), or the
scene's depth-stencil format (nearest, sampled through a depth-aspect view).
Contents are undefined until the first CopyFramebufferToImage.
====================
*/
ImageHandle VulkanBackend::CreateCaptureImage( int w, int h, bool depth, bool hdrFloat ) {
	if ( device == VK_NULL_HANDLE || w <= 0 || h <= 0 ) {
		return 0;
	}
	if ( depth && sceneDepthFormat == VK_FORMAT_UNDEFINED ) {
		return 0;
	}

	VkImageCreateInfo ici = {};
	ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
	ici.imageType = VK_IMAGE_TYPE_2D;
	ici.format = depth ? sceneDepthFormat
	           : ( hdrFloat ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM );
	ici.extent = { (uint32_t)w, (uint32_t)h, 1 };
	ici.mipLevels = 1;
	ici.arrayLayers = 1;
	ici.samples = VK_SAMPLE_COUNT_1_BIT;
	ici.tiling = VK_IMAGE_TILING_OPTIMAL;
	ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
	ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	VmaAllocationCreateInfo aci = {};
	aci.usage = VMA_MEMORY_USAGE_AUTO;
	VkImage image = VK_NULL_HANDLE;
	VmaAllocation alloc = NULL;
	if ( !vkCheck( vmaCreateImage( vma, &ici, &aci, &image, &alloc, NULL ), "vmaCreateImage(capture)" ) ) {
		return 0;
	}

	ImageRec rec;
	rec.image = image;
	rec.alloc = alloc;
	{
		VkImageViewCreateInfo vi = {};
		vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
		vi.image = image;
		vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
		vi.format = ici.format;
		// A colour capture samples as opaque, like the GL_RGB texture the stock renderer copies
		// into. The blit carries the scene target's alpha along, which is whatever the last blend
		// left there - and in the float scene buffer the additive light passes push it far above
		// 1. Stock materials that draw a capture back alpha-blended (the implicit _scratch
		// material of the double vision, the D3XP _currentRender blend-backs, a camera monitor)
		// then extrapolated src*a + dst*(1-a) instead of blending: negative, complement-coloured
		// output wherever a bright light was on screen.
		if ( !depth ) {
			vi.components.a = VK_COMPONENT_SWIZZLE_ONE;
		}
		vi.subresourceRange.aspectMask = depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
		vi.subresourceRange.levelCount = 1;
		vi.subresourceRange.layerCount = 1;
		if ( !vkCheck( vkCreateImageView( device, &vi, NULL, &rec.view ), "vkCreateImageView(capture)" ) ) {
			vmaDestroyImage( vma, image, alloc );
			return 0;
		}
	}
	rec.sampler = GetSampler( depth ? TF_NEAREST : TF_LINEAR, TR_CLAMP, false );
	rec.live = true;
	rec.layout = VK_IMAGE_LAYOUT_UNDEFINED;
	rec.isDepth = depth;
	rec.width = w;
	rec.height = h;

	for ( size_t i = 0; i < imageTable.size(); i++ ) {
		if ( !imageTable[i].live ) {
			imageTable[i] = rec;
			return (ImageHandle)( i + 1 );
		}
	}
	imageTable.push_back( rec );
	return (ImageHandle)imageTable.size();
}

/*
====================
VulkanBackend::CopyFramebufferToImage

Copy a scene-image rect into a capture image, mid-pass: the render pass is
suspended (every pass variant leaves the color image TRANSFER_SRC_OPTIMAL)
and the next draw's EnsureScenePass resumes with the load variant.

src rect arrives in GL window coordinates (origin bottom-left). Color copies
blit with a vertical flip so the capture matches GL's bottom-up texture
memory — explicit-texcoord consumers (the player-view _scratch warps) then
sample identically to GL. Depth copies stay native top-down: their consumers
address by gl_FragCoord, which is top-down here, so native orientation is the
self-consistent one (and depth blits can't flip anyway).
====================
*/
void VulkanBackend::CopyFramebufferToImage( ImageHandle dst, int dstX, int dstY,
                                            int srcX, int srcY, int w, int h, bool depth ) {
	if ( device == VK_NULL_HANDLE || !frameOpen || skipFrame ) {
		return;
	}
	// "has the source been written this frame?" The source is the active frame target (the HDR scene
	// buffer) when one is set, else the swapchain sceneColor -- gate on THAT image's flag, exactly as
	// BeginPass picks everWritten. Testing sceneEverWritten unconditionally skipped every capture on the
	// first frame after a resize / vid_restart while an HDR frame target was active (sceneColor is only
	// written at the swap-time resolve), leaving the freshly (re)created capture image in UNDEFINED --
	// a later draw then sampled it as SHADER_READ_ONLY (validation error + one frame of garbled
	// _currentRender / _currentDepth feeding haze / glass / RT origins).
	bool srcWritten = sceneEverWritten;
	if ( frameTarget != 0 ) {
		const RenderTarget *ft = LookupTarget( frameTarget );
		if ( ft != NULL && ft->colorTarget ) {
			srcWritten = ft->everWritten;
		}
	}
	if ( !srcWritten ) {
		return;
	}
	if ( dst < 1 || dst > (ImageHandle)imageTable.size() || !imageTable[dst - 1].live ) {
		return;
	}
	ImageRec &rec = imageTable[dst - 1];
	if ( rec.isDepth != depth ) {
		return;
	}

	// The source is the active frame color: the frame target when one is set (the HDR scene
	// buffer, which under sub-native FSR2 is the WORLD render size, smaller than the window),
	// else sceneColor at the window size. Clip and flip against THAT image -- against the window
	// a render-size frame put every _currentRender / _currentDepth capture rows off, breaking
	// everything that reads them (RT shadow origins, SSAO, glass, reflections, haze).
	int sceneW = (int)sceneExtent.width;
	int sceneH = (int)sceneExtent.height;
	if ( frameTarget != 0 ) {
		const RenderTarget *ft = LookupTarget( frameTarget );
		if ( ft != NULL ) {
			sceneW = ft->w;
			sceneH = ft->h;
		}
	}
	// clip against the scene image (GL coords) and the destination
	if ( srcX < 0 ) { w += srcX; dstX -= srcX; srcX = 0; }
	if ( srcY < 0 ) { h += srcY; dstY -= srcY; srcY = 0; }
	if ( srcX + w > sceneW ) { w = sceneW - srcX; }
	if ( srcY + h > sceneH ) { h = sceneH - srcY; }
	if ( dstX + w > rec.width )  { w = rec.width - dstX; }
	if ( dstY + h > rec.height ) { h = rec.height - dstY; }
	if ( w <= 0 || h <= 0 || dstX < 0 || dstY < 0 ) {
		return;
	}
	const int vkTop = sceneH - srcY - h;	// GL bottom-left rect -> VK top-left row

	VkCommandBuffer cb = frames[frameIndex].cb;
	if ( insideScenePass ) {
		vkCmdEndRenderPass( cb );
		insideScenePass = false;
	}

	// destination -> TRANSFER_DST (orders after every prior read, this frame's
	// recorded draws and earlier submitted frames alike)
	VkImageMemoryBarrier toDst = {};
	toDst.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
	toDst.srcAccessMask = rec.layout == VK_IMAGE_LAYOUT_UNDEFINED ? 0 : VK_ACCESS_SHADER_READ_BIT;
	toDst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	toDst.oldLayout = rec.layout;
	toDst.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	toDst.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	toDst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	toDst.image = rec.image;
	// layout-transition barriers must cover every aspect of a combined
	// depth/stencil format, even when the copy itself only touches depth
	toDst.subresourceRange.aspectMask = depth
		? ( VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT ) : VK_IMAGE_ASPECT_COLOR_BIT;
	toDst.subresourceRange.levelCount = 1;
	toDst.subresourceRange.layerCount = 1;
	vkCmdPipelineBarrier( cb,
		rec.layout == VK_IMAGE_LAYOUT_UNDEFINED ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
		VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &toDst );

	if ( !depth ) {
		// source = the active frame color (sceneColor, or the HDR buffer when a
		// frame target is set). sceneColor rests in TRANSFER_SRC between passes; a
		// sampled color target rests in SHADER_READ_ONLY, so round-trip it here.
		VkImage       srcImg = FrameColorImage();
		VkImageLayout between = FrameColorBetweenLayout();
		const bool    needRT = ( between != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL );
		if ( needRT ) {
			VkImageMemoryBarrier b = {};
			b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
			b.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
			b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
			b.oldLayout = between;
			b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
			b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			b.image = srcImg;
			b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
			b.subresourceRange.levelCount = 1;
			b.subresourceRange.layerCount = 1;
			vkCmdPipelineBarrier( cb, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
				0, 0, NULL, 0, NULL, 1, &b );
		}
		// flip while blitting (reversed src y corners) to reach GL's bottom-up layout
		VkImageBlit blit = {};
		blit.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		blit.srcSubresource.layerCount = 1;
		blit.srcOffsets[0] = { srcX, vkTop + h, 0 };
		blit.srcOffsets[1] = { srcX + w, vkTop, 1 };
		blit.dstSubresource = blit.srcSubresource;
		blit.dstOffsets[0] = { dstX, dstY, 0 };
		blit.dstOffsets[1] = { dstX + w, dstY + h, 1 };
		vkCmdBlitImage( cb, srcImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
			rec.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_NEAREST );
		if ( needRT ) {
			VkImageMemoryBarrier b = {};
			b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
			b.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
			b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
			b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
			b.newLayout = between;
			b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			b.image = srcImg;
			b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
			b.subresourceRange.levelCount = 1;
			b.subresourceRange.layerCount = 1;
			vkCmdPipelineBarrier( cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
				0, 0, NULL, 0, NULL, 1, &b );
		}
	} else {
		// depth (sceneDepth, or the HDR buffer's depth-stencil when a frame target
		// is set) stays DEPTH_STENCIL_ATTACHMENT_OPTIMAL between passes; round-trip
		// it through TRANSFER_SRC for the copy
		VkImage srcDepth = FrameDepthImage();
		VkImageMemoryBarrier srcBar = {};
		srcBar.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		srcBar.srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
		srcBar.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
		srcBar.oldLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
		srcBar.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
		srcBar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		srcBar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		srcBar.image = srcDepth;
		srcBar.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
		srcBar.subresourceRange.levelCount = 1;
		srcBar.subresourceRange.layerCount = 1;
		vkCmdPipelineBarrier( cb, VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
			0, 0, NULL, 0, NULL, 1, &srcBar );

		VkImageCopy c = {};
		c.srcSubresource.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
		c.srcSubresource.layerCount = 1;
		c.srcOffset = { srcX, vkTop, 0 };
		c.dstSubresource = c.srcSubresource;
		c.dstOffset = { dstX, dstY, 0 };
		c.extent = { (uint32_t)w, (uint32_t)h, 1 };
		vkCmdCopyImage( cb, srcDepth, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
			rec.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c );

		VkImageMemoryBarrier srcBack = srcBar;
		srcBack.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
		srcBack.dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
		srcBack.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
		srcBack.newLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
		vkCmdPipelineBarrier( cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
			VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
			0, 0, NULL, 0, NULL, 1, &srcBack );
	}

	// destination -> SHADER_READ for the stages that sample it
	VkImageMemoryBarrier toRead = toDst;
	toRead.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	toRead.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
	toRead.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	toRead.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	vkCmdPipelineBarrier( cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
		0, 0, NULL, 0, NULL, 1, &toRead );
	rec.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
}

/*
====================
VulkanBackend::UpdateTexture2D

Full same-size re-upload of an RGBA8 texture inside the frame's command
stream (cinematic frames). Staged through the per-slot transfer ring; the
in-cb barriers order the write against this frame's earlier samples and any
still-executing prior frame.
====================
*/
void VulkanBackend::UpdateTexture2D( ImageHandle dst, int w, int h, const void *pixels ) {
	if ( device == VK_NULL_HANDLE || !frameOpen || skipFrame || pixels == NULL ) {
		return;
	}
	if ( dst < 1 || dst > (ImageHandle)imageTable.size() || !imageTable[dst - 1].live ) {
		return;
	}
	ImageRec &rec = imageTable[dst - 1];
	if ( rec.width != w || rec.height != h ) {
		return;		// size changes recreate the image (caller's contract)
	}

	const int bytes = w * h * 4;
	BufferHandle stagingHandle = 0;
	int stagingOfs = AllocFromRing( stagingRing[frameIndex], pixels, bytes, 16, 0, &stagingHandle );
	VkBuffer staging = LookupBuffer( stagingHandle );
	if ( staging == VK_NULL_HANDLE ) {
		return;
	}

	VkCommandBuffer cb = frames[frameIndex].cb;
	if ( insideScenePass ) {
		vkCmdEndRenderPass( cb );
		insideScenePass = false;
	}

	VkImageMemoryBarrier toDst = {};
	toDst.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
	toDst.srcAccessMask = rec.layout == VK_IMAGE_LAYOUT_UNDEFINED ? 0 : VK_ACCESS_SHADER_READ_BIT;
	toDst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	toDst.oldLayout = rec.layout;
	toDst.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	toDst.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	toDst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	toDst.image = rec.image;
	toDst.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	toDst.subresourceRange.levelCount = 1;
	toDst.subresourceRange.layerCount = 1;
	vkCmdPipelineBarrier( cb,
		rec.layout == VK_IMAGE_LAYOUT_UNDEFINED ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
		VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &toDst );

	VkBufferImageCopy c = {};
	c.bufferOffset = (VkDeviceSize)stagingOfs;
	c.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	c.imageSubresource.layerCount = 1;
	c.imageExtent = { (uint32_t)w, (uint32_t)h, 1 };
	vkCmdCopyBufferToImage( cb, staging, rec.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c );

	VkImageMemoryBarrier toRead = toDst;
	toRead.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	toRead.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
	toRead.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	toRead.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	vkCmdPipelineBarrier( cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
		0, 0, NULL, 0, NULL, 1, &toRead );
	rec.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
}

/*
====================
VulkanBackend::ReadPixelsRGB

M6 screenshots: read a rect of the last completed frame out of the scene
image (it keeps the frame between passes/frames, layout TRANSFER_SRC) into
the glReadPixels(GL_RGB) layout the callers expect — GL window coords, rows
bottom-up, padded to 4-byte boundaries. Synchronous by design: waits the
queue idle, one-off copy through the upload command buffer, fence wait.
====================
*/
bool VulkanBackend::ReadPixelsRGB( unsigned char *dest, int x, int y, int w, int h ) {
	if ( device == VK_NULL_HANDLE || sceneColor == VK_NULL_HANDLE || !sceneEverWritten
	     || dest == NULL || uploadCb == VK_NULL_HANDLE ) {
		return false;
	}
	const int sceneW = (int)sceneExtent.width;
	const int sceneH = (int)sceneExtent.height;
	if ( x < 0 || y < 0 || w <= 0 || h <= 0 || x + w > sceneW || y + h > sceneH ) {
		// clamp like glReadPixels would; out-of-range rows stay untouched
		if ( x < 0 ) { w += x; x = 0; }
		if ( y < 0 ) { h += y; y = 0; }
		if ( x + w > sceneW ) { w = sceneW - x; }
		if ( y + h > sceneH ) { h = sceneH - y; }
		if ( w <= 0 || h <= 0 ) {
			return false;
		}
	}

	// all rendering that wrote the image must be complete before we copy
	vkQueueWaitIdle( gfxQueue );

	VkBuffer buf = VK_NULL_HANDLE;
	VmaAllocation alloc = NULL;
	byte *mapped = NULL;
	{
		VkBufferCreateInfo bci = {};
		bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
		bci.size = (VkDeviceSize)w * h * 4;
		bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
		VmaAllocationCreateInfo aci = {};
		aci.usage = VMA_MEMORY_USAGE_AUTO;
		aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
		aci.requiredFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
		VmaAllocationInfo info = {};
		if ( !vkCheck( vmaCreateBuffer( vma, &bci, &aci, &buf, &alloc, &info ), "vmaCreateBuffer(readback)" ) ) {
			return false;
		}
		mapped = (byte *)info.pMappedData;
	}

	BeginSyncUpload( "sync:ReadPixelsRGB" );

	// make the color writes available to transfer reads (queue is idle, so
	// this is a memory barrier, not an execution race)
	VkMemoryBarrier mb = {};
	mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
	mb.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
	mb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
	vkCmdPipelineBarrier( uploadCb,
		VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
		VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, NULL, 0, NULL );

	// GL bottom-left rect -> VK top-left row
	VkBufferImageCopy c = {};
	c.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	c.imageSubresource.layerCount = 1;
	c.imageOffset = { x, sceneH - y - h, 0 };
	c.imageExtent = { (uint32_t)w, (uint32_t)h, 1 };
	vkCmdCopyImageToBuffer( uploadCb, sceneColor, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &c );

	EndSyncUpload( "vkWaitForFences(ReadPixelsRGB)" );

	// RGBA top-down -> RGB bottom-up with 4-byte row padding (the GL contract)
	const int dstRow = ( w * 3 + 3 ) & ~3;
	for ( int r = 0; r < h; r++ ) {
		const byte *src = mapped + (size_t)( h - 1 - r ) * w * 4;
		byte *dst = dest + (size_t)r * dstRow;
		for ( int i = 0; i < w; i++ ) {
			dst[i * 3 + 0] = src[i * 4 + 0];
			dst[i * 3 + 1] = src[i * 4 + 1];
			dst[i * 3 + 2] = src[i * 4 + 2];
		}
	}

	vmaDestroyBuffer( vma, buf, alloc );
	return true;
}

/*
====================
VulkanBackend::CreateTextureCube

Six RGBA8 faces in GL_TEXTURE_CUBE_MAP_POSITIVE_X.. order, with a CPU mip
chain per face (the same R_MipMap the GL path uses in GenerateCubeImage).
Sampler is clamp-to-edge — the only mode that makes sense on a cube.
====================
*/
ImageHandle VulkanBackend::CreateTextureCube( int size, const void * const pics[6],
                                              int textureFilter, bool allowMips ) {
	if ( device == VK_NULL_HANDLE || size <= 0 || pics == NULL || uploadCb == VK_NULL_HANDLE ) {
		return 0;
	}
	for ( int f = 0; f < 6; f++ ) {
		if ( pics[f] == NULL ) {
			return 0;
		}
	}

	// per-face level lists (level 0 borrows the caller's pixels)
	struct level_t { const byte *data; int size; };
	std::vector<level_t> levels[6];
	std::vector<byte *> owned;
	uint32_t numLevels = 1;
	for ( int f = 0; f < 6; f++ ) {
		levels[f].push_back( { (const byte *)pics[f], size } );
		if ( allowMips ) {
			const byte *src = (const byte *)pics[f];
			int ls = size;
			while ( ls > 1 ) {
				byte *shrunk = R_MipMap( src, ls, ls, false );
				ls >>= 1;
				owned.push_back( shrunk );
				levels[f].push_back( { shrunk, ls } );
				src = shrunk;
			}
		}
		numLevels = (uint32_t)levels[f].size();
	}

	VkDeviceSize faceBytes = 0;
	for ( uint32_t l = 0; l < numLevels; l++ ) {
		faceBytes += (VkDeviceSize)levels[0][l].size * levels[0][l].size * 4;
	}
	const VkDeviceSize total = faceBytes * 6;

	// staging buffer: all levels of face 0, then face 1, ...
	VkBuffer staging = VK_NULL_HANDLE;
	VmaAllocation stagingAlloc = NULL;
	{
		VkBufferCreateInfo bci = {};
		bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
		bci.size = total;
		bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
		VmaAllocationCreateInfo aci = {};
		aci.usage = VMA_MEMORY_USAGE_AUTO;
		aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
		aci.requiredFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
		VmaAllocationInfo info = {};
		if ( !vkCheck( vmaCreateBuffer( vma, &bci, &aci, &staging, &stagingAlloc, &info ), "vmaCreateBuffer(cube staging)" ) ) {
			for ( size_t i = 0; i < owned.size(); i++ ) { R_StaticFree( owned[i] ); }
			return 0;
		}
		byte *dst = (byte *)info.pMappedData;
		for ( int f = 0; f < 6; f++ ) {
			for ( uint32_t l = 0; l < numLevels; l++ ) {
				const size_t bytes = (size_t)levels[f][l].size * levels[f][l].size * 4;
				memcpy( dst, levels[f][l].data, bytes );
				dst += bytes;
			}
		}
	}
	for ( size_t i = 0; i < owned.size(); i++ ) { R_StaticFree( owned[i] ); }

	VkImage image = VK_NULL_HANDLE;
	VmaAllocation alloc = NULL;
	{
		VkImageCreateInfo ici = {};
		ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
		ici.flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
		ici.imageType = VK_IMAGE_TYPE_2D;
		ici.format = VK_FORMAT_R8G8B8A8_UNORM;
		ici.extent = { (uint32_t)size, (uint32_t)size, 1 };
		ici.mipLevels = numLevels;
		ici.arrayLayers = 6;
		ici.samples = VK_SAMPLE_COUNT_1_BIT;
		ici.tiling = VK_IMAGE_TILING_OPTIMAL;
		ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
		ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		VmaAllocationCreateInfo aci = {};
		aci.usage = VMA_MEMORY_USAGE_AUTO;
		if ( !vkCheck( vmaCreateImage( vma, &ici, &aci, &image, &alloc, NULL ), "vmaCreateImage(cube)" ) ) {
			vmaDestroyBuffer( vma, staging, stagingAlloc );
			return 0;
		}
	}

	// r_vkCubeUploadAsync: recorded on this slot's pre-frame upload cb like a 2D texture (see UploadTexture2DLevels).
	// No bindless rewrite here (cubes are not in the array), so the 2D path's recently-freed-slot skip is not needed.
	bool async = false;
	{
		VkCommandBuffer cb = uploadCb;
		VkCommandBuffer pre = ( r_vkCubeUploadAsync.GetBool() && r_vkTextureUploadAsync.GetBool() ) ? OpenPreUpload() : VK_NULL_HANDLE;
		if ( pre != VK_NULL_HANDLE ) {
			cb = pre;
			async = true;
		} else {
			BeginSyncUpload( "sync:CreateTextureCube" );
		}

		VkImageMemoryBarrier toDst = {};
		toDst.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		toDst.srcAccessMask = 0;
		toDst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		toDst.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		toDst.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		toDst.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		toDst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		toDst.image = image;
		toDst.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		toDst.subresourceRange.levelCount = numLevels;
		toDst.subresourceRange.layerCount = 6;
		vkCmdPipelineBarrier( cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
			0, 0, NULL, 0, NULL, 1, &toDst );

		VkDeviceSize bufOfs = 0;
		for ( int f = 0; f < 6; f++ ) {
			for ( uint32_t l = 0; l < numLevels; l++ ) {
				VkBufferImageCopy c = {};
				c.bufferOffset = bufOfs;
				c.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
				c.imageSubresource.mipLevel = l;
				c.imageSubresource.baseArrayLayer = (uint32_t)f;
				c.imageSubresource.layerCount = 1;
				c.imageExtent = { (uint32_t)levels[f][l].size, (uint32_t)levels[f][l].size, 1 };
				vkCmdCopyBufferToImage( cb, staging, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c );
				bufOfs += (VkDeviceSize)levels[f][l].size * levels[f][l].size * 4;
			}
		}

		VkImageMemoryBarrier toRead = toDst;
		toRead.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		toRead.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
		toRead.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		toRead.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		// async: no fence wait follows, so the barrier must reach every later reader on the queue (compute and ray-query
		// passes too), as in UploadTexture2DLevels
		vkCmdPipelineBarrier( cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
			async ? VK_PIPELINE_STAGE_ALL_COMMANDS_BIT : VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
			0, 0, NULL, 0, NULL, 1, &toRead );

		if ( async ) {
			preUploadPending.push_back( std::make_pair( staging, stagingAlloc ) );	// freed after the slot's frame fence
			staging = VK_NULL_HANDLE;
		} else {
			EndSyncUpload( "vkWaitForFences(CreateTextureCube)" );
		}
	}
	if ( staging != VK_NULL_HANDLE ) {
		vmaDestroyBuffer( vma, staging, stagingAlloc );
	}

	ImageRec rec;
	rec.image = image;
	rec.alloc = alloc;
	{
		VkImageViewCreateInfo vi = {};
		vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
		vi.image = image;
		vi.viewType = VK_IMAGE_VIEW_TYPE_CUBE;
		vi.format = VK_FORMAT_R8G8B8A8_UNORM;
		vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		vi.subresourceRange.levelCount = numLevels;
		vi.subresourceRange.layerCount = 6;
		if ( !vkCheck( vkCreateImageView( device, &vi, NULL, &rec.view ), "vkCreateImageView(cube)" ) ) {
			if ( async ) {
				SubmitPreUpload( PRE_UPLOAD_WAIT_IDLE );	// the unsubmitted pre-upload copies into it: finish that first (OOM path)
			}
			vmaDestroyImage( vma, image, alloc );
			return 0;
		}
	}
	rec.sampler = GetSampler( textureFilter, TR_CLAMP, numLevels > 1 );
	rec.live = true;

	for ( size_t i = 0; i < imageTable.size(); i++ ) {
		if ( !imageTable[i].live ) {
			imageTable[i] = rec;
			return (ImageHandle)( i + 1 );
		}
	}
	imageTable.push_back( rec );
	return (ImageHandle)imageTable.size();
}

/*
====================
VulkanBackend::CreateShadowDummy / DestroyShadowDummy

1x1 D32 image (single face or cube) in SHADER_READ_ONLY layout plus a
compare-enabled sampler, so sampler2DShadow / samplerCubeShadow descriptor
slots are always valid. Content is never actually sampled — the shaders gate
the shadow lookups on u_shadowParms.x, which stays 0 until M7 shadow maps.
====================
*/
bool VulkanBackend::CreateShadowDummy( ShadowDummy &d, bool cube ) {
	VkImageCreateInfo ici = {};
	ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
	ici.flags = cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0;
	ici.imageType = VK_IMAGE_TYPE_2D;
	ici.format = VK_FORMAT_D32_SFLOAT;
	ici.extent = { 1, 1, 1 };
	ici.mipLevels = 1;
	ici.arrayLayers = cube ? 6 : 1;
	ici.samples = VK_SAMPLE_COUNT_1_BIT;
	ici.tiling = VK_IMAGE_TILING_OPTIMAL;
	ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
	ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	VmaAllocationCreateInfo aci = {};
	aci.usage = VMA_MEMORY_USAGE_AUTO;
	if ( !vkCheck( vmaCreateImage( vma, &ici, &aci, &d.image, &d.alloc, NULL ), "vmaCreateImage(shadow dummy)" ) ) {
		return false;
	}

	// transition to SHADER_READ_ONLY (content undefined, never read)
	BeginSyncUpload( "sync:CreateShadowDummy" );
	VkImageMemoryBarrier b = {};
	b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
	b.srcAccessMask = 0;
	b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
	b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.image = d.image;
	b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
	b.subresourceRange.levelCount = 1;
	b.subresourceRange.layerCount = cube ? 6 : 1;
	vkCmdPipelineBarrier( uploadCb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
		0, 0, NULL, 0, NULL, 1, &b );
	EndSyncUpload( "vkWaitForFences(CreateShadowDummy)" );

	VkImageViewCreateInfo vi = {};
	vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
	vi.image = d.image;
	vi.viewType = cube ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D;
	vi.format = VK_FORMAT_D32_SFLOAT;
	vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
	vi.subresourceRange.levelCount = 1;
	vi.subresourceRange.layerCount = cube ? 6 : 1;
	if ( !vkCheck( vkCreateImageView( device, &vi, NULL, &d.view ), "vkCreateImageView(shadow dummy)" ) ) {
		return false;
	}

	VkSamplerCreateInfo sci = {};
	sci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
	sci.magFilter = sci.minFilter = VK_FILTER_LINEAR;
	sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
	sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
	sci.compareEnable = VK_TRUE;
	sci.compareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
	return vkCheck( vkCreateSampler( device, &sci, NULL, &d.sampler ), "vkCreateSampler(shadow dummy)" );
}

void VulkanBackend::DestroyShadowDummy( ShadowDummy &d ) {
	if ( d.sampler ) { vkDestroySampler( device, d.sampler, NULL ); }
	if ( d.view )    { vkDestroyImageView( device, d.view, NULL ); }
	if ( d.image )   { vmaDestroyImage( vma, d.image, d.alloc ); }
	d = ShadowDummy();
}

/*
===============================================================================

	M7 render targets — depth shadow maps (docs/vulkan-backend.md M7)

	Depth-only offscreen targets, 2D (projected/spot lights) or 6-face cube
	(point lights). shadow_sm/shadow_sm_cube write the light's linear falloff to
	gl_FragDepth, which interaction.frag compares against — an explicit [0,1]
	value, so the GL/VK NDC-depth difference is irrelevant here. The one VK
	nuance: the pass renders with a plain (non-Y-flipped) viewport, so the
	projective (s/q, t/q) write reads back self-consistently, matching GL.

===============================================================================
*/

// Shared LINEAR + clamp + LEQUAL-compare sampler for every shadow map (matches
// GL3's per-target GL_COMPARE_REF_TO_TEXTURE / GL_LEQUAL / GL_LINEAR setup).
VkSampler VulkanBackend::ShadowCompareSampler() {
	if ( shadowCompareSampler == VK_NULL_HANDLE ) {
		VkSamplerCreateInfo sci = {};
		sci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
		sci.magFilter = sci.minFilter = VK_FILTER_LINEAR;
		sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
		sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
		sci.compareEnable = VK_TRUE;
		sci.compareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
		sci.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;	// out-of-map = depth 1 = unshadowed
		vkCheck( vkCreateSampler( device, &sci, NULL, &shadowCompareSampler ), "vkCreateSampler(shadow compare)" );
	}
	return shadowCompareSampler;
}

// The single depth-only render pass every shadow target shares: clear depth →
// draw occluders → leave the image SHADER_READ_ONLY for sampling. Cube faces
// are single-layer depth attachments, structurally identical to the 2D map.
bool VulkanBackend::EnsureShadowPass() {
	if ( shadowPass != VK_NULL_HANDLE ) {
		return true;
	}
	VkAttachmentDescription att = {};
	att.format = VK_FORMAT_D32_SFLOAT;
	att.samples = VK_SAMPLE_COUNT_1_BIT;
	att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
	att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
	att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
	att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
	att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	att.finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

	VkAttachmentReference depthRef = { 0, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };
	VkSubpassDescription sub = {};
	sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
	sub.pDepthStencilAttachment = &depthRef;

	// prior sampling of last frame's map must finish before we overwrite it;
	// our depth writes must be visible to the interaction pass that samples it
	VkSubpassDependency deps[2] = {};
	deps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
	deps[0].dstSubpass = 0;
	deps[0].srcStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
	deps[0].srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
	deps[0].dstStageMask = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
	deps[0].dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
	deps[1].srcSubpass = 0;
	deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
	deps[1].srcStageMask = VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
	deps[1].srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
	deps[1].dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
	deps[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;

	VkRenderPassCreateInfo rpi = {};
	rpi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
	rpi.attachmentCount = 1;
	rpi.pAttachments = &att;
	rpi.subpassCount = 1;
	rpi.pSubpasses = &sub;
	rpi.dependencyCount = 2;
	rpi.pDependencies = deps;
	return vkCheck( vkCreateRenderPass( device, &rpi, NULL, &shadowPass ), "vkCreateRenderPass(shadow)" );
}

int VulkanBackend::ClampTargetSize( int size, const char *kind, bool cube ) const {
	if ( size <= 0 ) {
		return 1;
	}
	// Clamp to the actual device limit only. Exceeding maxImageDimension is guaranteed-invalid
	// usage (a validation-error / device-lost path), so that is the real safety bound. Do NOT
	// impose an arbitrary lower ceiling: color targets are screen-sized and a hard 4096 cap
	// would squish the scene on high-res / ultrawide displays (this class of GPU reports far
	// more than 4096, e.g. 16384-32768).
	int limit = cube ? (int)physProps.limits.maxImageDimensionCube
	                 : (int)physProps.limits.maxImageDimension2D;
	if ( limit < 1 ) {
		limit = 16384; // defensive fallback if the driver reported nothing
	}
	if ( size <= limit ) {
		return size;
	}
	common->Warning( "VK: %s size %d exceeds the device limit %d; clamping to %d to avoid an invalid-usage / device-lost path",
		kind, size, limit, limit );
	return limit;
}

// Allocate a depth image (2D or cube), its sample view + per-face render views,
// framebuffer(s), and register the sampleable ImageRec. Returns false (and
// leaves t clean) on failure.
bool VulkanBackend::CreateDepthTarget( RenderTarget &t, int w, int h, bool cube ) {
	if ( device == VK_NULL_HANDLE || !EnsureShadowPass() ) {
		return false;
	}
	const int safeW = ClampTargetSize( w, cube ? "cube shadow" : "shadow map", cube );
	const int safeH = ClampTargetSize( h, cube ? "cube shadow" : "shadow map", cube );
	const int layers = cube ? 6 : 1;
	t.cube = cube;
	t.w = safeW;
	t.h = safeH;
	t.depthFormat = VK_FORMAT_D32_SFLOAT;

	VkImageCreateInfo ici = {};
	ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
	ici.flags = cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0;
	ici.imageType = VK_IMAGE_TYPE_2D;
	ici.format = t.depthFormat;
	ici.extent = { (uint32_t)safeW, (uint32_t)safeH, 1 };
	ici.mipLevels = 1;
	ici.arrayLayers = (uint32_t)layers;
	ici.samples = VK_SAMPLE_COUNT_1_BIT;
	ici.tiling = VK_IMAGE_TILING_OPTIMAL;
	ici.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
	ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	VmaAllocationCreateInfo aci = {};
	aci.usage = VMA_MEMORY_USAGE_AUTO;
	if ( !vkCheck( vmaCreateImage( vma, &ici, &aci, &t.depthImage, &t.depthAlloc, NULL ), "vmaCreateImage(shadow map)" ) ) {
		t = RenderTarget();
		return false;
	}

	// sampled view: cube (all 6 layers) or plain 2D
	VkImageViewCreateInfo vwi = {};
	vwi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
	vwi.image = t.depthImage;
	vwi.viewType = cube ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D;
	vwi.format = t.depthFormat;
	vwi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
	vwi.subresourceRange.levelCount = 1;
	vwi.subresourceRange.layerCount = (uint32_t)layers;
	if ( !vkCheck( vkCreateImageView( device, &vwi, NULL, &t.sampleView ), "vkCreateImageView(shadow sample)" ) ) {
		FreeTargetObjects( t );
		t = RenderTarget();
		return false;
	}

	// render view(s) + framebuffer(s). 2D reuses the sample view as its
	// attachment; the cube needs one single-layer 2D view per face.
	for ( int f = 0; f < layers; f++ ) {
		VkImageView renderView = t.sampleView;
		if ( cube ) {
			VkImageViewCreateInfo fvi = vwi;
			fvi.viewType = VK_IMAGE_VIEW_TYPE_2D;
			fvi.subresourceRange.baseArrayLayer = (uint32_t)f;
			fvi.subresourceRange.layerCount = 1;
			if ( !vkCheck( vkCreateImageView( device, &fvi, NULL, &t.faceView[f] ), "vkCreateImageView(shadow face)" ) ) {
				FreeTargetObjects( t );
				t = RenderTarget();
				return false;
			}
			renderView = t.faceView[f];
		}
		VkFramebufferCreateInfo fbi = {};
		fbi.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
		fbi.renderPass = shadowPass;
		fbi.attachmentCount = 1;
		fbi.pAttachments = &renderView;
		fbi.width = (uint32_t)safeW;
		fbi.height = (uint32_t)safeH;
		fbi.layers = 1;
		if ( !vkCheck( vkCreateFramebuffer( device, &fbi, NULL, &t.fb[f] ), "vkCreateFramebuffer(shadow)" ) ) {
			FreeTargetObjects( t );
			t = RenderTarget();
			return false;
		}
	}

	// register the sampleable ImageRec (borrowed image/view — freed by the RT,
	// not the generic image path). The descriptor writer binds it at unit 7/8.
	ImageRec rec;
	rec.image = t.depthImage;
	rec.alloc = NULL;					// owned by the RenderTarget
	rec.view = t.sampleView;			// owned by the RenderTarget
	rec.sampler = ShadowCompareSampler();
	rec.live = true;
	rec.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	rec.isDepth = true;
	rec.width = w;
	rec.height = h;
	t.sampleImage = 0;
	for ( size_t i = 0; i < imageTable.size(); i++ ) {
		if ( !imageTable[i].live ) {
			imageTable[i] = rec;
			t.sampleImage = (ImageHandle)( i + 1 );
			break;
		}
	}
	if ( t.sampleImage == 0 ) {
		imageTable.push_back( rec );
		t.sampleImage = (ImageHandle)imageTable.size();
	}

	t.live = true;
	return true;
}

RenderTargetHandle VulkanBackend::CreateRenderTarget( ImageFormat fmt, int w, int h ) {
	if ( device == VK_NULL_HANDLE || w <= 0 || h <= 0 ) {
		return 0;
	}
	// IF_DEPTH24 = a 2D shadow map (depth-only). IF_RGBA16F/IF_RGBA8 = a color-only
	// target sampled as an ordinary texture: the HDR FXAA ping, and later the SSR
	// march/history buffers. IF_DEPTH24_STENCIL8 (SSAO color+depth) still stubbed.
	if ( fmt == IF_DEPTH24 ) {
		int slot = AllocTargetSlot();
		if ( !CreateDepthTarget( targetTable[slot], w, h, false ) ) {
			targetTable[slot] = RenderTarget();
			return 0;
		}
		return EncodeTargetHandle( slot );
	}
	VkFormat cf = ( fmt == IF_RGBA16F ) ? VK_FORMAT_R16G16B16A16_SFLOAT
	            : ( fmt == IF_RGBA32F ) ? VK_FORMAT_R32G32B32A32_SFLOAT
	            : ( fmt == IF_R16F ) ? VK_FORMAT_R16_SFLOAT
	            : ( fmt == IF_RG16F ) ? VK_FORMAT_R16G16_SFLOAT
	            : ( fmt == IF_RG32F ) ? VK_FORMAT_R32G32_SFLOAT
	            : ( fmt == IF_RGBA8 ) ? VK_FORMAT_R8G8B8A8_UNORM : VK_FORMAT_UNDEFINED;
	if ( cf == VK_FORMAT_UNDEFINED ) {
		return 0;
	}
	int slot = AllocTargetSlot();
	if ( !CreateColorTarget( targetTable[slot], w, h, cf, 1, /*ds*/false, /*frameCapable*/false ) ) {
		targetTable[slot] = RenderTarget();
		return 0;
	}
	return EncodeTargetHandle( slot );
}

// SSAO Phase 1: a color target carrying a render-generated mip chain. Level 0 is a
// normal color attachment (a fullscreen linearize pass renders into it); levels 1..N
// are filled by a per-level max-downsample (BeginTargetMipPass + a downsample shader).
// The whole chain is sampled with an explicit textureLod (see CreateColorTarget).
RenderTargetHandle VulkanBackend::CreateRenderTargetMipped( ImageFormat fmt, int w, int h, int mipLevels ) {
	if ( device == VK_NULL_HANDLE || w <= 0 || h <= 0 ) {
		return 0;
	}
	VkFormat cf = ( fmt == IF_RGBA16F ) ? VK_FORMAT_R16G16B16A16_SFLOAT
	            : ( fmt == IF_R16F ) ? VK_FORMAT_R16_SFLOAT
	            : ( fmt == IF_RGBA8 ) ? VK_FORMAT_R8G8B8A8_UNORM : VK_FORMAT_UNDEFINED;
	if ( cf == VK_FORMAT_UNDEFINED ) {
		return 0;
	}
	// clamp the request to the image's real mip count (floor(log2(max(w,h))) + 1)
	int maxLevels = 1;
	for ( int d = ( w > h ? w : h ); d > 1; d >>= 1 ) { maxLevels++; }
	if ( mipLevels < 1 ) { mipLevels = 1; }
	if ( mipLevels > maxLevels ) { mipLevels = maxLevels; }
	// the per-level view/framebuffer/input arrays are [MAX_MIP]; never index past them
	if ( mipLevels > RenderTarget::MAX_MIP ) { mipLevels = RenderTarget::MAX_MIP; }

	int slot = AllocTargetSlot();
	if ( !CreateColorTarget( targetTable[slot], w, h, cf, 1, /*ds*/false, /*frameCapable*/false, mipLevels ) ) {
		targetTable[slot] = RenderTarget();
		return 0;
	}
	return EncodeTargetHandle( slot );
}

// RTAO ray + NRD guide MRT: R16F hit distance, R16F view z, RGBA16F packed normal; color-only.
RenderTargetHandle VulkanBackend::CreateRenderTargetBlurRay( int w, int h ) {
	if ( device == VK_NULL_HANDLE ) {
		return 0;
	}
	// @0 = the blur's RGBA16F working data; @1 = the RG8 per-pixel summary the tile pass reads
	static const VkFormat fmts[2] = { VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R8G8_UNORM };
	int slot = AllocTargetSlot();
	if ( !CreateColorTarget( targetTable[slot], w, h, VK_FORMAT_R16G16B16A16_SFLOAT, 2, /*ds*/false, /*frameCapable*/false, /*mipLevels*/1, fmts ) ) {
		targetTable[slot] = RenderTarget();
		return 0;
	}
	return EncodeTargetHandle( slot );
}

RenderTargetHandle VulkanBackend::CreateRenderTargetRtaoMrt( int w, int h ) {
	if ( device == VK_NULL_HANDLE ) {
		return 0;
	}
	static const VkFormat fmts[3] = { VK_FORMAT_R16_SFLOAT, VK_FORMAT_R16_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT };
	int slot = AllocTargetSlot();
	if ( !CreateColorTarget( targetTable[slot], w, h, VK_FORMAT_R16_SFLOAT, 3, /*ds*/false, /*frameCapable*/false, /*mipLevels*/1, fmts ) ) {
		targetTable[slot] = RenderTarget();
		return 0;
	}
	return EncodeTargetHandle( slot );
}

// RT GI radiance MRT (docs/rtx-rtgi.md H6): attachment 0 = RGBA16F radiance (vs the RTAO MRT's R16F
// occlusion) so a bounce hit's colour fits; 1 = R16F signed view z, 2 = RGBA16F packed world normal -
// the same NRD guides the RTAO ray writes, so the H6b DIFFUSE denoise drops in with the RTAO wiring. VK only.
// ReSTIR DI SH gather MRT: the RTGI MRT plus a 4th RGBA16F attachment for SH1 (direction * luminance)
RenderTargetHandle VulkanBackend::CreateRenderTargetRtgiShMrt( int w, int h ) {
	if ( device == VK_NULL_HANDLE ) {
		return 0;
	}
	static const VkFormat fmts[4] = { VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R16_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT };
	int slot = AllocTargetSlot();
	if ( !CreateColorTarget( targetTable[slot], w, h, VK_FORMAT_R16G16B16A16_SFLOAT, 4, /*ds*/false, /*frameCapable*/false, /*mipLevels*/1, fmts ) ) {
		targetTable[slot] = RenderTarget();
		return 0;
	}
	return EncodeTargetHandle( slot );
}

RenderTargetHandle VulkanBackend::CreateRenderTargetReStirDIMrt( int w, int h ) {
	if ( device == VK_NULL_HANDLE ) {
		return 0;
	}
	// att1 = ( view z, gradient luminance ) at FULL float precision: the R1 gradient reconstructs last frame's sample point from
	// the stored view z and must land on the very point the gather shaded (a half-float z wobbles it with the FSR2 jitter)
	// att3 = ( SH1.xyz, chosen light row + 1 + 0.25 x boost reason ) at FULL float precision: the row id is an integer, exact
	// to 2048 in fp16, which capped the light buffer at 511 rows; emissive mode's one-row-per-fixture needs thousands (E2 v3)
	static const VkFormat fmts[4] = { VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R32G32_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R32G32B32A32_SFLOAT };
	int slot = AllocTargetSlot();
	if ( !CreateColorTarget( targetTable[slot], w, h, VK_FORMAT_R16G16B16A16_SFLOAT, 4, /*ds*/false, /*frameCapable*/false, /*mipLevels*/1, fmts ) ) {
		targetTable[slot] = RenderTarget();
		return 0;
	}
	return EncodeTargetHandle( slot );
}

RenderTargetHandle VulkanBackend::CreateRenderTargetRtgiMrt( int w, int h ) {
	if ( device == VK_NULL_HANDLE ) {
		return 0;
	}
	static const VkFormat fmts[3] = { VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R16_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT };
	int slot = AllocTargetSlot();
	if ( !CreateColorTarget( targetTable[slot], w, h, VK_FORMAT_R16G16B16A16_SFLOAT, 3, /*ds*/false, /*frameCapable*/false, /*mipLevels*/1, fmts ) ) {
		targetTable[slot] = RenderTarget();
		return 0;
	}
	return EncodeTargetHandle( slot );
}

// Begin a fullscreen pass rendering into mip LEVEL of a mipped color target (level >= 1;
// level 0 is the linearize pass via BeginTargetPass). Uses the level's own framebuffer.
// The color-target render pass's external dependencies serialize this write against the
// previous frame's ssao.frag reads of this level (WAR) and make the just-written source
// level visible to the next level's sample — so no manual barriers are needed.
void VulkanBackend::BeginTargetMipPass( RenderTargetHandle rt, int level, const ClearArgs *clear ) {
	if ( !frameOpen || skipFrame ) {
		return;
	}
	RenderTarget *t = LookupTarget( rt );
	if ( t == NULL || !t->colorTarget || level < 1 || level >= t->colorMipLevels
	     || t->colorLevelFb[level] == VK_NULL_HANDLE ) {
		if ( frameOpen ) { fakePassDepth++; }		// balance the caller's EndPass
		return;
	}
	VkCommandBuffer cb = frames[frameIndex].cb;
	if ( insideScenePass ) {
		vkCmdEndRenderPass( cb );
		insideScenePass = false;
	}
	const int lw = ( ( t->w >> level ) > 1 ) ? ( t->w >> level ) : 1;
	const int lh = ( ( t->h >> level ) > 1 ) ? ( t->h >> level ) : 1;
	VkClearValue cv = {};
	if ( clear != NULL && clear->color ) {
		cv.color.float32[0] = clear->rgba[0]; cv.color.float32[1] = clear->rgba[1];
		cv.color.float32[2] = clear->rgba[2]; cv.color.float32[3] = clear->rgba[3];
	}
	VkRenderPassBeginInfo rbi = {};
	rbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
	rbi.renderPass = t->colorClearPass;
	rbi.framebuffer = t->colorLevelFb[level];
	rbi.renderArea.extent = { (uint32_t)lw, (uint32_t)lh };
	rbi.clearValueCount = 1;
	rbi.pClearValues = &cv;
	vkCmdBeginRenderPass( cb, &rbi, VK_SUBPASS_CONTENTS_INLINE );
	EnterTargetPass( lw, lh, /*flipY*/true, t->colorClearPass, t->passClass, 1 );
	t->everWritten = true;
}

// A single-level sampleable handle for one mip level, to feed as the downsample source.
ImageHandle VulkanBackend::GetRenderTargetMipImage( RenderTargetHandle rt, int mipLevel ) {
	RenderTarget *t = LookupTarget( rt );
	if ( t == NULL || !t->colorTarget || mipLevel < 0 || mipLevel >= t->colorMipLevels ) {
		return 0;
	}
	return t->colorLevelInput[mipLevel];
}

RenderTargetHandle VulkanBackend::CreateRenderTargetCube( ImageFormat fmt, int size ) {
	if ( device == VK_NULL_HANDLE || size <= 0 ) {
		return 0;
	}
	if ( fmt != IF_DEPTH24 ) {
		return 0;
	}
	int slot = -1;
	for ( size_t i = 0; i < targetTable.size(); i++ ) {
		if ( !targetTable[i].live ) { slot = (int)i; break; }
	}
	if ( slot < 0 ) {
		targetTable.push_back( RenderTarget() );
		slot = (int)targetTable.size() - 1;
	}
	if ( !CreateDepthTarget( targetTable[slot], size, size, true ) ) {
		return 0;
	}
	return EncodeTargetHandle( slot );
}

ImageHandle VulkanBackend::GetRenderTargetImage( RenderTargetHandle rt ) {
	if ( rt != 0 && rt == mergeNormalTarget ) {
		return mergeNormalSampleImage;		// merged SSAO normal (no targetTable entry)
	}
	RenderTarget *t = LookupTarget( rt );
	if ( t == NULL ) {
		return 0;
	}
	return t->colorTarget ? t->colorSampleImage[0] : t->sampleImage;
}

// stash the interrupted scene viewport, point the dynamic viewport/scissor at
// the target, and mark the target pass open. Shared tail of every BeginTargetPass
// / BeginCubeFacePass. flipY: shadow maps render un-flipped (projective read/write
// self-consistency); color targets render flipped like the scene (their fullscreen
// resolve samples them 1:1 back onto sceneColor).
void VulkanBackend::EnterTargetPass( int w, int h, bool flipY, VkRenderPass pipePass,
                                     uint8_t passClass, int colorAtt ) {
	memcpy( savedVpRect, vpRect, sizeof( vpRect ) );
	memcpy( savedScRect, scRect, sizeof( scRect ) );
	vpRect[0] = 0; vpRect[1] = 0; vpRect[2] = w; vpRect[3] = h;
	scRect[0] = 0; scRect[1] = 0; scRect[2] = w; scRect[3] = h;
	curRenderH = h;
	curFlipY = flipY;
	curPipelinePass = pipePass;
	curPassClass = passClass;
	curColorAtt = colorAtt;
	insideTargetPass = true;
	// The weapon/model depth-range hack (SetDepthRange) is dropped in a target pass by default
	// (shadow maps want the full [0,1] range). A scene-depth-sealing normal prepass must keep it,
	// or the depth-hacked view weapon lands at the wrong depth in that buffer and world geometry
	// intersects it (SSAO/RTGI leak onto the weapon). Requested one-shot via SetNextTargetHonorsDepthRange.
	targetHonorsDepthRange = nextTargetHonorsDepthRange;
	nextTargetHonorsDepthRange = false;
	dynStateDirty = true;
}

// begin an offscreen pass into a target. 2D depth (shadow map) and color (the HDR
// FXAA ping, later SSAO/SSR fullscreen buffers) both route here; cube depth faces
// go through BeginCubeFacePass. Suspends the scene pass; the scene resumes on the
// next Draw's EnsureScenePass (or this target's EndPass).
void VulkanBackend::BeginTargetPass( RenderTargetHandle rt, const ClearArgs *clear ) {
	// one-shot sub-rect (SetNextTargetPassArea): consumed HERE, before any early-out, so a
	// skipped pass can never leak its area onto some later, unrelated target pass
	const int passArea[4] = { nextPassArea[0], nextPassArea[1], nextPassArea[2], nextPassArea[3] };
	nextPassArea[2] = nextPassArea[3] = 0;
	const bool loadContent = nextPassLoad;	// SetNextTargetPassLoad: one-shot, consumed here like the area
	nextPassLoad = false;
	if ( !frameOpen || skipFrame ) {
		return;
	}
	RenderTarget *t = LookupTarget( rt );
	if ( t == NULL || t->cube ) {
		if ( frameOpen ) { fakePassDepth++; }	// invalid / wrong entry point → balance the EndPass
		return;
	}
	VkCommandBuffer cb = frames[frameIndex].cb;
	if ( insideScenePass ) {
		vkCmdEndRenderPass( cb );				// suspend the scene pass
		insideScenePass = false;
	}

	VkRenderPassBeginInfo rbi = {};
	rbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
	rbi.renderArea.extent = { (uint32_t)t->w, (uint32_t)t->h };
	// SetNextTargetPassArea: clear + render only a sub-rect of a color target. The GL bottom-up
	// rect converts to the target's top-down rows (color targets store the view upright) and is
	// clamped to the target; an empty result falls back to the whole target. One-shot.
	if ( passArea[2] > 0 && passArea[3] > 0 && t->colorTarget ) {
		int ax = passArea[0], ay = t->h - ( passArea[1] + passArea[3] );
		int aw = passArea[2], ah = passArea[3];
		if ( ax < 0 ) { aw += ax; ax = 0; }
		if ( ay < 0 ) { ah += ay; ay = 0; }
		if ( ax + aw > t->w ) { aw = t->w - ax; }
		if ( ay + ah > t->h ) { ah = t->h - ay; }
		if ( aw > 0 && ah > 0 ) {
			rbi.renderArea.offset = { ax, ay };
			rbi.renderArea.extent = { (uint32_t)aw, (uint32_t)ah };
		}
	}
	if ( t->colorTarget ) {
		// clear each color attachment (fullscreen draws overwrite it anyway) + ds
		VkClearValue cv[5] = {};		// up to 4 color (RTGI albedo) + 1 depth
		if ( clear != NULL && clear->color ) {
			for ( int c = 0; c < t->colorCount; c++ ) {
				// attachment 2 is the RG16F velocity MRT (R1/A2): sky/uncovered pixels are
				// never drawn into the normal prepass, so they keep the clear value — which
				// for velocity must be ZERO motion, not the flat-normal color the other
				// attachments clear to. Leave cv[2] zero-initialised.
				if ( c >= 2 ) { continue; }
				cv[c].color.float32[0] = clear->rgba[0]; cv[c].color.float32[1] = clear->rgba[1];
				cv[c].color.float32[2] = clear->rgba[2]; cv[c].color.float32[3] = clear->rgba[3];
			}
		}
		if ( t->hasDepth ) { cv[t->colorCount].depthStencil.depth = 1.0f; }
		// SetNextTargetPassLoad: keep color + depth (the load variant, built lazily for a one-shot target; its
		// initial layouts are exactly what the previous pass on this target left: shader-read color, attachment
		// depth). A target never written yet has nothing to load -> clear as usual.
		VkRenderPass pass = t->colorClearPass;
		if ( loadContent && t->everWritten ) {
			if ( t->colorLoadPass == VK_NULL_HANDLE ) {
				BuildColorPasses( *t, /*frameCapable*/true );
			}
			if ( t->colorLoadPass != VK_NULL_HANDLE ) {
				pass = t->colorLoadPass;
			}
		}
		rbi.renderPass = pass;
		rbi.framebuffer = t->colorFb;
		rbi.clearValueCount = (uint32_t)( t->colorCount + ( t->hasDepth ? 1 : 0 ) );
		rbi.pClearValues = cv;
		vkCmdBeginRenderPass( cb, &rbi, VK_SUBPASS_CONTENTS_INLINE );
		EnterTargetPass( t->w, t->h, /*flipY*/true, pass, t->passClass, t->colorCount );
		t->everWritten = true;
	} else {
		VkClearValue cv = {};
		cv.depthStencil.depth = 1.0f;
		rbi.renderPass = shadowPass;
		rbi.framebuffer = t->fb[0];
		rbi.clearValueCount = 1;
		rbi.pClearValues = &cv;
		vkCmdBeginRenderPass( cb, &rbi, VK_SUBPASS_CONTENTS_INLINE );
		EnterTargetPass( t->w, t->h, /*flipY*/false, shadowPass, /*PC_SHADOW*/1, /*colorAtt*/0 );
	}
}

void VulkanBackend::BeginCubeFacePass( RenderTargetHandle rt, int face, const ClearArgs *clear ) {
	if ( !frameOpen || skipFrame ) {
		return;
	}
	RenderTarget *t = LookupTarget( rt );
	if ( t == NULL || !t->cube || face < 0 || face > 5 ) {
		if ( frameOpen ) { fakePassDepth++; }
		return;
	}
	VkCommandBuffer cb = frames[frameIndex].cb;
	if ( insideScenePass ) {
		vkCmdEndRenderPass( cb );
		insideScenePass = false;
	}
	VkClearValue cv = {};
	cv.depthStencil.depth = 1.0f;
	VkRenderPassBeginInfo rbi = {};
	rbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
	rbi.renderPass = shadowPass;
	rbi.framebuffer = t->fb[face];
	rbi.renderArea.extent = { (uint32_t)t->w, (uint32_t)t->h };
	rbi.clearValueCount = 1;
	rbi.pClearValues = &cv;
	vkCmdBeginRenderPass( cb, &rbi, VK_SUBPASS_CONTENTS_INLINE );

	EnterTargetPass( t->w, t->h, /*flipY*/false, shadowPass, /*PC_SHADOW*/1, /*colorAtt*/0 );
}

// free a target's Vulkan objects (framebuffers, views, image). Never touches
// the imageTable slot — that is cleared eagerly by DestroyRenderTarget so no
// new draw samples a target being torn down.
void VulkanBackend::FreeTargetObjects( RenderTarget &t ) {
	// FSR2 (R1/C2) caches a depth-only view keyed on the scene target's dsImage. Drop the
	// cache when that image dies: a recreated target could get the SAME handle value back
	// from the driver (ABA), which would false-negative the rebuild check in RunFsr2 and
	// leave FSR2 sampling a view of a destroyed image.
	if ( t.dsImage != VK_NULL_HANDLE && t.dsImage == fsr2DepthSrc ) {
		if ( fsr2DepthView != VK_NULL_HANDLE ) {
			retiredImages[frameIndex].push_back( { VK_NULL_HANDLE, NULL, fsr2DepthView } );
			fsr2DepthView = VK_NULL_HANDLE;
		}
		fsr2DepthSrc = VK_NULL_HANDLE;
	}
	// Same ABA hazard for the merged-normal framebuffer, which binds this target's depth when it is
	// the active frame target (HDR). Forget the cached depth-image identity so the next
	// BeginNormalPrepass rebuilds the framebuffer (and retires the stale one) instead of matching a
	// reused handle value and keeping a framebuffer bound to a destroyed depth view.
	if ( t.dsImage != VK_NULL_HANDLE && t.dsImage == mergeNormalFbDepth ) {
		mergeNormalFbDepth = VK_NULL_HANDLE;
	}
	for ( int f = 0; f < 6; f++ ) {
		if ( t.fb[f] )       { vkDestroyFramebuffer( device, t.fb[f], NULL ); t.fb[f] = VK_NULL_HANDLE; }
	}
	for ( int f = 0; f < 6; f++ ) {
		if ( t.faceView[f] ) { vkDestroyImageView( device, t.faceView[f], NULL ); t.faceView[f] = VK_NULL_HANDLE; }
	}
	if ( t.sampleView )      { vkDestroyImageView( device, t.sampleView, NULL ); t.sampleView = VK_NULL_HANDLE; }
	if ( t.depthImage )      { vmaDestroyImage( vma, t.depthImage, t.depthAlloc ); t.depthImage = VK_NULL_HANDLE; t.depthAlloc = NULL; }

	// color-target resources
	if ( t.colorFb )         { vkDestroyFramebuffer( device, t.colorFb, NULL ); t.colorFb = VK_NULL_HANDLE; }
	if ( t.colorClearPass )  { vkDestroyRenderPass( device, t.colorClearPass, NULL ); t.colorClearPass = VK_NULL_HANDLE; }
	if ( t.colorLoadPass )   { vkDestroyRenderPass( device, t.colorLoadPass, NULL ); t.colorLoadPass = VK_NULL_HANDLE; }
	if ( t.colorClearDSPass ){ vkDestroyRenderPass( device, t.colorClearDSPass, NULL ); t.colorClearDSPass = VK_NULL_HANDLE; }
	// SSAO Phase 1 mip chain per-level views + framebuffers (L >= 1; L 0 = colorView[0])
	for ( int L = 1; L < RenderTarget::MAX_MIP; L++ ) {
		if ( t.colorLevelFb[L] )   { vkDestroyFramebuffer( device, t.colorLevelFb[L], NULL ); t.colorLevelFb[L] = VK_NULL_HANDLE; }
		if ( t.colorLevelView[L] ) { vkDestroyImageView( device, t.colorLevelView[L], NULL ); t.colorLevelView[L] = VK_NULL_HANDLE; }
	}
	// all 4 color attachments: normal/mat (RGBA8), velocity (RG16F, 3-MRT) and the RTGI
	// albedo (RGBA8, 4-MRT — docs/rtx-rtgi.md H6c). The bound was 3 before the albedo
	// attachment was added, which leaked colorImage[3] on every free (unfreed VMA dedicated
	// allocation → vid_restart / in-game quit abort at Ultra Nightmare). Unused slots are
	// null-guarded, so iterating the full array is safe for the smaller layouts.
	for ( int c = 0; c < 4; c++ ) {
		if ( t.colorSampleView[c] ) { vkDestroyImageView( device, t.colorSampleView[c], NULL ); t.colorSampleView[c] = VK_NULL_HANDLE; }
		if ( t.colorView[c] )  { vkDestroyImageView( device, t.colorView[c], NULL ); t.colorView[c] = VK_NULL_HANDLE; }
		if ( t.colorImage[c] ) { vmaDestroyImage( vma, t.colorImage[c], t.colorAlloc[c] ); t.colorImage[c] = VK_NULL_HANDLE; t.colorAlloc[c] = NULL; }
	}
	if ( t.dsView )          { vkDestroyImageView( device, t.dsView, NULL ); t.dsView = VK_NULL_HANDLE; }
	if ( t.dsImage )         { vmaDestroyImage( vma, t.dsImage, t.dsAlloc ); t.dsImage = VK_NULL_HANDLE; t.dsAlloc = NULL; }
}

// free every imageTable slot a target lent out (depth sample + color samples)
void VulkanBackend::ReleaseTargetSampleSlots( RenderTarget &t ) {
	// depth sample + ALL 4 color sample slots (incl. colorSampleImage[3], the RTGI albedo
	// on a 4-MRT — docs/rtx-rtgi.md H6c). This array was [0..2] before the 4th attachment
	// was added and was never widened, so the albedo's borrowed imageTable slot was never
	// released. With FreeTargetObjects now owning+freeing colorImage[3]/colorView[3] (c<4),
	// a stale live slot aliasing them made the DestroyM2Resources imageTable sweep destroy
	// that same image+view a SECOND time -> driver heap double-free ("corrupted size vs
	// prev_size" / "Couldn't find object") on teardown. Freed once by FreeTargetObjects now.
	ImageHandle handles[5] = { t.sampleImage, t.colorSampleImage[0], t.colorSampleImage[1],
	                           t.colorSampleImage[2], t.colorSampleImage[3] };
	for ( int i = 0; i < 5; i++ ) {
		ImageHandle h = handles[i];
		if ( h >= 1 && h <= (ImageHandle)imageTable.size() ) {
			imageTable[h - 1] = ImageRec();
			imageTable[h - 1].live = false;
		}
	}
	// SSAO Phase 1: per-level source handles
	for ( int L = 0; L < RenderTarget::MAX_MIP; L++ ) {
		ImageHandle h = t.colorLevelInput[L];
		if ( h >= 1 && h <= (ImageHandle)imageTable.size() ) {
			imageTable[h - 1] = ImageRec();
			imageTable[h - 1].live = false;
		}
		t.colorLevelInput[L] = 0;
	}
	t.sampleImage = 0;
	t.colorSampleImage[0] = t.colorSampleImage[1] = t.colorSampleImage[2] = t.colorSampleImage[3] = 0;
}

void VulkanBackend::DestroyRenderTarget( RenderTargetHandle rt ) {
	RenderTarget *t = LookupTarget( rt );
	if ( t == NULL ) {
		return;
	}
	// stop new draws from sampling it immediately (the ImageRec slots are freed
	// for reuse). The shadow caches evict mid-frame, so when a frame is recording
	// defer the Vulkan-object destruction to this slot's retire list (freed after
	// its fence, once no in-flight cb can reference the sample views). Between
	// frames frameIndex has already advanced, so the retire list would drain on
	// the wrong fence — waitIdle + free immediately instead (same reasoning as
	// DestroyImage).
	// the sample handles this target lends to texture sets (shadow unit 7/8, HDR unit 0, SSAO
	// levels), collected before ReleaseTargetSampleSlots clears them
	ImageHandle freed[5 + RenderTarget::MAX_MIP];
	int numFreed = 0;
	freed[numFreed++] = t->sampleImage;
	for ( int c = 0; c < 4; c++ ) {
		freed[numFreed++] = t->colorSampleImage[c];
	}
	for ( int L = 0; L < RenderTarget::MAX_MIP; L++ ) {
		freed[numFreed++] = t->colorLevelInput[L];
	}
	ReleaseTargetSampleSlots( *t );
	if ( frameOpen && !skipFrame ) {
		retiredTargets[frameIndex].push_back( *t );
	} else {
		vkDeviceWaitIdle( device );		// a skipped frame has no recording cb and won't advance frameIndex; drain + free now
		FreeTargetObjects( *t );
	}
	*t = RenderTarget();		// free the target-table slot
	InvalidateTextureSetsFor( freed, numFreed );	// only the cached sets that bind a freed sample handle
}

void VulkanBackend::DrainRetiredTargets( int slot ) {
	for ( size_t i = 0; i < retiredTargets[slot].size(); i++ ) {
		FreeTargetObjects( retiredTargets[slot][i] );
	}
	retiredTargets[slot].clear();
}

// teardown: device is idle. Free every retired + live target and the shared
// pass/sampler, and clear their imageTable slots.
void VulkanBackend::DestroyAllTargets() {
	for ( int slot = 0; slot < FRAMES_IN_FLIGHT; slot++ ) {
		DrainRetiredTargets( slot );
	}
	for ( size_t i = 0; i < targetTable.size(); i++ ) {
		RenderTarget &t = targetTable[i];
		if ( !t.live ) {
			continue;
		}
		ReleaseTargetSampleSlots( t );
		FreeTargetObjects( t );
		t = RenderTarget();
	}
	targetTable.clear();
	// Bump the handle generation: slots are now reissued from 1, so any RenderTargetHandle minted
	// by this (now dead) backend lifetime must resolve to invalid via LookupTarget/TargetSlotIndex
	// after reinit, forcing the frontend caches to rebuild cleanly instead of aliasing a new target.
	// Cycle 1..126 (never 0 so a stale gen-0 first-lifetime handle is rejected; never 0x7F so it
	// can't equal the MERGE_NORMAL_HANDLE gen field).
	rtGen = ( rtGen % 126 ) + 1;
	if ( shadowPass )           { vkDestroyRenderPass( device, shadowPass, NULL ); shadowPass = VK_NULL_HANDLE; }
	if ( shadowCompareSampler ) { vkDestroySampler( device, shadowCompareSampler, NULL ); shadowCompareSampler = VK_NULL_HANDLE; }
}

/*
===============================================================================

	M7 color render targets — HDR scene buffer (docs/hdr-pipeline.md, r_hdr)

	A color target carries 1-2 sampleable color attachments (+ optional depth-
	stencil) and, unlike the depth shadow maps, is *sampled* as an ordinary
	texture after being rendered into. Its render passes therefore end the color
	attachment in SHADER_READ_ONLY so the descriptor path (which assumes that
	layout) binds it with no special case; the load-pass initialLayout is the same
	SHADER_READ_ONLY, so the between-pass round-trip is render-pass-managed.

	The HDR scene buffer is a *frame* target (SetFrameTarget): the whole scene
	renders into an RGBA16F color + depth-stencil target across the usual
	clear / clearDS / load pass sequence, then hdrresolve.frag samples it back
	onto the swapchain sceneColor. Colour is float, so fog/gradient banding is
	gone; matches the GL3 path exactly.

===============================================================================
*/

// format signature -> pipeline-key pass class. Scene pipelines rendered into the
// RGBA8 swapchain path (class 0) and the RGBA16F HDR buffer (class 2) are render-
// pass-incompatible (different color format), so they must be distinct cache keys.
uint8_t VulkanBackend::PassClassFor( VkFormat colorFmt, bool hasDepth, int colorCount ) const {
	if ( colorFmt == VK_FORMAT_R16G16B16A16_SFLOAT ) {
		if ( hasDepth ) { return 2; }		// HDR scene buffer
		// RGBA16F-led MRTs (RTGI ray+guides: RGBA16F+R16F+RGBA16F; ReSTIR DI gather: RGBA16F+RG32F+RGBA16F+RGBA32F) are
		// distinct attachment layouts from the single RGBA16F target: their own classes, never aliased with 3
		return colorCount >= 4 ? 14 : ( colorCount >= 2 ? 13 : 3 );	// 3 = RGBA16F color-only (AA ping, SSR)
	}
	if ( colorFmt == VK_FORMAT_R16G16_SFLOAT ) { return 11; }		// RG16F color-only (velocity copies): its own class, not RGBA8's 4
	if ( colorFmt == VK_FORMAT_R32G32_SFLOAT ) { return 12; }		// RG32F color-only (ReSTIR DI side copy): a pipeline built for RG16F is
																	// render-pass-incompatible here (validation VUID 02684, 2026-10-12)
	if ( colorFmt == VK_FORMAT_R32G32B32A32_SFLOAT ) { return 15; }	// RGBA32F color-only (the ReSTIR DI att3 side copy, E2 v3): its own class for the same reason
	if ( colorFmt == VK_FORMAT_R16_SFLOAT ) {
		// 9 = the RTAO ray + guide MRT (R16F + R16F + RGBA16F): a different attachment layout, so its
		// pipelines MUST NOT share a cache key with the single R16F class
		return colorCount >= 3 ? 9 : 7;		// 7 = single-channel half-float (SSAO linear-depth mip, RTAO legacy)
	}
	// RGBA8 family (SSAO buffers later)
	if ( !hasDepth )      { return 4; }		// color-only RGBA8
	if ( colorCount >= 4 ) { return 10; }	// 4-MRT gbuffer + RTGI albedo (RGBA8+RGBA8+RG16F+RGBA8+depth, docs/rtx-rtgi.md H6c): distinct layout, MUST NOT alias class 8
	if ( colorCount >= 3 ) { return 8; }	// 3-MRT velocity gbuffer (RGBA8+RGBA8+RG16F+depth): distinct layout, MUST NOT alias class 6
	return colorCount >= 2 ? 6 : 5;			// color+depth (+MRT)
}

// The per-target render passes. colorClearPass always; the load/clearDS variants
// only for a frame target (a nested one-shot target never re-loads its content).
bool VulkanBackend::BuildColorPasses( RenderTarget &t, bool frameCapable ) {
	const int nColor = t.colorCount;
	const int variants = frameCapable ? 3 : 1;		// 0=clear, 1=load, 2=clearDS
	for ( int v = 0; v < variants; v++ ) {
		VkRenderPass *dst = ( v == 0 ) ? &t.colorClearPass : ( v == 1 ? &t.colorLoadPass : &t.colorClearDSPass );
		if ( *dst != VK_NULL_HANDLE ) {
			continue;		// already built (a lazy later call adds only the missing variants)
		}
		const bool clearColor = ( v == 0 );			// clear resets color; load/clearDS keep it
		const bool clearDS    = ( v == 0 || v == 2 );

		VkAttachmentDescription atts[5] = {};		// up to 4 color (RTGI albedo) + 1 depth
		VkAttachmentReference   colorRefs[4] = {};
		for ( int c = 0; c < nColor; c++ ) {
			atts[c].format = t.colorFormat[c];
			atts[c].samples = VK_SAMPLE_COUNT_1_BIT;
			atts[c].loadOp = clearColor ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
			atts[c].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
			atts[c].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
			atts[c].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
			atts[c].initialLayout = clearColor ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
			atts[c].finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
			colorRefs[c].attachment = (uint32_t)c;
			colorRefs[c].layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
		}
		VkAttachmentReference depthRef = { (uint32_t)nColor, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };
		if ( t.hasDepth ) {
			VkAttachmentDescription &d = atts[nColor];
			d.format = sceneDepthFormat;
			d.samples = VK_SAMPLE_COUNT_1_BIT;
			d.loadOp = clearDS ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
			d.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
			d.stencilLoadOp = clearDS ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
			d.stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;
			d.initialLayout = clearDS ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
			d.finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
		}

		VkSubpassDescription sub = {};
		sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
		sub.colorAttachmentCount = (uint32_t)nColor;
		sub.pColorAttachments = colorRefs;
		sub.pDepthStencilAttachment = t.hasDepth ? &depthRef : NULL;

		// prior sample of this target (last pass / last frame) must finish before we
		// overwrite it; our writes must be visible to whoever samples it next
		VkSubpassDependency deps[2] = {};
		deps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
		deps[0].dstSubpass = 0;
		deps[0].srcStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT
		                     | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
		deps[0].srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
		deps[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT
		                     | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
		deps[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT
		                      | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
		deps[1].srcSubpass = 0;
		deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
		deps[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
		deps[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
		deps[1].dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
		deps[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;

		VkRenderPassCreateInfo rpi = {};
		rpi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
		rpi.attachmentCount = (uint32_t)( nColor + ( t.hasDepth ? 1 : 0 ) );
		rpi.pAttachments = atts;
		rpi.subpassCount = 1;
		rpi.pSubpasses = &sub;
		rpi.dependencyCount = 2;
		rpi.pDependencies = deps;

		if ( !vkCheck( vkCreateRenderPass( device, &rpi, NULL, dst ), "vkCreateRenderPass(color target)" ) ) {
			return false;
		}
	}
	return true;
}

bool VulkanBackend::CreateColorTarget( RenderTarget &t, int w, int h, VkFormat colorFmt,
                                       int colorCount, bool wantDepthStencil, bool frameCapable,
                                       int mipLevels, const VkFormat *mrtFormats ) {
	if ( device == VK_NULL_HANDLE || colorCount < 1 || colorCount > 4 ) {
		return false;
	}
	if ( wantDepthStencil && sceneDepthFormat == VK_FORMAT_UNDEFINED ) {
		return false;
	}
	const int safeW = ClampTargetSize( w, "color target" );
	const int safeH = ClampTargetSize( h, "color target" );
	if ( mipLevels < 1 ) { mipLevels = 1; }
	const bool mipped = mipLevels > 1;
	t.colorTarget = true;
	t.colorCount = colorCount;
	for ( int c = 0; c < colorCount; c++ ) {
		t.colorFormat[c] = mrtFormats ? mrtFormats[c] : colorFmt;	// NULL = broadcast (bit-identical for existing callers)
	}
	t.hasDepth = wantDepthStencil;
	t.colorMipLevels = mipLevels;
	t.w = safeW;
	t.h = safeH;
	t.passClass = PassClassFor( colorFmt, wantDepthStencil, colorCount );

	VmaAllocationCreateInfo aci = {};
	aci.usage = VMA_MEMORY_USAGE_AUTO;

	for ( int c = 0; c < colorCount; c++ ) {
		VkImageCreateInfo ici = {};
		ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
		ici.imageType = VK_IMAGE_TYPE_2D;
		ici.format = t.colorFormat[c];
		ici.extent = { (uint32_t)safeW, (uint32_t)safeH, 1 };
		ici.mipLevels = (uint32_t)mipLevels;
		ici.arrayLayers = 1;
		ici.samples = VK_SAMPLE_COUNT_1_BIT;
		ici.tiling = VK_IMAGE_TILING_OPTIMAL;
		// SAMPLED: read back by the resolve/next feature; TRANSFER_SRC: the M5
		// _currentRender capture blits from it while this is the frame target. The SSAO
		// Phase 1 mip chain renders each level as a COLOR_ATTACHMENT (already set), so no
		// transfer-dst is needed — coarse levels are drawn by a downsample shader.
		// TRANSFER_DST: the FSR2 resolve (R1/C2) copies its output back over the HDR scene
		// buffer's attachment 0. Universally supported for color formats, so unconditional.
		ici.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
		          | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
		ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		if ( !vkCheck( vmaCreateImage( vma, &ici, &aci, &t.colorImage[c], &t.colorAlloc[c], NULL ),
		               "vmaCreateImage(color target)" ) ) {
			FreeTargetObjects( t );
			return false;
		}
		// level-0-only view: the framebuffer attachment (fullscreen draws write level 0).
		VkImageViewCreateInfo vwi = {};
		vwi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
		vwi.image = t.colorImage[c];
		vwi.viewType = VK_IMAGE_VIEW_TYPE_2D;
		vwi.format = t.colorFormat[c];
		vwi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		vwi.subresourceRange.levelCount = 1;
		vwi.subresourceRange.layerCount = 1;
		if ( !vkCheck( vkCreateImageView( device, &vwi, NULL, &t.colorView[c] ), "vkCreateImageView(color target)" ) ) {
			FreeTargetObjects( t );
			return false;
		}
		// all-levels sample view: ssao.frag textureLods coarser mips through this.
		// Single-mip targets reuse colorView[c] (colorSampleView stays null).
		if ( mipped ) {
			VkImageViewCreateInfo svi = vwi;
			svi.subresourceRange.levelCount = (uint32_t)mipLevels;
			if ( !vkCheck( vkCreateImageView( device, &svi, NULL, &t.colorSampleView[c] ), "vkCreateImageView(color mip sample)" ) ) {
				FreeTargetObjects( t );
				return false;
			}
		}
	}

	if ( wantDepthStencil ) {
		VkImageCreateInfo ici = {};
		ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
		ici.imageType = VK_IMAGE_TYPE_2D;
		ici.format = sceneDepthFormat;
		ici.extent = { (uint32_t)safeW, (uint32_t)safeH, 1 };
		ici.mipLevels = 1;
		ici.arrayLayers = 1;
		ici.samples = VK_SAMPLE_COUNT_1_BIT;
		ici.tiling = VK_IMAGE_TILING_OPTIMAL;
		// SAMPLED: FSR2 / depth-based effects sample this target's depth through a
		// depth-aspect view (FrameDepthView), same as the scene depth above
		ici.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT
		          | VK_IMAGE_USAGE_SAMPLED_BIT;
		ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		if ( !vkCheck( vmaCreateImage( vma, &ici, &aci, &t.dsImage, &t.dsAlloc, NULL ), "vmaCreateImage(target ds)" ) ) {
			FreeTargetObjects( t );
			return false;
		}
		VkImageViewCreateInfo vwi = {};
		vwi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
		vwi.image = t.dsImage;
		vwi.viewType = VK_IMAGE_VIEW_TYPE_2D;
		vwi.format = sceneDepthFormat;
		vwi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
		vwi.subresourceRange.levelCount = 1;
		vwi.subresourceRange.layerCount = 1;
		if ( !vkCheck( vkCreateImageView( device, &vwi, NULL, &t.dsView ), "vkCreateImageView(target ds)" ) ) {
			FreeTargetObjects( t );
			return false;
		}
	}

	if ( !BuildColorPasses( t, frameCapable ) ) {
		FreeTargetObjects( t );
		return false;
	}

	VkImageView views[5] = {};		// up to 4 color (RTGI albedo) + 1 depth
	int nv = 0;
	for ( int c = 0; c < colorCount; c++ ) { views[nv++] = t.colorView[c]; }
	if ( wantDepthStencil ) { views[nv++] = t.dsView; }
	VkFramebufferCreateInfo fbi = {};
	fbi.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
	fbi.renderPass = t.colorClearPass;		// compatible with the load/clearDS variants
	fbi.attachmentCount = (uint32_t)nv;
	fbi.pAttachments = views;
	fbi.width = (uint32_t)safeW;
	fbi.height = (uint32_t)safeH;
	fbi.layers = 1;
	if ( !vkCheck( vkCreateFramebuffer( device, &fbi, NULL, &t.colorFb ), "vkCreateFramebuffer(color target)" ) ) {
		FreeTargetObjects( t );
		return false;
	}

	// zeroed and resting in SHADER_READ_ONLY before anything can sample it (InitColorImage)
	InitColorImage( t.colorImage, colorCount, (uint32_t)mipLevels, "color target" );

	// register each color attachment as a sampleable ImageRec (SHADER_READ_ONLY,
	// linear/clamp — the resolve samples 1:1). Views/images owned by the target.
	for ( int c = 0; c < colorCount; c++ ) {
		ImageRec rec;
		rec.image = t.colorImage[c];
		rec.alloc = NULL;
		// mipped targets sample the whole chain (all-levels view + a maxLod-unclamped,
		// NEAREST-mip sampler so an explicit textureLod reaches every coarse level; the
		// plain TF_LINEAR sampler clamps maxLod to 0 and would pin every fetch to mip 0).
		rec.view = mipped ? t.colorSampleView[c] : t.colorView[c];
		rec.sampler = GetSampler( TF_LINEAR, TR_CLAMP, mipped );
		rec.live = true;
		rec.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		rec.isDepth = false;
		rec.isColorTarget = true;
		rec.width = safeW;
		rec.height = safeH;
		ImageHandle handle = 0;
		for ( size_t i = 0; i < imageTable.size(); i++ ) {
			if ( !imageTable[i].live ) { imageTable[i] = rec; handle = (ImageHandle)( i + 1 ); break; }
		}
		if ( handle == 0 ) {
			imageTable.push_back( rec );
			handle = (ImageHandle)imageTable.size();
		}
		t.colorSampleImage[c] = handle;
	}

	// SSAO Phase 1 mip chain: per-level single-level views (attachment + downsample
	// source), a framebuffer per level 1..N-1 to render the max-downsample into, and a
	// single-level ImageRec per level so it can be bound as the next level's source.
	// Level 0 reuses colorView[0] (its framebuffer is colorFb, the linearize target).
	if ( mipped ) {
		for ( int L = 0; L < mipLevels; L++ ) {
			const int lw = ( ( safeW >> L ) > 1 ) ? ( safeW >> L ) : 1;
			const int lh = ( ( safeH >> L ) > 1 ) ? ( safeH >> L ) : 1;
			VkImageView lv = t.colorView[0];
			if ( L > 0 ) {
				VkImageViewCreateInfo lvi = {};
				lvi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
				lvi.image = t.colorImage[0];
				lvi.viewType = VK_IMAGE_VIEW_TYPE_2D;
				lvi.format = colorFmt;
				lvi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
				lvi.subresourceRange.baseMipLevel = (uint32_t)L;
				lvi.subresourceRange.levelCount = 1;
				lvi.subresourceRange.layerCount = 1;
				if ( !vkCheck( vkCreateImageView( device, &lvi, NULL, &t.colorLevelView[L] ), "vkCreateImageView(mip level)" ) ) {
					ReleaseTargetSampleSlots( t );	// the color sample slots are already registered; free them so the teardown sweep can't double-destroy them
					FreeTargetObjects( t );
					return false;
				}
				lv = t.colorLevelView[L];
				VkFramebufferCreateInfo lfb = {};
				lfb.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
				lfb.renderPass = t.colorClearPass;		// compatible: same format, 1 color, no depth
				lfb.attachmentCount = 1;
				lfb.pAttachments = &lv;
				lfb.width = (uint32_t)lw;
				lfb.height = (uint32_t)lh;
				lfb.layers = 1;
				if ( !vkCheck( vkCreateFramebuffer( device, &lfb, NULL, &t.colorLevelFb[L] ), "vkCreateFramebuffer(mip level)" ) ) {
					ReleaseTargetSampleSlots( t );	// as above: release the registered sample slots before freeing the VK objects
					FreeTargetObjects( t );
					return false;
				}
			}
			// a single-level sampleable ImageRec so this level can feed the next as a
			// downsample source (texelFetch lod 0; NEAREST, no filtering). isColorTarget
			// is left false — the downsample reads by absolute texel, not the flipped quad.
			ImageRec rec;
			rec.image = t.colorImage[0];
			rec.alloc = NULL;
			rec.view = lv;
			rec.sampler = GetSampler( TF_NEAREST, TR_CLAMP, false );
			rec.live = true;
			rec.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
			rec.isColorTarget = false;
			rec.width = lw;
			rec.height = lh;
			ImageHandle lh2 = 0;
			for ( size_t i = 0; i < imageTable.size(); i++ ) {
				if ( !imageTable[i].live ) { imageTable[i] = rec; lh2 = (ImageHandle)( i + 1 ); break; }
			}
			if ( lh2 == 0 ) { imageTable.push_back( rec ); lh2 = (ImageHandle)imageTable.size(); }
			t.colorLevelInput[L] = lh2;
		}
	}

	t.everWritten = false;
	t.live = true;
	return true;
}

// slot allocation shared by every Create* entry point
// RenderTargetHandle generation (see the class declaration). 0 for the first backend lifetime so
// handles are unchanged (slot+1); bumped to 1..126 on each teardown in DestroyAllTargets.
unsigned int VulkanBackend::rtGen = 0;

int VulkanBackend::AllocTargetSlot() {
	for ( size_t i = 0; i < targetTable.size(); i++ ) {
		if ( !targetTable[i].live ) { return (int)i; }
	}
	targetTable.push_back( RenderTarget() );
	return (int)targetTable.size() - 1;
}

RenderTargetHandle VulkanBackend::CreateRenderTargetColorDepthStencil( ImageFormat fmt, int w, int h ) {
	if ( device == VK_NULL_HANDLE || w <= 0 || h <= 0 ) {
		return 0;
	}
	VkFormat cf = ( fmt == IF_RGBA16F ) ? VK_FORMAT_R16G16B16A16_SFLOAT
	            : ( fmt == IF_RGBA8 ) ? VK_FORMAT_R8G8B8A8_UNORM : VK_FORMAT_UNDEFINED;
	if ( cf == VK_FORMAT_UNDEFINED ) {
		common->Warning( "VK CreateRenderTargetColorDepthStencil: only IF_RGBA8/IF_RGBA16F supported" );
		return 0;
	}
	int slot = AllocTargetSlot();
	if ( !CreateColorTarget( targetTable[slot], w, h, cf, 1, /*ds*/true, /*frameCapable*/true ) ) {
		targetTable[slot] = RenderTarget();
		return 0;
	}
	common->DPrintf( "VK: created %dx%d %s color+depth-stencil frame target (handle %d)\n",
		w, h, fmt == IF_RGBA16F ? "RGBA16F" : "RGBA8", slot + 1 );
	return EncodeTargetHandle( slot );
}

// color + depth(-stencil) target for a depth-tested offscreen geometry pass (the
// SSAO normal G-buffer). colorCount 2 adds a second RGBA8 attachment (SSR
// material MRT, GetRenderTargetImage2). Rendered via BeginTargetPass, single-pass,
// the depth attachment written/tested but not sampled. Uses sceneDepthFormat
// (carries an unused stencil vs GL's DEPTH_COMPONENT24 — harmless).
RenderTargetHandle VulkanBackend::CreateRenderTargetColorDepth( ImageFormat fmt, int w, int h, int colorCount ) {
	if ( device == VK_NULL_HANDLE || w <= 0 || h <= 0 ) {
		return 0;
	}
	if ( fmt != IF_RGBA8 ) {
		common->Warning( "VK CreateRenderTargetColorDepth: only IF_RGBA8 supported" );
		return 0;
	}
	if ( colorCount < 1 || colorCount > 4 ) {
		common->Warning( "VK CreateRenderTargetColorDepth: colorCount must be 1-4" );
		return 0;
	}
	// colorCount 3 = the R1 velocity gbuffer: RGBA8 normal @0, RGBA8 SSR @1, RG16F velocity @2.
	// colorCount 4 adds RGBA8 albedo @3 (docs/rtx-rtgi.md H6c: receiver albedo for the RT GI apply).
	const VkFormat velFormats[3] = { VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R16G16_SFLOAT };
	const VkFormat albedoFormats[4] = { VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_R8G8B8A8_UNORM };
	const VkFormat *mrt = ( colorCount == 4 ) ? albedoFormats : ( colorCount == 3 ) ? velFormats : NULL;
	int slot = AllocTargetSlot();
	if ( !CreateColorTarget( targetTable[slot], w, h, VK_FORMAT_R8G8B8A8_UNORM, colorCount, /*ds*/true, /*frameCapable*/false, /*mipLevels*/1, mrt ) ) {
		targetTable[slot] = RenderTarget();
		return 0;
	}
	common->DPrintf( "VK: created %dx%d RGBA8 color+depth render target (handle %d, %d color)\n",
		w, h, slot + 1, colorCount );
	return EncodeTargetHandle( slot );
}

ImageHandle VulkanBackend::GetRenderTargetImage2( RenderTargetHandle rt ) {
	if ( rt != 0 && rt == mergeNormalTarget ) {
		return mergeMatSampleImage;			// merged SSR material MRT (no targetTable entry)
	}
	RenderTarget *t = LookupTarget( rt );
	return ( t && t->colorCount >= 2 ) ? t->colorSampleImage[1] : 0;
}

// third color attachment = the RG16F velocity MRT of the 3-MRT normal prepass (R1/A2),
// or the merged prepass's velocity attachment when the merge carries it.
ImageHandle VulkanBackend::GetRenderTargetImage3( RenderTargetHandle rt ) {
	if ( rt != 0 && rt == mergeNormalTarget ) {
		return mergeVelSampleImage;			// merged velocity MRT (no targetTable entry; 0 when not carried)
	}
	RenderTarget *t = LookupTarget( rt );
	return ( t && t->colorCount >= 3 ) ? t->colorSampleImage[2] : 0;
}

// fourth color attachment = the RGBA8 receiver-albedo of the 4-MRT RTGI prepass (docs/rtx-rtgi.md H6c).
// No merged-target branch: the albedo prepass forces the standalone target, so it is never the merge.
ImageHandle VulkanBackend::GetRenderTargetImage4( RenderTargetHandle rt ) {
	RenderTarget *t = LookupTarget( rt );
	return ( t && t->colorCount >= 4 ) ? t->colorSampleImage[3] : 0;
}

// the color/depth image the current frame target resolves to (for M5 captures)
VkImage VulkanBackend::FrameColorImage() const {
	if ( frameTarget != 0 ) {
		const RenderTarget &t = targetTable[( frameTarget & RT_IDX_MASK ) - 1];
		if ( t.live && t.colorTarget ) { return t.colorImage[0]; }
	}
	return sceneColor;
}
VkImageLayout VulkanBackend::FrameColorBetweenLayout() const {
	// a sampled color target rests in SHADER_READ_ONLY between passes; the
	// swapchain sceneColor rests in TRANSFER_SRC (its render passes' finalLayout)
	if ( frameTarget != 0 ) {
		const RenderTarget &t = targetTable[( frameTarget & RT_IDX_MASK ) - 1];
		if ( t.live && t.colorTarget ) { return VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL; }
	}
	return VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
}
VkImage VulkanBackend::FrameDepthImage() const {
	if ( frameTarget != 0 ) {
		const RenderTarget &t = targetTable[( frameTarget & RT_IDX_MASK ) - 1];
		if ( t.live && t.hasDepth ) { return t.dsImage; }
	}
	return sceneDepth;
}
VkImageView VulkanBackend::FrameDepthView() const {
	if ( frameTarget != 0 ) {
		const RenderTarget &t = targetTable[( frameTarget & RT_IDX_MASK ) - 1];
		if ( t.live && t.hasDepth ) { return t.dsView; }
	}
	return sceneDepthView;
}

// SSAO normal-pass merge (docs/ssao-normal-merge.md). A dedicated handle special-cased
// in GetRenderTargetImage so BindRTUnit works without a targetTable entry (the merged
// normal owns its own image/pass/fb, freed by DestroyMergeNormal — no double-free).
static const rhi::RenderTargetHandle MERGE_NORMAL_HANDLE = 0x7FFF0001u;

void VulkanBackend::DestroyMergeNormal() {
	if ( mergeNormalFb )    { vkDestroyFramebuffer( device, mergeNormalFb, NULL ); mergeNormalFb = VK_NULL_HANDLE; }
	if ( mergeNormalPass )  { vkDestroyRenderPass( device, mergeNormalPass, NULL ); mergeNormalPass = VK_NULL_HANDLE; }
	if ( mergeNormalView )  { vkDestroyImageView( device, mergeNormalView, NULL ); mergeNormalView = VK_NULL_HANDLE; }
	if ( mergeNormalImage ) { vmaDestroyImage( vma, mergeNormalImage, mergeNormalAlloc ); mergeNormalImage = VK_NULL_HANDLE; mergeNormalAlloc = NULL; }
	if ( mergeMatView )     { vkDestroyImageView( device, mergeMatView, NULL ); mergeMatView = VK_NULL_HANDLE; }
	if ( mergeMatImage )    { vmaDestroyImage( vma, mergeMatImage, mergeMatAlloc ); mergeMatImage = VK_NULL_HANDLE; mergeMatAlloc = NULL; }
	if ( mergeVelView )     { vkDestroyImageView( device, mergeVelView, NULL ); mergeVelView = VK_NULL_HANDLE; }
	if ( mergeVelImage )    { vmaDestroyImage( vma, mergeVelImage, mergeVelAlloc ); mergeVelImage = VK_NULL_HANDLE; mergeVelAlloc = NULL; }
	if ( mergeNormalSampleImage >= 1 && mergeNormalSampleImage <= (ImageHandle)imageTable.size() ) {
		imageTable[mergeNormalSampleImage - 1].live = false;
	}
	if ( mergeMatSampleImage >= 1 && mergeMatSampleImage <= (ImageHandle)imageTable.size() ) {
		imageTable[mergeMatSampleImage - 1].live = false;
	}
	if ( mergeVelSampleImage >= 1 && mergeVelSampleImage <= (ImageHandle)imageTable.size() ) {
		imageTable[mergeVelSampleImage - 1].live = false;
	}
	// A released sample slot is free for reuse (RegisterMergeSampleImage takes the first free
	// slot, normally the same one), so a cached texture set keyed on that handle would now bind
	// a destroyed view. Drop the cache, like every other path that frees a sample slot.
	if ( mergeNormalSampleImage != 0 || mergeMatSampleImage != 0 || mergeVelSampleImage != 0 ) {
		InvalidateTextureSets();
	}
	mergeNormalSampleImage = 0;
	mergeMatSampleImage = 0;
	mergeVelSampleImage = 0;
	mergeNormalMrt = false;
	mergeNormalVel = false;
	mergeNormalW = mergeNormalH = 0;
	mergeNormalFbDepth = VK_NULL_HANDLE;
	mergeNormalTarget = 0;
}

// register a sampleable RGBA8 ImageRec (view already created) into imageTable, returning
// its 1-based handle; used for the merged normal (+ optional SSR material) color images.
ImageHandle VulkanBackend::RegisterMergeSampleImage( VkImage img, VkImageView view, int w, int h ) {
	ImageRec rec;
	rec.image = img;
	rec.alloc = NULL;					// owned by the merge* allocs, freed in DestroyMergeNormal
	rec.view = view;
	rec.sampler = GetSampler( TF_LINEAR, TR_CLAMP, false );
	rec.live = true;
	rec.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	rec.isDepth = false;
	rec.isColorTarget = true;
	rec.width = w; rec.height = h;
	for ( size_t i = 0; i < imageTable.size(); i++ ) {
		if ( !imageTable[i].live ) { imageTable[i] = rec; return (ImageHandle)( i + 1 ); }
	}
	imageTable.push_back( rec );
	return (ImageHandle)imageTable.size();
}

// (re)create the normal color image (+ optional SSR material and velocity MRTs), the render
// pass, and their sampleable ImageRecs at size w*h. The framebuffer (which binds the *scene*
// depth) is (re)built lazily in BeginNormalPrepass since FrameDepthImage() changes with HDR
// mode. wantVel implies the material attachment too (attachment order must mirror the
// standalone 3-MRT target — normal 0, mat 1, velocity 2 — so the gbuffer pipeline's output
// locations line up and the passClass is shared).
bool VulkanBackend::EnsureMergeNormal( int w, int h, bool wantMrt, bool wantVel ) {
	wantMrt = wantMrt || wantVel;
	if ( mergeNormalImage != VK_NULL_HANDLE && mergeNormalW == w && mergeNormalH == h
	     && mergeNormalMrt == wantMrt && mergeNormalVel == wantVel ) {
		return true;
	}
	DestroyMergeNormal();
	if ( sceneDepthFormat == VK_FORMAT_UNDEFINED ) {
		return false;
	}

	VkImageCreateInfo ici = {};
	ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
	ici.imageType = VK_IMAGE_TYPE_2D;
	ici.format = VK_FORMAT_R8G8B8A8_UNORM;
	ici.extent = { (uint32_t)w, (uint32_t)h, 1 };
	ici.mipLevels = 1;
	ici.arrayLayers = 1;
	ici.samples = VK_SAMPLE_COUNT_1_BIT;
	ici.tiling = VK_IMAGE_TILING_OPTIMAL;
	ici.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
	ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	VmaAllocationCreateInfo aci = {};
	aci.usage = VMA_MEMORY_USAGE_AUTO;
	if ( !vkCheck( vmaCreateImage( vma, &ici, &aci, &mergeNormalImage, &mergeNormalAlloc, NULL ), "vmaCreateImage(merge normal)" ) ) {
		mergeNormalImage = VK_NULL_HANDLE; return false;
	}
	VkImageViewCreateInfo vwi = {};
	vwi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
	vwi.image = mergeNormalImage;
	vwi.viewType = VK_IMAGE_VIEW_TYPE_2D;
	vwi.format = VK_FORMAT_R8G8B8A8_UNORM;
	vwi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	vwi.subresourceRange.levelCount = 1;
	vwi.subresourceRange.layerCount = 1;
	if ( !vkCheck( vkCreateImageView( device, &vwi, NULL, &mergeNormalView ), "vkCreateImageView(merge normal)" ) ) {
		DestroyMergeNormal(); return false;
	}

	// optional 2nd color attachment (SSR rough/metal). Same format/usage as the normal.
	if ( wantMrt ) {
		if ( !vkCheck( vmaCreateImage( vma, &ici, &aci, &mergeMatImage, &mergeMatAlloc, NULL ), "vmaCreateImage(merge mat)" ) ) {
			mergeMatImage = VK_NULL_HANDLE; DestroyMergeNormal(); return false;
		}
		vwi.image = mergeMatImage;
		if ( !vkCheck( vkCreateImageView( device, &vwi, NULL, &mergeMatView ), "vkCreateImageView(merge mat)" ) ) {
			DestroyMergeNormal(); return false;
		}
	}

	// optional 3rd color attachment (RG16F per-object velocity, R1/A2), matching the
	// standalone 3-MRT target's format
	if ( wantVel ) {
		ici.format = VK_FORMAT_R16G16_SFLOAT;
		if ( !vkCheck( vmaCreateImage( vma, &ici, &aci, &mergeVelImage, &mergeVelAlloc, NULL ), "vmaCreateImage(merge vel)" ) ) {
			mergeVelImage = VK_NULL_HANDLE; DestroyMergeNormal(); return false;
		}
		vwi.image = mergeVelImage;
		vwi.format = VK_FORMAT_R16G16_SFLOAT;
		if ( !vkCheck( vkCreateImageView( device, &vwi, NULL, &mergeVelView ), "vkCreateImageView(merge vel)" ) ) {
			DestroyMergeNormal(); return false;
		}
	}

	// render pass: normal (+ mat) color (clear -> shader-read) + shared scene depth. The depth
	// is CLEARed and sealed by the gbuffer geometry here, then STOREd so the resumed scene pass
	// loads it for the depth-EQUAL interactions. (B1 used DON'T_CARE because it kept zfill to
	// re-seal depth afterwards; steps 2-3 skip zfill, so this pass IS the seal and MUST preserve
	// it — with DON'T_CARE the driver discards the sealed depth and the scene fails depth-EQUAL.)
	const int nColor = wantVel ? 3 : ( wantMrt ? 2 : 1 );
	const int depthIdx = nColor;			// depth is the last attachment
	VkAttachmentDescription atts[4] = {};
	const VkFormat colorFormats[3] = { VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R16G16_SFLOAT };
	for ( int c = 0; c < nColor; c++ ) {
		atts[c].format = colorFormats[c];
		atts[c].samples = VK_SAMPLE_COUNT_1_BIT;
		atts[c].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
		atts[c].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
		atts[c].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
		atts[c].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
		atts[c].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		atts[c].finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	}
	atts[depthIdx].format = sceneDepthFormat;
	atts[depthIdx].samples = VK_SAMPLE_COUNT_1_BIT;
	atts[depthIdx].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
	atts[depthIdx].storeOp = VK_ATTACHMENT_STORE_OP_STORE;			// preserve the sealed depth
	atts[depthIdx].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
	atts[depthIdx].stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;	// preserve the cleared (0) stencil
	atts[depthIdx].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	atts[depthIdx].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

	VkAttachmentReference colorRefs[3] = {
		{ 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL },
		{ 1, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL },
		{ 2, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL },
	};
	VkAttachmentReference depthRef = { (uint32_t)depthIdx, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };
	VkSubpassDescription sub = {};
	sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
	sub.colorAttachmentCount = (uint32_t)nColor;
	sub.pColorAttachments = colorRefs;
	sub.pDepthStencilAttachment = &depthRef;
	VkSubpassDependency deps[2] = {};
	deps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
	deps[0].dstSubpass = 0;
	deps[0].srcStageMask = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
	deps[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT
	                     | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
	deps[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
	// outgoing: color -> shader read (SSAO/SSR sample the normal + mat); depth write -> the scene
	// pass's depth test (EARLY/LATE fragment tests read the sealed depth for depth-EQUAL).
	deps[1].srcSubpass = 0;
	deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
	deps[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT
	                     | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
	deps[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
	deps[1].dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT
	                     | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
	deps[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT
	                     | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
	VkRenderPassCreateInfo rpi = {};
	rpi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
	rpi.attachmentCount = (uint32_t)( nColor + 1 ); rpi.pAttachments = atts;
	rpi.subpassCount = 1; rpi.pSubpasses = &sub;
	rpi.dependencyCount = 2; rpi.pDependencies = deps;
	if ( !vkCheck( vkCreateRenderPass( device, &rpi, NULL, &mergeNormalPass ), "vkCreateRenderPass(merge normal)" ) ) {
		DestroyMergeNormal(); return false;
	}

	// sampleable ImageRecs so SSAO/SSR/FSR2 bind them via GetRenderTargetImage / 2 / 3
	mergeNormalSampleImage = RegisterMergeSampleImage( mergeNormalImage, mergeNormalView, w, h );
	if ( wantMrt ) {
		mergeMatSampleImage = RegisterMergeSampleImage( mergeMatImage, mergeMatView, w, h );
	}
	if ( wantVel ) {
		mergeVelSampleImage = RegisterMergeSampleImage( mergeVelImage, mergeVelView, w, h );
	}

	mergeNormalMrt = wantMrt;
	mergeNormalVel = wantVel;
	mergeNormalW = w; mergeNormalH = h;
	mergeNormalFb = VK_NULL_HANDLE;
	mergeNormalFbDepth = VK_NULL_HANDLE;
	mergeNormalTarget = MERGE_NORMAL_HANDLE;
	return true;
}

RenderTargetHandle VulkanBackend::BeginNormalPrepass( int w, int h, const ClearArgs *clear, bool wantMrt, bool wantVel ) {
	if ( !frameOpen || skipFrame || device == VK_NULL_HANDLE || w <= 0 || h <= 0 ) {
		return 0;
	}
	if ( !EnsureMergeNormal( w, h, wantMrt, wantVel ) ) {
		return 0;
	}
	const int nColor = wantVel ? 3 : ( wantMrt || wantVel ? 2 : 1 );
	// (re)build the framebuffer when the scene depth image changes (HDR toggle / resize)
	VkImage depthImg = FrameDepthImage();
	if ( mergeNormalFb == VK_NULL_HANDLE || mergeNormalFbDepth != depthImg ) {
		if ( mergeNormalFb ) {
			// the previous frame (other slot) may still be executing against this framebuffer, so
			// retire it fence-safely instead of destroying it now. A throwaway RenderTarget carrying
			// only colorFb routes through FreeTargetObjects, which frees exactly that field. Reached
			// only with a frame open (early-out above), so frameIndex names this frame's slot.
			RenderTarget old;
			old.colorFb = mergeNormalFb;
			retiredTargets[frameIndex].push_back( old );
			mergeNormalFb = VK_NULL_HANDLE;
		}
		VkImageView views[4];
		views[0] = mergeNormalView;
		if ( wantMrt || wantVel ) { views[1] = mergeMatView; }
		if ( wantVel ) { views[2] = mergeVelView; }
		views[nColor] = FrameDepthView();
		VkFramebufferCreateInfo fbi = {};
		fbi.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
		fbi.renderPass = mergeNormalPass;
		fbi.attachmentCount = (uint32_t)( nColor + 1 ); fbi.pAttachments = views;
		fbi.width = (uint32_t)w; fbi.height = (uint32_t)h; fbi.layers = 1;
		if ( !vkCheck( vkCreateFramebuffer( device, &fbi, NULL, &mergeNormalFb ), "vkCreateFramebuffer(merge normal)" ) ) {
			mergeNormalFb = VK_NULL_HANDLE; return 0;
		}
		mergeNormalFbDepth = depthImg;
	}

	VkCommandBuffer cb = frames[frameIndex].cb;
	if ( insideScenePass ) {
		vkCmdEndRenderPass( cb );			// suspend the scene pass (like BeginTargetPass)
		insideScenePass = false;
	}
	VkClearValue cv[4] = {};
	if ( clear != NULL && clear->color ) {
		for ( int c = 0; c < nColor; c++ ) {
			// attachment 2 is the RG16F velocity MRT: sky/uncovered pixels keep the clear
			// value, which for velocity must be ZERO motion, not the flat-normal color
			// (same rule as BeginTargetPass's standalone 3-MRT clear)
			if ( c == 2 ) {
				continue;
			}
			cv[c].color.float32[0] = clear->rgba[0]; cv[c].color.float32[1] = clear->rgba[1];
			cv[c].color.float32[2] = clear->rgba[2]; cv[c].color.float32[3] = clear->rgba[3];
		}
	}
	cv[nColor].depthStencil.depth = 1.0f;
	VkRenderPassBeginInfo rbi = {};
	rbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
	rbi.renderPass = mergeNormalPass;
	rbi.framebuffer = mergeNormalFb;
	rbi.renderArea.extent = { (uint32_t)w, (uint32_t)h };
	rbi.clearValueCount = (uint32_t)( nColor + 1 );
	rbi.pClearValues = cv;
	vkCmdBeginRenderPass( cb, &rbi, VK_SUBPASS_CONTENTS_INLINE );
	// same passClass as the standalone RGBA8+depth normal target (colorCount 1 or 2) so the
	// gbuffer pipeline is shared with the standalone path
	EnterTargetPass( w, h, /*flipY*/true, mergeNormalPass, PassClassFor( VK_FORMAT_R8G8B8A8_UNORM, true, nColor ), /*colorAtt*/nColor );
	// this pass replaces zfill as the scene-depth seal: the view weapon's depth-range hack
	// must land in it, or its interactions fail depth-EQUAL and the weapon renders unlit (black)
	targetHonorsDepthRange = true;
	return mergeNormalTarget;
}

// SetFrameTarget: route the whole scene into an offscreen color target (HDR), or
// back to the swapchain sceneColor path (rt == 0). Any open scene pass is closed
// so the next Draw re-opens against the new destination.
/*
====================
VulkanBackend::SetFramePresent

One-shot, consumed by the next BeginFrame: false for a swap-less command list
(CaptureRenderToFile), which then records and submits without acquiring or
presenting a swapchain image.
====================
*/
void VulkanBackend::SetFramePresent( bool present ) {
	framePresent = present;
}

void VulkanBackend::SetFrameTarget( RenderTargetHandle rt ) {
	if ( !frameOpen || skipFrame ) {
		frameTarget = rt;		// remembered; takes effect when a frame is open
		return;
	}
	if ( rt != 0 ) {
		RenderTarget *t = LookupTarget( rt );
		if ( t == NULL || !t->colorTarget ) {
			return;				// invalid handle — stay where we are
		}
	}
	if ( insideScenePass ) {
		vkCmdEndRenderPass( frames[frameIndex].cb );
		insideScenePass = false;
	}
	frameTarget = rt;
	// the resume viewport/extent tracks the new destination
	if ( rt != 0 ) {
		RenderTarget *t = &targetTable[( rt & RT_IDX_MASK ) - 1];
		curRenderH = t->h;
		curPipelinePass = t->colorClearPass;
		curPassClass = t->passClass;
		curColorAtt = t->colorCount;
	} else {
		curRenderH = (int)sceneExtent.height;
		curPipelinePass = passClear;
		curPassClass = 0;
		curColorAtt = 1;
	}
	curFlipY = true;
	dynStateDirty = true;
}

// RR12 (docs/rtx-reflections.md): the lit scene as a sampleable image, but only when it is genuinely
// safe to sample this instant. A frame target (the HDR RGBA16F scene buffer) rests in SHADER_READ_ONLY
// between passes, so while the scene pass is suspended for the RT reflection pass it can be sampled with
// no barrier (exactly how RB_RHI_Fxaa reads rhiHdrRT). The swapchain sceneColor path rests in
// TRANSFER_SRC and is NOT sampleable, so return 0 there and let the caller fall back.
rhi::ImageHandle VulkanBackend::GetFrameColorSampleImage() {
	if ( frameTarget == 0 ) {
		return 0;								// swapchain sceneColor path (TRANSFER_SRC between passes)
	}
	if ( FrameColorBetweenLayout() != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL ) {
		return 0;								// not resting sampleable this frame
	}
	return GetRenderTargetImage( frameTarget );	// the frame target's sampleable color image
}

// the shader stages: vert + frag, + tesc + tese when tessellating
uint32_t VulkanBackend::PipelineStages( const ShaderRec &sh, bool tessellate, VkPipelineShaderStageCreateInfo stages[4] ) {
	memset( stages, 0, sizeof( VkPipelineShaderStageCreateInfo ) * 4 );
	stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
	stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
	stages[0].module = sh.vert;
	stages[0].pName = "main";
	stages[1] = stages[0];
	stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
	stages[1].module = sh.frag;
	uint32_t stageCount = 2;
	if ( tessellate ) {
		// tesc + tese ride alongside vert + frag; the tese re-runs the vertex
		// body on the PN-evaluated position (docs/tessellation.md)
		stages[stageCount].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
		stages[stageCount].stage = VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT;
		stages[stageCount].module = sh.tesc;
		stages[stageCount].pName = "main";
		stageCount++;
		stages[stageCount].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
		stages[stageCount].stage = VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT;
		stages[stageCount].module = sh.tese;
		stages[stageCount].pName = "main";
		stageCount++;
	}
	return stageCount;
}

// the vertex input state for the layout (binding + attrs are the caller's storage vin points into)
void VulkanBackend::PipelineVertexInput( const PipelineDesc &desc, VkVertexInputBindingDescription &binding, VkVertexInputAttributeDescription attrs[6], VkPipelineVertexInputStateCreateInfo &vin ) {
	// vertex layouts (must match the GL3 VAO setups / shader locations)
	memset( &binding, 0, sizeof( binding ) );
	memset( attrs, 0, sizeof( VkVertexInputAttributeDescription ) * 6 );
	uint32_t attrCount = 0;
	uint32_t bindingCount = 1;
	if ( desc.vertexLayout == VL_NONE ) {
		// no vertex input: the shader fetches vertices itself via device address
		// (Phase 3.2b batched zfill). No bound vertex buffer, so no binding either.
		bindingCount = 0;
		attrCount = 0;
	} else if ( desc.vertexLayout == VL_DRAWVERT ) {
		binding.stride = sizeof( idDrawVert );
		attrs[0] = { 0, 0, VK_FORMAT_R32G32B32_SFLOAT, (uint32_t)offsetof( idDrawVert, xyz ) };
		attrs[1] = { 1, 0, VK_FORMAT_R32G32_SFLOAT,    (uint32_t)offsetof( idDrawVert, st ) };
		attrs[2] = { 2, 0, VK_FORMAT_R32G32B32_SFLOAT, (uint32_t)offsetof( idDrawVert, normal ) };
		attrs[3] = { 3, 0, VK_FORMAT_R32G32B32_SFLOAT, (uint32_t)offsetof( idDrawVert, tangents ) };
		attrs[4] = { 4, 0, VK_FORMAT_R32G32B32_SFLOAT, (uint32_t)( offsetof( idDrawVert, tangents ) + sizeof( idVec3 ) ) };
		attrs[5] = { 5, 0, VK_FORMAT_R8G8B8A8_UNORM,   (uint32_t)offsetof( idDrawVert, color ) };
		attrCount = 6;
	} else if ( desc.vertexLayout == VL_IMMEDIATE ) {
		// imVert_t: float xyz[3] @0, float st[2] @12, byte color[4] @20 (24 B).
		// Same locations generic.vert reads (0/1/5); the missing 2/3/4 are
		// unconsumed (the benign "attribute not consumed" pipeline warning).
		binding.stride = 24;
		attrs[0] = { 0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0 };
		attrs[1] = { 1, 0, VK_FORMAT_R32G32_SFLOAT,    12 };
		attrs[2] = { 5, 0, VK_FORMAT_R8G8B8A8_UNORM,   20 };
		attrCount = 3;
	} else {
		binding.stride = sizeof( shadowCache_t );
		attrs[0] = { 0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 0 };
		attrCount = 1;
	}
	binding.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;

	memset( &vin, 0, sizeof( vin ) );
	vin.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
	vin.vertexBindingDescriptionCount = bindingCount;
	vin.pVertexBindingDescriptions = bindingCount ? &binding : NULL;
	vin.vertexAttributeDescriptionCount = attrCount;
	vin.pVertexAttributeDescriptions = attrs;
}

// the input assembly: patches when tessellating, else the GL primMode of an immediate draw (triangle list for every normal draw)
void VulkanBackend::PipelineInputAssembly( const PipelineDesc &desc, bool tessellate, VkPipelineInputAssemblyStateCreateInfo &ia ) {
	memset( &ia, 0, sizeof( ia ) );
	ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
	ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
	// a tessellated draw feeds the tessellator triangular patches: the same
	// indexed triangle list, reinterpreted as 3-control-point patches. Skip the
	// GL primMode switch below (only immediate-mode debug draws set desc.topology).
	if ( tessellate ) {
		ia.topology = VK_PRIMITIVE_TOPOLOGY_PATCH_LIST;
	} else
	// desc.topology carries a GL primMode for immediate-mode debug draws; -1
	// (every normal draw) stays triangle list. GL_LINE_LOOP has no VK analogue —
	// degrade to a line strip (leaves the loop open; only debug wireframes).
	switch ( desc.topology ) {
	case GL_POINTS:         ia.topology = VK_PRIMITIVE_TOPOLOGY_POINT_LIST; break;
	case GL_LINES:          ia.topology = VK_PRIMITIVE_TOPOLOGY_LINE_LIST; break;
	case GL_LINE_LOOP:
	case GL_LINE_STRIP:     ia.topology = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP; break;
	case GL_TRIANGLE_STRIP: ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; break;
	case GL_TRIANGLE_FAN:   ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN; break;
	default:                ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; break;
	}
}

// the depth test / write / func and the M4 stencil configs
void VulkanBackend::PipelineDepthStencil( const PipelineDesc &desc, unsigned int bits, VkPipelineDepthStencilStateCreateInfo &ds ) {
	memset( &ds, 0, sizeof( ds ) );
	ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
	ds.depthTestEnable = VK_TRUE;
	ds.depthWriteEnable = ( bits & GLS_DEPTHMASK ) ? VK_FALSE : VK_TRUE;
	ds.depthCompareOp = ( bits & GLS_DEPTHFUNC_EQUAL ) ? VK_COMPARE_OP_EQUAL
	                  : ( ( bits & GLS_DEPTHFUNC_ALWAYS ) ? VK_COMPARE_OP_ALWAYS : VK_COMPARE_OP_LESS_OR_EQUAL );

	// M4 stencil: the compact StencilState enum bakes the handful of configs
	// RB_RHI_StencilShadowPass / the light loop drive through qglStencil* on
	// GL. "front" is GL front-facing; the CCW front-face below preserves GL's
	// facing exactly, so the ops translate literally (mirror variants swap
	// front/back like the firstFace/secondFace swap in the GL path).
	if ( desc.stencilState != SS_DISABLED ) {
		ds.stencilTestEnable = VK_TRUE;
		VkStencilOpState front = {};
		front.failOp = front.passOp = front.depthFailOp = VK_STENCIL_OP_KEEP;
		front.compareOp = VK_COMPARE_OP_ALWAYS;
		front.compareMask = 0xff;
		front.writeMask = 0xff;
		front.reference = 128;
		VkStencilOpState back = front;

		int vol = desc.stencilState;
		bool mirror = false;
		switch ( vol ) {
		case SS_VOLUME_PRELOAD_MIRROR:	vol = SS_VOLUME_PRELOAD; mirror = true; break;
		case SS_VOLUME_ZPASS_MIRROR:	vol = SS_VOLUME_ZPASS;   mirror = true; break;
		case SS_VOLUME_ZFAIL_MIRROR:	vol = SS_VOLUME_ZFAIL;   mirror = true; break;
		default: break;
		}
		switch ( vol ) {
		case SS_ALWAYS:
			break;			// ALWAYS + KEEP, ref 128 — the defaults above
		case SS_SHADOW_TEST:
			// qglStencilFunc( GL_GEQUAL, 128, 255 ): GL tests ref >= stored,
			// Vulkan compareOp compares (ref & mask) OP (stored & mask)
			front.compareOp = back.compareOp = VK_COMPARE_OP_GREATER_OR_EQUAL;
			break;
		case SS_VOLUME_PRELOAD:
			// qglStencilOpSeparate( BACK, KEEP, DECR, DECR ) / ( FRONT, KEEP, INCR, INCR )
			front.reference = back.reference = 1;
			front.depthFailOp = front.passOp = VK_STENCIL_OP_INCREMENT_AND_WRAP;
			back.depthFailOp = back.passOp = VK_STENCIL_OP_DECREMENT_AND_WRAP;
			break;
		case SS_VOLUME_ZPASS:
			// qglStencilOpSeparate( BACK, KEEP, KEEP, INCR ) / ( FRONT, KEEP, KEEP, DECR )
			front.reference = back.reference = 1;
			front.passOp = VK_STENCIL_OP_DECREMENT_AND_WRAP;
			back.passOp = VK_STENCIL_OP_INCREMENT_AND_WRAP;
			break;
		case SS_VOLUME_ZFAIL:
			// qglStencilOpSeparate( BACK, KEEP, DECR, KEEP ) / ( FRONT, KEEP, INCR, KEEP )
			front.reference = back.reference = 1;
			front.depthFailOp = VK_STENCIL_OP_INCREMENT_AND_WRAP;
			back.depthFailOp = VK_STENCIL_OP_DECREMENT_AND_WRAP;
			break;
		}
		if ( mirror ) {
			VkStencilOpState tmp = front; front = back; back = tmp;
		}
		ds.front = front;
		ds.back = back;
	}
}

// the blend factors + colour write mask of the GLS_ state bits
void VulkanBackend::PipelineBlendAttachment( unsigned int bits, VkPipelineColorBlendAttachmentState &att ) {
	auto mapBlend = []( unsigned int b, bool isSrc ) -> VkBlendFactor {
		if ( isSrc ) {
			switch ( b ) {
			case GLS_SRCBLEND_ZERO:					return VK_BLEND_FACTOR_ZERO;
			case GLS_SRCBLEND_ONE:					return VK_BLEND_FACTOR_ONE;
			case GLS_SRCBLEND_DST_COLOR:			return VK_BLEND_FACTOR_DST_COLOR;
			case GLS_SRCBLEND_ONE_MINUS_DST_COLOR:	return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
			case GLS_SRCBLEND_SRC_ALPHA:			return VK_BLEND_FACTOR_SRC_ALPHA;
			case GLS_SRCBLEND_ONE_MINUS_SRC_ALPHA:	return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
			case GLS_SRCBLEND_DST_ALPHA:			return VK_BLEND_FACTOR_DST_ALPHA;
			case GLS_SRCBLEND_ONE_MINUS_DST_ALPHA:	return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
			case GLS_SRCBLEND_ALPHA_SATURATE:		return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
			case GLS_SRCBLEND_SRC_COLOR:			return VK_BLEND_FACTOR_SRC_COLOR;
			default:								return VK_BLEND_FACTOR_ONE;
			}
		}
		switch ( b ) {
		case GLS_DSTBLEND_ZERO:					return VK_BLEND_FACTOR_ZERO;
		case GLS_DSTBLEND_ONE:					return VK_BLEND_FACTOR_ONE;
		case GLS_DSTBLEND_SRC_COLOR:			return VK_BLEND_FACTOR_SRC_COLOR;
		case GLS_DSTBLEND_ONE_MINUS_SRC_COLOR:	return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
		case GLS_DSTBLEND_SRC_ALPHA:			return VK_BLEND_FACTOR_SRC_ALPHA;
		case GLS_DSTBLEND_ONE_MINUS_SRC_ALPHA:	return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
		case GLS_DSTBLEND_DST_ALPHA:			return VK_BLEND_FACTOR_DST_ALPHA;
		case GLS_DSTBLEND_ONE_MINUS_DST_ALPHA:	return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
		default:								return VK_BLEND_FACTOR_ONE;
		}
	};

	memset( &att, 0, sizeof( att ) );
	const unsigned int srcBits = bits & GLS_SRCBLEND_BITS;
	const unsigned int dstBits = bits & GLS_DSTBLEND_BITS;
	att.blendEnable = !( srcBits == GLS_SRCBLEND_ONE && dstBits == GLS_DSTBLEND_ZERO );
	att.srcColorBlendFactor = att.srcAlphaBlendFactor = mapBlend( srcBits, true );
	att.dstColorBlendFactor = att.dstAlphaBlendFactor = mapBlend( dstBits, false );
	att.colorBlendOp = att.alphaBlendOp = VK_BLEND_OP_ADD;
	att.colorWriteMask =
		( ( bits & GLS_REDMASK )   ? 0 : VK_COLOR_COMPONENT_R_BIT )
	  | ( ( bits & GLS_GREENMASK ) ? 0 : VK_COLOR_COMPONENT_G_BIT )
	  | ( ( bits & GLS_BLUEMASK )  ? 0 : VK_COLOR_COMPONENT_B_BIT )
	  | ( ( bits & GLS_ALPHAMASK ) ? 0 : VK_COLOR_COMPONENT_A_BIT );
}

/*
====================
VulkanBackend::GetPipeline

(stateBits, shader, vertexLayout, cullType) -> VkPipeline, created on first
use against the scene render pass. The GLS_* decode mirrors the GL3 backend's
ApplyState table exactly.
====================
*/
VkPipeline VulkanBackend::GetPipeline( const PipelineDesc &desc ) {
	const int RELEVANT = GLS_SRCBLEND_BITS | GLS_DSTBLEND_BITS | GLS_DEPTHMASK
	                   | GLS_REDMASK | GLS_GREENMASK | GLS_BLUEMASK | GLS_ALPHAMASK
	                   | GLS_POLYMODE_LINE | GLS_DEPTHFUNC_EQUAL | GLS_DEPTHFUNC_LESS | GLS_DEPTHFUNC_ALWAYS;
	const unsigned int bits = (unsigned int)( desc.stateBits & RELEVANT );
	// desc.tessellate (bit 18, free between RELEVANT's bit 17 and passClass at 24)
	// keeps the tessellated (patch-list, tesc+tese) and flat variants of the same
	// shader on distinct cache entries. Only honoured when the shader actually
	// carries a tess pair and the device supports tessellation.
	const bool tessellate = desc.tessellate && haveTessellation
		&& desc.shader >= 1 && desc.shader <= (ShaderHandle)shaderTable.size()
		&& shaderTable[desc.shader - 1].tesc != VK_NULL_HANDLE
		&& shaderTable[desc.shader - 1].tese != VK_NULL_HANDLE;
	// curPassClass (bits 24-31, free above RELEVANT's bit 17) keeps pipelines for
	// render-pass-incompatible destinations apart: the same shader+state built for
	// the RGBA8 swapchain scene (class 0) and the RGBA16F HDR buffer (class 2) are
	// distinct cache entries built against distinct render passes.
	const unsigned long long key = (unsigned long long)bits
		| ( (unsigned long long)( tessellate ? 1 : 0 ) << 18 )
		| ( (unsigned long long)( curPassClass & 0xff ) << 24 )
		| ( (unsigned long long)( desc.shader & 0xffff ) << 32 )
		| ( (unsigned long long)( desc.vertexLayout & 0xf ) << 48 )
		| ( (unsigned long long)( desc.cullType & 0xf ) << 52 )
		| ( (unsigned long long)( desc.stencilState & 0xf ) << 56 )
		| ( (unsigned long long)( desc.topology & 0xf ) << 60 );

	auto it = pipelineCache.find( key );
	if ( it != pipelineCache.end() ) {
		return it->second;
	}

	if ( desc.shader < 1 || desc.shader > (ShaderHandle)shaderTable.size()
	     || shaderTable[desc.shader - 1].failed ) {
		pipelineCache[key] = VK_NULL_HANDLE;
		return VK_NULL_HANDLE;
	}
	const ShaderRec &sh = shaderTable[desc.shader - 1];

	VkPipelineShaderStageCreateInfo stages[4];
	const uint32_t stageCount = PipelineStages( sh, tessellate, stages );

	VkVertexInputBindingDescription binding;
	VkVertexInputAttributeDescription attrs[6];
	VkPipelineVertexInputStateCreateInfo vin;
	PipelineVertexInput( desc, binding, attrs, vin );

	VkPipelineInputAssemblyStateCreateInfo ia;
	PipelineInputAssembly( desc, tessellate, ia );

	VkPipelineViewportStateCreateInfo vp = {};
	vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
	vp.viewportCount = 1;
	vp.scissorCount = 1;

	// Winding (verified empirically with the M2 frame dump, 2026-08-02): with
	// the negative-height viewport, VK's framebuffer-space winding for a GUI
	// quad comes out such that COUNTER_CLOCKWISE-as-front + the legacy cull
	// mapping (front-sided culls FRONT, as GL3Backend::ApplyCull) keeps
	// idTech4's CW-wound triangles — CLOCKWISE-as-front culled every GUI quad
	// in the engine (all-black menu).
	VkPipelineRasterizationStateCreateInfo rs = {};
	rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
	rs.polygonMode = ( ( bits & GLS_POLYMODE_LINE ) && haveFillModeNonSolid )
		? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL;
	rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
	rs.cullMode = desc.cullType == CT_TWO_SIDED ? VK_CULL_MODE_NONE
	            : ( desc.cullType == CT_BACK_SIDED ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_FRONT_BIT );
	rs.lineWidth = 1.0f;
	// depth bias always enabled + dynamic (SetPolygonOffset): (0, 0) — the
	// BeginFrame default — is exactly "disabled"
	rs.depthBiasEnable = VK_TRUE;

	VkPipelineMultisampleStateCreateInfo ms = {};
	ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
	ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

	VkPipelineDepthStencilStateCreateInfo ds;
	PipelineDepthStencil( desc, bits, ds );

	VkPipelineColorBlendAttachmentState att;
	PipelineBlendAttachment( bits, att );

	VkPipelineColorBlendStateCreateInfo cb = {};
	cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
	// blend-attachment count must match the active subpass: 0 for the depth-only
	// shadow pass, 1 for the scene / HDR / color targets, 2 for an MRT target. The
	// MRT attachments share one blend config (the SSR material buffer isn't blended).
	VkPipelineColorBlendAttachmentState attArr[4] = { att, att, att, att };	// up to 4 color attachments (RTGI albedo, docs/rtx-rtgi.md H6c)
	cb.attachmentCount = (uint32_t)curColorAtt;
	cb.pAttachments = ( curColorAtt > 0 ) ? attArr : NULL;

	const VkDynamicState dyn[3] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR,
	                                VK_DYNAMIC_STATE_DEPTH_BIAS };
	VkPipelineDynamicStateCreateInfo dsi = {};
	dsi.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
	dsi.dynamicStateCount = 3;
	dsi.pDynamicStates = dyn;

	// triangular patches carry 3 control points (the triangle's corners); the
	// tesc/tese do PN evaluation over the barycentric domain.
	VkPipelineTessellationStateCreateInfo ts = {};
	ts.sType = VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO;
	ts.patchControlPoints = 3;

	VkGraphicsPipelineCreateInfo pci = {};
	pci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
	pci.stageCount = stageCount;
	pci.pStages = stages;
	pci.pVertexInputState = &vin;
	pci.pInputAssemblyState = &ia;
	pci.pTessellationState = tessellate ? &ts : NULL;
	pci.pViewportState = &vp;
	pci.pRasterizationState = &rs;
	pci.pMultisampleState = &ms;
	pci.pDepthStencilState = &ds;
	pci.pColorBlendState = &cb;
	pci.pDynamicState = &dsi;
	pci.layout = pipeLayout;
	// curPipelinePass is the render pass of the active destination (scene passClear,
	// the HDR buffer's colorClearPass, a shadow/AA nested pass, ...). It's compatible
	// with that destination's load/clearDS variants (same formats), and curPassClass
	// in the cache key keeps render-pass-incompatible destinations on separate keys.
	pci.renderPass = curPipelinePass ? curPipelinePass : passClear;
	pci.subpass = 0;
	// r_vkPipelineStats (G0 register readout): capture the driver's statistics for the pipelines the filter names
	const bool statsWanted = havePipelineExecProps && VK_PipelineStatsWanted( sh.name.c_str() );
	pci.flags = statsWanted ? VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR : 0;

	VkPipeline pipeline = VK_NULL_HANDLE;
	frameTraceScope_t ftsPipe( FTS_EV_PIPELINE );	// r_frameTrace: a pipeline compiled this frame
	if ( !vkCheck( vkCreateGraphicsPipelines( device, diskPipelineCache, 1, &pci, NULL, &pipeline ),
	               va( "vkCreateGraphicsPipelines(%s)", sh.name.c_str() ) ) ) {
		pipeline = VK_NULL_HANDLE;
	}
	if ( statsWanted && pipeline != VK_NULL_HANDLE ) {
		PrintPipelineStats( pipeline, sh.name.c_str() );
	}
	pipelineCache[key] = pipeline;
	return pipeline;
}

/*
====================
VulkanBackend::EnsureScenePass

2D draws arrive without an explicit BeginPass (the GL executor draws straight
onto the current framebuffer); Vulkan draws must sit inside a render pass.
====================
*/
void VulkanBackend::EnsureScenePass() {
	if ( !insideScenePass && frameOpen && !skipFrame ) {
		BeginPass( NULL );
	}
}

/*
====================
VulkanBackend::SetViewport / SetScissor

GL-convention rects (origin bottom-left); converted to Vulkan's top-left
origin here. The viewport uses the negative-height trick (core in 1.1) so
NDC stays y-up and the matrices remain GL-identical.
====================
*/
void VulkanBackend::SetViewport( int x, int y, int w, int h ) {
	vpRect[0] = x; vpRect[1] = y; vpRect[2] = w; vpRect[3] = h;
	dynStateDirty = true;
}

void VulkanBackend::SetScissor( int x, int y, int w, int h ) {
	scRect[0] = x; scRect[1] = y; scRect[2] = w; scRect[3] = h;
	dynStateDirty = true;
}

void VulkanBackend::SetNextTargetHonorsDepthRange() {
	nextTargetHonorsDepthRange = true;	// consumed by the next EnterTargetPass (weapon depth hack in the normal prepass)
}

void VulkanBackend::SetNextTargetPassLoad() {
	nextPassLoad = true;
}

void VulkanBackend::SetNextTargetPassArea( int x, int y, int w, int h ) {
	nextPassArea[0] = x; nextPassArea[1] = y; nextPassArea[2] = w; nextPassArea[3] = h;
}

void VulkanBackend::SetDepthRange( float minDepth, float maxDepth ) {
	depthRangeMin = minDepth;
	depthRangeMax = maxDepth;
	dynStateDirty = true;
}

// GL polygon offset -> dynamic depth bias: units maps to the constant factor
// (minimum-resolvable-depth steps, same definition as GL), factor to the
// slope factor. Every pipeline enables depth bias; (0, 0) is a no-op.
void VulkanBackend::SetPolygonOffset( bool enable, float factor, float units ) {
	polyOfsFactor = enable ? factor : 0.0f;
	polyOfsUnits = enable ? units : 0.0f;
	dynStateDirty = true;
}

// the per-light stencil clear (GL: scissored qglClear(GL_STENCIL_BUFFER_BIT))
void VulkanBackend::ClearStencilBuffer( int value ) {
	if ( !frameOpen || skipFrame ) {
		return;
	}
	EnsureScenePass();
	if ( !insideScenePass ) {
		return;
	}
	VkClearAttachment att = {};
	att.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
	att.clearValue.depthStencil.stencil = (uint32_t)value;
	// GL's clear respects the scissor rect; replicate with the current scissor
	// (converted from GL's bottom-left origin, clamped to the framebuffer)
	VkClearRect rect = {};
	int sx = scRect[0], sy = scRect[1], sw = scRect[2], sh = scRect[3];
	if ( sw < 0 ) { sw = 0; }
	if ( sh < 0 ) { sh = 0; }
	// the current framebuffer's extent: the frame target's (the render-size HDR scene under
	// sub-native FSR2), else the window's
	int fbW = (int)sceneExtent.width, fbH = (int)sceneExtent.height;
	if ( frameTarget != 0 ) {
		const RenderTarget *ft = LookupTarget( frameTarget );
		if ( ft != NULL ) { fbW = ft->w; fbH = ft->h; }
	}
	int top = fbH - ( sy + sh );
	if ( sx < 0 ) { sw += sx; sx = 0; }
	if ( top < 0 ) { sh += top; top = 0; }
	if ( sx + sw > fbW ) { sw = fbW - sx; }
	if ( top + sh > fbH ) { sh = fbH - top; }
	if ( sw <= 0 || sh <= 0 ) {
		return;
	}
	rect.rect.offset = { sx, top };
	rect.rect.extent = { (uint32_t)sw, (uint32_t)sh };
	rect.layerCount = 1;
	vkCmdClearAttachments( frames[frameIndex].cb, 1, &att, 1, &rect );
}

/*
====================
VulkanBackend::BindPipeline
====================
*/
void VulkanBackend::BindPipeline( const PipelineDesc &desc ) {
	currentDesc = desc;
}

/*
====================
VulkanBackend::Draw
====================
*/
void VulkanBackend::Draw( const DrawArgs &args ) {
	if ( !frameOpen || skipFrame || args.indexCount <= 0 ) {
		return;
	}
	// r_vkBdaZfill (Phase 3.2b consume): route the flat world-static depth-prepass through the
	// manual-vertex-fetch variant, which reads positions from the vertex buffer's DEVICE ADDRESS
	// instead of bound attributes — the first GPU-driven-draw building block. Pixel-identical
	// (same position bytes, same invariant u_mvpMatrix*pos, same clip/texcoord). Fires only for the
	// flat (non-tessellated) zfill shader over an addressable persistent buffer; streamed/skinned
	// surfaces report address 0 and fall through to the normal draw below.
	if ( r_vkBdaZfill.GetInteger() >= 1 && zfillBdaShaderHandle != 0
	     && currentDesc.shader == zfillShaderHandle && !currentDesc.tessellate ) {
		unsigned long long vbAddr = GetBufferDeviceAddress( args.vertexBuffer );
		if ( vbAddr != 0 ) {
			vbAddr += (unsigned long long)(uint32_t)args.vertexOffset;	// point at this surface's idDrawVert[0]
			ShaderHandle saved = currentDesc.shader;
			currentDesc.shader = zfillBdaShaderHandle;					// select the BDA pipeline for this draw
			VkCommandBuffer cb;
			bool ok = BindForDraw( args, cb );
			currentDesc.shader = saved;
			if ( ok ) {
				vkCmdPushConstants( cb, pipeLayout, VK_SHADER_STAGE_VERTEX_BIT, 0,
				                    (uint32_t)sizeof( vbAddr ), &vbAddr );
				vkCmdDrawIndexed( cb, (uint32_t)args.indexCount, 1, (uint32_t)args.firstIndex, 0, 0 );
				bdaZfillDraws++;
			}
			return;
		}
		bdaZfillFallback++;		// address 0 (streamed/skinned) — fall through to the normal draw
	}
	// r_vkIndirectTest: validate the Phase-3 indirect-draw seed by routing this exact draw
	// through DrawIndexedIndirect — write a 1-command VkDrawIndexedIndirectCommand into the
	// per-frame indirect ring and draw from it. Pixel-identical when the plumbing is right.
	// vertexOffset stays 0 in the command: the vertex buffer's byte offset lives in the buffer
	// binding (BindForDraw), matching the 0 vertexOffset vkCmdDrawIndexed uses in the direct path.
	if ( r_vkIndirectTest.GetBool() ) {
		VkDrawIndexedIndirectCommand cmd;
		cmd.indexCount = (uint32_t)args.indexCount;
		cmd.instanceCount = 1;
		cmd.firstIndex = (uint32_t)args.firstIndex;
		cmd.vertexOffset = 0;
		cmd.firstInstance = 0;
		BufferHandle ah = 0;
		int aofs = AllocFromRing( indirectRing[frameIndex], &cmd, (int)sizeof( cmd ), 4, 0, &ah );
		if ( ah ) {
			DrawIndexedIndirect( args, ah, aofs, 1, (int)sizeof( cmd ), 0, 0 );
			return;
		}
		// ring not ready (pre-init / overflow past a failed grow) — fall through to the direct draw
	}
	VkCommandBuffer cb;
	if ( !BindForDraw( args, cb ) ) {
		return;
	}
	vkCmdDrawIndexed( cb, (uint32_t)args.indexCount, 1, (uint32_t)args.firstIndex, 0, 0 );
}

/*
====================
VulkanBackend::DrawIndexedIndirect

The Phase-3 indirect-draw seed: same bindings as Draw, but the draw parameters come
from a GPU-resident VkDrawIndexedIndirectCommand[] (a compute cull pass will write it).
See RHI.h. The 1.4 floor guarantees the vkCmdDraw*Indirect[Count] COMMANDS exist, but the
count-buffer form needs the drawIndirectCount FEATURE and a >1 drawCount needs
multiDrawIndirect — both enabled at device creation when present, gated below when absent.
====================
*/
void VulkanBackend::DrawIndexedIndirect( const DrawArgs &args, BufferHandle argsBuffer, int argsOffset,
                                         int drawCount, int stride, BufferHandle countBuffer, int countOffset ) {
	if ( drawCount <= 0 ) {
		return;
	}
	VkBuffer ab = LookupBuffer( argsBuffer );
	if ( ab == VK_NULL_HANDLE ) {
		return;
	}
	// feature gates: without the enabled feature the command is UB / a validation error, so
	// degrade (skip + warn once) rather than issue it. Universal on desktop, so this is a net.
	if ( countBuffer && !haveDrawIndirectCount ) {
		if ( !indirectFeatureWarned ) {
			indirectFeatureWarned = true;
			common->Warning( "VK: DrawIndexedIndirect count form needs drawIndirectCount (unsupported) - skipped" );
		}
		return;
	}
	if ( drawCount > 1 && !haveMultiDrawIndirect ) {
		if ( !indirectFeatureWarned ) {
			indirectFeatureWarned = true;
			common->Warning( "VK: DrawIndexedIndirect drawCount>1 needs multiDrawIndirect (unsupported) - skipped" );
		}
		return;
	}
	VkCommandBuffer cb;
	if ( !BindForDraw( args, cb ) ) {
		return;
	}
	if ( countBuffer ) {
		VkBuffer cbuf = LookupBuffer( countBuffer );
		if ( cbuf == VK_NULL_HANDLE ) {
			return;
		}
		// GPU-written count form (Phase 3 cull output): draw min(*count, drawCount) commands
		vkCmdDrawIndexedIndirectCount( cb, ab, (VkDeviceSize)argsOffset, cbuf, (VkDeviceSize)countOffset,
		                               (uint32_t)drawCount, (uint32_t)stride );
	} else {
		vkCmdDrawIndexedIndirect( cb, ab, (VkDeviceSize)argsOffset, (uint32_t)drawCount, (uint32_t)stride );
	}
}

/*
====================
VulkanBackend::DrawZfillBatch

Phase 3.2b consume — Increment 2. One non-indexed vkCmdDrawIndirect for the whole
solid-opaque world-static depth-prepass bucket. Each item's geometry is addressed by
device-address pointers (no bound vb/ib): the batch shader fetches the index via
obj.ib[gl_VertexIndex] then the vertex via obj.vb[index], and the MVP from the same
per-object record (indexed by gl_InstanceIndex == the command's firstInstance). Per-frame
double-buffered SSBO (ObjRec[]) + VkDrawIndirectCommand[], both BU_STORAGE (host-visible,
addressable, INDIRECT usage), grown on demand. The frontend gates this to front-sided
(non-mirror) views over the flat solid bucket, so the state below matches the normal zfill.
Pixel-identical: same MVP bytes, same invariant `mvp * vec4(pos,1)` -> bit-identical depth.
====================
*/
void VulkanBackend::DrawZfillBatch( const ZfillBatchItem *items, int count,
                                    const ZfillBatchGroup *groups, int groupCount ) {
	if ( count <= 0 || !items || groupCount <= 0 || !groups || !frameOpen || skipFrame
	     || !haveBufferDeviceAddress || zfillBatchShaderHandle == 0
	     || !haveDrawIndirectFirstInstance || !haveMultiDrawIndirect ) {
		return;
	}
	EnsureScenePass();
	if ( !insideScenePass ) {
		return;
	}
	const int slot = frameIndex;
	struct ObjRec { unsigned long long vb, ib; float mvp[16]; };	// 80 B, matches std430 (align 16)
	const int objStride = (int)sizeof( ObjRec );
	const int cmdStride = (int)sizeof( VkDrawIndirectCommand );

	// grow the per-slot buffers to hold `count` objects (safe to destroy+recreate: this slot's
	// prior contents were consumed FRAMES_IN_FLIGHT frames ago, fence-waited at BeginFrame).
	if ( batchCapacity[slot] < count ) {
		int newCap = batchCapacity[slot] ? batchCapacity[slot] : 256;
		while ( newCap < count ) { newCap *= 2; }
		if ( batchObjBuf[slot] ) { DestroyBuffer( batchObjBuf[slot] ); batchObjBuf[slot] = 0; }
		if ( batchCmdBuf[slot] ) { DestroyBuffer( batchCmdBuf[slot] ); batchCmdBuf[slot] = 0; }
		batchObjBuf[slot] = CreateBuffer( BU_STORAGE, newCap * objStride, NULL );
		batchCmdBuf[slot] = CreateBuffer( BU_STORAGE, newCap * cmdStride, NULL );
		batchCapacity[slot] = ( batchObjBuf[slot] && batchCmdBuf[slot] ) ? newCap : 0;
	}
	if ( batchObjBuf[slot] == 0 || batchCmdBuf[slot] == 0 ) {
		return;		// alloc failed — skip (surfaces were skipped in the loop → a transient hole; dev path)
	}
	byte *objMap = bufferMapped[batchObjBuf[slot] - 1];
	byte *cmdMap = bufferMapped[batchCmdBuf[slot] - 1];
	if ( objMap == NULL || cmdMap == NULL ) {
		return;
	}
	// write the object records + one indirect command per item straight into host-visible memory
	for ( int i = 0; i < count; i++ ) {
		ObjRec *r = (ObjRec *)( objMap + (size_t)i * objStride );
		r->vb = items[i].vbAddr;
		r->ib = items[i].ibAddr;
		memcpy( r->mvp, items[i].mvp, sizeof( r->mvp ) );
		VkDrawIndirectCommand *c = (VkDrawIndirectCommand *)( cmdMap + (size_t)i * cmdStride );
		c->vertexCount = (uint32_t)items[i].indexCount;
		c->instanceCount = 1;
		c->firstVertex = 0;
		c->firstInstance = (uint32_t)i;			// -> gl_InstanceIndex selects ObjRec i
	}

	unsigned long long objAddr = GetBufferDeviceAddress( batchObjBuf[slot] );
	VkBuffer cmdVk = LookupBuffer( batchCmdBuf[slot] );
	if ( objAddr == 0 || cmdVk == VK_NULL_HANDLE ) {
		return;
	}

	VkCommandBuffer cb = frames[slot].cb;

	// batch pipeline: no vertex input (VL_NONE — verts fetched via BDA), the batch shader, and the
	// flat solid zfill depth state. cullType default = CT_FRONT_SIDED (frontend gates to it).
	PipelineDesc pd;
	pd.stateBits = GLS_DEPTHFUNC_LESS;
	pd.shader = zfillBatchShaderHandle;
	pd.vertexLayout = VL_NONE;
	pd.stencilState = SS_ALWAYS;
	VkPipeline pipeline = GetPipeline( pd );
	if ( pipeline == VK_NULL_HANDLE ) {
		return;
	}
	vkCmdBindPipeline( cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline );
	boundPipeline = pipeline;					// keep the redundant-bind tracking honest
	// the batch shader uses no descriptor sets (MVP/geometry all via BDA push constant), so bind none
	vkCmdPushConstants( cb, pipeLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, (uint32_t)sizeof( objAddr ), &objAddr );

	// one indirect draw per scissor group, over the group's contiguous command sub-range. All groups
	// read the SAME uploaded SSBO (firstInstance is the global item index), so nothing is re-written
	// between draws — the multi-draw hazard the single-buffer-per-call version had. Set each group's
	// scissor via the shared ApplyDynState path (scRect + dirty), then restore the caller's scissor.
	const int savedSc[4] = { scRect[0], scRect[1], scRect[2], scRect[3] };
	for ( int g = 0; g < groupCount; g++ ) {
		if ( groups[g].itemCount <= 0 || groups[g].firstItem < 0
		     || groups[g].firstItem + groups[g].itemCount > count ) {
			continue;
		}
		scRect[0] = groups[g].scissorX; scRect[1] = groups[g].scissorY;
		scRect[2] = groups[g].scissorW; scRect[3] = groups[g].scissorH;
		dynStateDirty = true;
		ApplyDynState( cb, curFlipY );			// scene viewport + this group's scissor, bias 0
		vkCmdDrawIndirect( cb, cmdVk, (VkDeviceSize)( (size_t)groups[g].firstItem * cmdStride ),
		                   (uint32_t)groups[g].itemCount, (uint32_t)cmdStride );
		bdaZfillBatchDraws++;
	}
	scRect[0] = savedSc[0]; scRect[1] = savedSc[1]; scRect[2] = savedSc[2]; scRect[3] = savedSc[3];
	dynStateDirty = true;						// force the next real draw to re-apply the caller's scissor
	bdaZfillBatched += count;
}

/*
====================
VulkanBackend::ApplyDynState

Flush the dynamic viewport/scissor/depth-bias when dirty (shared by BindForDraw and
the batched DrawZfillBatch). effFlipY selects the scene's negative-height y-flip; the
scene rects (vpRect/scRect) and bias (polyOfs factor/units) come from the Set* setters.
====================
*/
void VulkanBackend::ApplyDynState( VkCommandBuffer cb, bool effFlipY ) {
	if ( !dynStateDirty ) {
		return;
	}
	// scene pass: negative-height viewport (y-up NDC like GL) with the GL bottom-left
	// rect converted to Vulkan's top-left. Offscreen target pass: a plain top-left
	// viewport at the target's height (the shadow map's projective write reads back
	// self-consistently, matching GL).
	const int renderH = curRenderH;
	VkViewport v = {};
	v.x = (float)vpRect[0];
	v.width = (float)vpRect[2];
	// Two separate questions. WHERE the GL bottom-up rect lands in the top-down framebuffer
	// depends on the target (curFlipY: the scene and color targets store the view upright, so
	// the rect converts; shadow maps don't). Whether the viewport is MIRRORED (negative height)
	// depends on the draw (effFlipY: a fullscreen pass sampling a color target cancels the
	// mirror). Cancelling the mirror must not move the rect: for a full-target rect the two
	// used to coincide, for a partial one the un-mirrored pass landed vertically mirrored.
	if ( effFlipY ) {
		v.y = (float)renderH - (float)vpRect[1];
		v.height = -(float)vpRect[3];
	} else if ( curFlipY ) {
		v.y = (float)renderH - (float)( vpRect[1] + vpRect[3] );
		v.height = (float)vpRect[3];
	} else {
		v.y = (float)vpRect[1];
		v.height = (float)vpRect[3];
	}
	// shadow-map passes always want the full [0,1] depth range: the weapon/model
	// depth hack (SetDepthRange) is a scene-only concern — except the merged normal
	// prepass, which seals the scene depth itself (targetHonorsDepthRange)
	const bool fullRange = insideTargetPass && !targetHonorsDepthRange;
	v.minDepth = fullRange ? 0.0f : depthRangeMin;
	v.maxDepth = fullRange ? 1.0f : depthRangeMax;
	vkCmdSetViewport( cb, 0, 1, &v );

	VkRect2D sc = {};
	int sx = scRect[0], sy = scRect[1], sw = scRect[2], sh = scRect[3];
	if ( sw < 0 ) { sw = 0; }
	if ( sh < 0 ) { sh = 0; }
	// the scissor is a framebuffer-space rect: it follows the TARGET's convention only. Keyed on
	// effFlipY it silently stopped converting for any pass with a color target on unit 0 - every
	// partial-rect fullscreen pass that samples a render target (r_rtShadowBlur's tile + blur
	// passes; the abandoned soft-shadow upsample before it) wrote a vertically mirrored band and
	// left the rest at its clear value: the "shadows cut along a horizontal line" bug.
	int top = curFlipY ? ( renderH - ( sy + sh ) ) : sy;
	if ( sx < 0 ) { sw += sx; sx = 0; }
	if ( top < 0 ) { sh += top; top = 0; }
	if ( sw < 0 ) { sw = 0; }
	if ( sh < 0 ) { sh = 0; }
	sc.offset = { sx, top };
	sc.extent = { (uint32_t)sw, (uint32_t)sh };
	vkCmdSetScissor( cb, 0, 1, &sc );

	vkCmdSetDepthBias( cb, polyOfsUnits, 0.0f, polyOfsFactor );
	dynStateDirty = false;
}

/*
====================
VulkanBackend::BindForDraw

Shared per-draw binding for Draw and DrawIndexedIndirect (viewport/scissor/depth-bias,
pipeline, set0 UBO, set1 texture set, vertex+index buffers). Returns false + draws nothing
when the frame/pass/pipeline/buffers aren't ready. Does not gate on args.indexCount — the
indirect path's count lives in its args buffer.
====================
*/
bool VulkanBackend::BindForDraw( const DrawArgs &args, VkCommandBuffer &cbOut ) {
	if ( !frameOpen || skipFrame ) {
		return false;
	}
	VkPipeline pipeline = GetPipeline( currentDesc );
	if ( pipeline == VK_NULL_HANDLE ) {
		return false;		// missing shader — degrade by not drawing
	}
	VkBuffer vb = LookupBuffer( args.vertexBuffer );
	VkBuffer ib = LookupBuffer( args.indexBuffer );
	if ( vb == VK_NULL_HANDLE || ib == VK_NULL_HANDLE ) {
		return false;
	}

	if ( insideTargetPass ) {
		// rendering into an offscreen shadow-map target: its render pass is
		// already open (BeginTargetPass/BeginCubeFacePass); don't touch the scene pass
	} else {
		EnsureScenePass();
		if ( !insideScenePass ) {
			return false;
		}
	}
	VkCommandBuffer cb = frames[frameIndex].cb;

	// A fullscreen pass sampling a color render target (HDR resolve/FXAA/SMAA) must
	// cancel the scene's negative-height flip: those targets are stored top-down,
	// so the shared GL fullscreen quad would otherwise sample them upside down. Only
	// post passes ever sample a color target as unit 0, so this is precise.
	bool effFlipY = curFlipY;
	if ( curFlipY && args.textures[0] >= 1 && args.textures[0] <= (ImageHandle)imageTable.size()
	     && imageTable[args.textures[0] - 1].live && imageTable[args.textures[0] - 1].isColorTarget ) {
		effFlipY = false;
	}
	if ( effFlipY != lastEffFlipY ) {
		lastEffFlipY = effFlipY;
		dynStateDirty = true;
	}

	ApplyDynState( cb, effFlipY );

	if ( pipeline != boundPipeline ) {
		vkCmdBindPipeline( cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline );
		boundPipeline = pipeline;
	}

	// set 0: the slot's dynamic-offset UBO
	uint32_t dynOfs = (uint32_t)args.uniformOffset;
	vkCmdBindDescriptorSets( cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeLayout,
		0, 1, &uboSet[frameIndex], 1, &dynOfs );

	// set 2 (RR4 bindless materials): bind the persistent bindless texture array once per frame cb. Only
	// ssr_rt statically uses set 2; every other pipeline ignores it. Same pipeLayout, so the per-draw
	// set 0/1 rebinds below never disturb it.
	if ( bindlessSet != VK_NULL_HANDLE && !bindlessBoundThisCb ) {
		vkCmdBindDescriptorSets( cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeLayout, 2, 1, &bindlessSet, 0, NULL );
		bindlessBoundThisCb = true;
	}

	// set 1: per-draw texture set from the frame pool (dummy in empty slots)
	{
		VkDescriptorSet texSet = VK_NULL_HANDLE;
		// exact identity of this draw's 17 handles in binding order (not a hash — see TexSetKey);
		// index i here must match binding i in the descriptor-write loop below
		TexSetKey key;
		for ( int i = 0; i < 8; i++ ) { key.h[i] = args.textures[i]; }
		key.h[8]  = args.shadowCube;
		key.h[9]  = args.ssao;
		key.h[10] = args.occlusion;
		key.h[11] = args.parallax;
		key.h[12] = args.shadowCubeDyn;
		key.h[13] = args.shadowMask;
		key.h[14] = args.decalMask;
		key.h[15] = args.tessHeight;
		key.h[16] = args.contactDepth;
		key.biased = ( texMipBias != 0.0f ) ? 1u : 0u;	// r_upscaleMipBias: material samplers swapped below
		bool needsTexBind = true;
		if ( boundTexSet != VK_NULL_HANDLE && boundTexKey == key ) {
			texSet = boundTexSet;
			needsTexBind = false;
		} else {
			// The cross-frame cache has no natural eviction: wandering a large level
			// accumulates unique (texture x light x ssao x occlusion) combos forever,
			// and once its live set count reaches texturePool's capacity
			// vkAllocateDescriptorSets fails, this Draw bails, and lit geometry drops
			// out (the level goes dark, self-lit GUI screens aside). Flush the whole
			// cache at a high-water mark well under the pool size (the sets retire
			// behind the fence and rebuild on demand); with FRAMES_IN_FLIGHT slots the
			// peak occupancy stays ~(FRAMES_IN_FLIGHT+1)*cap, inside the pool's 4x cap.
			if ( texturePool && (int)textureSetCache.size() >= MAX_FRAME_SETS ) {
				InvalidateTextureSets();
			}
			auto it = textureSetCache.find( key );
			if ( it != textureSetCache.end() ) {
				texSet = it->second;
			} else {
				VkDescriptorSetAllocateInfo ai = {};
				ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
				ai.descriptorPool = texturePool ? texturePool : framePool[frameIndex];
				ai.descriptorSetCount = 1;
				ai.pSetLayouts = &setLayoutTex;
				bool frameOnly = false;		// one-frame set from framePool: not cached
				if ( vkAllocateDescriptorSets( device, &ai, &texSet ) != VK_SUCCESS ) {
					// texturePool full: a view needing more distinct sets than the cache cap
					// (comm1 noclip: ~1500 entities x ~1100 lights) flushes the cache several
					// times in one frame, and those retired generations fill the pool until
					// their fence passes. Take a one-frame set from this slot's per-frame pool
					// (reset in BeginFrame; the bound fast path is cleared there too) instead
					// of dropping the draw.
					bool ok = false;
					if ( texturePool && framePool[frameIndex] ) {
						ai.descriptorPool = framePool[frameIndex];
						ok = vkAllocateDescriptorSets( device, &ai, &texSet ) == VK_SUCCESS;
						frameOnly = ok;
					}
					if ( !ok ) {
						if ( !framePoolWarned ) {
							framePoolWarned = true;
							common->Warning( "VK: descriptor pool exhausted while allocating texture set" );
						}
						return false;
					}
				}
				// bindings 0-7 = units, 8 = shadow cube, 9 = SSAO, 10 = occlusion map,
				// 11 = parallax height map. Empty slots take a dummy typed for what the
				// shaders statically declare: unit 7 is interaction.frag's sampler2DShadow
				// and 8 its samplerCubeShadow (depth-compare dummies until M7 shadow maps);
				// everything else is sampler2D (white). Real handles always win.
				VkDescriptorImageInfo infos[VK_TEX_BINDINGS];
				VkWriteDescriptorSet writes[VK_TEX_BINDINGS];
				const ImageRec &dummy = imageTable[dummyImage - 1];
				for ( int i = 0; i < VK_TEX_BINDINGS; i++ ) {
					VkSampler sampler = dummy.sampler;
					VkImageView view = dummy.view;
					if ( i < 8 && args.textures[i] >= 1 && args.textures[i] <= (ImageHandle)imageTable.size()
					     && imageTable[args.textures[i] - 1].live ) {
						const ImageRec &rec = imageTable[args.textures[i] - 1];
						sampler = rec.sampler;
						view = rec.view;
					} else if ( i == 7 ) {
						sampler = dummyShadow2D.sampler;
						view = dummyShadow2D.view;
					} else if ( i == 8 ) {
						if ( args.shadowCube >= 1 && args.shadowCube <= (ImageHandle)imageTable.size()
						     && imageTable[args.shadowCube - 1].live ) {
							const ImageRec &rec = imageTable[args.shadowCube - 1];
							sampler = rec.sampler;
							view = rec.view;
						} else {
							sampler = dummyShadowCube.sampler;
							view = dummyShadowCube.view;
						}
					} else if ( i == 9 && args.ssao >= 1 && args.ssao <= (ImageHandle)imageTable.size()
					            && imageTable[args.ssao - 1].live ) {
						const ImageRec &rec = imageTable[args.ssao - 1];		// SSAO/GTAO buffer (else white)
						sampler = rec.sampler;
						view = rec.view;
					} else if ( i == 10 && args.occlusion >= 1 && args.occlusion <= (ImageHandle)imageTable.size()
					            && imageTable[args.occlusion - 1].live ) {
						const ImageRec &rec = imageTable[args.occlusion - 1];	// baked occlusion map (else white)
						sampler = rec.sampler;
						view = rec.view;
					} else if ( i == 11 && args.parallax >= 1 && args.parallax <= (ImageHandle)imageTable.size()
					            && imageTable[args.parallax - 1].live ) {
						const ImageRec &rec = imageTable[args.parallax - 1];	// parallax height map (else white)
						sampler = rec.sampler;
						view = rec.view;
					} else if ( i == 12 ) {
						// dynamic-layer shadow cube (lever B). samplerCubeShadow -> the cube depth
						// dummy when no movers-only layer is bound, mirroring unit 8.
						if ( args.shadowCubeDyn >= 1 && args.shadowCubeDyn <= (ImageHandle)imageTable.size()
						     && imageTable[args.shadowCubeDyn - 1].live ) {
							const ImageRec &rec = imageTable[args.shadowCubeDyn - 1];
							sampler = rec.sampler;
							view = rec.view;
						} else {
							sampler = dummyShadowCube.sampler;
							view = dummyShadowCube.view;
						}
					} else if ( i == 13 && args.shadowMask >= 1 && args.shadowMask <= (ImageHandle)imageTable.size()
					            && imageTable[args.shadowMask - 1].live ) {
						const ImageRec &rec = imageTable[args.shadowMask - 1];	// blurred RT shadow mask (else white = lit)
						sampler = rec.sampler;
						view = rec.view;
					} else if ( i == 14 && args.decalMask >= 1 && args.decalMask <= (ImageHandle)imageTable.size()
					            && imageTable[args.decalMask - 1].live ) {
						const ImageRec &rec = imageTable[args.decalMask - 1];	// decal metal retention (else white = untouched)
						sampler = rec.sampler;
						view = rec.view;
					} else if ( i == 15 ) {
						// DUDE tess displacement height. Falls back to the MID-GREY dummy, not
						// the white one: the shader displaces by (h - 0.5) (docs/tessellation.md).
						if ( args.tessHeight >= 1 && args.tessHeight <= (ImageHandle)imageTable.size()
						     && imageTable[args.tessHeight - 1].live ) {
							const ImageRec &rec = imageTable[args.tessHeight - 1];
							sampler = rec.sampler;
							view = rec.view;
						} else if ( dummyGrey >= 1 && dummyGrey <= (ImageHandle)imageTable.size()
						            && imageTable[dummyGrey - 1].live ) {
							const ImageRec &rec = imageTable[dummyGrey - 1];
							sampler = rec.sampler;
							view = rec.view;
						}
					} else if ( i == 16 && args.contactDepth >= 1 && args.contactDepth <= (ImageHandle)imageTable.size()
					            && imageTable[args.contactDepth - 1].live ) {
						const ImageRec &rec = imageTable[args.contactDepth - 1];	// captured scene depth (else white = raw 1 = lit)
						sampler = rec.sampler;
						view = rec.view;
					}
					// r_upscaleMipBias: the material units (0-7) and the parallax height map (11) take
					// the mip-biased twin; BiasedSampler leaves render-target and dummy samplers alone
					if ( key.biased && ( i < 8 || i == 11 ) ) {
						sampler = BiasedSampler( sampler );
					}
					infos[i] = {};
					infos[i].sampler = sampler;
					infos[i].imageView = view;
					infos[i].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
					writes[i] = {};
					writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
					writes[i].dstSet = texSet;
					writes[i].dstBinding = (uint32_t)i;
					writes[i].descriptorCount = 1;
					writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
					writes[i].pImageInfo = &infos[i];
				}
				vkUpdateDescriptorSets( device, VK_TEX_BINDINGS, writes, 0, NULL );
				if ( !frameOnly ) {
					textureSetCache[key] = texSet;
				}
			}
			boundTexSet = texSet;
			boundTexKey = key;
		}
		if ( needsTexBind ) {
			vkCmdBindDescriptorSets( cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeLayout,
				1, 1, &texSet, 0, NULL );
		}
	}

	VkDeviceSize vbOfs = (VkDeviceSize)args.vertexOffset;
	vkCmdBindVertexBuffers( cb, 0, 1, &vb, &vbOfs );
	// DUDE: skip the redundant index-buffer rebind. The IB is always bound at offset 0 /
	// UINT32 and this is the ONLY vkCmdBindIndexBuffer in the backend, so the cb's index
	// binding changes nowhere else; consecutive draws off the shared static IB share it.
	// (The VB bind above is NOT cached -- its offset varies per draw.) Invalidated with the
	// other bind caches when the frame cb is re-begun.
	if ( ib != boundIb ) {
		vkCmdBindIndexBuffer( cb, ib, 0, VK_INDEX_TYPE_UINT32 );
		boundIb = ib;
	}
	cbOut = cb;
	return true;
}

/*
====================
VulkanBackend::DrawImmediate

M6 debug drawing (idImmediateMode → the generic program). A non-indexed
batch of imVert_t (24 B) as `primMode`, streamed through the vertex + UBO
rings. Fixed pipeline state: alpha blend, depth-test LEQUAL, no depth write —
debug lines/polygons/portals read over the scene. Unlike GL (which inherits
the caller's GL_State), the state is baked here, so "depth test off" debug
lines are still depth-tested; acceptable for the dev overlays.
====================
*/
void VulkanBackend::DrawImmediate( const void *verts, int numVerts, unsigned int primMode,
                                   const float mvp[16], bool textured ) {
	if ( device == VK_NULL_HANDLE || !frameOpen || skipFrame || numVerts <= 0 || verts == NULL ) {
		return;
	}

	BufferHandle vbh = 0;
	int vertOfs = AllocFromRing( vertRing[frameIndex], verts, numVerts * 24, 4, 0, &vbh );
	VkBuffer vb = LookupBuffer( vbh );
	if ( vb == VK_NULL_HANDLE ) {
		return;
	}

	// generic-program uniforms: identity texture matrix, straight per-vertex
	// color (modulate 1 / add 0 / color 1), alpha test off — matches the GL3 path
	RenderParams p;
	memset( &p, 0, sizeof( p ) );
	memcpy( p.mvpMatrix, mvp, sizeof( p.mvpMatrix ) );
	p.diffuseMatrixS[0] = 1.0f;
	p.diffuseMatrixT[1] = 1.0f;
	p.vertexColorModulate[0] = p.vertexColorModulate[1] = p.vertexColorModulate[2] = p.vertexColorModulate[3] = 1.0f;
	p.color[0] = p.color[1] = p.color[2] = p.color[3] = 1.0f;
	BufferHandle ubh = 0;
	int uniOfs = AllocFromRing( uboRing[frameIndex], &p, sizeof( p ), uboAlign, MAX_UNIFORM_SLICE, &ubh );

	PipelineDesc pd;
	pd.stateBits = GLS_SRCBLEND_SRC_ALPHA | GLS_DSTBLEND_ONE_MINUS_SRC_ALPHA | GLS_DEPTHMASK;
	pd.shader = LoadShader( "generic" );
	pd.vertexLayout = VL_IMMEDIATE;
	pd.cullType = CT_TWO_SIDED;
	pd.topology = (int)primMode;
	VkPipeline pipeline = GetPipeline( pd );
	if ( pipeline == VK_NULL_HANDLE ) {
		return;
	}
	// untextured lines/points/tris: the generic program samples unit 0 and
	// multiplies by vertex color, so the white dummy gives pure vertex color.
	// textured debug immediate draws aren't plumbed (no bound-image state on
	// VK) — they also fall back to the white texel.
	if ( textured ) {
		static bool warnedTex = false;
		if ( !warnedTex ) {
			warnedTex = true;
			common->Printf( "VK: textured DrawImmediate falls back to white (no bound-image state)\n" );
		}
	}

	EnsureScenePass();
	if ( !insideScenePass ) {
		return;
	}
	VkCommandBuffer cb = frames[frameIndex].cb;

	if ( dynStateDirty ) {
		const float fbH = (float)curRenderH;		// the frame target's height (see ApplyDynState), not the window's
		VkViewport v = {};
		v.x = (float)vpRect[0];
		v.y = fbH - (float)vpRect[1];
		v.width = (float)vpRect[2];
		v.height = -(float)vpRect[3];
		v.minDepth = depthRangeMin;
		v.maxDepth = depthRangeMax;
		vkCmdSetViewport( cb, 0, 1, &v );
		VkRect2D sc = {};
		int sx = scRect[0], sy = scRect[1], sw = scRect[2], sh = scRect[3];
		int top = curRenderH - ( sy + sh );
		if ( sx < 0 ) { sw += sx; sx = 0; }
		if ( top < 0 ) { sh += top; top = 0; }
		if ( sw < 0 ) { sw = 0; }
		if ( sh < 0 ) { sh = 0; }
		sc.offset = { sx, top };
		sc.extent = { (uint32_t)sw, (uint32_t)sh };
		vkCmdSetScissor( cb, 0, 1, &sc );
		vkCmdSetDepthBias( cb, polyOfsUnits, 0.0f, polyOfsFactor );
		dynStateDirty = false;
	}

	vkCmdBindPipeline( cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline );
	boundPipeline = VK_NULL_HANDLE;		// bypassed the normal Draw path; force a rebind next

	uint32_t dynOfs = (uint32_t)uniOfs;
	vkCmdBindDescriptorSets( cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeLayout, 0, 1, &uboSet[frameIndex], 1, &dynOfs );

	// set 1: all-dummy texture set (white on every unit) — debug draws are
	// untextured; a white texel yields pure vertex color through generic.frag
	{
		VkDescriptorSet texSet = VK_NULL_HANDLE;
		const TexSetKey key = {};		// all-dummy set: same identity BindForDraw produces for all-zero args
		auto it = textureSetCache.find( key );
		if ( it != textureSetCache.end() ) {
			texSet = it->second;
		} else {
			VkDescriptorSetAllocateInfo ai = {};
			ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
			ai.descriptorPool = texturePool ? texturePool : framePool[frameIndex];
			ai.descriptorSetCount = 1;
			ai.pSetLayouts = &setLayoutTex;
			if ( vkAllocateDescriptorSets( device, &ai, &texSet ) != VK_SUCCESS ) {
				return;
			}
			VkDescriptorImageInfo infos[VK_TEX_BINDINGS];
			VkWriteDescriptorSet writes[VK_TEX_BINDINGS];
			const ImageRec &dummy = imageTable[dummyImage - 1];
			for ( int i = 0; i < VK_TEX_BINDINGS; i++ ) {
				// units 8 and 12 are samplerCubeShadow -> the cube depth dummy; 7 is the 2D shadow dummy.
				// DUDE: unit 15 is the signed tess height -> mid-grey, so even this all-dummy set
				// can never read as "displace everything outward" (docs/tessellation.md).
				const bool cubeShadow = ( i == 8 || i == 12 );
				const bool greySlot = ( i == 15 && dummyGrey >= 1 && dummyGrey <= (ImageHandle)imageTable.size() );
				const ImageRec &slotDummy = greySlot ? imageTable[dummyGrey - 1] : dummy;
				infos[i] = {};
				infos[i].sampler = ( i == 7 ) ? dummyShadow2D.sampler : ( cubeShadow ? dummyShadowCube.sampler : slotDummy.sampler );
				infos[i].imageView = ( i == 7 ) ? dummyShadow2D.view : ( cubeShadow ? dummyShadowCube.view : slotDummy.view );
				infos[i].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
				writes[i] = {};
				writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
				writes[i].dstSet = texSet;
				writes[i].dstBinding = (uint32_t)i;
				writes[i].descriptorCount = 1;
				writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
				writes[i].pImageInfo = &infos[i];
			}
			vkUpdateDescriptorSets( device, VK_TEX_BINDINGS, writes, 0, NULL );
			textureSetCache[key] = texSet;
		}
		vkCmdBindDescriptorSets( cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeLayout, 1, 1, &texSet, 0, NULL );
		// reflect what is actually bound at set 1 so a following Draw rebinds correctly instead of
		// trusting the pre-immediate set (its key no longer matches this all-dummy set)
		boundTexSet = texSet;
		boundTexKey = key;
	}

	VkDeviceSize vbOfs = (VkDeviceSize)vertOfs;
	vkCmdBindVertexBuffers( cb, 0, 1, &vb, &vbOfs );
	vkCmdDraw( cb, (uint32_t)numVerts, 1, 0, 0 );
}

/*
====================
M6: ImGui on Vulkan — swapchain targets + init/shutdown + glue

The pass loads the blitted frame (initialLayout TRANSFER_DST) and hands the
image to present (finalLayout PRESENT_SRC); EndFrame begins it only when
draw data is pending. The pass object survives swapchain recreation (only
views/framebuffers rebuild); a surface-format change recreates it and asks
the ImGui backend for a new pipeline.
====================
*/
bool VulkanBackend::CreateImGuiTargets() {
#ifndef IMGUI_DISABLE
	if ( device == VK_NULL_HANDLE || swapImages.empty() || swapFormat == VK_FORMAT_UNDEFINED ) {
		return false;
	}

	const bool formatChanged = imguiPass != VK_NULL_HANDLE && imguiPassFormat != swapFormat;
	if ( formatChanged ) {
		vkDestroyRenderPass( device, imguiPass, NULL );
		imguiPass = VK_NULL_HANDLE;
	}
	if ( imguiPass == VK_NULL_HANDLE ) {
		VkAttachmentDescription att = {};
		att.format = swapFormat;
		att.samples = VK_SAMPLE_COUNT_1_BIT;
		att.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
		att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
		att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
		att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
		att.initialLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;	// after the scene blit
		att.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

		VkAttachmentReference colorRef = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
		VkSubpassDescription sub = {};
		sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
		sub.colorAttachmentCount = 1;
		sub.pColorAttachments = &colorRef;

		VkSubpassDependency dep = {};
		dep.srcSubpass = VK_SUBPASS_EXTERNAL;
		dep.dstSubpass = 0;
		dep.srcStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
		dep.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		dep.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
		dep.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

		VkRenderPassCreateInfo rpi = {};
		rpi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
		rpi.attachmentCount = 1;
		rpi.pAttachments = &att;
		rpi.subpassCount = 1;
		rpi.pSubpasses = &sub;
		rpi.dependencyCount = 1;
		rpi.pDependencies = &dep;
		if ( !vkCheck( vkCreateRenderPass( device, &rpi, NULL, &imguiPass ), "vkCreateRenderPass(imgui)" ) ) {
			return false;
		}
		imguiPassFormat = swapFormat;

		if ( formatChanged && imguiUp ) {
			ImGui_ImplVulkan_PipelineInfo pi = {};
			pi.RenderPass = imguiPass;
			ImGui_ImplVulkan_CreateMainPipeline( &pi );
		}
	}

	DestroyImGuiTargets();
	imguiViews.resize( swapImages.size(), VK_NULL_HANDLE );
	imguiFbs.resize( swapImages.size(), VK_NULL_HANDLE );
	for ( size_t i = 0; i < swapImages.size(); i++ ) {
		VkImageViewCreateInfo vi = {};
		vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
		vi.image = swapImages[i];
		vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
		vi.format = swapFormat;
		vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		vi.subresourceRange.levelCount = 1;
		vi.subresourceRange.layerCount = 1;
		if ( !vkCheck( vkCreateImageView( device, &vi, NULL, &imguiViews[i] ), "vkCreateImageView(imgui)" ) ) {
			return false;
		}
		VkFramebufferCreateInfo fbi = {};
		fbi.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
		fbi.renderPass = imguiPass;
		fbi.attachmentCount = 1;
		fbi.pAttachments = &imguiViews[i];
		fbi.width = swapExtent.width;
		fbi.height = swapExtent.height;
		fbi.layers = 1;
		if ( !vkCheck( vkCreateFramebuffer( device, &fbi, NULL, &imguiFbs[i] ), "vkCreateFramebuffer(imgui)" ) ) {
			return false;
		}
	}
	return true;
#else
	return false;
#endif
}

void VulkanBackend::DestroyImGuiTargets() {
	for ( size_t i = 0; i < imguiFbs.size(); i++ ) {
		if ( imguiFbs[i] ) { vkDestroyFramebuffer( device, imguiFbs[i], NULL ); }
	}
	imguiFbs.clear();
	for ( size_t i = 0; i < imguiViews.size(); i++ ) {
		if ( imguiViews[i] ) { vkDestroyImageView( device, imguiViews[i], NULL ); }
	}
	imguiViews.clear();
}

bool VulkanBackend::ImGuiInit() {
#ifndef IMGUI_DISABLE
	if ( device == VK_NULL_HANDLE ) {
		return false;
	}
	if ( imguiUp ) {
		return true;
	}
	if ( !CreateImGuiTargets() ) {
		common->Warning( "VK ImGui: couldn't create the swapchain render targets" );
		return false;
	}

	ImGui_ImplVulkan_InitInfo ii = {};
	ii.ApiVersion = VK_API_VERSION_1_4;
	ii.Instance = instance;
	ii.PhysicalDevice = physical;
	ii.Device = device;
	ii.QueueFamily = gfxFamily;
	ii.Queue = gfxQueue;
	ii.DescriptorPoolSize = 2 * IMGUI_IMPL_VULKAN_MINIMUM_IMAGE_SAMPLER_POOL_SIZE;
	ii.MinImageCount = 2;
	ii.ImageCount = (uint32_t)swapImages.size();
	ii.PipelineInfoMain.RenderPass = imguiPass;
	if ( !ImGui_ImplVulkan_Init( &ii ) ) {
		common->Warning( "VK ImGui: ImGui_ImplVulkan_Init failed" );
		return false;
	}
	imguiUp = true;
	return true;
#else
	return false;
#endif
}

void VulkanBackend::ImGuiShutdown() {
#ifndef IMGUI_DISABLE
	if ( !imguiUp ) {
		return;
	}
	if ( device != VK_NULL_HANDLE ) {
		vkDeviceWaitIdle( device );
	}
	ImGui_ImplVulkan_Shutdown();
	imguiUp = false;
	imguiDrawData = NULL;
#endif
}

// ---- VulkanImGui.h glue (called from sys_imgui.cpp / the executor) ----
bool VK_ImGuiInit() {
	return vkBackend.ImGuiInit();
}
void VK_ImGuiShutdown() {
	vkBackend.ImGuiShutdown();
}
// ---------------------------------------------------------------------------
// Deep-dive debug HUD (r_vkDebugHud) + optional NVIDIA telemetry via NVML.
//
// NVML (libnvidia-ml) is loaded lazily and is entirely optional: on non-NVIDIA
// GPUs, or when the library isn't installed, every field reads back "unavailable"
// and the HUD shows N/A. It is the boost-clock / thermal / power canary the
// device-loss hunt needs — Vulkan itself exposes none of those.
// ---------------------------------------------------------------------------
// NVML entry points we use (subset). Typedef'd locally so we don't need the NVML SDK headers.
typedef int ( *PFN_nvmlInit )( void );                                // nvmlInit_v2
typedef int ( *PFN_nvmlDeviceGetHandleByIndex )( unsigned, void ** ); // _v2
typedef int ( *PFN_nvmlDeviceGetClockInfo )( void *, int, unsigned * );
typedef int ( *PFN_nvmlDeviceGetTemperature )( void *, int, unsigned * );
typedef int ( *PFN_nvmlDeviceGetPowerUsage )( void *, unsigned * );
typedef int ( *PFN_nvmlDeviceGetEnforcedPowerLimit )( void *, unsigned * );
typedef int ( *PFN_nvmlDeviceGetMemoryInfo )( void *, void * );
typedef int ( *PFN_nvmlDeviceGetPerformanceState )( void *, int * );  // P0..P15 (0 = max perf)

static struct NvmlApi {
	bool      tried = false;
	uintptr_t lib = 0;
	void     *dev = NULL;
	PFN_nvmlInit                        Init = NULL;
	PFN_nvmlDeviceGetHandleByIndex      GetHandle = NULL;
	PFN_nvmlDeviceGetClockInfo          GetClock = NULL;
	PFN_nvmlDeviceGetTemperature        GetTemp = NULL;
	PFN_nvmlDeviceGetPowerUsage         GetPower = NULL;
	PFN_nvmlDeviceGetEnforcedPowerLimit GetPowerLimit = NULL;
	PFN_nvmlDeviceGetMemoryInfo         GetMem = NULL;
	PFN_nvmlDeviceGetPerformanceState   GetPstate = NULL;
} nvml;

static bool NvmlEnsure() {
	if ( nvml.tried ) {
		return nvml.dev != NULL;
	}
	nvml.tried = true; // only attempt to load once per session

#ifdef _WIN32
	nvml.lib = Sys_DLL_Load( "nvml.dll" );
#else
	nvml.lib = Sys_DLL_Load( "libnvidia-ml.so.1" );
	if ( !nvml.lib ) {
		nvml.lib = Sys_DLL_Load( "libnvidia-ml.so" );
	}
#endif
	if ( !nvml.lib ) {
		return false; // not an NVIDIA setup, or the management lib isn't installed
	}

	nvml.Init          = (PFN_nvmlInit)                        Sys_DLL_GetProcAddress( nvml.lib, "nvmlInit_v2" );
	nvml.GetHandle     = (PFN_nvmlDeviceGetHandleByIndex)      Sys_DLL_GetProcAddress( nvml.lib, "nvmlDeviceGetHandleByIndex_v2" );
	nvml.GetClock      = (PFN_nvmlDeviceGetClockInfo)          Sys_DLL_GetProcAddress( nvml.lib, "nvmlDeviceGetClockInfo" );
	nvml.GetTemp       = (PFN_nvmlDeviceGetTemperature)        Sys_DLL_GetProcAddress( nvml.lib, "nvmlDeviceGetTemperature" );
	nvml.GetPower      = (PFN_nvmlDeviceGetPowerUsage)         Sys_DLL_GetProcAddress( nvml.lib, "nvmlDeviceGetPowerUsage" );
	nvml.GetPowerLimit = (PFN_nvmlDeviceGetEnforcedPowerLimit) Sys_DLL_GetProcAddress( nvml.lib, "nvmlDeviceGetEnforcedPowerLimit" );
	nvml.GetMem        = (PFN_nvmlDeviceGetMemoryInfo)         Sys_DLL_GetProcAddress( nvml.lib, "nvmlDeviceGetMemoryInfo" );
	nvml.GetPstate     = (PFN_nvmlDeviceGetPerformanceState)  Sys_DLL_GetProcAddress( nvml.lib, "nvmlDeviceGetPerformanceState" );

	if ( !nvml.Init || !nvml.GetHandle || nvml.Init() != 0 /*NVML_SUCCESS==0*/ ) {
		return false;
	}
	if ( nvml.GetHandle( 0, &nvml.dev ) != 0 || nvml.dev == NULL ) {
		nvml.dev = NULL;
		return false;
	}
	return true;
}

// Sample NVML into the ring, throttled to ~10 Hz. Called once per frame from BeginFrame while the
// device is alive (never after a loss — by then the ring already holds the pre-crash history).
static void VkSampleTelemetry() {
	if ( !NvmlEnsure() ) {
		return;
	}
	unsigned int now = Sys_Milliseconds();
	if ( vkTelemetryCount > 0 && ( now - vkTelemetryLastMs ) < 100 ) {
		return;
	}
	vkTelemetryLastMs = now;

	VkTelemetrySample s;
	s.timeMs = now;
	unsigned v = 0;
	if ( nvml.GetClock  && nvml.GetClock( nvml.dev, 1 /*SM*/, &v ) == 0 )  { s.smClockMHz = v; }
	if ( nvml.GetClock  && nvml.GetClock( nvml.dev, 2 /*MEM*/, &v ) == 0 ) { s.memClockMHz = v; }
	if ( nvml.GetTemp   && nvml.GetTemp( nvml.dev, 0 /*GPU*/, &v ) == 0 )  { s.tempC = v; }
	if ( nvml.GetPower  && nvml.GetPower( nvml.dev, &v ) == 0 )            { s.powerW = ( v + 500 ) / 1000; }
	int ps = 32;
	if ( nvml.GetPstate && nvml.GetPstate( nvml.dev, &ps ) == 0 )          { s.pstate = (unsigned)ps; }

	vkTelemetryRing[vkTelemetryHead] = s;
	vkTelemetryHead = ( vkTelemetryHead + 1 ) % VK_TELEMETRY_RING;
	if ( vkTelemetryCount < VK_TELEMETRY_RING ) {
		vkTelemetryCount++;
	}

	// slow-changing extras for the HUD's power-limit / VRAM lines (~1 Hz)
	if ( vkTelemetryExtraMs == 0 || ( now - vkTelemetryExtraMs ) >= 1000 ) {
		vkTelemetryExtraMs = now;
		if ( nvml.GetPowerLimit && nvml.GetPowerLimit( nvml.dev, &v ) == 0 ) { vkTelemetryPowerLimitW = ( v + 500 ) / 1000; }
		if ( nvml.GetMem ) {
			// nvmlMemory_t (v1) = { unsigned long long total, free, used }; over-size the buffer defensively.
			unsigned long long mem[8] = { 0 };
			if ( nvml.GetMem( nvml.dev, mem ) == 0 ) {
				vkTelemetryMemTotalMB = mem[0] / ( 1024ull * 1024ull );
				vkTelemetryMemUsedMB  = mem[2] / ( 1024ull * 1024ull );
			}
		}
	}
}

// Newest ring sample for the HUD. Returns false if NVML is unavailable or nothing sampled yet.
static bool VkLatestTelemetry( VkTelemetrySample &out ) {
	if ( !NvmlEnsure() || vkTelemetryCount == 0 ) {
		return false;
	}
	out = vkTelemetryRing[ ( vkTelemetryHead - 1 + VK_TELEMETRY_RING ) % VK_TELEMETRY_RING ];
	return true;
}

void VulkanBackend::DrawDebugHud() {
#ifndef IMGUI_DISABLE
	// VRAM from VMA's per-heap budget; sum device-local heaps for the "app VRAM" figure.
	uint64_t vramUsed = 0, vramBudget = 0, hostUsed = 0;
	if ( vma != NULL && physical != VK_NULL_HANDLE ) {
		VkPhysicalDeviceMemoryProperties mp;
		vkGetPhysicalDeviceMemoryProperties( physical, &mp );
		VmaBudget budgets[VK_MAX_MEMORY_HEAPS];
		vmaGetHeapBudgets( vma, budgets );
		for ( uint32_t i = 0; i < mp.memoryHeapCount; ++i ) {
			if ( mp.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT ) {
				vramUsed   += budgets[i].usage;
				vramBudget += budgets[i].budget;
			} else {
				hostUsed   += budgets[i].usage;
			}
		}
	}

	VkTelemetrySample gpu;
	const bool haveGpu = VkLatestTelemetry( gpu );

	ImGui::SetNextWindowPos( ImVec2( 12.0f, 12.0f ), ImGuiCond_Always );
	ImGui::SetNextWindowBgAlpha( 0.72f );
	ImGui::SetNextWindowSizeConstraints( ImVec2( 250.0f, 0.0f ), ImVec2( 560.0f, 10000.0f ) );
	const int flags = ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoDecoration
		| ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoFocusOnAppearing;
	if ( !ImGui::Begin( "VkDebugHud", NULL, flags ) ) {
		ImGui::End();
		return;
	}

	ImGui::TextUnformatted( "VULKAN DEEP-DIVE" );
	ImGui::SameLine();
	if ( vkDeviceDead ) {
		ImGui::TextColored( ImVec4( 1.0f, 0.30f, 0.30f, 1.0f ), "DEVICE LOST" );
	} else {
		ImGui::TextColored( ImVec4( 0.40f, 0.90f, 0.45f, 1.0f ), "device OK" );
	}
	ImGui::Separator();

	// --- GPU canary (NVML): clock coloured as it climbs toward the boost danger zone ---
	if ( haveGpu ) {
		ImVec4 clkCol( 0.55f, 0.95f, 0.55f, 1.0f );
		if ( gpu.smClockMHz >= 1900 )      clkCol = ImVec4( 1.0f, 0.45f, 0.30f, 1.0f );
		else if ( gpu.smClockMHz >= 1700 ) clkCol = ImVec4( 1.0f, 0.85f, 0.35f, 1.0f );
		// P-state: a frame cap makes this oscillate P8<->P0, and the big up-ramps are the di/dt
		// transients suspected of killing a marginal card. Colour it like the clock.
		if ( gpu.pstate <= 15 ) {
			ImGui::TextColored( clkCol, "P-state  : P%u", gpu.pstate );
		}
		ImGui::TextColored( clkCol, "SM clock : %u MHz", gpu.smClockMHz );
		ImGui::Text( "Mem clock: %u MHz", gpu.memClockMHz );
		ImVec4 tCol = ( gpu.tempC >= 83 ) ? ImVec4( 1.0f, 0.5f, 0.3f, 1.0f ) : ImVec4( 0.80f, 0.80f, 0.82f, 1.0f );
		ImGui::TextColored( tCol, "Temp     : %u C", gpu.tempC );
		if ( vkTelemetryPowerLimitW > 0 ) {
			ImGui::Text( "Power    : %u / %u W", gpu.powerW, vkTelemetryPowerLimitW );
		} else {
			ImGui::Text( "Power    : %u W", gpu.powerW );
		}
	} else {
		ImGui::TextDisabled( "GPU clock/temp/power: NVML N/A" );
	}
	ImGui::Separator();

	// --- VRAM (VMA app view + NVML whole-GPU view) ---
	if ( vramBudget > 0 ) {
		const double usedMB = (double)vramUsed   / ( 1024.0 * 1024.0 );
		const double budMB  = (double)vramBudget / ( 1024.0 * 1024.0 );
		ImGui::Text( "VRAM app : %.0f / %.0f MB", usedMB, budMB );
		ImGui::ProgressBar( (float)( (double)vramUsed / (double)vramBudget ), ImVec2( 210.0f, 0.0f ) );
	} else {
		ImGui::TextDisabled( "VRAM app : VMA budget N/A" );
	}
	if ( haveGpu && vkTelemetryMemTotalMB > 0 ) {
		ImGui::Text( "VRAM GPU : %llu / %llu MB", (unsigned long long)vkTelemetryMemUsedMB, (unsigned long long)vkTelemetryMemTotalMB );
	}
	if ( hostUsed > 0 ) {
		ImGui::Text( "Host mem : %.0f MB", (double)hostUsed / ( 1024.0 * 1024.0 ) );
	}
	ImGui::Separator();

	// --- Validation errors + recent messages ---
	const int errors = vkValidationErrors;
	ImVec4 eCol = ( errors > 0 ) ? ImVec4( 1.0f, 0.5f, 0.3f, 1.0f ) : ImVec4( 0.40f, 0.90f, 0.45f, 1.0f );
	ImGui::TextColored( eCol, "Validation errors: %d", errors );
	{
		std::lock_guard<std::mutex> lock( vkDebugMsgMutex );
		const size_t n = vkDebugMsgHistory.size();
		if ( n == 0 ) {
			ImGui::TextDisabled( "no validation/debug messages" );
		} else {
			const size_t showN = ( n < 4 ) ? n : 4;
			for ( size_t i = n - showN; i < n; ++i ) {
				char buf[120];
				idStr::Copynz( buf, vkDebugMsgHistory[i].c_str(), sizeof( buf ) );
				ImGui::TextColored( ImVec4( 0.82f, 0.78f, 0.60f, 1.0f ), "- %s", buf );
			}
		}
	}

	ImGui::End();
#endif
}

void VK_ImGuiDrawDebugHud() {
#ifndef IMGUI_DISABLE
	if ( vkBackend.ImGuiUp() ) {
		vkBackend.DrawDebugHud();
	}
#endif
}

void VK_ImGuiNewFrame() {
#ifndef IMGUI_DISABLE
	if ( vkBackend.ImGuiUp() ) {
		ImGui_ImplVulkan_NewFrame();
	}
#endif
}
void VK_ImGuiSetDrawData( void *imDrawData ) {
	vkBackend.ImGuiSetDrawData( imDrawData );
}

} // namespace rhi

#endif // DHEWM3_VULKAN
