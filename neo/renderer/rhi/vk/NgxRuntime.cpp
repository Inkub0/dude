/*
===========================================================================

DUDE GPL Source Code
Copyright (C) 2026 Inkub0

This file is part of the DUDE GPL Source Code. Licensed under the GNU
General Public License version 3 or later; see COPYING.txt.

===========================================================================
*/

#include "sys/platform.h"
#include "framework/Common.h"
#include "framework/CVarSystem.h"

#include "renderer/rhi/vk/NgxRuntime.h"

#include <string.h>
#include <wchar.h>
#include <stdlib.h>

#ifdef _WIN32
#include <windows.h>
#elif defined( __linux__ )
#include <dlfcn.h>
#include <sys/stat.h>
#endif

using namespace dudeNgx;

// DUDE's NGX project identity (a GUID DUDE made up; the driver only needs it to be stable and well-formed)
static const char *	NGX_PROJECT_ID		= "6b1f0c2a-4d3e-4a8b-9f27-d0de0a5e2c71";
static const char *	NGX_ENGINE_VERSION	= "1.0";

// the parameter keys DUDE uses
static const char *	KEY_SR_AVAILABLE		= "SuperSampling.Available";
static const char *	KEY_SR_INIT_RESULT		= "SuperSampling.FeatureInitResult";
static const char *	KEY_RR_AVAILABLE		= "SuperSamplingDenoising.Available";
static const char *	KEY_RR_INIT_RESULT		= "SuperSamplingDenoising.FeatureInitResult";
static const char *	KEY_OPTIMAL_CALLBACK	= "DLSSOptimalSettingsCallback";
static const char *	KEY_RR_OPTIMAL_CALLBACK	= "DLSSDOptimalSettingsCallback";
static const char *	KEY_WIDTH				= "Width";
static const char *	KEY_HEIGHT				= "Height";
static const char *	KEY_OUT_WIDTH			= "OutWidth";
static const char *	KEY_OUT_HEIGHT			= "OutHeight";
static const char *	KEY_DYN_MIN_WIDTH		= "DLSS.Get.Dynamic.Min.Render.Width";
static const char *	KEY_DYN_MIN_HEIGHT		= "DLSS.Get.Dynamic.Min.Render.Height";
static const char *	KEY_QUALITY				= "PerfQualityValue";
static const char *	KEY_RTX_VALUE			= "RTXValue";
static const char *	KEY_CREATION_NODE		= "CreationNodeMask";
static const char *	KEY_VISIBILITY_NODE		= "VisibilityNodeMask";
static const char *	KEY_CREATE_FLAGS		= "DLSS.Feature.Create.Flags";
static const char *	KEY_OUTPUT_SUBRECTS		= "DLSS.Enable.Output.Subrects";
static const char *	KEY_PRESET[] = {		// one hint per quality mode, indexed by QualityMode
	"DLSS.Hint.Render.Preset.Performance",
	"DLSS.Hint.Render.Preset.Balanced",
	"DLSS.Hint.Render.Preset.Quality",
	"DLSS.Hint.Render.Preset.UltraPerformance",
	"DLSS.Hint.Render.Preset.UltraQuality",
	"DLSS.Hint.Render.Preset.DLAA"
};
static const char *	KEY_RR_PRESET[] = {		// Ray Reconstruction's, indexed the same way
	"RayReconstruction.Hint.Render.Preset.Performance",
	"RayReconstruction.Hint.Render.Preset.Balanced",
	"RayReconstruction.Hint.Render.Preset.Quality",
	"RayReconstruction.Hint.Render.Preset.UltraPerformance",
	"RayReconstruction.Hint.Render.Preset.UltraQuality",
	"RayReconstruction.Hint.Render.Preset.DLAA"
};
static const char *	KEY_DENOISE_MODE		= "DLSS.Denoise.Mode";		// 1 = the unified denoiser + upscaler (RR)
static const char *	KEY_ROUGHNESS_MODE		= "DLSS.Roughness.Mode";	// 0 = roughness in its own resource
static const char *	KEY_USE_HW_DEPTH		= "DLSS.Use.HW.Depth";		// 1 = depth-buffer view, 0 = linear depth

