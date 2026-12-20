/*
===========================================================================
Doom 3 GPL Source Code (see ArbProgram.h for license header)
===========================================================================
*/

#ifndef __RHI_H__
#define __RHI_H__

// DUDE render hardware interface (docs/vulkan-port.md Phase 3).
//
// Minimal abstraction shaped by what idTech4 actually needs, implemented by
// the GL 3.3 core backend (rhi/GL3Backend.cpp) and later the Vulkan backend.
// Design guardrails (for the vulkan-rt profile, see plan): passes are
// begin/end-scoped (not VkRenderPass-shaped), geometry stays identifiable,
// descriptor-ish layout decisions live in the backends, sync is high-level.
//
// C++11, engine-independent header (no GL/VK includes here).

namespace rhi {

// opaque handles; 0 = invalid
typedef unsigned int BufferHandle;
typedef unsigned int ImageHandle;
typedef unsigned int SamplerHandle;
typedef unsigned int ShaderHandle;		// linked vert+frag program pair
typedef unsigned int RenderTargetHandle;	// offscreen FBO; 0 = the backbuffer
typedef unsigned int BlasHandle;		// bottom-level acceleration structure (R2 ray query); 0 = invalid

enum BufferUsage {
	BU_VERTEX,		// must stay 0 (the VK backend's switch default)
	BU_INDEX,
	BU_UNIFORM,		// per-draw ring slices (RenderParams / ArbParams)
	BU_STORAGE,		// GPU compute storage buffer (SSBO). VK only; GL 3.3 has no compute.
					// Phase 1: host-visible (BAR), read back via ReadBuffer; a device-local
					// staged variant is a Phase-2 follow-up (docs/gpu-offload-plan.md).
					// Also carries INDIRECT usage so a compute pass can write a
					// VkDrawIndexedIndirectCommand[] here for DrawIndexedIndirect (Phase 3 seed).
	BU_SKIN,		// dual-usage STORAGE|VERTEX buffer: written by the skinning compute
					// kernel, then bound as a vertex buffer by the draw passes (Phase 2
					// GPU MD5 skinning). VK only; the single hard prereq tessellation
					// composition needs (the tesc/tese read it as ordinary vertex input).
					// Host-visible+mapped for now (lets CreateBuffer pre-fill the static
					// st/color fields the kernel leaves alone); device-local is a follow-up.
	BU_STORAGE_DEVICE,	// GPU-ONLY storage buffer (docs/rtx-irradiance-cache.md C0): device-local, never
					// host-mapped, addressable (GetBufferDeviceAddress) and bindable as a compute
					// storage binding. For buffers the GPU both writes and reads every frame (the RT
					// irradiance cache: fragment-shader atomics into 32 MB) - BU_STORAGE's host-visible
					// memory would put that traffic across the bus. Contents are UNDEFINED at creation
					// (`data` is ignored; the owner clears it with a compute dispatch); UpdateBuffer /
					// ReadBuffer are no-ops on it. VK only; the GL3 backend treats it as a plain buffer.
	BU_STORAGE_UPLOAD	// DUDE (2026-10-27): a storage buffer the CPU only WRITES (initial data / UpdateBuffer) and never reads
					// back - the scene-light rows, the emissive table, the DI light map, read by the ray passes every
					// frame. Prefers DEVICE-LOCAL host-visible memory (resizable BAR) so the GPU reads it from VRAM, and
					// falls back to host memory where there is none. Mapped and addressable like BU_STORAGE; ReadBuffer
					// on it would be slow (write-combined), so it is not for read-back buffers.
};

enum ImageFormat {
	IF_RGBA8,
	IF_DEPTH24_STENCIL8,	// backend may substitute D32S8
	IF_RGBA16F,				// Tier-3 HDR target (post stack)
	IF_DEPTH24,				// depth-only; shadow-map target, sampler2DShadow-ready
	IF_R16F,				// single-channel half-float; SSAO linear-depth mip (Phase 2)
	IF_RG16F,				// two-channel half-float; motion-vector / velocity MRT (R1/A0)
	IF_RGBA32F,				// four-channel float; the ReSTIR DI gather's SH1 + chosen-row side channel (att3) and its copy: the row id is an
							// integer the gather stores in .w - exact to 2048 in fp16, which capped the light buffer; fp32 takes 4096 rows + the reason fraction
	IF_RG32F				// two-channel float; ReSTIR DI gather side data ( view z, gradient luminance ): the gradient re-shades last
							// frame's sample at the EXACT stored point, and a half-float view z moves it by up to d/2048 along the
							// view ray - under the FSR2 jitter that error changes every frame and flips the one-ray visibility at
							// every hard shadow edge (view 5 flicker, 2026-10-12)
};

enum VertexLayout {
	VL_DRAWVERT,	// idDrawVert: pos3/st2/normal3/tangent3/bitangent3/color4ub, locations 0-5
	VL_SHADOW,		// shadowCache_t: pos4 only, location 0
	VL_IMMEDIATE,	// imVert_t: pos3/st2/color4ub (24 B), locations 0/1/5 — debug drawing
	VL_NONE,		// no vertex input: the shader fetches vertices itself (BDA manual fetch,
					// Phase 3.2b batched zfill). No bound vertex buffer required.
	VL_COUNT
};

// Stencil configurations the world renderer actually uses (Phase 4 M4).
// GL keeps stencil as free-floating state (RhiWorld drives qglStencilFunc/
// OpSeparate directly and the GL3 backend ignores this field); Vulkan bakes
// it into the pipeline, so the same choices travel as a compact enum in
// PipelineDesc. Ops are wrap variants; masks are 255. "front" below means
// GL front-facing — the VK backend's CCW front-face setup preserves GL's
// facing exactly (verified with the M2 winding work).
enum StencilState {
	SS_DISABLED = 0,		// stencil test off (all 2D / non-world paths)
	SS_ALWAYS,				// test enabled, ALWAYS pass, KEEP — depth fill / unshadowed
	SS_SHADOW_TEST,			// GEQUAL ref 128 — interactions test against the volumes
	SS_VOLUME_PRELOAD,		// caps preload: front INCR on zfail+zpass, back DECR
	SS_VOLUME_ZPASS,		// depth-pass volumes: front DECR on zpass, back INCR
	SS_VOLUME_ZFAIL,		// Carmack's reverse: front INCR on zfail, back DECR
	SS_VOLUME_PRELOAD_MIRROR,	// mirror views swap the faces
	SS_VOLUME_ZPASS_MIRROR,
	SS_VOLUME_ZFAIL_MIRROR,
	SS_COUNT
};

// GLS_* state bits from Material.h travel through unchanged; a pipeline is
// (stateBits, shader, vertexLayout) and backends cache whatever object that
// maps to (GL: program+state apply, VK: VkPipeline keyed the same way).
struct PipelineDesc {
	int				stateBits = 0;		// GLS_* blend/depth/stencil/mask bits
	ShaderHandle	shader = 0;
	VertexLayout	vertexLayout = VL_DRAWVERT;
	int				cullType = 0;		// CT_* from Material.h
	int				stencilState = SS_DISABLED;	// StencilState (GL3 backend ignores it)
	// primitive topology as a GL primMode (GL_LINES/POINTS/TRIANGLES/…); -1 =
	// triangle list (the default every non-immediate draw uses). Only the
	// Vulkan backend reads it (bakes topology into the pipeline); GL3 passes
	// primMode straight to glDrawArrays and ignores this.
	int				topology = -1;
	// DUDE tessellation (docs/tessellation.md): route this draw through the
	// bound shader's tessellation-control/eval stages (patch-list topology, PN
	// smoothing of enemy/prop meshes). Requires the shader to have a tess variant
	// loaded and the device to support tessellation. Ignored by the GL3 backend
	// (its GL 3.3 core context has no tessellation stages).
	bool			tessellate = false;
};

struct DrawArgs {
	BufferHandle	vertexBuffer;
	int				vertexOffset;	// bytes into the buffer
	BufferHandle	indexBuffer;
	int				firstIndex;
	int				indexCount;
	BufferHandle	uniformBuffer;	// UBO ring slice
	int				uniformOffset;	// aligned to backend's requirement
	int				uniformSize;
	ImageHandle		textures[8];	// by unit, 0 = unbound
	SamplerHandle	samplers[8];
	ImageHandle		shadowCube;		// point-light cube depth map; bound to unit 8
									// as a GL_TEXTURE_CUBE_MAP (0 = unbound)
	ImageHandle		ssao;			// SSAO/GTAO buffer; bound to unit 9 (0 = unbound)
	ImageHandle		occlusion;		// baked occlusion map; bound to unit 10 (0 = unbound)
	ImageHandle		parallax;		// parallax height map; bound to unit 11 (0 = unbound)
	ImageHandle		shadowCubeDyn;	// static/dynamic split (lever B): movers-only cube depth; bound to unit 12 (0 = unbound)
	ImageHandle		shadowMask;		// r_rtShadowBlur: this light's blurred screen-space RT shadow mask; bound to unit 13 (0 = unbound, VK only)
	ImageHandle		decalMask;		// r_decalMetalMask: screen-space metal retention under decals; bound to unit 14 (VK; GL3 raw-binds it. 0 = unbound -> white = untouched)
	ImageHandle		tessHeight;		// DUDE: SIGNED height map the tessellation-eval stage displaces with; bound to unit 15
									// (VK only -- GL3 has no tess stages). 0 = unbound -> MID-GREY, not white:
									// the shader computes (h - 0.5), so a white dummy would shove every tessellated
									// surface out by full strength. See docs/tessellation.md.
	ImageHandle		contactDepth;	// DUDE contact shadows (docs/contact-shadows.md): the captured scene depth
									// (_currentDepth) the interaction pass marches; bound to unit 16 (VK; GL3
									// raw-binds it loop-global). 0 = unbound -> white = raw depth 1 = no occluder = lit.
};

struct ClearArgs {
	bool	color, depth, stencil;
	float	rgba[4];
	unsigned char stencilValue;
};

// A GPU compute dispatch (docs/gpu-offload-plan.md Phase 1). The foundational
// primitive later phases build GPU skinning / culling on. Vulkan only — the GL3
// backend (GL 3.3 core, no compute) no-ops it. storage[] binds BU_STORAGE buffers
// to std430 bindings 0..7; a small pushConstants blob carries params (element
// counts etc.); groups* are the work-group counts. Recorded outside any render pass.
struct ComputeArgs {
	ShaderHandle	shader;				// from CreateComputeShader (0 = skip, no-op)
	BufferHandle	storage[8];			// storage-buffer bindings 0..7 (0 = unbound)
	// byte offset / range of each binding inside its buffer (0 / 0 = the whole buffer). A slice of this
	// frame's storage ring (AllocStorage) sets both; the offset honours the device's storage alignment.
	int				storageOffset[8] = {};
	int				storageRange[8] = {};
	// DUDE: sampled images at bindings 8 and 9 (combined image sampler, each image's own sampler - its
	// filter and wrap), 0 = unbound. Vulkan; the md5 tessellation GPU bake reads the height map with it.
	ImageHandle		images[2] = {};
	const void *	pushConstants;		// params bound at push-constant offset 0 (NULL = none)
	int				pushConstantSize;	// bytes, <= 128
	unsigned int	groupsX, groupsY, groupsZ;
	// Batch hint: when true, Dispatch records the dispatch but omits its trailing
	// compute->consumer barrier. The caller is then responsible for one PostComputeBarrier()
	// after the whole batch — a fan of independent dispatches (each writing its own buffer)
	// needs no barrier between them, only one before their results are read (MD5 skin/deform
	// flush). Default false = self-barrier, the safe standalone behaviour.
	bool			deferBarrier = false;
	// Mid-scene dispatch (docs/rtx-irradiance-cache.md C0): record this dispatch BETWEEN the passes of
	// an open scene (after a target pass's EndPass, inside the world view) instead of the pre-scene
	// window. The backend ends the open scene render pass first (a dispatch is illegal inside one) and
	// the next Draw resumes it with the load variant (EnsureScenePass) - the same contract the NRD
	// denoise uses. Still refused inside an open TARGET pass. Default false = pre-scene only.
	bool			midScene = false;
	// This dispatch consumes storage-buffer writes made by FRAGMENT shaders earlier this frame (the
	// RT irradiance cache's accumulation atomics from the gather): emit a fragment->compute memory
	// barrier before it. The trailing compute->consumer barrier already covers the other direction.
	bool			afterFragmentWrites = false;
};

// The temporal upscaler dispatch (docs/fsr-temporal-pipeline.md R1/C2; shared with DLSS since
// docs/dlss.md D1): `upscaler` names which one resolves (temporalUpscaler_t, tr_local.h). Vulkan
// only; the GL3 backend returns false and the frame is unchanged. Described for FSR2 below. The backend reads sceneRT's
// color[0] (pre-tonemap RGBA16F scene) + depth attachment and velocityRT's 3rd
// attachment (RG16F per-object motion vectors, R1/A2), runs the FSR2 temporal
// resolve, and copies the result back over sceneRT color[0] — so everything after
// (eye adaptation, bloom, HUD composite, tonemap/grain at the resolve) consumes the
// temporally-stabilised scene with no reorder of the frame. jitter[XY] is the applied
// projection jitter in pixels, engine convention (+Y-up); the backend owns the sign
// flips into FSR2's top-left convention (see RunFsr2's derivation comment).
struct TemporalUpscaleArgs {
	int					upscaler;		// temporalUpscaler_t: TU_FSR2 / TU_DLSS
	RenderTargetHandle	sceneRT;		// RGBA16F color + depth-stencil frame target (rhiHdrRT), the RENDER size
	RenderTargetHandle	velocityRT;		// 3-MRT velocity gbuffer (attachment 2 = RG16F)
	// DUDE sub-native: the display-size RGBA16F target the upscaled output is written to (its
	// size is FSR2's display size). 0 = Native-AA copy-back over sceneRT (render == display).
	RenderTargetHandle	outputRT;
	float	jitterX, jitterY;			// viewDef->jitter, pixels, +Y-up
	float	frameTimeMs;				// wall-clock delta since the previous dispatch
	float	fovYRadians;				// vertical field of view
	float	zNear;						// near plane (Doom units)
	bool	reset;						// camera cut / teleport / first frame: drop FSR2 history
	float	sharpness;					// FSR2 only: RCAS [0,1]; < 0 disables the sharpening pass
	// R1/D auto-reactive: strength of the generated reactive mask (additive particles,
	// muzzle flashes, GUI screens get less history = no ghost trails). < 0 disables; also
	// inert unless Fsr2CaptureOpaque ran this frame (the mask needs the opaque-only copy).
	float	reactiveScale;
	// DLSS Ray Reconstruction (docs/dlss-ray-reconstruction.md RR2, TU_DLSS only): this frame's render-size guide MRT
	// (att0 diffuse albedo, att2 world normal + roughness in w, att3 specular albedo) and the view's matrices (float[16],
	// the engine's column-major layout, view-to-clip unjittered). 0 = Super Resolution, exactly as before.
	RenderTargetHandle	rrGuideRT;
	float	worldToView[16], viewToClip[16];
};

// H4 RTAO denoise (docs/rtx-rtao.md H4c). Vulkan + RT hardware only; other backends
// return false. The backend runs the NRD REBLUR_DIFFUSE_OCCLUSION instance over the
// caller-produced guide inputs and the noisy ray pass, writing the denoised occlusion
// into a backend-owned R16F storage image exposed via GetRtaoOutputImage(). Matrices are
// column-major GL-style float[16], Doom world units throughout (viewZ negative, RH).
struct RtaoDenoiseArgs {
	RenderTargetHandle	rayRT;			// IN_DIFF_HITDIST: the noisy normalized-hit-distance R16F
	RenderTargetHandle	viewzRT;		// IN_VIEWZ: signed linear view Z, R16F
	RenderTargetHandle	normalRT;		// IN_NORMAL_ROUGHNESS: NRD encoding-2 pack, RGBA16F
	ImageHandle			velImage;		// IN_MV: RG16F screen-space velocity (+Y-up engine values)
	int		w, h;
	float	viewToClip[16], viewToClipPrev[16];
	float	worldToView[16], worldToViewPrev[16];
	float	jitterX, jitterY;			// applied projection jitter, pixels
	float	jitterPrevX, jitterPrevY;
	float	mvScaleX, mvScaleY;			// engine velocity -> NRD mv (sign/convention flips)
	float	hitDistA, hitDistB;			// MUST match the ray shader's normalization
	float	denoisingRange;				// world units; sky lies beyond
	unsigned int frameIndex;
	bool	reset;						// history invalid: CLEAR_AND_RESTART
	int		viewzAtt, normalAtt;		// colour-attachment index of the guide inside viewzRT / normalRT (0 = a single-colour target)
	bool	giMode;						// H6b: denoise GI (REBLUR_DIFFUSE, RGBA16F radiance+hitdist in rayRT att0) into GetRtgiOutputImage, instead of RTAO occlusion
	int		maxAccumFrames;				// GI only (giMode): ReBLUR max accumulated history frames (r_rtgiHistory); shorter = less ghosting, more noise. 0 = NRD default (RTAO path)
	ImageHandle	confImage;				// GI only (giMode): IN_DIFF_CONFIDENCE, per-pixel history confidence 0..1 (r_rtgiConfidence). 0 = not provided (NRD antilag only)
	ImageHandle	disoccMixImage;			// ReLAX only: IN_DISOCCLUSION_THRESHOLD_MIX, 1 = force this pixel's history invalid (alternate threshold ~0). 0 = not provided
	int		checkerboard;				// GI only (giMode): 0 = off; 1 = ReBLUR checkerboard BLACK (even frame); 2 = WHITE (odd frame). rayRT holds the packed half-res radiance, guides are full-res
	// giMode ReBLUR spatial-cleanup overrides (0 = keep NRD default). ReSTIR DI sets these to fight the 1-spp
	// noise the denoiser leaves on fine detail (edge-stopped) + moving silhouettes (thin history); RTGI/RTAO
	// leave them 0. See docs/rtx-restir-di.md.
	float	prepassBlurRadius;			// diffusePrepassBlurRadius (px): pre-accumulation spatial reuse pre-blur - the main lever for probabilistic/1-spp input
	int		historyFixFrameNum;			// historyFixFrameNum: spatial-reconstruction frames after a (dis)occlusion (clamped < fast-history window)
	float	maxBlurRadius;				// maxBlurRadius (px): base spatial denoise radius
	float	edgeStopScale;				// scales lobeAngleFraction + planeDistanceSensitivity (>1 blurs across depth/normal edges more; grate-noise lever, costs detail)
	// ReSTIR DI SH mode (docs/rtx-restir-di.md): REBLUR_DIFFUSE_SH instead of REBLUR_DIFFUSE - rayRT att0 = IN_DIFF_SH0
	// (same layout as radiance+hitdist), att shAtt = IN_DIFF_SH1 (direction * luminance); outputs GetRtgiOutputImage (SH0)
	// + GetRtgiOutputSh1Image (SH1). The apply re-resolves the cosine against the FULL-res normal, so bump-mapped
	// shading detail survives the denoise + the reduced-res gather.
	bool	shMode;
	int		shAtt;
	// R0 (docs/rtx-restir-di.md Plan R0 / rtx-nrd.md N0): the lag knobs, GENERIC for every consumer (RTAO / RTGI / DI).
	// 0 = keep NRD's default for each; the caller's cvars default to today's effective values so nothing moves until tuned.
	int		fastFrames;					// maxFastAccumulatedFrameNum (clamped <= main history; NRD default 6)
	float	fastClampSigma;				// fastHistoryClampingSigmaScale [1;3] (NRD default 2.0; 1.5 dirty signals, 1.1 occlusion)
	int		stabilizedFrames;			// maxStabilizedFrameNum: 0 = NRD default (63, clamped to main), >0 = frames, <0 = stabilization pass OFF
	bool	antilagOff;					// push ReblurAntilagSettings inert (the A/B NRD recommends for an initial integration)
	bool	returnHistoryLength;		// giMode: output .w = accumulated frames instead of AO (nothing consumes the GI/DI .w AO); R3 reads it
	float	disocclusionThreshold;		// CommonSettings::disocclusionThreshold [0.01;0.02] (0 = NRD default 0.01); looser = fewer false resets on moving objects
	bool	validation;					// run NRD's validation pass into GetNrdValidationImage() (RGBA8 overlay: accumulated frames / resets / antilag)
	// R2 (docs/rtx-restir-di.md Plan R2): the denoiser family for giMode. 0 = ReBLUR (REBLUR_DIFFUSE / _SH, YCoCg + normalized
	// hitDist in, YCoCg out), 1 = ReLAX (RELAX_DIFFUSE / _SH, LINEAR radiance + RAW hitDist in; linear out, or YCoCg SH0 in SH
	// mode) - NRD: "RELAX ... has been designed for RTXDI". Needs the instance created with ReLAX (DI is ReLAX-only since R6).
	int		denoiser;
	float	relaxPrepass;				// RELAX diffusePrepassBlurRadius (px); Remix direct: 0 (ours is a spatial-reuse-free gather, so this is the only pre-blur)
	float	relaxPhiLuminance;			// RELAX diffusePhiLuminance (A-trous luminance edge stopping; NRD 2.0, RTXDI sample 1.0); 0 = default
	int		relaxAtrous;				// RELAX atrousIterationNum [2;8]; 0 = default (5)
	int		relaxVarianceHistory;		// RELAX spatialVarianceEstimationHistoryThreshold (NRD 3, RTXDI sample 1); <0 = default
	float	relaxConfRelax;				// RELAX confidenceDrivenRelaxationMultiplier (Remix 0.7; its luminance 1.4 / normal 0.6 edge relaxations ride along); 0 = off
	bool	relaxAntiFirefly;			// RELAX enableAntiFirefly (NRD default false; Remix/RTXDI true)
	// r_rtReStirDIGiSeparate (docs/rtx-restir-di.md "Separate GI denoise"): 0 = the denoiser this giMode / shMode / denoiser picks
	// (today's), 1 = the DI gather's SEPARATE bounce - its own RELAX_DIFFUSE_SH (own history) into GetRtgiBounceImage /
	// GetRtgiBounceSh1Image. Needs giMode + shMode + denoiser 1 and the instance built with it; declines (false) otherwise.
	int		channel;
};

class RHI {
public:
	virtual			~RHI() {}

