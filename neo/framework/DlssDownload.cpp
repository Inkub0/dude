/*
===========================================================================

DUDE GPL Source Code
Copyright (C) 2026 Inkub0

This file is part of the DUDE GPL Source Code. Licensed under the GNU
General Public License version 3 or later; see COPYING.txt.

===========================================================================
*/

#include "sys/platform.h"
#include "sys/sys_public.h"
#include "sys/sys_sdl.h"
#include "idlib/Str.h"
#include "framework/Common.h"
#include "framework/CmdSystem.h"
#include "framework/ModDownload.h"		// com_allowModDownload, ModDownload_HashFile
#include "framework/DlssDownload.h"
#include "renderer/tr_local.h"			// GLimp_GetSDLWindow, GLimp_GrabInput
#include "renderer/rhi/RHI.h"

#include <atomic>
#include <stdio.h>
#include <string.h>
#ifndef _WIN32
#include <unistd.h>
#endif

/*
===============================================================================

	The pinned library: NVIDIA's DLSS repository (github.com/NVIDIA/DLSS), release tag v310.9.16, the
	Super Resolution model library under lib/<platform>/rel/. The URL names the tag, never "main", so the
	SHA-256 stays meaningful; a newer DLSS is a new tag + hash here, for every platform. Only platforms where
	DUDE runs DLSS have an entry (Linux x86_64 and Windows x64, docs/dlss.md).

===============================================================================
*/

#if defined( __linux__ ) && defined( __x86_64__ )
#define DLSS_DL_HAVE_PIN 1
static const char *DLSS_DL_FILE		= "libnvidia-ngx-dlss.so.310.9.16";
static const char *DLSS_DL_URL		= "https://raw.githubusercontent.com/NVIDIA/DLSS/v310.9.16/lib/Linux_x86_64/rel/libnvidia-ngx-dlss.so.310.9.16";
static const char *DLSS_DL_SHA256	= "30982c937afed85c96b8d313323de9a650a2eec6de1bb0f714b21750f4ce98f6";
#elif defined( _WIN32 ) && defined( _WIN64 )
#define DLSS_DL_HAVE_PIN 1
static const char *DLSS_DL_FILE		= "nvngx_dlss.dll";
static const char *DLSS_DL_URL		= "https://raw.githubusercontent.com/NVIDIA/DLSS/v310.9.16/lib/Windows_x86_64/rel/nvngx_dlss.dll";
static const char *DLSS_DL_SHA256	= "d00b5b0ab29c3ca101b70c3a5ecb3a01b7ef33766a3383a28a18623083e6123e";
#else
#define DLSS_DL_HAVE_PIN 0
static const char *DLSS_DL_FILE		= "";
static const char *DLSS_DL_URL		= "";
static const char *DLSS_DL_SHA256	= "";
#endif
#ifdef _WIN32
static const char *DLSS_DL_PLATFORM_DIR	= "Windows_x86_64";
#else
static const char *DLSS_DL_PLATFORM_DIR	= "Linux_x86_64";
#endif
static const char *DLSS_DL_RELEASE	= "NVIDIA/DLSS v310.9.16 (DLSS 4.5)";
static const int	DLSS_DL_MAX_SECONDS = 900;		// 59 MB: room for a slow connection

/*
===============================================================================
	state
===============================================================================
*/

// written by the worker, read by the main thread: the state is the only shared variable the worker writes
// last (release), after its result text, so the main thread reads the text only once the state says it is done
static std::atomic<int>	dlState( DLSSDL_IDLE );
static bool				dlDeclined = false;		// main thread: the player said no this session
static bool				dlRescanPending = false;	// main thread: NGX restart still owed (mid-frame retries)
static bool				dlReported = false;		// main thread: the finished download was reported
static xthreadInfo		dlThread;
static bool				dlThreadLive = false;
static char				dlTargetDir[1024];
static char				dlPartPath[1100];
static char				dlFinalPath[1100];
static char				dlResult[512];			// worker's failure reason / main thread's status

static void DL_SetText( const char *text ) {
	idStr::Copynz( dlResult, text, sizeof( dlResult ) );
}

// the executable's folder: NGX looks for feature libraries there (docs/dlss.md)
static bool DL_ResolveTarget( void ) {
	idStr exe;
	if ( !Sys_GetPath( PATH_EXE, exe ) || exe.IsEmpty() ) {
		return false;
	}
	exe.StripFilename();
	idStr::Copynz( dlTargetDir, exe.c_str(), sizeof( dlTargetDir ) );
	idStr::snPrintf( dlFinalPath, sizeof( dlFinalPath ), "%s/%s", dlTargetDir, DLSS_DL_FILE );
	idStr::snPrintf( dlPartPath, sizeof( dlPartPath ), "%s.part", dlFinalPath );
	return true;
}

