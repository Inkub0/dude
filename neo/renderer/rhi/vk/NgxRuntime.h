/*
===========================================================================

DUDE GPL Source Code
Copyright (C) 2026 Inkub0

This file is part of the DUDE GPL Source Code. Licensed under the GNU
General Public License version 3 or later; see COPYING.txt.

===========================================================================
*/

#ifndef __NGX_RUNTIME_H__
#define __NGX_RUNTIME_H__

#include <vulkan/vulkan.h>

// the driver's NGX core and NVIDIA's Super Resolution model library, by platform (for messages)
#ifdef _WIN32
#define NGX_CORE_LIBRARY_NAME	"nvngx.dll"
#define NGX_DLSS_LIBRARY_NAME	"nvngx_dlss.dll"
#define NGX_RR_LIBRARY_NAME		"nvngx_dlssd.dll"
#else
#define NGX_CORE_LIBRARY_NAME	"libnvidia-ngx.so.1"
#define NGX_DLSS_LIBRARY_NAME	"libnvidia-ngx-dlss.so.<version>"
#define NGX_RR_LIBRARY_NAME		"libnvidia-ngx-builtin-dlssd.so"
#endif

/*
===============================================================================

NgxRuntime - NVIDIA DLSS through the driver's NGX runtime (docs/dlss.md)

DUDE contains no NVIDIA code and links no NVIDIA library. At run time it opens
the NGX core that the NVIDIA driver installs (libnvidia-ngx.so.1) and resolves
its entry points by name. The DLSS Super Resolution model library
(libnvidia-ngx-dlss.so.*) is NOT shipped with DUDE: the player places it next
to the dude executable, where the NGX core looks for feature libraries. DLSS Ray
Reconstruction needs nothing from the player: the driver ships it built in
(libnvidia-ngx-builtin-dlssd.so, driver 620 and newer).

The declarations below are DUDE's own description of the binary interface the
driver exports (entry-point argument order, structure layouts, enum values and
parameter-key strings), limited to what DUDE calls. Linux only for now; every
call is a no-op returning false elsewhere.

===============================================================================
*/