	// ---- lifecycle ----
	// Init is called with a live context/device (and again after vid_restart,
	// where all previous handles are already dead with the old context).
	virtual bool	Init() = 0;
	virtual void	Shutdown() = 0;

	// ---- frame ----
	virtual void	BeginFrame( int windowWidth, int windowHeight ) = 0;
	virtual void	EndFrame() = 0;						// present handled by glimp/swapchain
	// Whether the command list about to run ends in a present (RC_SWAP_BUFFERS). The frontend
	// also issues swap-less lists (CaptureRenderToFile: objective cam shots, savegame previews);
	// GL only swaps in the RC_SWAP_BUFFERS case, so a backend that owns its presentation (Vulkan)
	// must not present those either. One-shot: consumed by the next BeginFrame, defaults to true.
	virtual void	SetFramePresent( bool present ) {}
	// DUDE: height of the image the scene pass draws into this frame - the frame target's, else
	// the scene image's - for screen-position math that has to place a viewport smaller than that
	// image on a top-down backend (Vulkan: a glass probe face renders at the tile size straight
	// into the window-sized scene image). 0 = bottom-up like GL, where a viewport at (0, 0) needs
	// no correction.
	virtual int		SceneImageHeight() { return 0; }

	// ---- passes (begin/end-scoped; backend decides render-pass objects) ----
	virtual void	BeginPass( const ClearArgs *clear ) = 0;	// NULL = load existing
	// begin a pass rendering INTO an offscreen target instead of the backbuffer.
	// Sets the viewport to the whole target; the matching EndPass restores the
	// backbuffer and the previous viewport. Nests one level under the main pass
	// (a plain FBO bind/unbind in GL terms), keeping the begin/end-scoped model.
	virtual void	BeginTargetPass( RenderTargetHandle rt, const ClearArgs *clear ) = 0;
	// Restrict the NEXT BeginTargetPass on a color target to a sub-rectangle (GL convention,
	// origin bottom-left, in target pixels): only that area is cleared and may be drawn to - the
	// caller MUST keep its scissor inside it - and the target's contents outside it become
	// UNDEFINED. For passes that touch a small part of a big target many times a frame (a
	// per-light screen-space mask): a full-target clear each time is pure bandwidth. One-shot;
	// backends without the notion ignore it (the pass then clears the whole target as usual).
	virtual void	SetNextTargetPassArea( int x, int y, int w, int h ) {}
	// one-shot: the next BeginTargetPass LOADS the target's existing color + depth instead of clearing (a second
	// draw phase into a target that already holds content, e.g. the ReSTIR DI prepass's deferred view weapon).
	// Backends without the variant fall back to the clear.
	virtual void	SetNextTargetPassLoad() {}
	// Make the NEXT BeginTargetPass keep the active weapon/model depth-range hack (SetDepthRange)
	// instead of forcing the full [0,1] range. Needed for a scene-depth-sealing normal prepass so
	// the depth-hacked view weapon lands at the same depth as the main view (else close world
	// geometry intersects it and SSAO/RTGI leak onto the weapon). One-shot; Vulkan-only concern
	// (GL3 depth range is global state and already applies in target passes), so GL3 ignores it.
	virtual void	SetNextTargetHonorsDepthRange() {}
	virtual void	EndPass() = 0;
	virtual void	SetViewport( int x, int y, int w, int h ) = 0;
	virtual void	SetScissor( int x, int y, int w, int h ) = 0;
	// depth-range window (the weapon/model depth hacks): GL maps it to
	// glDepthRange, Vulkan to the viewport's min/max depth. Reset to 0..1 by
	// BeginFrame.
	virtual void	SetDepthRange( float minDepth, float maxDepth ) {}
	// polygon offset (shadow volumes, polygonOffset materials): Vulkan dynamic
	// depth bias; the GL3 backend keeps its literal qglPolygonOffset path in
	// RhiWorld and ignores this (default no-op). Reset (disabled) by BeginFrame.
	virtual void	SetPolygonOffset( bool enable, float factor, float units ) {}
	// clear the stencil buffer to `value` within the current scissor rect,
	// mid-pass (the per-light stencil clear). GL path uses qglClear directly;
	// Vulkan implements this as vkCmdClearAttachments.
	virtual void	ClearStencilBuffer( int value ) {}