static bool DL_TargetWritable( void ) {
#ifndef _WIN32
	return dlTargetDir[0] != '\0' && access( dlTargetDir, W_OK ) == 0;
#else
	return dlTargetDir[0] != '\0';
#endif
}

/*
===============================================================================
	worker
===============================================================================
*/

// No engine calls here (console, cvars, renderer): plain file + process work, the result goes into dlResult
static int DL_Worker( void * ) {
	remove( dlPartPath );
	if ( !Sys_DownloadURL( DLSS_DL_URL, dlPartPath, DLSS_DL_MAX_SECONDS ) ) {
		DL_SetText( "Download failed (no connection, or neither curl nor wget is installed)" );
		dlState.store( DLSSDL_FAILED, std::memory_order_release );
		return 0;
	}
	idStr got;
	if ( !ModDownload_HashFile( dlPartPath, got ) || got.Icmp( DLSS_DL_SHA256 ) != 0 ) {
		remove( dlPartPath );
		DL_SetText( "The downloaded file failed the checksum check and was discarded" );
		dlState.store( DLSSDL_FAILED, std::memory_order_release );
		return 0;
	}
	remove( dlFinalPath );
	if ( rename( dlPartPath, dlFinalPath ) != 0 ) {
		remove( dlPartPath );
		DL_SetText( "Could not move the library into place next to the executable" );
		dlState.store( DLSSDL_FAILED, std::memory_order_release );
		return 0;
	}
	DL_SetText( "" );
	dlState.store( DLSSDL_INSTALLED, std::memory_order_release );
	return 0;
}

/*
===============================================================================
	public
===============================================================================
*/

bool DlssDownload_CanOffer( void ) {
	if ( !DLSS_DL_HAVE_PIN || com_allowModDownload.GetInteger() == 0 ) {
		return false;
	}
	if ( dlState.load( std::memory_order_acquire ) == DLSSDL_RUNNING || dlState.load( std::memory_order_acquire ) == DLSSDL_INSTALLED ) {
		return false;
	}
	if ( rhi::GetActiveBackendType() != rhi::BT_VULKAN ) {
		return false;
	}
	rhi::RHI *r = rhi::GetRHI();
	return r != NULL && r->DlssLibraryMissing();
}

bool DlssDownload_Start( void ) {
	if ( !DLSS_DL_HAVE_PIN ) {
		common->Printf( "dlssDownload: no DLSS library is pinned for this platform\n" );
		return false;
	}
	if ( dlState.load( std::memory_order_acquire ) == DLSSDL_RUNNING ) {
		return false;
	}
	if ( !DL_ResolveTarget() ) {
		DL_SetText( "Could not find the executable's folder" );
		dlState.store( DLSSDL_FAILED, std::memory_order_release );
		return false;
	}
	if ( !DL_TargetWritable() ) {
		DL_SetText( va( "The executable's folder is not writable - place %s from github.com/NVIDIA/DLSS (lib/%s/rel) in %s yourself",
			DLSS_DL_FILE, DLSS_DL_PLATFORM_DIR, dlTargetDir ) );
		dlState.store( DLSSDL_FAILED, std::memory_order_release );
		common->Printf( "dlssDownload: %s\n", dlResult );
		return false;
	}
	if ( dlThreadLive ) {
		Sys_DestroyThread( dlThread );		// a finished earlier attempt (its result was already taken)
		dlThreadLive = false;
	}
	common->Printf( "dlssDownload: fetching %s (%s, about 59 MB) into %s ...\n", DLSS_DL_FILE, DLSS_DL_RELEASE, dlTargetDir );
	DL_SetText( "" );
	dlReported = false;
	dlState.store( DLSSDL_RUNNING, std::memory_order_release );
	Sys_CreateThread( DL_Worker, NULL, dlThread, "dlssDownload" );
	dlThreadLive = true;
	return true;
}

