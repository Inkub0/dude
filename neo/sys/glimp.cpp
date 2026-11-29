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

#include "sys/sys_sdl.h"

#if SDL_VERSION_ATLEAST(3, 0, 0)
  // backwards-compat with SDL2
  #define SDL_WINDOW_ALLOW_HIGHDPI SDL_WINDOW_HIGH_PIXEL_DENSITY
  #define SDL_GL_DeleteContext SDL_GL_DestroyContext
  typedef SDL_WindowFlags My_SDL_WindowFlags;
#else // SDL1.2 or SDL2
  // for compat with SDL3 - unfortunately SDL2 also has a SDL_WindowFlags type, but it's an enum
  typedef Uint32 My_SDL_WindowFlags;
#endif

#include "sys/platform.h"
#include "framework/Licensee.h"
#include "framework/GameTitle.h"

#include "renderer/tr_local.h"

#include "sys/sys_imgui.h"

#if defined(_WIN32) && defined(ID_ALLOW_TOOLS)
#include "sys/win32/win_local.h"

// SDL3 doesn't have SDL_syswm.h
#if ! SDL_VERSION_ATLEAST(3, 0, 0)
  #include <SDL_syswm.h>
#endif

// from SDL_windowsopengl.h (internal SDL2 header)
#ifndef WGL_ARB_pixel_format
#define WGL_NUMBER_PIXEL_FORMATS_ARB   0x2000
#define WGL_DRAW_TO_WINDOW_ARB         0x2001
#define WGL_DRAW_TO_BITMAP_ARB         0x2002
#define WGL_ACCELERATION_ARB           0x2003
#define WGL_NEED_PALETTE_ARB           0x2004
#define WGL_NEED_SYSTEM_PALETTE_ARB    0x2005
#define WGL_SWAP_LAYER_BUFFERS_ARB     0x2006
#define WGL_SWAP_METHOD_ARB            0x2007
#define WGL_NUMBER_OVERLAYS_ARB        0x2008
#define WGL_NUMBER_UNDERLAYS_ARB       0x2009
#define WGL_TRANSPARENT_ARB            0x200A
#define WGL_TRANSPARENT_RED_VALUE_ARB  0x2037
#define WGL_TRANSPARENT_GREEN_VALUE_ARB 0x2038
#define WGL_TRANSPARENT_BLUE_VALUE_ARB 0x2039
#define WGL_TRANSPARENT_ALPHA_VALUE_ARB 0x203A
#define WGL_TRANSPARENT_INDEX_VALUE_ARB 0x203B
#define WGL_SHARE_DEPTH_ARB            0x200C
#define WGL_SHARE_STENCIL_ARB          0x200D
#define WGL_SHARE_ACCUM_ARB            0x200E
#define WGL_SUPPORT_GDI_ARB            0x200F
#define WGL_SUPPORT_OPENGL_ARB         0x2010
#define WGL_DOUBLE_BUFFER_ARB          0x2011
#define WGL_STEREO_ARB                 0x2012
#define WGL_PIXEL_TYPE_ARB             0x2013
#define WGL_COLOR_BITS_ARB             0x2014
#define WGL_RED_BITS_ARB               0x2015
#define WGL_RED_SHIFT_ARB              0x2016
#define WGL_GREEN_BITS_ARB             0x2017
#define WGL_GREEN_SHIFT_ARB            0x2018
#define WGL_BLUE_BITS_ARB              0x2019
#define WGL_BLUE_SHIFT_ARB             0x201A
#define WGL_ALPHA_BITS_ARB             0x201B
#define WGL_ALPHA_SHIFT_ARB            0x201C
#define WGL_ACCUM_BITS_ARB             0x201D
#define WGL_ACCUM_RED_BITS_ARB         0x201E
#define WGL_ACCUM_GREEN_BITS_ARB       0x201F
#define WGL_ACCUM_BLUE_BITS_ARB        0x2020
#define WGL_ACCUM_ALPHA_BITS_ARB       0x2021
#define WGL_DEPTH_BITS_ARB             0x2022
#define WGL_STENCIL_BITS_ARB           0x2023
#define WGL_AUX_BUFFERS_ARB            0x2024
#define WGL_NO_ACCELERATION_ARB        0x2025
#define WGL_GENERIC_ACCELERATION_ARB   0x2026
#define WGL_FULL_ACCELERATION_ARB      0x2027
#define WGL_SWAP_EXCHANGE_ARB          0x2028
#define WGL_SWAP_COPY_ARB              0x2029
#define WGL_SWAP_UNDEFINED_ARB         0x202A
#define WGL_TYPE_RGBA_ARB              0x202B
#define WGL_TYPE_COLORINDEX_ARB        0x202C
#endif

#ifndef WGL_ARB_multisample
#define WGL_SAMPLE_BUFFERS_ARB         0x2041
#define WGL_SAMPLES_ARB                0x2042
#endif

#endif // _WIN32 and ID_ALLOW_TOOLS

#if SDL_VERSION_ATLEAST(2, 0, 0)
static SDL_Window *window = NULL;
static SDL_GLContext context = NULL;
#else
static SDL_Surface *window = NULL;
#define SDL_WINDOW_OPENGL SDL_OPENGL
#define SDL_WINDOW_FULLSCREEN SDL_FULLSCREEN
#ifdef DHEWM3_VULKAN
// SDL1.2 can't do Vulkan windows; GLimp_VulkanProbe() already returns false
// there, so this define only keeps the (unsupported) combo compiling
#define SDL_WINDOW_VULKAN 0
#endif
#endif

#if SDL_VERSION_ATLEAST(3, 0, 0)

extern idCVar in_grabKeyboard;

// RGBA bytes, rows top to bottom
static void SetSDLIconRGBA( const byte *pixels, int width, int height )
{
	SDL_Surface* icon = SDL_CreateSurfaceFrom(width, height,
	                                          SDL_PIXELFORMAT_RGBA32, (void*)pixels,
	                                          4*width);

	SDL_SetWindowIcon(window, icon);
	SDL_DestroySurface(icon);
}

#else // SDL2 and SDL1.2

// RGBA bytes, rows top to bottom
static void SetSDLIconRGBA( const byte *pixels, int width, int height )
{
	Uint32 rmask, gmask, bmask, amask;

	// ok, the following is pretty stupid.. SDL_CreateRGBSurfaceFrom() pretends to use a void* for the data,
	// but it's really treated as endian-specific Uint32* ...
#if SDL_BYTEORDER == SDL_BIG_ENDIAN
	rmask = 0xff000000;
	gmask = 0x00ff0000;
	bmask = 0x0000ff00;
	amask = 0x000000ff;
#else
	rmask = 0x000000ff;
	gmask = 0x0000ff00;
	bmask = 0x00ff0000;
	amask = 0xff000000;
#endif

	SDL_Surface* icon = SDL_CreateRGBSurfaceFrom((void*)pixels, width, height,
			32, 4*width, rmask, gmask, bmask, amask);

#if SDL_VERSION_ATLEAST(2, 0, 0)
	SDL_SetWindowIcon(window, icon);
#else
	SDL_WM_SetIcon(icon, NULL);
#endif

	SDL_FreeSurface(icon);
}
#endif // SDL2 and SDL1.2