	// ---- resources (Chunk B+) ----
	virtual BufferHandle	CreateBuffer( BufferUsage usage, int size, const void *data ) = 0;
	virtual void			UpdateBuffer( BufferHandle b, int offset, int size, const void *data ) = 0;
	virtual void			DestroyBuffer( BufferHandle b ) = 0;
	// Synchronous read-back of a buffer's contents into dst (GPU compute output;
	// docs/gpu-offload-plan.md Phase 1). Stalls, so a dev/validation path — not a
	// per-frame call. Backends without a compute lane return false. VK: memcpy of the
	// host-visible BU_STORAGE mapping after a queue idle (device-local staging is a
	// Phase-2 extension).
	virtual bool			ReadBuffer( BufferHandle b, void *dst, int size ) { return false; }
	// GPU virtual address of a buffer (Vulkan buffer_device_address / BDA). Lets a shader
	// dereference the buffer through a raw pointer (GL_EXT_buffer_reference) instead of a bound
	// vertex buffer or descriptor — the Phase 3.2b path to per-draw geometry without a single
	// unified vertex buffer (docs/gpu-offload-plan.md §3.2b). 0 = unsupported (GL 3.3 has no
	// equivalent, device lacks the feature) or invalid handle.
	virtual unsigned long long	GetBufferDeviceAddress( BufferHandle b ) { return 0; }
	// Named GPU timing scopes (VK; r_vkGpuTime 2): bracket a stretch of GPU work, anywhere in the
	// frame, render pass open or not. Same-named scopes add up within a frame, so a per-light pass
	// reports its total plus how many times it ran. Not nestable. name must be a string literal.
	virtual void			GpuScopeBegin( const char *name ) {}
	virtual void			GpuScopeEnd() {}
	// DUDE benchmark (timeDemo; docs/benchmark.md): keep the GPU frame timer running while the
	// r_*GpuTime print cvars are off, and hand out the latest completed frame's GPU time.
	// serial increments once per new sample so a per-frame poller can tell repeats apart.
	// Backends without a timer (or none read back yet) return false.
	virtual void			SetGpuTimerRequested( bool on ) {}
	virtual bool			GetGpuFrameMs( double &ms, int &serial ) { return false; }
	virtual ImageHandle		CreateImage( ImageFormat fmt, int w, int h, const void *pixels ) = 0;
	virtual void			DestroyImage( ImageHandle i ) = 0;
	// The base level size of a live image (what textureSize( sampler, 0 ) returns for its bindless slot); false = unknown.
	virtual bool			GetImageSize( ImageHandle i, int &w, int &h ) { return false; }