// The driver's newer extension-requirement queries answer "not implemented" for Super Resolution
// on driver 620 (probe 2026-12-13); its older one-shot query returns this fixed list, and the
// features only report available once the device has every one of them.
static const char *	NGX_INSTANCE_EXTS[] = { "VK_KHR_get_physical_device_properties2" };
static const char *	NGX_DEVICE_EXTS[] = {
	"VK_NVX_binary_import",
	"VK_NVX_image_view_handle",
	"VK_KHR_buffer_device_address",
	"VK_KHR_push_descriptor"
};

typedef Result ( *optimalSettingsFn_t )( ParameterMap *params );

NgxRuntime::NgxRuntime() {
	memset( this, 0, sizeof( *this ) );
}

int NgxRuntime::NumInstanceExtensions() { return sizeof( NGX_INSTANCE_EXTS ) / sizeof( NGX_INSTANCE_EXTS[0] ); }
const char *NgxRuntime::InstanceExtension( int i ) { return NGX_INSTANCE_EXTS[i]; }
int NgxRuntime::NumDeviceExtensions() { return sizeof( NGX_DEVICE_EXTS ) / sizeof( NGX_DEVICE_EXTS[0] ); }
const char *NgxRuntime::DeviceExtension( int i ) { return NGX_DEVICE_EXTS[i]; }

#ifdef _WIN32
/*
====================
Win_LoadNgxCore

The driver's nvngx.dll. NVIDIA's own loader reads its folder from the registry
(HKLM\SOFTWARE\NVIDIA Corporation\Global\NGXCore, FullPath: the driver store);
without that key (Proton/Wine put the DLL in system32) it is loaded from System32
only, never from the executable's folder or the current directory.
====================
*/
static HMODULE Win_LoadNgxCoreFrom( const wchar_t *dir ) {
	wchar_t path[MAX_PATH + 32];
	_snwprintf( path, sizeof( path ) / sizeof( path[0] ), L"%ls\\nvngx.dll", dir );
	path[sizeof( path ) / sizeof( path[0] ) - 1] = 0;
	// altered search path: the core's own dependencies resolve from its folder
	return LoadLibraryExW( path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH );
}

static HMODULE Win_LoadNgxCore( void ) {
	HKEY key;
	if ( RegOpenKeyExW( HKEY_LOCAL_MACHINE, L"SOFTWARE\\NVIDIA Corporation\\Global\\NGXCore", 0, KEY_READ, &key ) == ERROR_SUCCESS ) {
		wchar_t dir[MAX_PATH + 1];
		DWORD type = 0, size = sizeof( dir ) - sizeof( wchar_t );
		const LONG got = RegQueryValueExW( key, L"FullPath", NULL, &type, (LPBYTE)dir, &size );
		RegCloseKey( key );
		if ( got == ERROR_SUCCESS && type == REG_SZ && size >= sizeof( wchar_t ) ) {
			dir[size / sizeof( wchar_t )] = 0;		// the stored string need not be terminated
			HMODULE lib = dir[0] ? Win_LoadNgxCoreFrom( dir ) : NULL;
			if ( lib != NULL ) {
				return lib;
			}
		}
	}
	wchar_t sys[MAX_PATH + 1];
	const UINT n = GetSystemDirectoryW( sys, MAX_PATH );
	if ( n == 0 || n >= MAX_PATH ) {
		return NULL;
	}
	return Win_LoadNgxCoreFrom( sys );
}
#endif

/*
====================
NgxRuntime::LoadCore
====================
*/
bool NgxRuntime::LoadCore() {
#if defined( _WIN32 ) || defined( __linux__ )
	if ( core != NULL ) {
		return true;
	}
	// the driver's NGX core; never unloaded (its worker threads outlive Shutdown1)
#ifdef _WIN32
	HMODULE lib = Win_LoadNgxCore();
#define NGX_SYMBOL( name ) (void *)GetProcAddress( lib, name )
#else
	void *lib = dlopen( "libnvidia-ngx.so.1", RTLD_NOW | RTLD_LOCAL );
#define NGX_SYMBOL( name ) dlsym( lib, name )
#endif
	if ( lib == NULL ) {
		return false;
	}
#define NGX_RESOLVE( member, name ) \
	*(void **)&member = NGX_SYMBOL( name ); \
	if ( member == NULL ) { common->Printf( "DLSS: the NVIDIA driver's NGX lacks %s - DLSS unavailable\n", name ); return false; }
	NGX_RESOLVE( pInitProjectId,			"NVSDK_NGX_VULKAN_Init_ProjectID" );
	NGX_RESOLVE( pShutdown1,				"NVSDK_NGX_VULKAN_Shutdown1" );
	NGX_RESOLVE( pGetCapabilityParameters,	"NVSDK_NGX_VULKAN_GetCapabilityParameters" );
	NGX_RESOLVE( pAllocateParameters,		"NVSDK_NGX_VULKAN_AllocateParameters" );
	NGX_RESOLVE( pDestroyParameters,		"NVSDK_NGX_VULKAN_DestroyParameters" );
	NGX_RESOLVE( pCreateFeature1,			"NVSDK_NGX_VULKAN_CreateFeature1" );
	NGX_RESOLVE( pReleaseFeature,			"NVSDK_NGX_VULKAN_ReleaseFeature" );
	NGX_RESOLVE( pEvaluateFeature,			"NVSDK_NGX_VULKAN_EvaluateFeature" );
#undef NGX_RESOLVE
#undef NGX_SYMBOL
	core = (void *)lib;
	return true;
#else
	return false;
#endif
}