/*
===============
LoadExeIcon

DUDE: the largest 32-bit program icon of a Windows executable (its first RT_GROUP_ICON),
as top-down RGBA. Reads the PE resource directory by hand, so it works on every
platform; every offset is bounds-checked (the file is whatever sits in the install).
Uncompressed 32-bit DIB icons first (Quake4.exe: 16, 32 and 48 px), else 24-bit ones with their
transparency from the AND mask (prey.exe: 16, 32 and 48 px, its only colour icons).
===============
*/
static bool LoadExeIcon( const char *path, idList<byte> &rgba, int &width, int &height )
{
	FILE *f = fopen( path, "rb" );
	if ( f == NULL ) {
		return false;
	}
	idList<byte> d;
	fseek( f, 0, SEEK_END );
	const long len = ftell( f );
	fseek( f, 0, SEEK_SET );
	if ( len < 0x40 || len > 64 * 1024 * 1024 ) {
		fclose( f );
		return false;
	}
	d.SetNum( (int)len );
	const bool read = fread( d.Ptr(), 1, (size_t)len, f ) == (size_t)len;
	fclose( f );
	if ( !read ) {
		return false;
	}
	const unsigned int size = (unsigned int)len;

	#define EXE_ICON_FITS( o, n ) ( (unsigned int)(o) <= size && (unsigned int)(n) <= size - (unsigned int)(o) )
	struct reader_t {
		const byte *p;
		unsigned int U16( unsigned int o ) const { return p[o] | ( p[o + 1] << 8 ); }
		unsigned int U32( unsigned int o ) const { return p[o] | ( p[o + 1] << 8 ) | ( p[o + 2] << 16 ) | ( (unsigned int)p[o + 3] << 24 ); }
	} r = { d.Ptr() };

	// PE header, optional header, resource data directory (index 2)
	const unsigned int pe = r.U32( 0x3c );
	if ( !EXE_ICON_FITS( pe, 24 ) || r.U32( pe ) != 0x00004550 ) {
		return false;
	}
	const unsigned int numSections = r.U16( pe + 6 );
	const unsigned int optSize = r.U16( pe + 20 );
	const unsigned int opt = pe + 24;
	if ( !EXE_ICON_FITS( opt, 2 ) ) {
		return false;
	}
	const unsigned int dataDirs = opt + ( r.U16( opt ) == 0x20b ? 112 : 96 );	// PE32+ : PE32
	if ( !EXE_ICON_FITS( dataDirs + 2 * 8, 8 ) || !EXE_ICON_FITS( opt + optSize, numSections * 40 ) ) {
		return false;
	}
	const unsigned int resRva = r.U32( dataDirs + 2 * 8 );

	// RVA -> file offset through the section table
	struct sections_t {
		const reader_t *r; unsigned int table, count;
		bool Offset( unsigned int rva, unsigned int &out ) const {
			for ( unsigned int i = 0; i < count; i++ ) {
				const unsigned int s = table + i * 40;
				const unsigned int vsize = r->U32( s + 8 ), va = r->U32( s + 12 );
				const unsigned int rawSize = r->U32( s + 16 ), raw = r->U32( s + 20 );
				const unsigned int span = vsize > rawSize ? vsize : rawSize;
				if ( rva >= va && rva - va < span ) {
					out = rva - va + raw;
					return true;
				}
			}
			return false;
		}
	} sections = { &r, opt + optSize, numSections };

	unsigned int resBase;
	if ( resRva == 0 || !sections.Offset( resRva, resBase ) ) {
		return false;
	}

	// a resource directory's entry with this id (0 = the first entry); top bit of the
	// result set = a subdirectory, offsets relative to resBase
	struct resDir_t {
		const reader_t *r; unsigned int base, size;
		bool Entry( unsigned int dir, unsigned int id, unsigned int &out ) const {
			const unsigned int o = base + dir;
			if ( !EXE_ICON_FITS( o, 16 ) ) {
				return false;
			}
			const unsigned int n = r->U16( o + 12 ) + r->U16( o + 14 );
			if ( !EXE_ICON_FITS( o + 16, n * 8 ) ) {
				return false;
			}
			for ( unsigned int i = 0; i < n; i++ ) {
				if ( id == 0 || r->U32( o + 16 + i * 8 ) == id ) {
					out = r->U32( o + 16 + i * 8 + 4 );
					return true;
				}
			}
			return false;
		}
		// type -> name -> language -> data entry: file offset + size of the data
		bool Data( unsigned int type, unsigned int name, unsigned int &offset, unsigned int &bytes, const sections_t &secs ) const {
			unsigned int e;
			if ( !Entry( 0, type, e ) || !( e & 0x80000000u ) || !Entry( e & 0x7fffffffu, name, e ) ) {
				return false;
			}
			for ( int depth = 0; ( e & 0x80000000u ) && depth < 4; depth++ ) {
				if ( !Entry( e & 0x7fffffffu, 0, e ) ) {
					return false;
				}
			}
			if ( ( e & 0x80000000u ) || !EXE_ICON_FITS( base + e, 8 ) ) {
				return false;
			}
			bytes = r->U32( base + e + 4 );
			return secs.Offset( r->U32( base + e ), offset ) && EXE_ICON_FITS( offset, bytes );
		}
	} res = { &r, resBase, size };

	// RT_GROUP_ICON (14): 6-byte header + 14-byte entries naming RT_ICON (3) ids
	unsigned int group, groupBytes;
	if ( !res.Data( 14, 0, group, groupBytes, sections ) || groupBytes < 6 ) {
		return false;
	}
	const unsigned int count = r.U16( group + 4 );
	unsigned int bestId = 0, bestSize = 0, bestBits = 0;
	for ( unsigned int i = 0; i < count && 6 + ( i + 1 ) * 14 <= groupBytes; i++ ) {
		const unsigned int e = group + 6 + i * 14;
		const unsigned int w = d[e] ? d[e] : 256;
		const unsigned int bits = r.U16( e + 6 );
		if ( ( bits != 32 && bits != 24 ) || w > 256 ) {
			continue;
		}
		// 32-bit over 24-bit, then the largest
		if ( bits > bestBits || ( bits == bestBits && w > bestSize ) ) {
			bestSize = w;
			bestBits = bits;
			bestId = r.U16( e + 12 );
		}
	}
	unsigned int icon, iconBytes;
	if ( bestId == 0 || !res.Data( 3, bestId, icon, iconBytes, sections ) || iconBytes < 40 ) {
		return false;
	}

	// BITMAPINFOHEADER: height covers the colour rows plus the AND mask
	const int w = (int)r.U32( icon + 4 );
	const int h = (int)r.U32( icon + 8 ) / 2;
	const unsigned int headerSize = r.U32( icon );
	const unsigned int bpp = r.U16( icon + 14 );
	if ( headerSize < 40 || w <= 0 || w > 256 || h <= 0 || h > 256 || ( bpp != 32 && bpp != 24 ) || r.U32( icon + 16 ) != 0 ) {
		return false;	// PNG-compressed, palettised, or not a plain DIB
	}
	const unsigned int colourStride = ( ( (unsigned int)w * bpp + 31 ) / 32 ) * 4;	// rows padded to 4 bytes
	const unsigned int colourBytes = colourStride * (unsigned int)h;
	const unsigned int maskStride = ( ( w + 31 ) / 32 ) * 4;
	if ( headerSize + colourBytes > iconBytes ) {
		return false;
	}
	const bool haveMask = headerSize + colourBytes + maskStride * h <= iconBytes;
	const byte *colour = d.Ptr() + icon + headerSize;
	const byte *mask = colour + colourBytes;

	rgba.SetNum( w * h * 4 );
	bool anyAlpha = false;
	const int pixelBytes = (int)bpp / 8;
	for ( int y = 0; y < h; y++ ) {
		const byte *src = colour + ( h - 1 - y ) * colourStride;	// DIB rows are bottom-up
		byte *dst = rgba.Ptr() + y * w * 4;
		for ( int x = 0; x < w; x++ ) {
			const byte *px = src + x * pixelBytes;
			dst[x * 4 + 0] = px[2];
			dst[x * 4 + 1] = px[1];
			dst[x * 4 + 2] = px[0];
			dst[x * 4 + 3] = bpp == 32 ? px[3] : 0;
			anyAlpha |= bpp == 32 && px[3] != 0;
		}
	}
	// a 24-bit icon, or an old-style 32-bit one with an empty alpha channel: transparency from the AND mask
	if ( !anyAlpha ) {
		for ( int y = 0; y < h; y++ ) {
			const byte *m = mask + ( h - 1 - y ) * maskStride;
			for ( int x = 0; x < w; x++ ) {
				const bool transparent = haveMask && ( m[x >> 3] & ( 0x80 >> ( x & 7 ) ) );
				rgba[( y * w + x ) * 4 + 3] = transparent ? 0 : 255;
			}
		}
	}
	#undef EXE_ICON_FITS

	width = w;
	height = h;
	return true;
}

static void SetSDLIcon()
{
	// DUDE: a title with its own program icon (Quake 4, GitHub #19) takes it from the
	// retail executable in the player's install; anything missing -> the Doom 3 icon
	const char *iconExe = GameTitle::Get().iconExe;
	const char *basePath = cvarSystem->GetCVarString( "fs_basepath" );
	if ( iconExe != NULL && basePath != NULL && basePath[0] != '\0' ) {
		idStr exe = basePath;
		exe.AppendPath( iconExe );
		idStr lower = basePath;
		idStr lowerName = iconExe;
		lowerName.ToLower();
		lower.AppendPath( lowerName );

		idList<byte> rgba;
		int width, height;
		if ( LoadExeIcon( exe.c_str(), rgba, width, height ) || LoadExeIcon( lower.c_str(), rgba, width, height ) ) {
			common->Printf( "Window icon: %dx%d from %s\n", width, height, iconExe );
			SetSDLIconRGBA( rgba.Ptr(), width, height );
			return;
		}
		common->Printf( "Window icon: no 24 or 32-bit program icon in %s/%s, using DUDE's own\n", basePath, iconExe );
	}

	#include "doom_icon.h" // contains the struct d3_icon
	SetSDLIconRGBA( d3_icon.pixel_data, d3_icon.width, d3_icon.height );
}

#if !SDL_VERSION_ATLEAST(3, 0, 0)
/*
===================
GLimp_ClosestFullscreenMode

SDL2: build a fully-specified SDL_DisplayMode for a real-fullscreen window, snapped to
the closest mode the display actually offers. Passing SDL_SetWindowDisplayMode() a mode
with only w/h set (refresh_rate == 0) makes SDL pick the driver's *default* mode for that
size — commonly 60 Hz even on a 144 Hz panel, which forces the whole engine to 60 Hz.
SDL_GetClosestDisplayMode() instead scans the real mode list: displayHz (r_displayRefresh)
is honored when non-zero, and 0 defaults to the desktop refresh, which is what a high-
refresh user expects. Falls back to the bare w/h request if no mode matches.
===================
*/
static SDL_DisplayMode GLimp_ClosestFullscreenMode( int w, int h, int displayHz, int displayIndex ) {
	SDL_DisplayMode want = {};
	want.w = w;
	want.h = h;
	want.refresh_rate = displayHz;			// 0 -> SDL treats as the desktop refresh
	SDL_DisplayMode closest = {};
	if ( SDL_GetClosestDisplayMode( displayIndex, &want, &closest ) != NULL ) {
		return closest;
	}
	return want;							// no match: keep at least the resolution
}
#endif // SDL2

#ifdef DHEWM3_VULKAN

#if SDL_VERSION_ATLEAST(3, 0, 0)
  #include <SDL3/SDL_vulkan.h>
#elif SDL_VERSION_ATLEAST(2, 0, 0)
  #include <SDL_vulkan.h>
#endif

/*
===================
GLimp_VulkanProbe

Phase 4 M0 scaffolding (docs/vulkan-backend.md): prove SDL can create a
Vulkan-capable window (no SDL_WINDOW_OPENGL, no GL context, loads the Vulkan
library) and hand us the instance extension list, without touching the GL path.
At M1 this grows into the real window bring-up: the game window itself is
created with SDL_WINDOW_VULKAN and qgl loading is skipped.
===================
*/
bool GLimp_VulkanProbe( void ) {
#if SDL_VERSION_ATLEAST(2, 0, 0)
	assert( SDL_WasInit( SDL_INIT_VIDEO ) );

	// creating the window is the real test: it loads the Vulkan library and
	// verifies the video driver can do Vulkan surfaces at all
#if SDL_VERSION_ATLEAST(3, 0, 0)
	SDL_Window *probe = SDL_CreateWindow( "dude-vulkan-probe", 64, 64,
	                                      SDL_WINDOW_VULKAN | SDL_WINDOW_HIDDEN );
#else
	SDL_Window *probe = SDL_CreateWindow( "dude-vulkan-probe",
	                                      SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED,
	                                      64, 64, SDL_WINDOW_VULKAN | SDL_WINDOW_HIDDEN );
#endif
	if ( probe == NULL ) {
		common->Warning( "Vulkan probe: SDL can't create a Vulkan-capable window: %s", SDL_GetError() );
		return false;
	}

	bool ok = false;
#if SDL_VERSION_ATLEAST(3, 0, 0)
	Uint32 extCount = 0;
	const char * const * exts = SDL_Vulkan_GetInstanceExtensions( &extCount );
	if ( exts != NULL ) {
		ok = true;
		common->Printf( "Vulkan probe: window OK, %u instance extensions:\n", (unsigned)extCount );
		for ( Uint32 i = 0; i < extCount; i++ ) {
			common->Printf( "  %s\n", exts[i] );
		}
	}
#else
	unsigned int extCount = 0;
	if ( SDL_Vulkan_GetInstanceExtensions( probe, &extCount, NULL ) ) {
		const char *exts[32] = {};
		unsigned int n = extCount < 32 ? extCount : 32;
		if ( SDL_Vulkan_GetInstanceExtensions( probe, &n, exts ) ) {
			ok = true;
			common->Printf( "Vulkan probe: window OK, %u instance extensions:\n", extCount );
			for ( unsigned int i = 0; i < n; i++ ) {
				common->Printf( "  %s\n", exts[i] );
			}
		}
	}
#endif
	if ( !ok ) {
		common->Warning( "Vulkan probe: SDL_Vulkan_GetInstanceExtensions failed: %s", SDL_GetError() );
	}

	SDL_DestroyWindow( probe );
	return ok;
#else // SDL1.2
	common->Warning( "Vulkan probe: the SDL 1.2 build has no Vulkan support" );
	return false;
#endif
}

#endif // DHEWM3_VULKAN

/*
===================
GLimp_Init
===================
*/
// DUDE Phase 4: true while the live window is a Vulkan one (no GL context) —
// gates the GL-only paths below (swap, gamma ramp, swap interval, ImGui-on-GL)
static bool windowIsVulkan = false;