	// Phase 4 M2 image ownership: engine texture upload. pixels is RGBA8;
	// textureFilter/textureRepeat carry the engine's textureFilter_t /
	// textureRepeat_t values so the backend derives the sampler; allowMips
	// builds a full CPU mip chain. Backends without an image path return 0
	// (the GL3 backend keeps binding through idImage; the default below keeps
	// it source-compatible).
	// DUDE: singleChannel (TD_MONO images) stores only the red channel, as R8 --
	// a quarter of the memory; pixels is still RGBA8 and the texture samples as (r,0,0,1).
	virtual ImageHandle		CreateTexture2D( int w, int h, const void *pixels,
	                                         int textureFilter, int textureRepeat,
	                                         bool allowMips, bool singleChannel = false ) { return 0; }

	// DUDE: parallel image load. Like CreateTexture2D, but the caller supplies the
	// full RGBA8 mip chain already built on a worker thread (levels[0] = base level
	// w×h, each following level half-size down to 1×1), so the CPU-heavy R_MipMap
	// work happens off the main thread. Only the GPU staging + submit runs here.
	// numLevels >= 1; if 1, the texture has no mips. Same default-0 contract.
	// singleChannel: as CreateTexture2D (the levels stay RGBA8).
	struct PrebuiltMip { const void *data; int w, h; };
	virtual ImageHandle		CreateTexture2DPrebuilt( int w, int h, const PrebuiltMip *levels,
	                                                 int numLevels, int textureFilter,
	                                                 int textureRepeat, bool singleChannel = false ) { return 0; }

	// DUDE: parallel image load. Between these two calls the texture creates above record
	// their copies into one command buffer instead of submitting and waiting per image;
	// EndTextureUploadBatch submits once, waits, and frees the staging buffers. Nothing may
	// sample a batched texture before the End. Default: no-op (the GL backend uploads
	// synchronously through qgl).
	virtual void			BeginTextureUploadBatch( void ) {}
	virtual void			EndTextureUploadBatch( void ) {}

	// DUDE: precompressed textures. A backend that samples block-compressed images natively
	// returns true (Vulkan: the textureCompressionBC feature, BC1-BC7); the engine then takes
	// the pak's .dds files at the compressing presets as the GL backend does, which saves the
	// VRAM and the decode. The formats are the ones the engine's DDS reader accepts; levels[0]
	// is the base level w x h, each following level half-size, bytes = the level's block data.
	// The blocks are sampled as they are (RXGB is BC3 with the normal's x in alpha, which the
	// shaders already decode).
	virtual bool			TextureCompressionAvailable( void ) const { return false; }
	enum CompressedFormat { CF_BC1_RGB, CF_BC1_RGBA, CF_BC2, CF_BC3, CF_BC7 };
	struct CompressedMip { const void *data; int w, h; int bytes; };
	virtual ImageHandle		CreateTexture2DCompressed( int w, int h, CompressedFormat format, const CompressedMip *levels,
	                                                   int numLevels, int textureFilter, int textureRepeat ) { return 0; }

	// Phase 4 M4: cube-map upload (normalization/ambient cube maps, env maps).
	// pics are six size×size RGBA8 faces in GL_TEXTURE_CUBE_MAP_POSITIVE_X..
	// order; sampler is always clamp-to-edge (the only mode that makes sense
	// on a cube). Same default-0 contract as CreateTexture2D.
	virtual ImageHandle		CreateTextureCube( int size, const void * const pics[6],
	                                           int textureFilter, bool allowMips ) { return 0; }

	virtual ShaderHandle	LoadShader( const char *name ) = 0;	// loads name.vert/.frag via VFS

	// Compile a transpiled vertex+fragment GLSL body pair (as emitted by
	// arb::ToGlsl — no #version/prelude line) into a linked program, cached by
	// name. GL3 compiles through the driver (GL3_FindProgramFromSource); Vulkan
	// through shaderc when built with DUDE_HAVE_SHADERC. Returns 0 when the
	// backend has no runtime compiler (Vulkan without shaderc), so the caller
	// degrades the stage. Used for custom (mod) ARB material stages the offline
	// builtin table doesn't cover.
	virtual ShaderHandle	CreateShaderFromGlsl( const char *name, const char *vertSrc, const char *fragSrc ) { return 0; }

	// Compile a standalone compute-shader GLSL source (its own #version, no graphics
	// prelude) into a compute pipeline, cached by name. Returns a ShaderHandle usable
	// as ComputeArgs::shader. Backends without a compute lane (GL 3.3) return 0.
	// docs/gpu-offload-plan.md Phase 1.
	virtual ShaderHandle	CreateComputeShader( const char *name, const char *glslSrc ) { return 0; }

	// Load a BUILD-TIME compiled compute shader: shaders/<name>.comp -> shaders/spv/<name>.comp.spv
	// through the same VFS -> dev source dir -> embedded lookup LoadShader uses for the graphics
	// stages (docs/rtx-irradiance-cache.md C0). Unlike CreateComputeShader this needs no runtime
	// shaderc and the GLSL is validated when the project builds (compile_spv.py handles .comp). The
	// returned handle is a ComputeArgs::shader. Cached by name; 0 = missing / failed / no compute lane.
	virtual ShaderHandle	LoadComputeShader( const char *name ) { return 0; }