bool DlssDownload_Offer( bool onceOnly ) {
#ifdef ID_DEDICATED
	return false;		// no window, no DLSS
#else
	if ( !DlssDownload_CanOffer() ) {
		return false;
	}
	if ( onceOnly && ( dlDeclined || dlState.load( std::memory_order_acquire ) != DLSSDL_IDLE ) ) {
		return false;
	}
	if ( !SDL_WasInit( SDL_INIT_VIDEO ) || !DL_ResolveTarget() ) {
		return false;
	}

	const idStr text = va(
		"DLSS needs NVIDIA's DLSS model library, which DUDE cannot include (NVIDIA's licence does not allow it in "
		"open source software).\n\n"
		"DUDE can download it for you from NVIDIA's official DLSS repository and check it against a known checksum:\n\n"
		"File: %s (about 59 MB)\n"
		"Source: github.com/%s\n"
		"Into: %s\n\n"
		"The file is NVIDIA's, under the NVIDIA RTX SDKs licence (LICENSE.txt in that repository). "
		"Until it is there, DUDE uses FSR2 instead.",
		DLSS_DL_FILE, DLSS_DL_RELEASE, dlTargetDir );

	enum { CHOICE_CANCEL, CHOICE_DOWNLOAD };
	SDL_MessageBoxButtonData buttons[2];
	const SDL_MessageBoxButtonData dl = { SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT, CHOICE_DOWNLOAD, "Download" };
	const SDL_MessageBoxButtonData cancel = { SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, CHOICE_CANCEL, "Not now" };
	buttons[0] = dl;
	buttons[1] = cancel;

	// the menu holds the mouse; let go so the dialog can be clicked (the event loop grabs again next frame)
	GLimp_GrabInput( 0 );
	const SDL_MessageBoxData box = { SDL_MESSAGEBOX_INFORMATION, (SDL_Window *)GLimp_GetSDLWindow(),
		"Download NVIDIA's DLSS library?", text.c_str(), 2, buttons, NULL };
	int choice = CHOICE_CANCEL;
#if SDL_VERSION_ATLEAST( 3, 0, 0 )
	const bool shown = SDL_ShowMessageBox( &box, &choice );
#else
	const bool shown = SDL_ShowMessageBox( &box, &choice ) == 0;
#endif
	if ( !shown || choice != CHOICE_DOWNLOAD ) {
		dlDeclined = true;
		common->Printf( "dlssDownload: not now - the dlssDownload command or the DLSS section of the settings menu (F10) offers it again\n" );
		return false;
	}
	return DlssDownload_Start();
#endif
}

void DlssDownload_Frame( void ) {
	const int state = dlState.load( std::memory_order_acquire );
	if ( dlThreadLive && ( state == DLSSDL_INSTALLED || state == DLSSDL_FAILED ) ) {
		// the worker stored its result last and is returning: join it now, so it leaves the engine's thread list
		// (left unjoined, the quit warns "Thread 'dlssDownload' still running")
		Sys_DestroyThread( dlThread );
		dlThreadLive = false;
	}
	if ( state == DLSSDL_FAILED && !dlReported ) {
		dlReported = true;
		common->Warning( "dlssDownload: %s", dlResult );
		return;
	}
	if ( state != DLSSDL_INSTALLED ) {
		return;
	}
	if ( !dlReported ) {
		dlReported = true;
		dlRescanPending = true;
		common->Printf( "dlssDownload: %s installed and verified at %s\n", DLSS_DL_FILE, dlFinalPath );
	}
	if ( dlRescanPending ) {
		rhi::RHI *r = rhi::GetRHI();
		if ( r == NULL || r->DlssRescan() ) {
			dlRescanPending = false;
			const bool ok = r != NULL && rhi::GetActiveBackendType() == rhi::BT_VULKAN && r->DlssAvailable();
			DL_SetText( ok ? "Installed - DLSS is ready" : "Installed - restart DUDE to use DLSS" );
			common->Printf( "dlssDownload: %s\n", dlResult );
		}
	}
}

dlssDownloadState_t DlssDownload_State( void ) {
	return (dlssDownloadState_t)dlState.load( std::memory_order_acquire );
}

const char *DlssDownload_StatusText( void ) {
	switch ( DlssDownload_State() ) {
		case DLSSDL_RUNNING:	return "Downloading NVIDIA's DLSS library (about 59 MB)...";
		case DLSSDL_INSTALLED:	return dlResult[0] ? dlResult : "Installed";
		case DLSSDL_FAILED:		return dlResult;
		default:				return "";
	}
}

const char *DlssDownload_FileName( void ) {
	return DLSS_DL_FILE;
}

const char *DlssDownload_TargetDir( void ) {
	if ( dlTargetDir[0] == '\0' ) {
		DL_ResolveTarget();
	}
	return dlTargetDir;
}

/*
==================
Com_DlssDownload_f

dlssDownload: fetch NVIDIA's DLSS model library now (typing the command is the consent).
==================
*/
static void Com_DlssDownload_f( const idCmdArgs &args ) {
	if ( com_allowModDownload.GetInteger() == 0 ) {
		common->Printf( "dlssDownload: downloads are off (com_allowModDownload 0)\n" );
		return;
	}
	if ( rhi::GetActiveBackendType() == rhi::BT_VULKAN && rhi::GetRHI() != NULL && rhi::GetRHI()->DlssAvailable() ) {
		common->Printf( "dlssDownload: DLSS Super Resolution is already available\n" );
		return;
	}
	DlssDownload_Start();
}

void DlssDownload_RegisterCommands( void ) {
	cmdSystem->AddCommand( "dlssDownload", Com_DlssDownload_f, CMD_FL_SYSTEM,
		"download NVIDIA's DLSS model library (pinned release, checksum-verified) next to the executable (docs/dlss.md)" );
}