/*
===================
GLimp_DisplayKey
===================
*/
idStr GLimp_DisplayKey( const char *sdlDisplayName ) {
	idStr key;
	for ( const char *c = sdlDisplayName ? sdlDisplayName : ""; *c; c++ ) {
		if ( *c != '"' ) {
			key += *c;
		}
	}
	key.StripLeading( ' ' );
	key.StripTrailingWhitespace();
	return key;
}

/*
===================
GLimp_PinnedDisplay

The display index of the monitor picked in the settings (r_fullscreenDisplay), or -1 = none:
(displayNames: GLimp_DisplayKey of each display)
auto, or the picked monitor is not connected. r_fullscreenDisplayName finds the monitor again
when the display order changed; a monitor that is not connected leaves both cvars alone, so it
wins again once it is back.
===================
*/
static int GLimp_PinnedDisplay( const idStrList& displayNames ) {
	const int want = r_fullscreenDisplay.GetInteger();
	if ( want < 0 ) {
		return -1;
	}
	const idStr name = GLimp_DisplayKey( r_fullscreenDisplayName.GetString() );
	if ( name.IsEmpty() ) {
		// picked before the name was stored: the index alone, and remember whose it is
		if ( want < displayNames.Num() ) {
			r_fullscreenDisplayName.SetString( displayNames[want] );
			return want;
		}
		common->Warning( "r_fullscreenDisplay %d is not connected (%d displays); using the mouse cursor's display\n",
		                 want, displayNames.Num() );
		return -1;
	}
	if ( want < displayNames.Num() && displayNames[want] == name ) {
		return want;
	}
	for ( int j = 0; j < displayNames.Num(); j++ ) {
		if ( displayNames[j] == name ) {
			common->Printf( "Monitor \"%s\" is display %d now (was %d)\n", name.c_str(), j, want );
			r_fullscreenDisplay.SetInteger( j );
			return j;
		}
	}
	common->Warning( "Monitor \"%s\" (r_fullscreenDisplay %d) is not connected; using the mouse cursor's display\n",
	                 name.c_str(), want );
	return -1;
}

bool GLimp_Init(glimpParms_t parms) {
	common->Printf("Initializing OpenGL subsystem\n");

	assert(SDL_WasInit(SDL_INIT_VIDEO));

	windowIsVulkan = false;
#ifdef DHEWM3_VULKAN
	windowIsVulkan = parms.vulkan;
#endif

	// DUDE Phase 4: Vulkan mode reuses the whole window machinery (display
	// pick, fullscreen modes, HighDPI) but asks for a Vulkan-capable window
	// and never creates a GL context — presentation is the backend's
	// swapchain. The SDL_GL_SetAttribute calls further down are inert without
	// the OPENGL flag, so they need no guards of their own.
	My_SDL_WindowFlags flags = windowIsVulkan ? SDL_WINDOW_VULKAN : SDL_WINDOW_OPENGL;

	if (parms.fullScreen == 1)
	{
#if SDL_VERSION_ATLEAST(3, 0, 0)
		// in SDL3 windows with SDL_WINDOW_FULLSCREEN set are fullscreen-desktop by default
		// and for exclusive fullscreen SDL_SetWindowFullscreenMode() must be called
		// after creating the window, so only set the flag if we want fullscreen-desktop mode
		if(parms.fullScreen && parms.fullScreenDesktop) {
			flags |= SDL_WINDOW_FULLSCREEN;
		}
#elif SDL_VERSION_ATLEAST(2, 0, 0)
		flags |= parms.fullScreenDesktop ? SDL_WINDOW_FULLSCREEN_DESKTOP : SDL_WINDOW_FULLSCREEN;
#else // SDL1.2
		flags |= SDL_WINDOW_FULLSCREEN;
#endif

	}

	r_windowResizable.ClearModified();
#if SDL_VERSION_ATLEAST(2, 0, 0)
	flags |= SDL_WINDOW_ALLOW_HIGHDPI;

	if ( r_windowResizable.GetBool() ) {
		flags |= SDL_WINDOW_RESIZABLE;
	}

	/* Doom3 has the nasty habit of modifying the default framebuffer's alpha channel and then
	 * relying on those modifications in blending operations (using GL_DST_(ONE_MINUS_)ALPHA).
	 * So far that hasn't been much of a problem, because Windows, macOS, X11 etc
	 * just ignore the alpha chan (unless maybe you explicitly tell a window it should be transparent).
	 * Unfortunately, Wayland by default *does* use the alpha channel, which often leads to
	 * rendering bugs (the window is partly transparent or very white in areas with low alpha).
	 * Mesa introduced an EGL extension that's supposed to fix that (EGL_EXT_present_opaque)
	 * and newer SDL2 versions use it by default (in the Wayland backend).
	 * Unfortunately, the implementation of that extension was broken (at least in Mesa before 24.1),
	 * seems like they just give you a visual without any alpha chan - which doesn't
	 * work for Doom3, as it needs a functioning alpha chan for blending operations, see above.
	 * See also: https://gitlab.freedesktop.org/mesa/mesa/-/issues/5886
	 *
	 * So to make sure DUDE (finally) works as expected on Wayland, we tell SDL2 to
	 * allow transparency and then fill the alpha-chan ourselves in RB_SwapBuffers()
	 * (unless the user disables that with r_fillWindowAlphaChan 0)
	 *
	 * NOTE: This bug is fixed in Mesa 24.1 and newer, and doesn't seem to occur with recent
	 *       NVIDIA drivers either, so for SDL3 (which should be mostly used with current drivers/mesa)
	 *       I don't enable this hack by default. If r_fillWindowAlphaChan == 1, it's enabled
	 *       when creating the window, though.
	 */
  #ifdef SDL_HINT_VIDEO_EGL_ALLOW_TRANSPARENCY
	SDL_SetHint(SDL_HINT_VIDEO_EGL_ALLOW_TRANSPARENCY, "1");
  #elif SDL_MAJOR_VERSION == 2 // little hack so this works if the SDL2 version used for building is older than runtime version
	SDL_SetHint("SDL_VIDEO_EGL_ALLOW_TRANSPARENCY", "1");
  #endif
#endif

	int colorbits = 24;
	int depthbits = 24;
	int stencilbits = 8;

	for (int i = 0; i < 16; i++) {

		int multisamples = parms.multiSamples;

		// 0 - default
		// 1 - minus colorbits
		// 2 - minus depthbits
		// 3 - minus stencil
		if ((i % 4) == 0 && i) {
			// one pass, reduce
			switch (i / 4) {
			case 2 :
				if (colorbits == 24)
					colorbits = 16;
				break;
			case 1 :
				if (depthbits == 24)
					depthbits = 16;
				else if (depthbits == 16)
					depthbits = 8;
			case 3 :
				if (stencilbits == 24)
					stencilbits = 16;
				else if (stencilbits == 16)
					stencilbits = 8;
			}
		}

		int tcolorbits = colorbits;
		int tdepthbits = depthbits;
		int tstencilbits = stencilbits;

		if ((i % 4) == 3) {
			// reduce colorbits
			if (tcolorbits == 24)
				tcolorbits = 16;
		}

		if ((i % 4) == 2) {
			// reduce depthbits
			if (tdepthbits == 24)
				tdepthbits = 16;
			else if (tdepthbits == 16)
				tdepthbits = 8;
		}

		if ((i % 4) == 1) {
			// reduce stencilbits
			if (tstencilbits == 24)
				tstencilbits = 16;
			else if (tstencilbits == 16)
				tstencilbits = 8;
			else
				tstencilbits = 0;
		}

		int channelcolorbits = 4;
		if (tcolorbits == 24)
			channelcolorbits = 8;

		int talphabits = channelcolorbits;

try_again:

		SDL_GL_SetAttribute(SDL_GL_RED_SIZE, channelcolorbits);
		SDL_GL_SetAttribute(SDL_GL_GREEN_SIZE, channelcolorbits);
		SDL_GL_SetAttribute(SDL_GL_BLUE_SIZE, channelcolorbits);
		SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
		SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, tdepthbits);
		SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, tstencilbits);

		SDL_GL_SetAttribute(SDL_GL_ALPHA_SIZE, talphabits);

		SDL_GL_SetAttribute(SDL_GL_STEREO, parms.stereo ? 1 : 0);

		SDL_GL_SetAttribute(SDL_GL_MULTISAMPLEBUFFERS, (multisamples > 1) ? 1 : 0);
		SDL_GL_SetAttribute(SDL_GL_MULTISAMPLESAMPLES, multisamples);

		// DUDE: GL 3.3 core context for the opengl3 backend; explicitly reset
		// to legacy defaults otherwise so vid_restart can switch back
		if ( parms.coreProfile ) {
			common->Printf( "Requesting an OpenGL 3.3 Core context (r_graphicsAPI opengl3)\n" );
			SDL_GL_SetAttribute( SDL_GL_CONTEXT_MAJOR_VERSION, 3 );
			SDL_GL_SetAttribute( SDL_GL_CONTEXT_MINOR_VERSION, 3 );
			SDL_GL_SetAttribute( SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE );
		} else {
			// SDL's defaults: 2.1 compatibility
			SDL_GL_SetAttribute( SDL_GL_CONTEXT_MAJOR_VERSION, 2 );
			SDL_GL_SetAttribute( SDL_GL_CONTEXT_MINOR_VERSION, 1 );
			SDL_GL_SetAttribute( SDL_GL_CONTEXT_PROFILE_MASK, 0 );
		}