	// ---- offscreen render targets (Phase 3.5 shadow maps; Phase 11 post stack) ----
	// Create an offscreen target and its backing texture. A depth format makes a
	// depth-only target (no color attachment) suitable for shadow maps, sampled
	// via GetRenderTargetImage() as a sampler2DShadow-ready depth texture. Returns
	// 0 on failure (e.g. incomplete FBO); callers must cope with an absent target.
	virtual RenderTargetHandle	CreateRenderTarget( ImageFormat fmt, int w, int h ) = 0;
	// Cube depth target for point-light (omni) shadow maps: six square depth faces
	// sampled as a samplerCubeShadow. Render each face with BeginCubeFacePass();
	// DestroyRenderTarget / GetRenderTargetImage work the same as the 2D target.
	virtual RenderTargetHandle	CreateRenderTargetCube( ImageFormat fmt, int size ) = 0;
	// Color target WITH a depth attachment, for a depth-tested offscreen geometry pass
	// (the SSAO normal G-buffer). Color is a sampleable RGBA8 texture (GetRenderTargetImage);
	// the depth attachment is written/tested but not sampled. colorCount 2 adds a second
	// RGBA8 attachment (MRT, GetRenderTargetImage2) — the SSR roughness/metalness buffer
	// riding the same geometry pass (docs/ssr.md). 0 on failure.
	virtual RenderTargetHandle	CreateRenderTargetColorDepth( ImageFormat fmt, int w, int h, int colorCount = 1 ) = 0;
	// Color target (IF_RGBA8 or IF_RGBA16F) with a combined DEPTH24_STENCIL8 attachment,
	// for the HDR scene buffer: an offscreen geometry pass that needs stencil (stencil
	// shadows) and a sampleable float color. GetRenderTargetImage returns the color. 0 on failure.
	virtual RenderTargetHandle	CreateRenderTargetColorDepthStencil( ImageFormat fmt, int w, int h ) = 0;
	// Color target with a render-generated mip chain (SSAO Phase 1 prefiltered depth,
	// docs/ssao-perf-optimization.md): a single mipLevels-deep color image whose level 0
	// is rendered by a fullscreen pass (BeginTargetPass renders into level 0) and whose
	// coarser levels are filled by a custom downsample shader — BeginTargetMipPass(level)
	// renders into a chosen level while GetRenderTargetMipImage(level-1) supplies the
	// source. The whole chain is sampleable through GetRenderTargetImage() with an
	// explicit textureLod (a mip-spanning sampler). Default returns 0 so a backend
	// without the capability degrades to the non-mipped path.
	virtual RenderTargetHandle	CreateRenderTargetMipped( ImageFormat fmt, int w, int h, int mipLevels ) { return 0; }
	// RTAO ray + NRD guide MRT (docs/rtx-rtao.md): three colour attachments, no depth - R16F normalised hit
	// distance @0, R16F signed view z @1, RGBA16F packed world normal @2 - so the ray pass writes the
	// denoiser's guides itself. Attachments 1/2 are read back with GetRenderTargetImage2/3. VK only.
	virtual RenderTargetHandle	CreateRenderTargetRtaoMrt( int w, int h ) { return 0; }
	// RT GI radiance MRT (docs/rtx-rtgi.md H6): like the RTAO MRT but attachment 0 is RGBA16F radiance
	// (vs R16F occlusion) so a bounce hit's colour fits; 1/2 are the same NRD guides (viewZ R16F, normal RGBA16F). VK only.
	virtual RenderTargetHandle	CreateRenderTargetRtgiMrt( int w, int h ) { return 0; }
	// ReSTIR DI SH gather MRT: att0 RGBA16F SH0 (YCoCg radiance + hitdist), att1 R16F viewZ, att2 RGBA16F packed normal,
	// att3 RGBA16F SH1 (direction * luminance)
	virtual RenderTargetHandle	CreateRenderTargetRtgiShMrt( int w, int h ) { return 0; }
	// ReSTIR DI gather MRT (R1, docs/rtx-restir-di.md Plan R1): the SH layout with att1 widened to RG16F ( viewZ, gradient
	// luminance ) and att3.w carrying the chosen light's row - the side data next frame's gradient pass re-shades. NRD reads
	// att1.x as IN_VIEWZ unchanged. Always 4 attachments (att3 = SH1 in SH mode, else just the row id).
	virtual RenderTargetHandle	CreateRenderTargetReStirDIMrt( int w, int h ) { return 0; }
	// RT shadow blur ray target (docs/rtx-shadow-blur.md, perf): attachment 0 = RGBA16F
	// (vis / hwX / dist / hwY, the blur's working data), attachment 1 = RG8 per-pixel SUMMARY
	// (R = visibility, G = penumbra half-width / HW_MAX, or 1.0 = untraced) so the tile
	// classification reads 2 bytes/texel instead of the 8-byte attachment 0. Attachment 1 is
	// read with GetRenderTargetImage2. VK only; 0 elsewhere → the caller uses the plain path.
	virtual RenderTargetHandle	CreateRenderTargetBlurRay( int w, int h ) { return 0; }
	// Begin a fullscreen pass rendering into a specific mip LEVEL of a mipped target
	// (level 1..mipLevels-1; level 0 uses BeginTargetPass). Paired with EndPass.
	virtual void				BeginTargetMipPass( RenderTargetHandle rt, int mipLevel, const ClearArgs *clear ) {}
	// A sampleable ImageHandle for one mip level, to feed as the downsample input. On
	// Vulkan this is a single-level view (sample it with texelFetch lod 0); on GL3 it is
	// the whole texture (sample level `mipLevel` with texelFetch). 0 if not mipped.
	virtual ImageHandle			GetRenderTargetMipImage( RenderTargetHandle rt, int mipLevel ) { return 0; }
	virtual void				DestroyRenderTarget( RenderTargetHandle rt ) = 0;
	// Route the whole frame into an offscreen target (the HDR scene buffer): BeginPass
	// clears into it and EndPass returns to it after nested target passes (shadow maps,
	// SSAO). rt == 0 restores the backbuffer. BeginFrame resets this to 0.
	virtual void				SetFrameTarget( RenderTargetHandle rt ) = 0;
	// The current frame target's color as a shader-sampleable image, IFF it is safe to sample right
	// now: a frame target is set and it rests in SHADER_READ between passes (the HDR scene buffer).
	// 0 when the scene is on the swapchain sceneColor path (TRANSFER_SRC, not sampleable) or no frame
	// target is set. RR12 (docs/rtx-reflections.md): the RT reflection pass reads the lit scene here to
	// shade an on-screen hit with its real radiance instead of a fake key light. Default 0 (backends
	// without a sampleable scene target — e.g. GL3, where RT reflections never run — opt out cleanly).
	virtual ImageHandle			GetFrameColorSampleImage() { return 0; }
	// begin a pass into one face (0..5 = +X,-X,+Y,-Y,+Z,-Z) of a cube target.
	// EndPass restores the backbuffer + viewport exactly like BeginTargetPass.
	virtual void				BeginCubeFacePass( RenderTargetHandle rt, int face, const ClearArgs *clear ) = 0;
	// SSAO normal-pass merge (docs/ssao-normal-merge.md): begin a prepass that renders
	// the normal G-buffer into a dedicated color image while sharing the *scene* depth
	// (FrameDepthImage), so the depth prepass geometry produces the normal in one pass
	// instead of a second opaque submission. Returns a RenderTargetHandle whose
	// GetRenderTargetImage is the normal (bind it like the standalone rhiNormalRT), or 0
	// where unsupported (GL3) so the caller runs the standalone pass. wantMrt adds a
	// second color attachment (SSR roughness/metalness, GetRenderTargetImage2) so the
	// merge also serves SSR; the pass then carries {normal, mat} + shared scene depth.
	// End with EndPass. Vulkan-only; the default is a no-op returning 0.
	virtual RenderTargetHandle	BeginNormalPrepass( int w, int h, const ClearArgs *clear, bool wantMrt = false, bool wantVel = false ) { return 0; }
	// the target's texture as a sampleable image handle — the same ImageHandle
	// abstraction future material textures will use (Phase 4 image ownership).
	virtual ImageHandle			GetRenderTargetImage( RenderTargetHandle rt ) = 0;
	// second color attachment of a colorCount-2 color+depth target (0 if absent)
	virtual ImageHandle			GetRenderTargetImage2( RenderTargetHandle rt ) = 0;
	// third color attachment (RG16F velocity MRT, R1/A2). Non-pure: only the VK
	// 3-MRT velocity gbuffer has one; every other target and the GL3 backend return 0.
	virtual ImageHandle			GetRenderTargetImage3( RenderTargetHandle rt ) { return 0; }
	// fourth color attachment = the RGBA8 receiver-albedo of the 4-MRT RTGI prepass (docs/rtx-rtgi.md H6c). VK only.
	virtual ImageHandle			GetRenderTargetImage4( RenderTargetHandle rt ) { return 0; }

	// per-draw uniform ring: writes `size` bytes and returns the aligned
	// offset (+ the ring's buffer in *buffer) for DrawArgs::uniformBuffer/
	// uniformOffset. Contents live at least until the frame is presented.
	virtual int				AllocUniforms( const void *data, int size, BufferHandle *buffer ) = 0;