namespace dudeNgx {

typedef unsigned int Result;
const Result	RESULT_SUCCESS		= 0x1;
inline bool		Failed( Result r )	{ return ( r & 0xFFF00000u ) == 0xBAD00000u; }

const int		INTERFACE_VERSION	= 0x15;		// the driver ABI revision DUDE speaks

enum Feature {
	FEATURE_SUPER_RESOLUTION	= 1,
	FEATURE_FRAME_GENERATION	= 11,
	FEATURE_RAY_RECONSTRUCTION	= 13
};

enum QualityMode {					// the driver's "perf/quality" value
	QUALITY_PERFORMANCE			= 0,
	QUALITY_BALANCED			= 1,
	QUALITY_QUALITY				= 2,
	QUALITY_ULTRA_PERFORMANCE	= 3,
	QUALITY_ULTRA_QUALITY		= 4,
	QUALITY_DLAA				= 5
};

enum CreateFlags {					// Super Resolution feature-creation flags
	FLAG_HDR_INPUT				= 1 << 0,
	FLAG_LOW_RES_MOTION_VECTORS	= 1 << 1,
	FLAG_JITTERED_MOTION_VECTORS	= 1 << 2,
	FLAG_INVERTED_DEPTH			= 1 << 3,
	FLAG_AUTO_EXPOSURE			= 1 << 6
};

enum SrPreset {						// Super Resolution model hint (0 = the library's default for the mode)
	SR_PRESET_DEFAULT	= 0,
	SR_PRESET_J			= 10,
	SR_PRESET_K			= 11,		// transformer, generation 1 (the default on RTX 20/30)
	SR_PRESET_L			= 12,		// transformer, generation 2 ("DLSS 4.5"), Ultra Performance
	SR_PRESET_M			= 13		// transformer, generation 2 ("DLSS 4.5"), Performance
};

enum RrPreset {						// Ray Reconstruction model hint (0 = the library's default)
	RR_PRESET_DEFAULT	= 0,
	RR_PRESET_D			= 4,		// transformer
	RR_PRESET_E			= 5,		// newer transformer
	RR_PRESET_F			= 6			// "RR 2", the library's default model
};

// the identity the driver keys features and logs on: a project GUID + "custom engine"
struct ProjectId {
	const char *	projectId;
	int				engineType;		// 0 = custom engine
	const char *	engineVersion;
};
struct AppIdentifier {
	int				type;			// 1 = project id
	union {
		ProjectId			project;
		unsigned long long	applicationId;
	} v;
};
struct FeatureQuery {
	int				interfaceVersion;
	int				feature;
	AppIdentifier	identity;
	const wchar_t *	dataPath;
	const void *	commonInfo;		// unused by DUDE (NULL)
};
struct FeatureSupport {
	unsigned int	unsupportedBits;	// 0 = supported; otherwise a bit set of reasons
	unsigned int	minArchitecture;
	char			minOsVersion[255];
};

// The driver's parameter map is a C++ object whose virtual methods set and read typed
// values by key. The slot order is fixed by the driver; the Direct3D resource setters/getters
// DUDE never calls are declared as opaque pointers to keep the order.
//
// Windows: the driver's nvngx.dll is built with MSVC, whose vtables put a group of overloaded
// virtuals in REVERSE declaration order (checked with clang -fdump-vtable-layouts, MS ABI).
// GCC/mingw lays out in declaration order, so the Windows declaration lists each group reversed
// to land every method in the driver's slot. The D3D slots are named apart here (no overload),
// so they are placed by hand where the driver's overloads sit.
#ifdef _WIN32
struct ParameterMap {
	virtual void	Set( const char *key, void *v ) = 0;
	virtual void	SetD3D12Slot( const char *key, void *v ) = 0;
	virtual void	SetD3D11Slot( const char *key, void *v ) = 0;
	virtual void	Set( const char *key, int v ) = 0;
	virtual void	Set( const char *key, unsigned int v ) = 0;
	virtual void	Set( const char *key, double v ) = 0;
	virtual void	Set( const char *key, float v ) = 0;
	virtual void	Set( const char *key, unsigned long long v ) = 0;
	virtual Result	Get( const char *key, void **v ) const = 0;
	virtual Result	GetD3D12Slot( const char *key, void **v ) const = 0;
	virtual Result	GetD3D11Slot( const char *key, void **v ) const = 0;
	virtual Result	Get( const char *key, int *v ) const = 0;
	virtual Result	Get( const char *key, unsigned int *v ) const = 0;
	virtual Result	Get( const char *key, double *v ) const = 0;
	virtual Result	Get( const char *key, float *v ) const = 0;
	virtual Result	Get( const char *key, unsigned long long *v ) const = 0;
	virtual void	Reset() = 0;
};
#else
struct ParameterMap {
	virtual void	Set( const char *key, unsigned long long v ) = 0;
	virtual void	Set( const char *key, float v ) = 0;
	virtual void	Set( const char *key, double v ) = 0;
	virtual void	Set( const char *key, unsigned int v ) = 0;
	virtual void	Set( const char *key, int v ) = 0;
	virtual void	SetD3D11Slot( const char *key, void *v ) = 0;
	virtual void	SetD3D12Slot( const char *key, void *v ) = 0;
	virtual void	Set( const char *key, void *v ) = 0;
	virtual Result	Get( const char *key, unsigned long long *v ) const = 0;
	virtual Result	Get( const char *key, float *v ) const = 0;
	virtual Result	Get( const char *key, double *v ) const = 0;
	virtual Result	Get( const char *key, unsigned int *v ) const = 0;
	virtual Result	Get( const char *key, int *v ) const = 0;
	virtual Result	GetD3D11Slot( const char *key, void **v ) const = 0;
	virtual Result	GetD3D12Slot( const char *key, void **v ) const = 0;
	virtual Result	Get( const char *key, void **v ) const = 0;
	virtual void	Reset() = 0;
};
#endif

struct FeatureHandle;					// opaque, owned by the driver

// a Vulkan image handed to an evaluate: the driver reads the view, image, range, format and size
struct ImageView {
	VkImageView				view;
	VkImage					image;
	VkImageSubresourceRange	range;
	VkFormat				format;
	unsigned int			width;
	unsigned int			height;
};
struct Resource {
	union {
		ImageView			image;
		struct { VkBuffer buffer; unsigned int sizeInBytes; } buffer;	// unused by DUDE; sizes the union
	} r;
	int						type;		// 0 = image view
	bool					readWrite;	// true for the storage image the driver writes
};

// one Super Resolution evaluate (render-size inputs, display-size output)
struct SrEvaluate {
	Resource *	color;			// pre-tonemap HDR scene, render size
	Resource *	depth;			// depth-only view, render size
	Resource *	motionVectors;	// render size
	Resource *	output;			// display size, storage
	float		jitterX, jitterY;	// pixels, the driver's convention
	float		mvScaleX, mvScaleY;	// engine velocity -> the driver's pixel motion
	unsigned	renderW, renderH;
	float		frameTimeMs;
	bool		reset;
};

// one Ray Reconstruction evaluate (docs/dlss-ray-reconstruction.md): the NOISY render-size frame and its guides in,
// the denoised + upscaled display-size frame out. RR replaces every denoiser and the upscaler.
struct RrEvaluate {
	Resource *	color;				// noisy HDR lighting, render size: not demodulated, not denoised
	Resource *	diffuseAlbedo;		// render size
	Resource *	specularAlbedo;		// render size: the pre-integrated specular reflectance
	Resource *	normals;			// render size: world-space normal in xyz
	Resource *	roughness;			// render size: linear roughness in r
	Resource *	depth;				// depth-only view (hwDepth at creation) or linear depth in r
	Resource *	motionVectors;		// render size
	Resource *	specularHitDistance;	// optional (NULL): world distance to the reflection hit
	Resource *	output;				// display size, storage
	const float *worldToView;		// 4x4
	const float *viewToClip;		// 4x4
	float		jitterX, jitterY;	// pixels, the driver's convention
	float		mvScaleX, mvScaleY;	// engine velocity -> the driver's pixel motion
	unsigned	renderW, renderH;
	float		frameTimeMs;
	bool		reset;
};

}	// namespace dudeNgx