#if SDL_VERSION_ATLEAST(2, 0, 0) // SDL2 and SDL3 window creation

		if ( r_glDebugContext.GetBool() ) {
			common->Printf( "Requesting an OpenGL Debug Context (r_glDebugContext is enabled)\n" );
			SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, SDL_GL_CONTEXT_DEBUG_FLAG);
		}

		if ( parms.fullScreen && parms.fullScreenDesktop ) {
			common->Printf( "Will create a pseudo-fullscreen window at the current desktop resolution\n" );
		} else {
			const char* windowMode = parms.fullScreen ? "fullscreen-" : "";
			common->Printf("Will create a %swindow with resolution %dx%d (r_mode = %d)\n",
						   windowMode, parms.width, parms.height, r_mode.GetInteger());
		}

		Uint32 selectedDisplay = 0;
		bool displayPinned = false;
	#if SDL_VERSION_ATLEAST(2, 0, 4)
		// put the window on the monitor picked in the settings, else on the display the
		// mousecursor currently is on
		{
			idStrList displayNames;
		#if SDL_VERSION_ATLEAST(3, 0, 0)
			float x, y;
			int numDisplays = 0;
			SDL_DisplayID* displayIDs = SDL_GetDisplays(&numDisplays);
		#else // SDL2
			int numDisplays = SDL_GetNumVideoDisplays();
			int x, y;
		#endif

			SDL_GetGlobalMouseState(&x, &y);

			common->Printf("SDL detected %d displays: \n", numDisplays);
			bool found = false;
			for ( int j=0; j<numDisplays; ++j ) {
				SDL_Rect rect;
		#if SDL_VERSION_ATLEAST(3, 0, 0)
				SDL_DisplayID displayId_x = displayIDs[j];
				const char* displayName = SDL_GetDisplayName( displayId_x );
		#else
				const char* displayName = SDL_GetDisplayName( j );
		#endif
				displayNames.Append( GLimp_DisplayKey( displayName ) );
		#if SDL_VERSION_ATLEAST(3, 0, 0)
				int numModes = 0;
				SDL_DisplayMode** modes = SDL_GetFullscreenDisplayModes(displayId_x, &numModes);
				common->Printf( " Display %d (ID %u) has the following modes:\n", j, displayId_x );
				for ( int dmIdx=0; dmIdx < numModes; ++dmIdx ) {
					SDL_DisplayMode* mode = modes[dmIdx];
					common->Printf( " - %d x %d @ %g Hz, density %g \n", mode->w, mode->h, mode->refresh_rate, mode->pixel_density );
				}
				SDL_free( modes );
				if ( SDL_GetDisplayBounds(displayId_x, &rect) ) {
					common->Printf("  Currently: %dx%d at (%d, %d) to (%d, %d)\n", rect.w, rect.h,
					               rect.x, rect.y, rect.x+rect.w, rect.y+rect.h);
		#else // SDL2
				int displayId_x = j;
				if (SDL_GetDisplayBounds(displayId_x, &rect) == 0) {
					// include the desktop refresh so mixed-rate multi-monitor users can tell
					// which index is their high-refresh panel (see r_fullscreenDisplay)
					SDL_DisplayMode ddm = {};
					int ddHz = ( SDL_GetDesktopDisplayMode(j, &ddm) == 0 ) ? ddm.refresh_rate : 0;
					common->Printf(" %d: %dx%d at (%d, %d) to (%d, %d) @ %d Hz\n", j, rect.w, rect.h,
					               rect.x, rect.y, rect.x+rect.w, rect.y+rect.h, ddHz);
		#endif
					if ( !found && x >= rect.x && x < rect.x + rect.w
						&& y >= rect.y && y < rect.y + rect.h )
					{
						selectedDisplay = j;
						found = true;
					}
				}
			}
			// explicit monitor (r_fullscreenDisplay + r_fullscreenDisplayName, the settings'
			// Monitor picker): the window opens there wherever the mouse is, so a mixed-refresh
			// multi-monitor user can force their high-refresh panel instead of a 60 Hz primary
			// display. The mouse cursor's display is only used when no monitor is picked or
			// the picked one is not connected.
			const int pinned = GLimp_PinnedDisplay( displayNames );
			if ( pinned >= 0 ) {
				selectedDisplay = pinned;
				displayPinned = true;
			}

		#if SDL_VERSION_ATLEAST(3, 0, 0)
			if(displayIDs != NULL) {
				SDL_DisplayID displayID = displayIDs[selectedDisplay];
				common->Printf("Will use display %u (%u)%s.\n", selectedDisplay, displayID,
				               displayPinned ? " (forced by r_fullscreenDisplay)" : " (mouse cursor's display)");
				selectedDisplay = displayID;
				SDL_free(displayIDs);
			}
		#else // SDL2
			common->Printf("Will use display %u%s.\n", selectedDisplay,
			               displayPinned ? " (forced by r_fullscreenDisplay)" : " (mouse cursor's display)");
		#endif
		}
	#endif // SDL_VERSION_ATLEAST(2, 0, 4)

		// a picked monitor gets an explicit position: with an "undefined" one SDL leaves the
		// placement to the window manager, which (xfwm, KWin, ...) opens new windows on the
		// monitor the mouse is on - and a fullscreen window goes fullscreen where it was placed
		const int windowPos = displayPinned ? SDL_WINDOWPOS_CENTERED_DISPLAY(selectedDisplay)
		                                    : SDL_WINDOWPOS_UNDEFINED_DISPLAY(selectedDisplay);

	#if SDL_VERSION_ATLEAST(3, 0, 0)
		SDL_PropertiesID props = SDL_CreateProperties();
		SDL_SetStringProperty(props, SDL_PROP_WINDOW_CREATE_TITLE_STRING, ENGINE_VERSION);
		SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_X_NUMBER, windowPos);
		SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_Y_NUMBER, windowPos);
		SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, parms.width);
		SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, parms.height);
		SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_FLAGS_NUMBER, flags);

		// See above for the big comment about Wayland and alpha channels.
		// When using SDL3 I assume that people usually won't be affected by this bug,
		// because it's fixed in recent Mesa versions (and also works with the NVIDIA driver).
		// However, with `r_fillWindowAlphaChan 1` its usage can still be enforced
		// on Unix-like platforms (I don't think there's a point in this on Windows or Mac)
	  #if defined(__unix__) && !defined(__APPLE__)
		if ( cvarSystem->GetCVarInteger( "r_fillWindowAlphaChan" ) == 1 ) {
			SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_TRANSPARENT_BOOLEAN, true);
		}
	  #endif

		window = SDL_CreateWindowWithProperties(props);
		SDL_DestroyProperties(props);
		if (window == NULL) {
			common->Warning("Couldn't set GL mode %d/%d/%d with %dx MSAA: %s",
							channelcolorbits, tdepthbits, tstencilbits, multisamples, SDL_GetError());

			// before trying to reduce color channel size or whatever, first try reducing MSAA, if possible
			if (multisamples > 1) {
				multisamples = (multisamples <= 2) ? 0 : (multisamples/2);

				// using goto because enhancing that logic which reduces attributes
				// based on i (so it'd first try reducing MSAA) would be too painful
				goto try_again;
			}

			continue;
		} else {
			// creating the window succeeded, so adjust r_multiSamples to the value that was actually used
			parms.multiSamples = multisamples;
			r_multiSamples.SetInteger(multisamples);
		}

		// handle exclusive fullscreen mode (windowed mode and fullscreen
		//  desktop were set when creating the window)
		// TODO: just call GLimp_SetScreenParms() ?
		if (parms.fullScreen && !parms.fullScreenDesktop) {
			SDL_DisplayID displayID = SDL_GetDisplayForWindow( window );
			SDL_DisplayMode mode = {};
			if ( SDL_GetClosestFullscreenDisplayMode(displayID, parms.width, parms.height,
			                                         parms.displayHz, true, &mode) )
			{
				if ( ! SDL_SetWindowFullscreenMode(window, &mode) ) {
					common->Warning("Can't set window fullscreen mode: %s\n", SDL_GetError());
					SDL_DestroyWindow(window);
					window = NULL;
					return false; // trying other color depth etc is unlikely to help with this issue
				}

				if ( ! SDL_SetWindowFullscreen(window, true) ) {
					common->Warning("Can't switch window to fullscreen mode: %s\n", SDL_GetError());
					SDL_DestroyWindow(window);
					window = NULL;
					return false; // trying other color depth etc is unlikely to help with this issue
				}
			} else {
				common->Warning("Can't get display mode: %s\n", SDL_GetError());
				SDL_DestroyWindow(window);
				window = NULL;
				return false; // trying other color depth etc is unlikely to help with this issue
			}
		}

		if ( ! SDL_SyncWindow(window) ) {
			common->Warning("SDL_SyncWindow() failed: %s\n", SDL_GetError());
			SDL_DestroyWindow(window);
			window = NULL;
			return false; // trying other color depth etc is unlikely to help with this issue
		}

	#else // SDL2
		window = SDL_CreateWindow(ENGINE_VERSION, windowPos, windowPos,
									parms.width, parms.height, flags);

		if (!window) {
			common->Warning("Couldn't set GL mode %d/%d/%d with %dx MSAA: %s",
							channelcolorbits, tdepthbits, tstencilbits, multisamples, SDL_GetError());

			// before trying to reduce color channel size or whatever, first try reducing MSAA, if possible
			if(multisamples > 1) {
				multisamples = (multisamples <= 2) ? 0 : (multisamples/2);

				// using goto because enhancing that logic which reduces attributes
				// based on i (so it'd first try reducing MSAA) would be too painful
				goto try_again;
			}

			continue;
		} else {
			// creating the window succeeded, so adjust r_multiSamples to the value that was actually used
			parms.multiSamples = multisamples;
			r_multiSamples.SetInteger(multisamples);
		}

		// A real-fullscreen window is created at SDL's default mode for the resolution
		// (often 60 Hz); pin it to the closest mode honoring the requested/desktop refresh
		// so a 144 Hz panel isn't dropped to 60 Hz. Harmless if the closest mode is the
		// same one SDL already chose.
		if ((flags & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_FULLSCREEN_DESKTOP)) == SDL_WINDOW_FULLSCREEN)
		{
			SDL_DisplayMode fsmode = GLimp_ClosestFullscreenMode( parms.width, parms.height,
			                                                      parms.displayHz, selectedDisplay );
			SDL_SetWindowDisplayMode( window, &fsmode );
		}

		/* Check if we're really in the requested display mode. There is
		   (or was) an SDL bug were SDL switched into the wrong mode
		   without giving an error code. See the bug report for details:
		   https://bugzilla.libsdl.org/show_bug.cgi?id=4700 */
		if ((flags & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_FULLSCREEN_DESKTOP)) == SDL_WINDOW_FULLSCREEN)
		{
			SDL_DisplayMode real_mode;
			if (SDL_GetWindowDisplayMode(window, &real_mode) != 0)
			{
				SDL_DestroyWindow(window);
				window = NULL;
				common->Warning("Can't get display mode: %s\n", SDL_GetError());
				return false; // trying other color depth etc is unlikely to help with this issue
			}
			if ((real_mode.w != parms.width) || (real_mode.h != parms.height))
			{
				common->Warning("Current display mode isn't requested display mode\n");
				common->Warning("Likely SDL bug #4700, trying to work around it..\n");
				int dIdx = SDL_GetWindowDisplayIndex(window);
				if(dIdx != selectedDisplay) {
					common->Warning("Window's display index is %d, but we wanted %d!\n", dIdx, selectedDisplay);
				}

				/* Mkay, try to hack around that. */
				SDL_DisplayMode wanted_mode = GLimp_ClosestFullscreenMode( parms.width, parms.height,
				                                                           parms.displayHz, selectedDisplay );

				if (SDL_SetWindowDisplayMode(window, &wanted_mode) != 0)
				{
					SDL_DestroyWindow(window);
					window = NULL;

					common->Warning("Can't force resolution to %ix%i: %s\n", parms.width, parms.height, SDL_GetError());

					return false; // trying other color depth etc is unlikely to help with this issue
				}

				/* The SDL doku says, that SDL_SetWindowSize() shouldn't be
				   used on fullscreen windows. But at least in my test with
				   SDL 2.0.9 the subsequent SDL_GetWindowDisplayMode() fails
				   if I don't call it. */
				SDL_SetWindowSize(window, wanted_mode.w, wanted_mode.h);

				if (SDL_GetWindowDisplayMode(window, &real_mode) != 0)
				{
					SDL_DestroyWindow(window);
					window = NULL;

					common->Warning("Can't get display mode: %s\n", SDL_GetError());

					return false; // trying other color depth etc is unlikely to help with this issue
				}

				if ((real_mode.w != parms.width) || (real_mode.h != parms.height))
				{
					SDL_DestroyWindow(window);
					window = NULL;

					common->Warning("Still in wrong display mode: %ix%i instead of %ix%i\n",
					                real_mode.w, real_mode.h, parms.width, parms.height);

					return false; // trying other color depth etc is unlikely to help with this issue
				}
				common->Warning("Now we have the requested resolution (%d x %d)\n", parms.width, parms.height);
			}
		}
	#endif // SDL2

		if ( windowIsVulkan ) {
			// DUDE Phase 4: no GL context; the Vulkan backend owns presentation
			// and reads r_swapInterval itself (present mode). ClearModified so
			// the GL swap-interval poll doesn't fire on the dead path.
			context = NULL;
			r_swapInterval.ClearModified();
		} else {
			context = SDL_GL_CreateContext(window);

			GLimp_SetSwapInterval( r_swapInterval.GetInteger() );
			r_swapInterval.ClearModified();
		}

		// for HighDPI, window size and drawable size can differ
		GLimp_UpdateWindowSize();

		SetSDLIcon(); // for SDL2  this must be done after creating the window

		// TODO: also check for fullscreen-desktop?
		glConfig.isFullscreen = (SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN) != 0;
		const char* fsStr = glConfig.isFullscreen ? "fullscreen " : "";
		if ( (int)glConfig.winWidth != glConfig.vidWidth ) {
			common->Printf( "Got a HighDPI %swindow with physical resolution %d x %d and virtual resolution %g x %g\n",
							fsStr, glConfig.vidWidth, glConfig.vidHeight, glConfig.winWidth, glConfig.winHeight );
		} else {
			common->Printf( "Got a %swindow with resolution %g x %g\n", fsStr, glConfig.winWidth, glConfig.winHeight );
		}