/*
====================
NgxRuntime::Init

The NGX data path (logs, the driver's per-app cache) is <fs_savepath>/ngx.
====================
*/
bool NgxRuntime::Init( VkInstance instance, VkPhysicalDevice physical, VkDevice device ) {
	if ( initialized && initDevice == device ) {
		return true;
	}
	if ( initTried && initDevice == device ) {
		return false;
	}
	initTried = true;
	initDevice = device;
	if ( core == NULL ) {
		common->Printf( "DLSS: unavailable (no NVIDIA driver NGX runtime, " NGX_CORE_LIBRARY_NAME ")\n" );
		return false;
	}
	if ( !deviceReady ) {
		common->Printf( "DLSS: unavailable (the Vulkan device lacks the extensions NGX needs)\n" );
		return false;
	}
#if defined( _WIN32 ) || defined( __linux__ )
	const char *savePath = cvarSystem->GetCVarString( "fs_savepath" );
	char dir[1024];
	idStr::snPrintf( dir, sizeof( dir ), "%s/ngx", ( savePath && savePath[0] ) ? savePath : "." );
	wchar_t wdir[1024];
#ifdef _WIN32
	// fs_savepath is UTF-8; the driver takes a UTF-16 path
	if ( MultiByteToWideChar( CP_UTF8, 0, dir, -1, wdir, 1024 ) <= 0 ) {
		wcscpy( wdir, L"." );
	} else {
		CreateDirectoryW( wdir, NULL );
	}
#else
	mkdir( dir, 0755 );
	if ( mbstowcs( wdir, dir, 1024 ) == (size_t)-1 ) {
		swprintf( wdir, 1024, L"." );
	}
#endif
	const Result r = pInitProjectId( NGX_PROJECT_ID, 0, NGX_ENGINE_VERSION, wdir, instance, physical, device, INTERFACE_VERSION, NULL );
	if ( Failed( r ) ) {
		common->Printf( "DLSS: NGX init failed (0x%08x)\n", r );
		return false;
	}
	initialized = true;
	return true;
#else
	return false;
#endif
}

/*
====================
NgxRuntime::Shutdown
====================
*/
void NgxRuntime::Shutdown( VkDevice device ) {
	if ( evalParams != NULL && pDestroyParameters != NULL ) {
		pDestroyParameters( evalParams );
	}
	evalParams = NULL;
	if ( rrEvalParams != NULL && pDestroyParameters != NULL ) {
		pDestroyParameters( rrEvalParams );
	}
	rrEvalParams = NULL;
	if ( initialized && pShutdown1 != NULL ) {
		int out = 0;
		pShutdown1( device, &out );
	}
	initialized = false;
	initTried = false;
	initDevice = VK_NULL_HANDLE;
	deviceReady = false;
}

/*
====================
NgxRuntime::FeatureAvailable / SuperResolutionAvailable / RayReconstructionAvailable
====================
*/
bool NgxRuntime::FeatureAvailable( const char *availableKey, const char *initResultKey, int *initResult ) const {
	if ( initResult ) {
		*initResult = 0;
	}
	if ( !initialized ) {
		return false;
	}
	ParameterMap *caps = NULL;
	if ( Failed( pGetCapabilityParameters( &caps ) ) || caps == NULL ) {
		return false;
	}
	int available = 0, init = 0;
	caps->Get( availableKey, &available );
	caps->Get( initResultKey, &init );
	pDestroyParameters( caps );
	if ( initResult ) {
		*initResult = init;
	}
	return available != 0;
}