	// frame-temporary geometry rings, same lifetime rules (core profiles have
	// no client-side arrays, so dynamic geometry streams through these).
	// Returned offsets are in bytes.
	virtual int				AllocVertices( const void *data, int size, BufferHandle *buffer ) = 0;
	virtual int				AllocIndices( const void *data, int size, BufferHandle *buffer ) = 0;
	// Frame-temporary compute input (DUDE): copies `data` into this frame's storage ring and returns its byte
	// offset, for ComputeArgs::storageOffset / storageRange. Valid for dispatches recorded this frame. *buffer = 0
	// where there is no such ring (GL3): the caller then creates a buffer of its own.
	virtual int				AllocStorage( const void *data, int size, BufferHandle *buffer ) { *buffer = 0; return 0; }

	// bumped whenever a ring orphans its storage (new frame or mid-frame
	// wrap); previously returned offsets are invalid for NEW draws once this
	// changes — callers caching stream results must revalidate against it
	virtual int				StreamGeneration() = 0;

	// ---- drawing (Chunk C+) ----
	virtual void	BindPipeline( const PipelineDesc &desc ) = 0;
	virtual void	Draw( const DrawArgs &args ) = 0;

	// GPU-driven indirect indexed draw (docs/gpu-offload-plan.md Phase 3, the seed
	// primitive). Binds the SAME pipeline / vertex+index / uniform / textures as
	// Draw(args) — args.indexCount/firstIndex are ignored — then issues the draw(s)
	// from a GPU-resident VkDrawIndexedIndirectCommand[] living in `argsBuffer` (a
	// BU_STORAGE buffer, which also carries INDIRECT usage) at byte `argsOffset`:
	// `drawCount` commands, `stride` bytes apart. When `countBuffer` is nonzero the
	// live draw count is read from it at `countOffset` (a GPU-written count, clamped
	// to drawCount) via vkCmdDrawIndexedIndirectCount — the form GPU culling will use
	// once a compute pass compacts the visible commands. Vulkan only; GL3 (GL 3.3, no
	// indirect draw) no-ops. All commands share the one bound vertex/index buffer, so
	// multi-draw (drawCount>1) needs a single GPU-resident geometry buffer (Phase 3).
	virtual void	DrawIndexedIndirect( const DrawArgs &args, BufferHandle argsBuffer, int argsOffset,
	                                     int drawCount, int stride,
	                                     BufferHandle countBuffer = 0, int countOffset = 0 ) {}

	// GPU virtual address of a buffer created with an address-capable usage (BDA). Declared
	// above as GetBufferDeviceAddress; the frontend uses it to build a ZfillBatch (below).

	// One draw for a whole bucket of solid-opaque depth-prepass surfaces (Phase 3.2b consume,
	// Increment 2). Each item carries its geometry as DEVICE ADDRESSES (vbAddr = base+vertexOffset,
	// ibAddr = base+firstIndex-bytes) plus the surface MVP; the backend uploads them to a per-object
	// SSBO, builds one VkDrawIndirectCommand per item (firstInstance = item index), and issues a
	// single non-indexed vkCmdDrawIndirect whose shader fetches indices+vertices through the
	// pointers (no bound vb/ib). Pixel-identical to per-surface zfill for the same surfaces. Vulkan
	// only; GL3 no-ops (the frontend never populates a batch there — GetBufferDeviceAddress is 0).
	struct ZfillBatchItem {
		unsigned long long	vbAddr;			// device address of idDrawVert[0] (+vertexOffset)
		unsigned long long	ibAddr;			// device address of the surface's first index
		int					indexCount;		// indices to draw (== vertexCount of the non-indexed draw)
		float				mvp[16];		// RB_RHI_SpaceMvp for the surface's space
	};
	// Surfaces sharing one scissor form a group; each becomes a separate indirect draw (one bound
	// scissor per draw) over a sub-range of the one uploaded item array. Items must be ordered so a
	// group's items are contiguous ([firstItem, firstItem+itemCount)). Scissor is a GL-convention
	// rect (same x/y/w/h as SetScissor); a zero-size or negative rect means "no scissor" (full view).
	struct ZfillBatchGroup {
		int	firstItem, itemCount;
		int	scissorX, scissorY, scissorW, scissorH;
	};
	// Upload all `count` items to one per-frame SSBO ONCE, then issue `groupCount` indirect draws
	// (one per scissor group) over the shared buffer. One upload avoids the multi-draw hazard of
	// re-writing a shared buffer between draws that only execute at submit.
	virtual void	DrawZfillBatch( const ZfillBatchItem *items, int count,
	                                const ZfillBatchGroup *groups, int groupCount ) {}
	// True when the frontend should collect a ZfillBatch this view (Vulkan, r_vkBdaZfill 2,
	// BDA supported, the batch shader loaded). GL3 / other modes return false → per-surface draw.
	virtual bool	ZfillBatchEnabled() { return false; }

	// ---- compute (docs/gpu-offload-plan.md Phase 1) ----
	// Record a GPU compute dispatch (see ComputeArgs). Vulkan records it on the frame
	// command buffer outside any render pass; the GL3 backend (no compute) no-ops.
	// The foundational primitive for CPU->GPU offload (skinning / culling).
	virtual void	Dispatch( const ComputeArgs &args ) {}
	// Emit the single compute->consumer barrier for a batch of Dispatch(deferBarrier=true)
	// calls: makes all preceding compute writes visible to vertex-attribute / index /
	// shader reads this frame. Call once after the batch (the skin + deform flushes). GL3 no-ops.
	virtual void	PostComputeBarrier() {}
	// Order FRAGMENT-shader storage-buffer accesses across target passes: earlier passes' writes become visible to later
	// passes' reads, and earlier reads finish before later writes (a target pass's implicit dependencies cover its
	// attachments only). Call between passes. VK only (device-address buffers); the default is a no-op.
	virtual void	FragmentStorageBarrier() {}
	// Like Dispatch but on a dedicated command buffer, submitted and WAITED ON (synchronous),
	// so the result is ready for a ReadBuffer immediately. For dev/validation and load-time
	// GPU work; stalls the GPU, so never per-frame. GL3 no-ops.
	virtual void	DispatchSync( const ComputeArgs &args ) {}
	// The temporal resolve over the scene target by the upscaler args.upscaler names (R1/C2 FSR2,
	// docs/dlss.md DLSS; Vulkan only; see TemporalUpscaleArgs). Records on the frame command
	// buffer after closing any open render pass; returns true when it ran and the output (outputRT,
	// or sceneRT at Native-AA) holds the resolved image. GL3 returns false (frame unchanged).
	virtual bool	RunTemporalUpscale( const TemporalUpscaleArgs &args ) { return false; }
	// DLSS Super Resolution can run on this device (NGX up + the player's model library found); cached per device
	virtual bool	DlssAvailable() { return false; }
	// DLSS Ray Reconstruction can run (the driver's built-in library; RR2 also needs DlssAvailable); cached per device
	virtual bool	RayReconstructionAvailable() { return false; }
	// DLSS Super Resolution is missing only for want of NVIDIA's model library: the driver's NGX runtime is up on this
	// device, so placing NVIDIA's model library (nvngx_dlss.dll / libnvidia-ngx-dlss.so.<version>) next to the executable would enable it (docs/dlss.md,
	// "Downloading the library"). False on GL3, without an NVIDIA driver, or when DLSS already runs
	virtual bool	DlssLibraryMissing() { return false; }
	// restart NGX so it looks for the model library again (after DUDE installed it). Between frames only: false
	// (nothing changed) while a frame is recording; the caller retries next frame. GL3: true, nothing to do
	virtual bool	DlssRescan() { return true; }
	// the render size DLSS uses for a display size + r_dlssMode value (0 = DLAA = the display size; 5 = Custom = r_renderScale)
	virtual bool	DlssRenderSize( int displayW, int displayH, int mode, int &w, int &h ) { return false; }
	// texture LOD bias for the material textures of the draws that follow (r_upscaleMipBias,
	// docs/upscale-mip-bias.md); set per view, 0 = none. GL3 ignores it (no temporal upscaler there)
	virtual void	SetTextureMipBias( float bias ) {}
	// low-latency frame pacing (r_lowLatency, docs/low-latency.md; Vulkan + NVIDIA Reflex): FrameStart runs at the
	// very top of the engine frame, before input is read (it may sleep there); RenderStart when the render frontend
	// begins. No-ops unless the backend runs a low-latency swapchain.
	virtual bool	LowLatencyAvailable() { return false; }	// the device can run r_lowLatency (settings menu)
	virtual const char *	LowLatencyName() { return NULL; }	// "NVIDIA Reflex" / "AMD Anti-Lag" / NULL
	virtual void	LowLatencyFrameStart() {}
	virtual void	LowLatencyRenderStart() {}