#else // SDL1.2 window creation
		SDL_WM_SetCaption(ENGINE_VERSION, ENGINE_VERSION);

		SetSDLIcon(); // for SDL1.2  this must be done before creating the window

		if (SDL_GL_SetAttribute(SDL_GL_SWAP_CONTROL, r_swapInterval.GetInteger()) < 0)
			common->Warning("SDL_GL_SWAP_CONTROL not supported");

		if ( r_glDebugContext.GetBool() ) {
			common->Warning( "r_glDebugContext is set, but not supported by SDL1.2!\n" );
		}

		r_swapInterval.ClearModified();

		window = SDL_SetVideoMode(parms.width, parms.height, colorbits, flags);
		if (!window) {
			common->DPrintf("Couldn't set GL mode %d/%d/%d: %s",
							channelcolorbits, tdepthbits, tstencilbits, SDL_GetError());

			// before trying to reduce color channel size or whatever, first try reducing MSAA, if possible
			if(multisamples > 1) {
				multisamples = (multisamples <= 2) ? 0 : (multisamples/2);

				// using goto because enhancing that logic which reduces attributes
				// based on i (so it'd first try reducing MSAA) would be too painful
				goto try_again;
			}

			continue;
		} else {
			// creating the window succeeded, so adjust r_multiSamples to the value that was actually used
			parms.multiSamples = multisamples;
			r_multiSamples.SetInteger(multisamples);
		}

		glConfig.vidWidth = window->w;
		glConfig.vidHeight = window->h;

		glConfig.isFullscreen = (window->flags & SDL_FULLSCREEN) == SDL_FULLSCREEN;
#endif

#if defined(_WIN32) && defined(ID_ALLOW_TOOLS)

#if ! SDL_VERSION_ATLEAST(2, 0, 0)
	#error "DUDE only supports the tools with SDL2, not SDL1!"
#endif

		// The tools are Win32 specific.  If building the tools
		// then we know we are win32 and we have to include this
		// config to get the editors to work.

#if SDL_VERSION_ATLEAST(3, 0, 0)
		HWND hwnd = (HWND)SDL_GetPointerProperty(SDL_GetWindowProperties(window), SDL_PROP_WINDOW_WIN32_HWND_POINTER, NULL);
		HDC hdc = (HDC)SDL_GetPointerProperty(SDL_GetWindowProperties(window), SDL_PROP_WINDOW_WIN32_HDC_POINTER, NULL);
		if ( hwnd && hdc ) {
			win32.hWnd = hwnd;
			win32.hDC = hdc;
#else // SDL2
		// Get the HWND for later use.
		SDL_SysWMinfo sdlinfo;
		SDL_version sdlver;
		SDL_VERSION(&sdlver);
		sdlinfo.version = sdlver;
		if (SDL_GetWindowWMInfo(window, &sdlinfo) && sdlinfo.subsystem == SDL_SYSWM_WINDOWS) {
			win32.hWnd = sdlinfo.info.win.window;
			win32.hDC = sdlinfo.info.win.hdc;
#endif
			// NOTE: hInstance is set in main()
			win32.hGLRC = qwglGetCurrentContext();

			int pfIdx = GetPixelFormat(win32.hDC);
			PIXELFORMATDESCRIPTOR src = {};
			if (DescribePixelFormat(win32.hDC, pfIdx, sizeof(PIXELFORMATDESCRIPTOR), &win32.pfd) == 0)
			{
				common->Warning("DescribePixelFormat() failed: %d!\n", GetLastError());
				PIXELFORMATDESCRIPTOR src =
				{
					sizeof(PIXELFORMATDESCRIPTOR),	// size of this pfd
					1,								// version number
					PFD_DRAW_TO_WINDOW |			// support window
					PFD_SUPPORT_OPENGL |			// support OpenGL
					PFD_DOUBLEBUFFER,				// double buffered
					PFD_TYPE_RGBA,					// RGBA type
					32,								// 32-bit color depth
					0, 0, 0, 0, 0, 0,				// color bits ignored
					8,								// 8 bit destination alpha
					0,								// shift bit ignored
					0,								// no accumulation buffer
					0, 0, 0, 0, 					// accum bits ignored
					24,								// 24-bit z-buffer
					8,								// 8-bit stencil buffer
					0,								// no auxiliary buffer
					PFD_MAIN_PLANE,					// main layer
					0,								// reserved
					0, 0, 0							// layer masks ignored
				};
				memcpy(&win32.pfd, &src, sizeof(PIXELFORMATDESCRIPTOR));
			}
			
			win32.piAttribIList = NULL;

			win32.wglGetPixelFormatAttribivARB = (BOOL(WINAPI*)(HDC,int,int,UINT,const int*,int*))SDL_GL_GetProcAddress("wglGetPixelFormatAttribivARB");
			win32.wglChoosePixelFormatARB = (BOOL(WINAPI*)(HDC,const int*,const FLOAT*,UINT,int*piFormats,UINT*))SDL_GL_GetProcAddress("wglChoosePixelFormatARB");

			if(win32.wglGetPixelFormatAttribivARB != NULL && win32.wglChoosePixelFormatARB != NULL) {
				const int queryAttributes[] = {
					// equivalents of all the SDL_GL_* attributes we set above (and ones set implicitly)
					WGL_DRAW_TO_WINDOW_ARB,
					WGL_RED_BITS_ARB,
					WGL_GREEN_BITS_ARB,
					WGL_BLUE_BITS_ARB,
					WGL_ALPHA_BITS_ARB,
					WGL_DOUBLE_BUFFER_ARB,
					WGL_DEPTH_BITS_ARB,
					WGL_STENCIL_BITS_ARB,
					// WGL_ACCUM_*_BITS_ARB - not used
					WGL_STEREO_ARB,
					WGL_SAMPLE_BUFFERS_ARB,
					WGL_SAMPLES_ARB,
					// WGL_FRAMEBUFFER_SRGB_CAPABLE_ARB - not used
					WGL_ACCELERATION_ARB,
				};
				enum { NUM_ATTRIBUTES = sizeof(queryAttributes)/sizeof(queryAttributes[0]) };
				int queryResults[NUM_ATTRIBUTES] = {};
				
				win32.wglGetPixelFormatAttribivARB(win32.hDC, pfIdx, PFD_MAIN_PLANE, NUM_ATTRIBUTES, queryAttributes, queryResults);
				
				static int attribIList[2*NUM_ATTRIBUTES+2] = {}; // +2 for terminating 0, 0 pair
				for(int i=0; i<NUM_ATTRIBUTES; ++i) {
					attribIList[i*2] = queryAttributes[i];
					attribIList[i*2+1] = queryResults[i];
				}
				win32.piAttribIList = attribIList;
			}
		} else {
			// TODO: can we just disable them?
			common->Error("SDL_GetWindowWMInfo(), which is needed for Tools to work, failed!");
		}		
#endif // defined(_WIN32) && defined(ID_ALLOW_TOOLS)

		idStr msaaStr;
		if (parms.multiSamples > 0)
			msaaStr = idStr::Format("%dx MSAA", parms.multiSamples);
		else
			msaaStr = "no MSAA";


		common->Printf("Requested %d color bits per chan, %d alpha %d depth, %d stencil and %s\n",
						channelcolorbits, talphabits, tdepthbits, tstencilbits, msaaStr.c_str());

		if ( windowIsVulkan ) {
			// no GL attributes to read back; describe the backend's scene
			// image (RGBA8 + D24/32S8) so GfxInfo_f has sane numbers
			glConfig.colorBits = 24;
			glConfig.alphabits = 8;
			glConfig.depthBits = 24;
			glConfig.stencilBits = 8;
			r_multiSamples.SetInteger( 0 );
		} else {
			int r, g, b, a, d, s, msaa;
			SDL_GL_GetAttribute(SDL_GL_RED_SIZE, &r);
			SDL_GL_GetAttribute(SDL_GL_GREEN_SIZE, &g);
			SDL_GL_GetAttribute(SDL_GL_BLUE_SIZE, &b);
			SDL_GL_GetAttribute(SDL_GL_ALPHA_SIZE, &a);
			SDL_GL_GetAttribute(SDL_GL_DEPTH_SIZE, &d);
			SDL_GL_GetAttribute(SDL_GL_STENCIL_SIZE, &s);
			SDL_GL_GetAttribute(SDL_GL_MULTISAMPLEBUFFERS, &msaa);
			if (msaa) {
				SDL_GL_GetAttribute(SDL_GL_MULTISAMPLESAMPLES, &msaa);
			}

			if (msaa > 0)
				msaaStr = idStr::Format("%dx MSAA", msaa);
			else
				msaaStr = "no MSAA";

			common->Printf("Got %d stencil bits, %d depth bits, color bits: r%d g%d b%d a%d and %s\n", s, d, r, g, b, a, msaaStr.c_str());

			glConfig.colorBits = r+g+b; // a bit imprecise, but seems to be used only in GfxInfo_f()
			glConfig.alphabits = a;
			glConfig.depthBits = d;
			glConfig.stencilBits = s;
			r_multiSamples.SetInteger(msaa);
		}

		glConfig.displayFrequency = 0;

		// for r_fillWindowAlphaChan -1, see also the big comment above
		glConfig.shouldFillWindowAlpha = false;
		glConfig.isWayland = false;
#if SDL_VERSION_ATLEAST(2, 0, 0)
		const char* videoDriver = SDL_GetCurrentVideoDriver();
		if (idStr::Icmp(videoDriver, "wayland") == 0) {
	#if SDL_MAJOR_VERSION == 2 // don't enable this hack by default with SDL3
			glConfig.shouldFillWindowAlpha = true;
	#endif
			glConfig.isWayland = true;
		}
#endif

		glConfig.haveDebugContext = false;
#if SDL_VERSION_ATLEAST(2, 0, 0)
		int cflags = 0;
	#if SDL_VERSION_ATLEAST(3, 0, 0)
		if ( SDL_GL_GetAttribute( SDL_GL_CONTEXT_FLAGS, &cflags ) ) {
	#else // SDL2
		if ( SDL_GL_GetAttribute( SDL_GL_CONTEXT_FLAGS, &cflags ) == 0 ) {
	#endif
			glConfig.haveDebugContext = (cflags & SDL_GL_CONTEXT_DEBUG_FLAG) != 0;
			if ( glConfig.haveDebugContext )
				common->Printf( "Got a debug context!\n" );
			else if( r_glDebugContext.GetBool() ) {
				common->Warning( "Requested a debug context, but didn't get one!\n" );
			}
		}
#endif
		break;
	}

	if (!window) {
		common->Warning("No usable GL mode found: %s", SDL_GetError());
		return false;
	}

#if SDL_VERSION_ATLEAST(2, 0, 0)
	// SDL1.2 has no context, and is not supported by ImGui anyway.
	// DUDE: works on both GL backends — sys_imgui picks the fixed-function GL2
	// ImGui renderer for the legacy context and the shader-based GL3 one for the
	// GL 3.3 core context (r_graphicsAPI opengl3). Under Vulkan the renderer
	// side needs the live backend (instance/device/swapchain), so R_InitOpenGL
	// runs ImGuiHooks::Init after rhi Init instead (Phase 4 M6).
	if ( !windowIsVulkan ) {
		D3::ImGuiHooks::Init(window, context);
	}
#endif

	return true;
}