bool NgxRuntime::SuperResolutionAvailable( int *initResult ) const {
	return FeatureAvailable( KEY_SR_AVAILABLE, KEY_SR_INIT_RESULT, initResult );
}

bool NgxRuntime::RayReconstructionAvailable( int *initResult ) const {
	return FeatureAvailable( KEY_RR_AVAILABLE, KEY_RR_INIT_RESULT, initResult );
}

/*
====================
NgxRuntime::OptimalRenderSize / RayReconstructionRenderSize

Each feature library publishes its own size callback in the capability parameters.
====================
*/
bool NgxRuntime::OptimalRenderSize( unsigned outW, unsigned outH, QualityMode mode, unsigned *renderW, unsigned *renderH,
		unsigned *minW, unsigned *minH ) const {
	return RenderSizeFor( KEY_OPTIMAL_CALLBACK, outW, outH, mode, renderW, renderH, minW, minH );
}

bool NgxRuntime::RayReconstructionRenderSize( unsigned outW, unsigned outH, QualityMode mode, unsigned *renderW, unsigned *renderH,
		unsigned *minW, unsigned *minH ) const {
	return RenderSizeFor( KEY_RR_OPTIMAL_CALLBACK, outW, outH, mode, renderW, renderH, minW, minH );
}

bool NgxRuntime::RenderSizeFor( const char *callbackKey, unsigned outW, unsigned outH, QualityMode mode, unsigned *renderW,
		unsigned *renderH, unsigned *minW, unsigned *minH ) const {
	*renderW = outW;
	*renderH = outH;
	if ( minW ) { *minW = outW; }
	if ( minH ) { *minH = outH; }
	if ( !initialized ) {
		return false;
	}
	ParameterMap *caps = NULL;
	if ( Failed( pGetCapabilityParameters( &caps ) ) || caps == NULL ) {
		return false;
	}
	void *fn = NULL;
	caps->Get( callbackKey, &fn );
	bool ok = false;
	if ( fn != NULL ) {
		caps->Set( KEY_WIDTH, outW );
		caps->Set( KEY_HEIGHT, outH );
		caps->Set( KEY_QUALITY, (int)mode );
		caps->Set( KEY_RTX_VALUE, 0 );
		if ( !Failed( ( (optimalSettingsFn_t)fn )( caps ) ) ) {
			unsigned w = 0, h = 0;
			caps->Get( KEY_OUT_WIDTH, &w );
			caps->Get( KEY_OUT_HEIGHT, &h );
			if ( w > 0 && h > 0 ) {
				*renderW = w;
				*renderH = h;
				ok = true;
				unsigned mw = 0, mh = 0;
				caps->Get( KEY_DYN_MIN_WIDTH, &mw );
				caps->Get( KEY_DYN_MIN_HEIGHT, &mh );
				if ( minW ) { *minW = ( mw > 0 && mw <= w ) ? mw : w; }
				if ( minH ) { *minH = ( mh > 0 && mh <= h ) ? mh : h; }
			}
		}
	}
	pDestroyParameters( caps );
	return ok;
}

/*
====================
NgxRuntime::CreateSuperResolution
====================
*/
FeatureHandle *NgxRuntime::CreateSuperResolution( VkDevice device, VkCommandBuffer cmd, unsigned renderW, unsigned renderH,
		unsigned outW, unsigned outH, QualityMode mode, SrPreset preset, int flags, Result *result ) {
	*result = 0;
	if ( !initialized ) {
		return NULL;
	}
	ParameterMap *p = NULL;
	if ( Failed( pAllocateParameters( &p ) ) || p == NULL ) {
		return NULL;
	}
	p->Set( KEY_CREATION_NODE, 1u );
	p->Set( KEY_VISIBILITY_NODE, 1u );
	p->Set( KEY_WIDTH, renderW );
	p->Set( KEY_HEIGHT, renderH );
	p->Set( KEY_OUT_WIDTH, outW );
	p->Set( KEY_OUT_HEIGHT, outH );
	p->Set( KEY_QUALITY, (int)mode );
	p->Set( KEY_CREATE_FLAGS, flags );
	p->Set( KEY_OUTPUT_SUBRECTS, 0 );
	for ( int i = 0; i < (int)( sizeof( KEY_PRESET ) / sizeof( KEY_PRESET[0] ) ); i++ ) {
		p->Set( KEY_PRESET[i], (unsigned)preset );
	}
	FeatureHandle *h = NULL;
	*result = pCreateFeature1( device, cmd, FEATURE_SUPER_RESOLUTION, p, &h );
	pDestroyParameters( p );
	return Failed( *result ) ? NULL : h;
}