	// H4 RTAO (docs/rtx-rtao.md): denoise the noisy AO rays via NRD (see RtaoDenoiseArgs);
	// the result is sampled through GetRtaoOutputImage (0 until the first successful run)
	virtual bool		RtaoDenoise( const RtaoDenoiseArgs &args ) { return false; }
	virtual ImageHandle	GetRtaoOutputImage() { return 0; }
	// H6b RT GI (docs/rtx-rtgi.md): the RtaoDenoise giMode path writes the denoised GI radiance
	// (RGBA16F: radiance .rgb, occlusion .w) here; 0 until the first successful GI denoise
	virtual ImageHandle	GetRtgiOutputImage() { return 0; }
	virtual ImageHandle	GetRtgiOutputSh1Image() { return 0; }	// SH mode: the denoised OUT_DIFF_SH1 (direction * luminance)
	// r_rtReStirDIGiSeparate: the DI gather's bounce denoised on its own (RtaoDenoiseArgs::channel 1) - SH0 (YCoCg) / SH1; 0 until one ran
	virtual ImageHandle	GetRtgiBounceImage() { return 0; }
	virtual ImageHandle	GetRtgiBounceSh1Image() { return 0; }
	virtual ImageHandle	GetNrdValidationImage() { return 0; }	// R0: NRD OUT_VALIDATION of the last denoise that asked for it (RtaoDenoiseArgs::validation)
	// R1/D: snapshot the scene color as the OPAQUE-ONLY input for FSR2's auto-reactive
	// mask. Called at the opaque/translucent split of the primary view (after the SSR
	// composite, before particles/blends draw); a straight same-orientation copy, unlike
	// the y-flipped _currentRender capture. Valid for this frame's FSR2 dispatch only. GL3 no-op.
	virtual void	Fsr2CaptureOpaque( RenderTargetHandle sceneRT ) {}

	// ---- ray-query acceleration structures (R2, docs/rtx-shadow-roadmap.md) ----
	// Vulkan-only, and only on RT-capable hardware (KHR_acceleration_structure +
	// KHR_ray_query); GL3 and non-RT devices no-op. Gate all feature work on this.
	virtual bool	SupportsRayQuery() { return false; }
	// Build one BLAS over an indexed triangle soup, SYNCHRONOUSLY (load-time / validation;
	// the per-frame refit lane comes with animated geometry). positions is a float3 array
	// read with posStride bytes between vertices (pass sizeof(idDrawVert) to feed idDrawVert
	// arrays in place); indexes is 3 ints per triangle. The input buffers are staged
	// internally and freed after the build - the caller keeps ownership of its arrays.
	virtual BlasHandle	CreateBlas( const float *positions, int numVerts, int posStride,
	                                const int *indexes, int numIndexes ) { return 0; }
	virtual void	DestroyBlas( BlasHandle blas ) {}
	// One triangle geometry of a device-buffer-fed BLAS (R3.5 animated casters): a surface's
	// GPU-resident skinned vertices + its static index buffer, both referenced by device address
	// (GetBufferDeviceAddress). The first 3 floats at vertexAddress are xyz; vertexStride is the
	// full vertex size (pass sizeof(idDrawVert)=60 to feed gpuSkinVB in place). indexCount is 3x
	// triangles; the 32-bit indices are local to this surface's own vertices (0..vertexCount-1).
	struct BlasGeometry {
		unsigned long long	vertexAddress = 0;	// device address of vertex xyz (VkDeviceAddress)
		unsigned int		vertexStride = 0;	// bytes between consecutive vertices
		unsigned int		vertexCount = 0;	// vertices (drives maxVertex)
		unsigned long long	indexAddress = 0;	// device address of the 32-bit index buffer
		unsigned int		indexCount = 0;		// 3 * triangles
		unsigned int		baseColor = 0;		// RR3: material average colour, packed RGBA8 (0 = leave, shader defaults)
		unsigned int		texIndex = 0;		// RR4: diffuse image handle (bindless slot+1); 0 = none
		unsigned int		emitIndex = 0;		// RR16g: self-illum (additive glow) stage image handle (bindless slot+1); 0 = none.
											// Carried into the geo row's flags bits 16-31 so the reflection samples the glow PER-PIXEL
											// (only the lit texels bright) instead of a flat per-surface average that white-washes emissive parts.
		// perforated casters (grates/fences): 0 = opaque geometry (the default - traversal never
		// surfaces it as a candidate); 1..255 = alpha-tested: the geometry is built NON-opaque and
		// this is the material's alpha reference * 255. A ray that doesn't force gl_RayFlagsOpaque
		// gets each triangle as a candidate and confirms it by sampling texIndex's alpha at the
		// hit st (texIndex must then be the COVERAGE image). A BLAS holding only noShadows grates is
		// instanced with RT_MASK_PERFORATED so the opaque-forcing consumers never see it; a perforated
		// surface that casts on its own (a see-through floor) stays a non-opaque geometry inside its
		// solid 0xFF instance, which those consumers see solid - a forced-opaque ray never gets candidates.
		unsigned int		alphaTest = 0;
	};
	// Ray visibility mask bits. Ordinary instances use 0xFF (every ray). Perforated-caster
	// instances use RT_MASK_PERFORATED alone, and every consumer that can't alpha-test traces
	// with cull mask RT_MASK_SOLID_RAYS (0xFD in the shaders) - so grates stay invisible to the
	// hard shadow ray / RTAO / reflections exactly as before they entered the scene.
	static const unsigned int RT_MASK_PERFORATED = 0x02;
	static const unsigned int RT_MASK_SOLID_RAYS = 0xFD;
	// View-hidden casters (issue #27): an entity whose SURFACE is suppressed in the view but whose
	// SHADOW is not - the first-person player body under g_showPlayerShadow 1. It enters the ray
	// scene with this bit alone, so only light-shadow rays leaving a WORLD surface see it (the
	// raster paths' shadow volume / shadow map); every other ray (reflections, AO, GI, volumetrics,
	// RT contact shadows) and a shadow ray leaving the view weapon trace without it - the gun sits
	// inside the body and would black out (2026-10-12). Shaders: 0xF9 = solid rays minus it, 0xFB =
	// all rays minus it; 0xFD / 0xFF stay the shadow-ray masks that include it.
	static const unsigned int RT_MASK_VIEW_HIDDEN = 0x04;
	// Build ONE multi-geometry BLAS straight from GPU device buffers (no CPU staging), one geometry
	// per surface. allowUpdate builds it refit-capable (ALLOW_UPDATE) and allocates the persistent
	// update-scratch RefitBlas reuses. SYNCHRONOUS (load-time / first-sight / topology change; the
	// per-frame hot path is RefitBlas). The source buffers must already hold the pose to capture, so
	// order the skinning compute before this. Returns a BlasHandle or 0. VK + RT hardware only; else 0.
	virtual BlasHandle	CreateBlasFromBuffers( const BlasGeometry *geoms, int count, bool allowUpdate ) { return 0; }
	// Refit an ALLOW_UPDATE BLAS in place from the SAME topology's current device buffers (only the
	// vertices moved — skinning). Inside an open frame it records on the frame command buffer (never
	// stalls) with an AS-write->AS-read barrier for the following TLAS build, so call it after the skin
	// compute + its compute->AS-build barrier and BEFORE the TLAS build that reads this BLAS. Called
	// out of frame (validation) it runs synchronously on the upload queue. geoms must match the build's
	// per-geometry vertex/primitive counts (topology fixed). VK + RT hardware only; else no-op.
	virtual void	RefitBlas( BlasHandle blas, const BlasGeometry *geoms, int count ) {}
	// One animated (GPU-skinned) shadow caster staged for the per-entity BLAS cache (R3.5 S3).
	// key identifies the entity across frames (stable id); topoSig captures model + per-surface
	// counts + gpuSkinVB handles so a change (model swap / LOD / buffer realloc) forces a rebuild
	// instead of a refit. geoms points at the caster's per-surface gpuSkinVB geometry, valid only
	// for the UpdateAnimCasters call (the backend copies it). transform is the model->world 3x4 for
	// the eventual TLAS instance (S4); mask is its ray visibility mask.
	struct AnimCaster {
		unsigned int		key = 0;
		unsigned long long	topoSig = 0;
		const BlasGeometry *geoms = NULL;
		int					geomCount = 0;
		float				transform[12] = {};
		unsigned int		mask = 0xFF;
	};
	// Stage this frame's animated casters (frontend, BETWEEN frames — like UpdateTlas). Replaces the
	// previous set; pass count 0 to clear (feature off / no casters). The backend copies the data and
	// drives the per-entity BLAS cache in RefreshAnimBlas after the skin flush. VK + RT only; else no-op.
	virtual void	UpdateAnimCasters( const AnimCaster *casters, int count ) {}
	// Build/refit the staged animated casters' per-entity BLASes on the frame command buffer, then
	// batch one AS-write->AS-read barrier and retire casters gone beyond the grace window. MUST be
	// called once per frame AFTER the skin compute flush (so gpuSkinVB holds this frame's pose) and
	// before the TLAS build that will reference them (S4). VK + RT only; else no-op.
	virtual void	RefreshAnimBlas() {}
	// Cumulative animated-BLAS lifecycle counters + current live BLAS count (r_shadowMapCacheDebug
	// readout). VK + RT only; leaves the outputs at 0 otherwise.
	virtual void	AnimBlasStats( int &builds, int &refits, int &retires, int &live ) { builds = refits = retires = live = 0; }
	// Device-local (VRAM) usage + budget in bytes, summed over device-local heaps (VK_EXT_memory_budget
	// via VMA): usage = everything this app has allocated, budget = what the driver says we can use
	// (total minus other processes' reservation). Returns false where it can't be queried (GL3), leaving
	// the outputs untouched. Used to size the shadow-map cache against real free VRAM, not a fixed fraction.
	virtual bool	GetDeviceLocalMemory( uint64_t &usageBytes, uint64_t &budgetBytes ) { return false; }
	// RT reflections RR0 (docs/rtx-reflections.md): the per-instance geometry table's populated row
	// count last frame + how many carry monster attributes (readout to confirm it tracks the TLAS
	// instances before anything consumes it). VK + RT only; 0 otherwise.
	virtual void	RtReflStats( int &geoRows, int &geoMonsterRows ) { geoRows = geoMonsterRows = 0; }
	// RT reflections RR2: device address of the geometry table matching the TLAS GetTlasAddress()
	// returns this frame (0 = none / no per-frame slot). The reflection shader reads it via
	// buffer_reference to fetch a monster hit's gpuSkinVB attributes. VK + RT only; 0 otherwise.
	virtual unsigned long long	GetRtGeoTableAddress() { return 0; }
	struct RtInstance {
		float			transform[12];		// row-major 3x4 (VkTransformMatrixKHR layout)
		BlasHandle		blas;
		unsigned int	mask;				// 8-bit ray visibility mask (0xFF = all rays)
	};
	// (Re)build the single scene TLAS over `count` instances, synchronously for now (the
	// per-frame rebuild moves onto the frame command buffer when R3 consumes it). Returns
	// the TLAS device address - what accelerationStructureEXT(uvec2) wants in a shader -
	// or 0 on failure. Replaces any previous TLAS.
	virtual unsigned long long	BuildTlas( const RtInstance *instances, int count ) { return 0; }
	// Device address of the current scene TLAS (0 = none). Reads 0 after a backend restart
	// dropped the scene - callers treat that as "rebuild needed". While UpdateTlas runs per
	// frame this returns the frame-slot TLAS the upcoming frame will read.
	virtual unsigned long long	GetTlasAddress() { return 0; }
	// Address of the STATIC synchronous scene (BuildTlas result) — never the per-frame slot,
	// so it excludes movers-at-current-pose and animated casters. The r_rtWorldTest validator
	// uses this (its CPU reference is the static build-time soup) so it never traverses the
	// per-frame dynamic BLAS and matches without mover-drift false positives. 0 = no scene.
	virtual unsigned long long	GetStaticTlasAddress() { return 0; }
	// Per-frame TLAS refresh (movers): re-instance the scene with CURRENT transforms.
	// Asynchronous - the build is recorded at the start of the next frame's command buffer
	// (AS-build -> fragment-shader barrier), so unlike BuildTlas it never stalls the queue.
	// Call once per game frame from the frontend, between frames; instances referencing
	// dead BLAS handles are skipped. The synchronous BuildTlas scene stays as the fallback
	// when no per-frame build is live. VK-only; GL3 no-ops.
	virtual void	UpdateTlas( const RtInstance *instances, int count ) {}
	// Per-frame ANIMATED casters (monsters, R3): hand the backend one combined WORLD-space
	// triangle soup (all visible monsters, their model-space verts pre-transformed by each
	// entity's matrix on the CPU). The backend rebuilds a single dynamic BLAS into the
	// upcoming frame slot and, in the SAME UpdateTlas call that follows, appends one identity
	// instance for it — so the monster geometry rides the per-frame TLAS with current poses.
	// Rebuilt (not refit) each frame: negligible at Doom 3 scale, and no per-entity BLAS
	// lifecycle. Call BEFORE UpdateTlas each frame; omit the call (or count 0) for no monsters.
	// VK-only; GL3 no-ops.
	virtual void	UpdateDynamicGeometry( const float *worldPositions, int numVerts,
	                                       const int *indexes, int numIndexes ) {}
	// Build a throwaway TLAS that does NOT replace the persistent scene TLAS, for validators/tools
	// that trace test geometry while the live scene stays intact. Instances reference BLAS handles
	// from CreateBlas / CreateBlasFromBuffers. Synchronous; release with DestroyStandaloneTlas.
	// Returns the TLAS device address or 0. VK + RT hardware only; else 0.
	virtual unsigned long long	BuildStandaloneTlas( const RtInstance *instances, int count ) { return 0; }
	virtual void	DestroyStandaloneTlas() {}
	// Free the TLAS and every live BLAS (level transition / shutdown).
	virtual void	DestroyRtScene() {}