/*
===============================================================================

NgxRuntime: one per VulkanBackend. LoadCore() before instance creation decides whether
the NGX device extensions are requested; Init() is lazy (first DLSS use), because the
driver starts worker threads on init.

===============================================================================
*/

class NgxRuntime {
public:
					NgxRuntime();

	// dlopen the driver's NGX core + resolve the entry points; false = no NGX on this system
	bool			LoadCore();
	bool			CoreLoaded() const { return core != NULL; }

	// the extensions the driver needs on the instance / device for DLSS (valid after LoadCore)
	static int		NumInstanceExtensions();
	static const char *InstanceExtension( int i );
	static int		NumDeviceExtensions();
	static const char *DeviceExtension( int i );

	// the device was created with every device extension above (VulkanBackend decides)
	void			SetDeviceReady( bool ready ) { deviceReady = ready; }
	bool			DeviceReady() const { return deviceReady; }

	// lazy NGX init on this device; false + a console line on failure (tried once per device)
	bool			Init( VkInstance instance, VkPhysicalDevice physical, VkDevice device );
	bool			Initialized() const { return initialized; }
	void			Shutdown( VkDevice device );	// before vkDestroyDevice; never unloads the core

	// Super Resolution: availability (library found + supported), the driver's init result
	bool			SuperResolutionAvailable( int *initResult ) const;
	// Ray Reconstruction: availability (the driver's built-in library), the driver's init result
	bool			RayReconstructionAvailable( int *initResult ) const;
	// the recommended render size for an output size + quality mode; minW / minH (optional) receive the smallest
	// render size the mode accepts (any size from there up to the output size works for it)
	bool			OptimalRenderSize( unsigned outW, unsigned outH, dudeNgx::QualityMode mode, unsigned *renderW, unsigned *renderH,
						unsigned *minW = NULL, unsigned *minH = NULL ) const;
	// the same for Ray Reconstruction (its own size table)
	bool			RayReconstructionRenderSize( unsigned outW, unsigned outH, dudeNgx::QualityMode mode, unsigned *renderW, unsigned *renderH,
						unsigned *minW = NULL, unsigned *minH = NULL ) const;
	// create / release a Super Resolution feature (records into cmd)
	dudeNgx::FeatureHandle *CreateSuperResolution( VkDevice device, VkCommandBuffer cmd, unsigned renderW, unsigned renderH,
						unsigned outW, unsigned outH, dudeNgx::QualityMode mode, dudeNgx::SrPreset preset, int flags, dudeNgx::Result *result );
	void			Release( dudeNgx::FeatureHandle *h );
	// record one Super Resolution evaluate into cmd (outside a render pass; inputs in SHADER_READ_ONLY, output in GENERAL)
	dudeNgx::Result	EvaluateSuperResolution( VkCommandBuffer cmd, dudeNgx::FeatureHandle *h, const dudeNgx::SrEvaluate &e );
	// create a Ray Reconstruction feature (records into cmd; released with Release). hwDepth: the depth resource is a
	// depth-buffer view (true) or linear depth (false); packedRoughness: roughness rides the normals' w (true) or its own
	// texture's x (false)
	dudeNgx::FeatureHandle *CreateRayReconstruction( VkDevice device, VkCommandBuffer cmd, unsigned renderW, unsigned renderH,
						unsigned outW, unsigned outH, dudeNgx::QualityMode mode, dudeNgx::RrPreset preset, int flags, bool hwDepth,
						bool packedRoughness,
						dudeNgx::Result *result );
	// record one Ray Reconstruction evaluate into cmd (outside a render pass; inputs in SHADER_READ_ONLY, output in GENERAL)
	dudeNgx::Result	EvaluateRayReconstruction( VkCommandBuffer cmd, dudeNgx::FeatureHandle *h, const dudeNgx::RrEvaluate &e );

private:
	void *			core;
	bool			deviceReady;
	bool			initialized;
	bool			initTried;
	VkDevice		initDevice;
	dudeNgx::ParameterMap *evalParams;		// reused by every evaluate (allocated on first use, freed at Shutdown)
	dudeNgx::ParameterMap *rrEvalParams;	// the same for Ray Reconstruction (its own keys)