/*
===================
GLimp_SetScreenParms
===================
*/
bool GLimp_SetScreenParms(glimpParms_t parms) {
#if SDL_VERSION_ATLEAST(2, 0, 0)
	glimpParms_t curState = GLimp_GetCurState();

	if( parms.multiSamples != -1 && parms.multiSamples != curState.multiSamples ) {
		// if MSAA settings have changed, we really need a vid_restart
		return false;
	}

	bool wantFullscreenDesktop = parms.fullScreen && parms.fullScreenDesktop;

	// TODO: parms.displayHz ?

	if ( curState.fullScreenDesktop && wantFullscreenDesktop ) {
		return true; // nothing to do (resolution is not configurable in that mode)
	}

	if ( !parms.fullScreen ) { // we want windowed mode
		if ( curState.fullScreen &&
	#if SDL_VERSION_ATLEAST(3, 0, 0)
			SDL_SetWindowFullscreen( window, 0 ) == false
	#else
			SDL_SetWindowFullscreen( window, 0 ) != 0
	#endif
		) {
			common->Warning( "GLimp_SetScreenParms(): Couldn't switch to windowed mode, SDL error: %s\n", SDL_GetError() );
			return false;
		}
		SDL_RestoreWindow( window ); // make sure we're not maximized, then setting the size wouldn't work
		SDL_SetWindowSize( window, parms.width, parms.height );
  #if SDL_VERSION_ATLEAST(3, 0, 0)
		SDL_SyncWindow( window );
  #endif
	} else { // we want some kind of fullscreen mode

		// it's probably safest to first switch to windowed mode
		if ( curState.fullScreen ) {
			SDL_SetWindowFullscreen( window, 0 );
		}

	#if SDL_VERSION_ATLEAST(3, 0, 0)
		if ( wantFullscreenDesktop ) {
			SDL_SetWindowFullscreenMode( window, NULL ); // setting it to NULL enables fullscreen desktop mode
			SDL_SetWindowFullscreen( window, true );
			// TODO: check return values

			if ( ! SDL_SyncWindow( window ) ) {
				common->Warning( "SDL_SyncWindow() failed: %s\n", SDL_GetError() );
				//TODO: probably not SDL_DestroyWindow( window );
				//window = NULL;
				return false;
			}
		} else { // want real fullscreen
			SDL_DisplayID displayID = SDL_GetDisplayForWindow( window );
			SDL_DisplayMode mode = {};
			if ( SDL_GetClosestFullscreenDisplayMode( displayID, parms.width, parms.height,
			                                         parms.displayHz, true, &mode ) )
			{
				if ( ! SDL_SetWindowFullscreenMode( window, &mode ) ) {
					common->Warning( "Can't set window fullscreen mode: %s\n", SDL_GetError() );
					//TODO: probably not SDL_DestroyWindow( window );
					//window = NULL;
					return false;
				}

				if ( ! SDL_SetWindowFullscreen( window, true ) ) {
					common->Warning( "Can't switch window to fullscreen mode: %s\n", SDL_GetError() );
					//TODO: probably not SDL_DestroyWindow( window );
					//window = NULL;
					return false;
				}

				if ( ! SDL_SyncWindow( window ) ) {
					common->Warning( "SDL_SyncWindow() failed: %s\n", SDL_GetError() );
					//TODO: probably not SDL_DestroyWindow( window );
					//window = NULL;
					return false;
				}

			} else {
				if ( parms.displayHz != 0 ) {
					common->Warning( "Can't get display mode for %d x %d @ %dHz: %s\n", parms.width,
					                 parms.height, parms.displayHz, SDL_GetError() );
				} else {
					common->Warning( "Can't get display mode for %d x %d: %s\n", parms.width,
					                 parms.height, SDL_GetError() );
				}
				//TODO: probably not SDL_DestroyWindow( window );
				//window = NULL;
				return false;
			}
		}

	#else // SDL2
		if ( wantFullscreenDesktop ) {
			if ( SDL_SetWindowFullscreen( window, SDL_WINDOW_FULLSCREEN_DESKTOP ) != 0 ) {
				common->Warning( "GLimp_SetScreenParms(): Couldn't switch to fullscreen desktop mode, SDL error: %s\n", SDL_GetError() );
				return false;
			}
		} else { // want real fullscreen
			// snap to the closest real mode honoring parms.displayHz (r_displayRefresh); a
			// bare w/h request leaves refresh_rate 0 and SDL picks its default (often 60 Hz),
			// which is what pinned high-refresh panels to 60 (see GLimp_ClosestFullscreenMode).
			int dispIdx = SDL_GetWindowDisplayIndex( window );
			SDL_DisplayMode wanted_mode = GLimp_ClosestFullscreenMode( parms.width, parms.height,
			                                                           parms.displayHz, dispIdx < 0 ? 0 : dispIdx );

			if ( SDL_SetWindowDisplayMode( window, &wanted_mode ) != 0 )
			{
				common->Warning("GLimp_SetScreenParms(): Can't set fullscreen resolution to %ix%i: %s\n", wanted_mode.w, wanted_mode.h, SDL_GetError());
				return false;
			}

			SDL_SetWindowFullscreen( window, SDL_WINDOW_FULLSCREEN );

			/* The SDL doku says, that SDL_SetWindowSize() shouldn't be
			   used on fullscreen windows. But at least in my test with
			   SDL 2.0.9 the subsequent SDL_GetWindowDisplayMode() fails
			   if I don't call it. */
			SDL_SetWindowSize( window, wanted_mode.w, wanted_mode.h );

			SDL_DisplayMode real_mode = {};
			if ( SDL_GetWindowDisplayMode( window, &real_mode ) != 0 )
			{
				common->Warning( "GLimp_SetScreenParms(): Can't get display mode: %s\n", SDL_GetError() );
				return false; // trying other color depth etc is unlikely to help with this issue
			}

			if ( (real_mode.w != wanted_mode.w) || (real_mode.h != wanted_mode.h) )
			{
				common->Warning( "GLimp_SetScreenParms(): Still in wrong display mode: %ix%i instead of %ix%i\n",
				                 real_mode.w, real_mode.h, wanted_mode.w, wanted_mode.h );

				return false;
			}
		}
	#endif // SDL2
	}

	glConfig.isFullscreen = (SDL_GetWindowFlags( window ) & SDL_WINDOW_FULLSCREEN) != 0;

	return true;

#else // SDL1.2 - I don't feel like implementing this for old SDL, just do a full vid_restart, like before
	return false;
#endif
}

float GLimp_GetDisplayRefresh()
{
	if ( window == NULL ) {
		return -1.0f; // TODO: or 0? this is special though and ideally shouldn't happen
	}
#if SDL_VERSION_ATLEAST(3, 0, 0)
	My_SDL_WindowFlags winFlags = SDL_GetWindowFlags( window );
	bool isFullscreen = (winFlags & SDL_WINDOW_FULLSCREEN) != 0;
	if ( isFullscreen ) {
		const SDL_DisplayMode* fullscreenMode = SDL_GetWindowFullscreenMode( window );
		if (fullscreenMode != NULL) {
			return fullscreenMode->refresh_rate;
		}
	}
	// if we get here, it's windowed mode or fullscreen desktop
	int curdisplay = SDL_GetDisplayForWindow( window );
	if ( curdisplay == 0 ) {
		common->Warning( "GLimp_GetDisplayRefresh(): Can't get display for window, falling back to primary display: %s\n", SDL_GetError() );
		/* There are some obscure setups were SDL is
		   unable to get the current display,one X11
		   server with several screen is one of these,
		   so add a fallback to the first display. */
		curdisplay = SDL_GetPrimaryDisplay();
	}
	const SDL_DisplayMode *mode = SDL_GetCurrentDisplayMode( curdisplay );
	if ( mode == NULL ) {
		common->Warning( "GLimp_GetDisplayRefresh(): Can't get display mode for window: %s\n", SDL_GetError() );
		return 0.0f;
	}
	return mode->refresh_rate;
#elif SDL_VERSION_ATLEAST(2, 0, 0)
	My_SDL_WindowFlags winFlags = SDL_GetWindowFlags( window );
	bool isFullScreen = (winFlags & SDL_WINDOW_FULLSCREEN) != 0;
	bool isFullScreenDesktop = (winFlags & SDL_WINDOW_FULLSCREEN_DESKTOP) == SDL_WINDOW_FULLSCREEN_DESKTOP;
	if ( isFullScreen && !isFullScreenDesktop ) { // I think SDL_GetWindowDisplayMode() is only for "real" fullscreen?
		SDL_DisplayMode real_mode = {};
		if ( SDL_GetWindowDisplayMode( window, &real_mode ) == 0 ) {
			return real_mode.refresh_rate;
		} else {
			common->Warning( "GLimp_GetDisplayRefresh(): Can't get display mode: %s\n", SDL_GetError() );
		}
	}
	// if we get here, it's windowed mode or fullscreen desktop
	SDL_DisplayMode real_mode = {};
	int displayIndex = SDL_GetWindowDisplayIndex( window );
	if ( displayIndex < 0 ) {
		common->Warning( "GLimp_GetDisplayRefresh(): Can't get display index for window, falling back to first one: %s\n", SDL_GetError() );
		displayIndex = 0;
	}
	if ( SDL_GetDesktopDisplayMode(displayIndex, &real_mode) == 0 ) {
		return real_mode.refresh_rate;
	}
#endif
	// NOTE: SDL1.2 doesn't support querying (nor setting) this, as far as I can tell
	return 0.0f;
}

