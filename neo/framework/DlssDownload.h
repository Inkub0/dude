/*
===========================================================================

DUDE GPL Source Code
Copyright (C) 2026 Inkub0

This file is part of the DUDE GPL Source Code. Licensed under the GNU
General Public License version 3 or later; see COPYING.txt.

===========================================================================
*/

#ifndef __DLSSDOWNLOAD_H__
#define __DLSSDOWNLOAD_H__

/*
===============================================================================

	DLSS model library download (docs/dlss.md, "Downloading the library").

	DLSS Super Resolution needs NVIDIA's libnvidia-ngx-dlss.so.<version> next to
	the executable. DUDE cannot ship it (NVIDIA's licence forbids it in open
	source software), so on the player's consent it fetches the file from
	NVIDIA's own DLSS repository on GitHub, pinned to one release, checks it
	against a known SHA-256 and places it next to the executable, then restarts
	NGX so DLSS becomes available without relaunching the game.

	The transfer and the checksum run on a worker thread; everything that talks
	to the engine (dialog, console, NGX restart) stays on the main thread.

===============================================================================
*/

enum dlssDownloadState_t {
	DLSSDL_IDLE,			// nothing started this session
	DLSSDL_RUNNING,			// the worker is downloading / verifying
	DLSSDL_INSTALLED,		// placed and verified; DLSS restarted (or restarting)
	DLSSDL_FAILED			// see DlssDownload_StatusText
};

// The download can help here: this platform has a pinned library, downloads are allowed (com_allowModDownload),
// and the renderer reports DLSS missing only for want of the library (Vulkan, NVIDIA's NGX runtime up).
bool					DlssDownload_CanOffer( void );

// Ask the player (a dialog naming the file, NVIDIA's licence and the target folder) and start the download on
// consent. onceOnly: skip when the player already declined or the download already ran this session (the classic
// menu's Antialiasing row calls it on every pass over DLSS). Returns true when a download started.
bool					DlssDownload_Offer( bool onceOnly );

// Start the download without asking (the ImGui menu's button, which is itself the consent; the dlssDownload
// command). Returns true when it started.
bool					DlssDownload_Start( void );

// Main thread, once per frame between frames: finishes a completed download (console report, NGX restart).
void					DlssDownload_Frame( void );

// registers the dlssDownload console command (idCommonLocal::Init)
void					DlssDownload_RegisterCommands( void );

dlssDownloadState_t		DlssDownload_State( void );
// a one-line status for the menus ("Downloading...", "Installed - DLSS is ready", the failure reason)
const char *			DlssDownload_StatusText( void );
// the library's file name and the folder it goes into (next to the executable)
const char *			DlssDownload_FileName( void );
const char *			DlssDownload_TargetDir( void );

#endif /* !__DLSSDOWNLOAD_H__ */