	bool			FeatureAvailable( const char *availableKey, const char *initResultKey, int *initResult ) const;
	bool			RenderSizeFor( const char *callbackKey, unsigned outW, unsigned outH, dudeNgx::QualityMode mode,
						unsigned *renderW, unsigned *renderH, unsigned *minW, unsigned *minH ) const;

	// driver entry points (resolved by name from the core)
	dudeNgx::Result	( *pInitProjectId )( const char *projectId, int engineType, const char *engineVersion, const wchar_t *dataPath,
						VkInstance instance, VkPhysicalDevice physical, VkDevice device, int interfaceVersion, const dudeNgx::ParameterMap *params );
	// the driver's export takes an out-pointer the public SDK wrapper hides: it stores an int through it (0 after a
	// clean shutdown). Calling it with the device alone made it write through a stale register and corrupt the heap
	dudeNgx::Result	( *pShutdown1 )( VkDevice device, int *out );
	dudeNgx::Result	( *pGetCapabilityParameters )( dudeNgx::ParameterMap **out );
	dudeNgx::Result	( *pAllocateParameters )( dudeNgx::ParameterMap **out );
	dudeNgx::Result	( *pDestroyParameters )( dudeNgx::ParameterMap *p );
	dudeNgx::Result	( *pCreateFeature1 )( VkDevice device, VkCommandBuffer cmd, int feature, dudeNgx::ParameterMap *params, dudeNgx::FeatureHandle **out );
	dudeNgx::Result	( *pReleaseFeature )( dudeNgx::FeatureHandle *h );
	dudeNgx::Result	( *pEvaluateFeature )( VkCommandBuffer cmd, const dudeNgx::FeatureHandle *h, const dudeNgx::ParameterMap *params, void *progressCallback );
};

#endif /* !__NGX_RUNTIME_H__ */