/*
===================
GLimp_GetDisplayModeSizes

DUDE: the resolutions the menus offer are filtered to these, so a monitor is never offered a mode
it cannot show (Doom 3's list goes up to 7680x2160). Every refresh rate of a size counts once.
===================
*/
static int GLimp_AddModeSize( int *sizes, int count, int maxSizes, int w, int h ) {
	if ( w <= 0 || h <= 0 || count >= maxSizes ) {
		return count;
	}
	for ( int i = 0; i < count; i++ ) {
		if ( sizes[2*i] == w && sizes[2*i+1] == h ) {
			return count;
		}
	}
	sizes[2*count] = w;
	sizes[2*count+1] = h;
	return count + 1;
}

int GLimp_GetDisplayModeSizes( int *sizes, int maxSizes )
{
	int count = 0;
#if SDL_VERSION_ATLEAST(3, 0, 0)
	SDL_DisplayID display = ( window != NULL ) ? SDL_GetDisplayForWindow( window ) : 0;
	if ( display == 0 ) {
		display = SDL_GetPrimaryDisplay();
	}
	if ( display == 0 ) {
		return 0;
	}
	// SDL3 modes are in points; pixel_density turns them into the pixels r_mode means
	int numModes = 0;
	SDL_DisplayMode **modes = SDL_GetFullscreenDisplayModes( display, &numModes );
	if ( modes != NULL ) {
		for ( int i = 0; i < numModes; i++ ) {
			const float density = modes[i]->pixel_density > 0.0f ? modes[i]->pixel_density : 1.0f;
			count = GLimp_AddModeSize( sizes, count, maxSizes, idMath::Ftoi( modes[i]->w * density ), idMath::Ftoi( modes[i]->h * density ) );
		}
		SDL_free( modes );
	}
	const SDL_DisplayMode *desktop = SDL_GetDesktopDisplayMode( display );
	if ( desktop != NULL ) {
		const float density = desktop->pixel_density > 0.0f ? desktop->pixel_density : 1.0f;
		count = GLimp_AddModeSize( sizes, count, maxSizes, idMath::Ftoi( desktop->w * density ), idMath::Ftoi( desktop->h * density ) );
	}
#elif SDL_VERSION_ATLEAST(2, 0, 0)
	int displayIndex = ( window != NULL ) ? SDL_GetWindowDisplayIndex( window ) : 0;
	if ( displayIndex < 0 ) {
		displayIndex = 0;
	}
	const int numModes = SDL_GetNumDisplayModes( displayIndex );
	for ( int i = 0; i < numModes; i++ ) {
		SDL_DisplayMode mode = {};
		if ( SDL_GetDisplayMode( displayIndex, i, &mode ) == 0 ) {
			count = GLimp_AddModeSize( sizes, count, maxSizes, mode.w, mode.h );
		}
	}
	SDL_DisplayMode desktop = {};
	if ( SDL_GetDesktopDisplayMode( displayIndex, &desktop ) == 0 ) {
		count = GLimp_AddModeSize( sizes, count, maxSizes, desktop.w, desktop.h );
	}
#endif
	return count;
}

// sets a glimpParms_t based on the current true state (according to SDL)
// Note: here, ret.fullScreenDesktop is only true if currently in fullscreen desktop mode
//       (and ret.fullScreen is true as well)
glimpParms_t GLimp_GetCurState()
{
	glimpParms_t ret = {};

#if SDL_VERSION_ATLEAST(2, 0, 0)
	My_SDL_WindowFlags winFlags = SDL_GetWindowFlags( window );
	ret.fullScreen = (winFlags & SDL_WINDOW_FULLSCREEN) != 0;
	int curMultiSamples = 0;

  #if SDL_VERSION_ATLEAST(3, 0, 0)
	if ( SDL_GL_GetAttribute( SDL_GL_MULTISAMPLEBUFFERS, &curMultiSamples ) && curMultiSamples > 0 ) {
		if ( ! SDL_GL_GetAttribute( SDL_GL_MULTISAMPLESAMPLES, &curMultiSamples ) ) {
			curMultiSamples = 0; // SDL_GL_GetAttribute() call failed, assume no MSAA
		}
	} else {
		curMultiSamples = 0; // SDL_GL_GetAttribute() call failed, assume no MSAA
	}

	if (ret.fullScreen) {
		const SDL_DisplayMode* fullscreenMode = SDL_GetWindowFullscreenMode( window );
		if (fullscreenMode != NULL) {
			ret.width = fullscreenMode->w;
			ret.height = fullscreenMode->h;
			ret.displayHz = roundf(fullscreenMode->refresh_rate);
		} else {
			// SDL_WINDOW_FULLSCREEN is set, but SDL_GetWindowFullscreenMode() returns NULL
			// => fullscreen desktop mode
			ret.fullScreenDesktop = true;
		}
	}
  #else // SDL2
	if ( SDL_GL_GetAttribute( SDL_GL_MULTISAMPLEBUFFERS, &curMultiSamples ) == 0 && curMultiSamples > 0 ) {
		if ( SDL_GL_GetAttribute( SDL_GL_MULTISAMPLESAMPLES, &curMultiSamples ) != 0 ) {
			curMultiSamples = 0; // SDL_GL_GetAttribute() call failed, assume no MSAA
		}
	} else {
		curMultiSamples = 0; // SDL_GL_GetAttribute() call failed, assume no MSAA
	}

	ret.fullScreenDesktop = (winFlags & SDL_WINDOW_FULLSCREEN_DESKTOP) == SDL_WINDOW_FULLSCREEN_DESKTOP;
	if ( ret.fullScreen && !ret.fullScreenDesktop ) { // I think SDL_GetWindowDisplayMode() is only for "real" fullscreen?
		SDL_DisplayMode real_mode = {};
		if ( SDL_GetWindowDisplayMode( window, &real_mode ) == 0 ) {
			ret.width = real_mode.w;
			ret.height = real_mode.h;
			ret.displayHz = real_mode.refresh_rate;
		} else {
			common->Warning( "GLimp_GetCurState(): Can't get display mode: %s\n", SDL_GetError() );
		}
	}
  #endif

	ret.multiSamples = curMultiSamples;

	if ( ret.width == 0 && ret.height == 0 ) { // windowed mode, fullscreen-desktop mode or SDL_GetWindowDisplayMode() failed
		SDL_GetWindowSize( window, &ret.width, &ret.height );
	}

	if ( ret.displayHz == 0 ) {
		ret.displayHz = roundf(GLimp_GetDisplayRefresh());
	}

	assert( ret.width == glConfig.winWidth && ret.height == glConfig.winHeight );

	// DUDE (GitHub #8): the window manager owns the fullscreen state. On Wayland (and SDL2 running
	// on SDL3, sdl2-compat) a fullscreen switch completes only when the compositor confirms it,
	// after we recorded the state, and the compositor can change it on its own later (its fullscreen
	// key, window rules: Hyprland). So a mismatch is not a bug to stop on - the window's flag is
	// the truth; take it.
	if ( ret.fullScreen != glConfig.isFullscreen ) {
		static bool noted = false;
		if ( !noted ) {
			noted = true;
			common->Printf( "Window is %s, not %s as last set: the window manager changed it\n",
				ret.fullScreen ? "fullscreen" : "windowed", glConfig.isFullscreen ? "fullscreen" : "windowed" );
		}
		glConfig.isFullscreen = ret.fullScreen;
	}

#else
	assert( 0 && "Don't use GLimp_GetCurState() with SDL1.2 !" );
#endif

	return ret;
}

/*
===================
GLimp_Shutdown
===================
*/
void GLimp_Shutdown() {

	D3::ImGuiHooks::Shutdown();

	common->Printf("Shutting down OpenGL subsystem\n");

#if SDL_VERSION_ATLEAST(2, 0, 0)
	// Release any mouse capture / relative-mouse mode and keyboard grab, then flush
	// pending events, *before* tearing the window down. SDL's X11 backend restores the
	// cursor when relative-mouse/grab is active, and doing that against a window that is
	// mid-destruction intermittently throws BadWindow (X_TranslateCoords) on a vid_restart,
	// which cascades into a crash. Restoring the cursor now — while the window is still
	// fully valid — keeps that request on a live window, and the pump lets SDL settle the
	// state change before the destroy. (docs/known-bugs.md: intermittent vid_restart crash.)
	if (window) {
	#if SDL_VERSION_ATLEAST(3, 0, 0)
		SDL_SetWindowRelativeMouseMode(window, false);
		SDL_SetWindowMouseGrab(window, false);
		SDL_SetWindowKeyboardGrab(window, false);
	#else
		SDL_SetRelativeMouseMode(SDL_FALSE);
		SDL_SetWindowGrab(window, SDL_FALSE);
	#endif
		// Same reasoning as the grab release above: leave fullscreen
		// EXPLICITLY while the window is fully alive instead of letting
		// SDL_DestroyWindow do the implicit mode-restore mid-teardown —
		// that implicit path repositions windows with X_TranslateCoords
		// requests and threw BadWindow on a fullscreen Vulkan->GL backend
		// switch (docs/known-bugs.md, vid_restart crash).
	#if SDL_VERSION_ATLEAST(3, 0, 0)
		SDL_SetWindowFullscreen(window, false);
		SDL_SyncWindow(window);
	#else
		SDL_SetWindowFullscreen(window, 0);
	#endif
		SDL_PumpEvents();
	}

	if (context) {
		SDL_GL_DeleteContext(context);
		context = NULL;
	}

	if (window) {
		SDL_DestroyWindow(window);
		window = NULL;
		// drain the destroy's event fallout now: anything still queued for
		// the dead window gets dropped here (SDL no longer knows the id)
		// instead of surfacing during the next window's creation
		SDL_PumpEvents();
	}
#endif
	// note: the Vulkan backend's device/swapchain/surface are torn down by
	// RB_RHI_Shutdown() *before* this runs (same ordering the GL3 backend
	// relies on), so the surface never outlives the window
	windowIsVulkan = false;
}