/*
====================
NgxRuntime::Release
====================
*/
void NgxRuntime::Release( FeatureHandle *h ) {
	if ( h != NULL && pReleaseFeature != NULL ) {
		pReleaseFeature( h );
	}
}

/*
====================
NgxRuntime::EvaluateSuperResolution
====================
*/
Result NgxRuntime::EvaluateSuperResolution( VkCommandBuffer cmd, FeatureHandle *h, const SrEvaluate &e ) {
	if ( !initialized || h == NULL ) {
		return 0;
	}
	if ( evalParams == NULL && ( Failed( pAllocateParameters( &evalParams ) ) || evalParams == NULL ) ) {
		evalParams = NULL;
		return 0;
	}
	ParameterMap *p = evalParams;
	p->Set( "Color", (void *)e.color );
	p->Set( "Output", (void *)e.output );
	p->Set( "Depth", (void *)e.depth );
	p->Set( "MotionVectors", (void *)e.motionVectors );
	p->Set( "ExposureTexture", (void *)NULL );					// auto-exposure (set at creation)
	p->Set( "DLSS.Input.Bias.Current.Color.Mask", (void *)NULL );
	p->Set( "Jitter.Offset.X", e.jitterX );
	p->Set( "Jitter.Offset.Y", e.jitterY );
	p->Set( "MV.Scale.X", e.mvScaleX );
	p->Set( "MV.Scale.Y", e.mvScaleY );
	p->Set( "Reset", e.reset ? 1 : 0 );
	p->Set( "Sharpness", 0.0f );
	p->Set( "FrameTimeDeltaInMsec", e.frameTimeMs );
	p->Set( "DLSS.Render.Subrect.Dimensions.Width", e.renderW );
	p->Set( "DLSS.Render.Subrect.Dimensions.Height", e.renderH );
	p->Set( "DLSS.Input.Color.Subrect.Base.X", 0u );
	p->Set( "DLSS.Input.Color.Subrect.Base.Y", 0u );
	p->Set( "DLSS.Input.Depth.Subrect.Base.X", 0u );
	p->Set( "DLSS.Input.Depth.Subrect.Base.Y", 0u );
	p->Set( "DLSS.Input.MV.SubrectBase.X", 0u );
	p->Set( "DLSS.Input.MV.Subrect.Base.Y", 0u );
	p->Set( "DLSS.Output.Subrect.Base.X", 0u );
	p->Set( "DLSS.Output.Subrect.Base.Y", 0u );
	p->Set( "DLSS.Pre.Exposure", 1.0f );
	p->Set( "DLSS.Exposure.Scale", 1.0f );
	return pEvaluateFeature( cmd, h, p, NULL );
}

/*
====================
NgxRuntime::CreateRayReconstruction
====================
*/
FeatureHandle *NgxRuntime::CreateRayReconstruction( VkDevice device, VkCommandBuffer cmd, unsigned renderW, unsigned renderH,
		unsigned outW, unsigned outH, QualityMode mode, RrPreset preset, int flags, bool hwDepth, bool packedRoughness, Result *result ) {
	*result = 0;
	if ( !initialized ) {
		return NULL;
	}
	ParameterMap *p = NULL;
	if ( Failed( pAllocateParameters( &p ) ) || p == NULL ) {
		return NULL;
	}
	p->Set( KEY_CREATION_NODE, 1u );
	p->Set( KEY_VISIBILITY_NODE, 1u );
	p->Set( KEY_WIDTH, renderW );
	p->Set( KEY_HEIGHT, renderH );
	p->Set( KEY_OUT_WIDTH, outW );
	p->Set( KEY_OUT_HEIGHT, outH );
	p->Set( KEY_QUALITY, (int)mode );
	p->Set( KEY_CREATE_FLAGS, flags );
	p->Set( KEY_OUTPUT_SUBRECTS, 0 );
	p->Set( KEY_DENOISE_MODE, 1 );
	p->Set( KEY_ROUGHNESS_MODE, packedRoughness ? 1u : 0u );	// 1 = packed in the normals' w
	p->Set( KEY_USE_HW_DEPTH, hwDepth ? 1u : 0u );
	for ( int i = 0; i < (int)( sizeof( KEY_RR_PRESET ) / sizeof( KEY_RR_PRESET[0] ) ); i++ ) {
		p->Set( KEY_RR_PRESET[i], (unsigned)preset );
	}
	FeatureHandle *h = NULL;
	*result = pCreateFeature1( device, cmd, FEATURE_RAY_RECONSTRUCTION, p, &h );
	pDestroyParameters( p );
	return Failed( *result ) ? NULL : h;
}