	// ---- screen copies (_currentRender / _currentDepth / _scratch, Phase 4 M5) ----
	// The GL3 backend keeps the literal qglCopyTexSubImage2D path in idImage
	// (default no-ops here); the Vulkan backend implements captures as copies
	// out of the offscreen scene image.
	//
	// CreateCaptureImage allocates a sampleable copy target: RGBA8 color
	// (linear, clamp-to-edge — the capture filtering GL sets) or the scene's
	// depth format (nearest). hdrFloat makes the color target RGBA16F so an HDR
	// frame's capture (glass refraction / heat haze) keeps the un-clamped scene
	// instead of an 8-bit copy — mirrors GL3's GL_RGBA16F _currentRender in HDR.
	// Contents are undefined until the first copy.
	virtual ImageHandle	CreateCaptureImage( int w, int h, bool depth, bool hdrFloat = false ) { return 0; }
	// Copy a framebuffer rect into a capture image. src rect is in GL window
	// coordinates (origin bottom-left, like qglCopyTexSubImage2D); dst is in
	// texel rows from the start of the image. Color copies convert to GL's
	// bottom-up memory layout so explicit-texcoord consumers (the player-view
	// _scratch warps) sample identically to GL; depth copies stay in native
	// orientation (their consumers address by gl_FragCoord, which is native
	// per backend). Callable mid-pass — the backend suspends/resumes.
	virtual void	CopyFramebufferToImage( ImageHandle dst, int dstX, int dstY,
	                                        int srcX, int srcY, int w, int h, bool depth ) {}
	// Destroy that never stalls mid-frame: queued until no in-flight frame can
	// reference the image (capture/cinematic reallocation).
	virtual void	RetireImage( ImageHandle img ) { DestroyImage( img ); }
	// Full re-upload of an existing same-size RGBA8 texture, mid-frame safe
	// (cinematic frames): staged through a per-frame ring inside the frame's
	// command stream, ordered against this frame's earlier samples.
	virtual void	UpdateTexture2D( ImageHandle dst, int w, int h, const void *pixels ) {}

	// ---- readback (Phase 4 M6: screenshots / capture-to-file) ----
	// Read an RGB rect of the last completed frame into dest, matching the
	// glReadPixels(GL_RGB) contract the callers were written against: GL
	// window coordinates (origin bottom-left), rows bottom-up and padded to
	// 4-byte boundaries. Synchronous (screenshot-grade stall is fine).
	// Default false = unsupported; the GL backends keep their literal
	// glReadPixels paths.
	virtual bool	ReadPixelsRGB( unsigned char *dest, int x, int y, int w, int h ) { return false; }

	// ---- immediate-mode debug drawing (Chunk G) ----
	// Draws a batch of interleaved verts { float xyz[3]; float st[2];
	// byte rgba[4]; } (24 B, = imVert_t) as `primMode` (GL_LINES/POINTS/
	// TRIANGLES/TRIANGLE_FAN) through the generic program with the given MVP.
	// `textured`: sample the currently-bound unit-0 image; else a white texel.
	// State (blend/depth/cull/polygon-mode) is whatever the caller set; this
	// invalidates the pipeline cache so the next Draw re-binds cleanly.
	virtual void	DrawImmediate( const void *verts, int numVerts, unsigned int primMode,
	                               const float mvp[16], bool textured ) = 0;
};

// backend factories
RHI *		GetGL3RHI();
RHI *		GetVulkanRHI();		// NULL until Phase 4 M1 (rhi/vk/, DHEWM3_VULKAN builds)

// active-backend selection (Phase 4 M0). R_InitOpenGL records the backend it
// brought up; everything else asks GetRHI() instead of naming a backend.
// Callers must still gate on glConfig.rhiBackend — on the legacy GL path no
// RHI backend is initialized and GetRHI() must not be used to draw.
enum BackendType {
	BT_GL3,
	BT_VULKAN
};
void		SetActiveBackend( BackendType type );
BackendType	GetActiveBackendType();
RHI *		GetRHI();

} // namespace rhi

#endif /* !__RHI_H__ */