/*
===================
GLimp_GetSDLWindow

The live SDL window as void* (tr_local.h can't know SDL types): the Vulkan
backend creates its VkSurfaceKHR from it, and startup dialogs hide it
(GameTitle::GameLibraryMissing). NULL on SDL 1.2.
===================
*/
void *GLimp_GetSDLWindow( void ) {
#if SDL_VERSION_ATLEAST(2, 0, 0)
	return window;
#else
	return NULL;
#endif
}

/*
===================
GLimp_SwapBuffers
===================
*/
void GLimp_SwapBuffers() {
	// DUDE Phase 4: the Vulkan backend presents via its swapchain (EndFrame);
	// there is no GL context to swap
	if ( windowIsVulkan ) {
		return;
	}
	D3P_BeginCPUSample(SDL_GL_SwapWindow);
#if SDL_VERSION_ATLEAST(2, 0, 0)
	SDL_GL_SwapWindow(window);
#else
	SDL_GL_SwapBuffers();
#endif
	D3P_EndCPUSample(SDL_GL_SwapWindow);

	D3P_NAMED_FRAMEMARK("Render Frame");
}

// SDL3 doesn't support hardware gamma
#if ! SDL_VERSION_ATLEAST(3, 0, 0)
static bool gammaOrigError = false;
static bool gammaOrigSet = false;
static unsigned short gammaOrigRed[256];
static unsigned short gammaOrigGreen[256];
static unsigned short gammaOrigBlue[256];
#endif

/*
=================
GLimp_SetGamma
=================
*/
void GLimp_SetGamma(unsigned short red[256], unsigned short green[256], unsigned short blue[256]) {
	// DUDE Phase 4: no hardware gamma ramps on the Vulkan path — gamma /
	// brightness are applied in-shader there (r_gammaInShader, like SDL3)
	if ( windowIsVulkan ) {
		return;
	}
#if SDL_VERSION_ATLEAST(3, 0, 0)
	if ( ! r_gammaInShader.GetBool() ) {
		common->Warning( "This build of DUDE uses SDL3, which does not support hardware gamma." );
		common->Warning( "If you want to adjust gamma or brightness, enable r_gammaInShader" );
	}
#else // SDL2 and SDL1.2
	if (!window) {
		common->Warning("GLimp_SetGamma called without window");
		return;
	}

	if ( !gammaOrigSet ) {
		gammaOrigSet = true;
#if SDL_VERSION_ATLEAST(2, 0, 0)
		if ( SDL_GetWindowGammaRamp( window, gammaOrigRed, gammaOrigGreen, gammaOrigBlue ) == -1 ) {
#else
		if ( SDL_GetGammaRamp( gammaOrigRed, gammaOrigGreen, gammaOrigBlue ) == -1 ) {
#endif
			gammaOrigError = true;
			common->Warning( "Failed to get Gamma Ramp: %s\n", SDL_GetError() );
		}
	}


#if SDL_VERSION_ATLEAST(2, 0, 0)
	if (SDL_SetWindowGammaRamp(window, red, green, blue))
#else
	if (SDL_SetGammaRamp(red, green, blue))
#endif
		common->Warning("Couldn't set gamma ramp: %s", SDL_GetError());
#endif // SDL2 and SDL1.2
}

/*
=================
GLimp_ResetGamma

Restore original system gamma setting
=================
*/
void GLimp_ResetGamma() {
#if ! SDL_VERSION_ATLEAST(3, 0, 0) // only for SDL2 and SDL1.2
	if( gammaOrigError ) {
		common->Warning( "Can't reset hardware gamma because getting the Gamma Ramp at startup failed!\n" );
		common->Warning( "You might have to restart the game for gamma/brightness in shaders to work properly.\n" );
		return;
	}

	if( gammaOrigSet ) {
  #if SDL_VERSION_ATLEAST(2, 0, 0)
		SDL_SetWindowGammaRamp( window, gammaOrigRed, gammaOrigGreen, gammaOrigBlue );
  #else
		SDL_SetGammaRamp( gammaOrigRed, gammaOrigGreen, gammaOrigBlue );
  #endif
	}
#endif // ! SDL_VERSION_ATLEAST(3, 0, 0)
}


/*
=================
GLimp_ActivateContext
=================
*/
void GLimp_ActivateContext() {
	common->DPrintf("TODO: GLimp_ActivateContext\n");
}

/*
=================
GLimp_DeactivateContext
=================
*/
void GLimp_DeactivateContext() {
	common->DPrintf("TODO: GLimp_DeactivateContext\n");
}

/*
===================
GLimp_ExtensionPointer
===================
*/
GLExtension_t GLimp_ExtensionPointer(const char *name) {
	assert(SDL_WasInit(SDL_INIT_VIDEO));

	return (GLExtension_t)SDL_GL_GetProcAddress(name);
}

void GLimp_GrabInput(int flags) {
	if (!window) {
		common->Warning("GLimp_GrabInput called without window");
		return;
	}
#if SDL_VERSION_ATLEAST(3, 0, 0)
	if (flags & GRAB_HIDECURSOR) {
		SDL_HideCursor();
	} else {
		SDL_ShowCursor();
	}
	SDL_SetWindowRelativeMouseMode( window, (flags & GRAB_RELATIVEMOUSE) != 0 );
	if (flags & GRAB_GRABMOUSE) {
		SDL_SetWindowMouseGrab( window, true );
		SDL_SetWindowKeyboardGrab( window, in_grabKeyboard.GetBool() );
	} else {
		SDL_SetWindowMouseGrab( window, false );
		SDL_SetWindowKeyboardGrab( window, false );
	}
	if (flags & GRAB_ENABLETEXTINPUT) {
		SDL_StartTextInput( window );
	} else {
		SDL_StopTextInput( window );
	}
#elif SDL_VERSION_ATLEAST(2, 0, 0)
	SDL_ShowCursor( (flags & GRAB_HIDECURSOR) ? SDL_DISABLE : SDL_ENABLE );
	SDL_SetRelativeMouseMode( (flags & GRAB_RELATIVEMOUSE) ? SDL_TRUE : SDL_FALSE );
	SDL_SetWindowGrab( window, (flags & GRAB_GRABMOUSE) ? SDL_TRUE : SDL_FALSE );
	if (flags & GRAB_ENABLETEXTINPUT) {
		SDL_StartTextInput();
	} else {
		SDL_StopTextInput();
	}
#else
	SDL_ShowCursor( (flags & GRAB_HIDECURSOR) ? SDL_DISABLE : SDL_ENABLE );
	// ignore GRAB_GRABMOUSE, SDL1.2 doesn't support grabbing without relative mode
	// so only grab if we want relative mode
	SDL_WM_GrabInput( (flags & GRAB_RELATIVEMOUSE) ? SDL_GRAB_ON : SDL_GRAB_OFF );
#endif
}

static int cur_swapInterval = 0;
bool GLimp_SetSwapInterval( int swapInterval )
{
	// DUDE Phase 4: the Vulkan backend maps r_swapInterval to a present mode
	// itself (swapchain recreate on change); nothing to do at the GL layer
	if ( windowIsVulkan ) {
		cur_swapInterval = swapInterval;
		return true;
	}
#if SDL_VERSION_ATLEAST(2, 0, 0)
  #if SDL_VERSION_ATLEAST(3, 0, 0)
	if ( ! SDL_GL_SetSwapInterval( swapInterval ) ) {
  #elif SDL_VERSION_ATLEAST(2, 0, 0)
	if ( SDL_GL_SetSwapInterval( swapInterval ) < 0 ) {
  #endif
		common->Warning( "SDL_GL_SetSwapInterval( %d ) not supported", swapInterval );
		cur_swapInterval = 0;
		return false;
	}
	cur_swapInterval = swapInterval;
	return true;
#else
	common->Warning( "SDL1.2 does not support changing the swapinterval (vsync) on-the-fly!" );
	cur_swapInterval = 0;
	return false;
#endif
}

int GLimp_GetSwapInterval()
{
	return cur_swapInterval;
}

bool GLimp_SetWindowResizable( bool enableResizable )
{
#if SDL_VERSION_ATLEAST(3, 0, 0)
	SDL_SetWindowResizable( window, enableResizable );
	return true;
#elif SDL_VERSION_ATLEAST(2, 0, 5)
	SDL_SetWindowResizable( window, (SDL_bool)enableResizable );
	return true;
#else
	common->Warning( "DUDE must be built with SDL 2.0.5 or newer to change resizability of existing windows!" );
	return false;
#endif
}

void GLimp_UpdateWindowSize()
{
#if SDL_VERSION_ATLEAST(2, 0, 0)
	My_SDL_WindowFlags winFlags = SDL_GetWindowFlags( window );

  #if SDL_VERSION_ATLEAST(3, 0, 0)
	SDL_GetWindowSizeInPixels( window, &glConfig.vidWidth, &glConfig.vidHeight );

	const SDL_DisplayMode* fullscreenMode = SDL_GetWindowFullscreenMode( window );
	if ( (winFlags & SDL_WINDOW_FULLSCREEN) != 0 && fullscreenMode != NULL) {
		glConfig.winWidth = fullscreenMode->w;
		glConfig.winHeight = fullscreenMode->h;
	}
  #else // SDL2
	#ifdef DHEWM3_VULKAN
	if ( windowIsVulkan ) {
		// GL drawable queries don't apply to a Vulkan window
		SDL_Vulkan_GetDrawableSize( window, &glConfig.vidWidth, &glConfig.vidHeight );
	} else
	#endif
	SDL_GL_GetDrawableSize( window, &glConfig.vidWidth, &glConfig.vidHeight );
	if ( (winFlags & SDL_WINDOW_FULLSCREEN_DESKTOP) == SDL_WINDOW_FULLSCREEN ) {
		// real fullscreen mode => must use SDL_GetWindowDisplayMode()
		// TODO: well, theoretically SDL_GetWindowSize() should work for fullscreen mode as well,
		//       but not in all SDL versions, I think?
		//  And in fact it seems like with "real" fullscreen windows on XWayland SDL_GetWindowSize()
		//  returns the correct values and SDL_GetWindowDisplayMode() doesn't, when the fullscreen
		//  resolution is lower than the desktop resolution.. it's kind of messy.
		SDL_DisplayMode dm = {};
		if ( SDL_GetWindowDisplayMode( window, &dm ) == 0 ) {
			glConfig.winWidth = dm.w;
			glConfig.winHeight = dm.h;
			int ww=0, wh=0;
			SDL_GetWindowSize( window, &ww, &wh );
		} else {
			common->Warning( "GLimp_UpdateWindowSize(): SDL_GetWindowDisplayMode() failed: %s\n", SDL_GetError() );
		}
	}
  #endif // SDL2
	  else {
		int ww=0, wh=0;
		SDL_GetWindowSize( window, &ww, &wh );
		glConfig.winWidth = ww;
		glConfig.winHeight = wh;
	}

	// DUDE (GitHub #8): follow the fullscreen state too - the window manager can finish or change a
	// fullscreen switch after we asked for it (Wayland, sdl2-compat), and a size change comes with it
	glConfig.isFullscreen = ( winFlags & SDL_WINDOW_FULLSCREEN ) != 0;
#endif
}