/*
====================
NgxRuntime::EvaluateRayReconstruction
====================
*/
Result NgxRuntime::EvaluateRayReconstruction( VkCommandBuffer cmd, FeatureHandle *h, const RrEvaluate &e ) {
	if ( !initialized || h == NULL ) {
		return 0;
	}
	if ( rrEvalParams == NULL && ( Failed( pAllocateParameters( &rrEvalParams ) ) || rrEvalParams == NULL ) ) {
		rrEvalParams = NULL;
		return 0;
	}
	ParameterMap *p = rrEvalParams;
	p->Set( "Color", (void *)e.color );
	p->Set( "Output", (void *)e.output );
	p->Set( "Depth", (void *)e.depth );
	p->Set( "MotionVectors", (void *)e.motionVectors );
	p->Set( "DLSS.Input.DiffuseAlbedo", (void *)e.diffuseAlbedo );
	p->Set( "DLSS.Input.SpecularAlbedo", (void *)e.specularAlbedo );
	p->Set( "GBuffer.Normals", (void *)e.normals );
	p->Set( "GBuffer.Roughness", (void *)e.roughness );
	p->Set( "DLSSD.SpecularHitDistance", (void *)e.specularHitDistance );
	p->Set( "WorldToViewMatrix", (void *)e.worldToView );
	p->Set( "ViewToClipMatrix", (void *)e.viewToClip );
	p->Set( "ExposureTexture", (void *)NULL );					// auto-exposure (set at creation)
	p->Set( "DLSS.Input.Bias.Current.Color.Mask", (void *)NULL );
	p->Set( "Jitter.Offset.X", e.jitterX );
	p->Set( "Jitter.Offset.Y", e.jitterY );
	p->Set( "MV.Scale.X", e.mvScaleX );
	p->Set( "MV.Scale.Y", e.mvScaleY );
	p->Set( "Reset", e.reset ? 1 : 0 );
	p->Set( "FrameTimeDeltaInMsec", e.frameTimeMs );
	p->Set( "DLSS.Render.Subrect.Dimensions.Width", e.renderW );
	p->Set( "DLSS.Render.Subrect.Dimensions.Height", e.renderH );
	static const char *subrectBases[] = {
		"DLSS.Input.Color.Subrect.Base.X", "DLSS.Input.Color.Subrect.Base.Y",
		"DLSS.Input.Depth.Subrect.Base.X", "DLSS.Input.Depth.Subrect.Base.Y",
		"DLSS.Input.MV.SubrectBase.X", "DLSS.Input.MV.Subrect.Base.Y",
		"DLSS.Output.Subrect.Base.X", "DLSS.Output.Subrect.Base.Y",
		"DLSS.Input.DiffuseAlbedo.Subrect.Base.X", "DLSS.Input.DiffuseAlbedo.Subrect.Base.Y",
		"DLSS.Input.SpecularAlbedo.Subrect.Base.X", "DLSS.Input.SpecularAlbedo.Subrect.Base.Y",
		"DLSS.Input.Normals.Subrect.Base.X", "DLSS.Input.Normals.Subrect.Base.Y",
		"DLSS.Input.Roughness.Subrect.Base.X", "DLSS.Input.Roughness.Subrect.Base.Y",
		"DLSSD.SpecularHitDistance.Subrect.Base.X", "DLSSD.SpecularHitDistance.Subrect.Base.Y"
	};
	for ( int i = 0; i < (int)( sizeof( subrectBases ) / sizeof( subrectBases[0] ) ); i++ ) {
		p->Set( subrectBases[i], 0u );
	}
	p->Set( "DLSS.Pre.Exposure", 1.0f );
	p->Set( "DLSS.Exposure.Scale", 1.0f );
	return pEvaluateFeature( cmd, h, p, NULL );
}
