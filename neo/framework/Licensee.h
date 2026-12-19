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

/*
===============================================================================

	Definitions for information that is related to a licensee's game name and location.

===============================================================================
*/

#if defined(__AROS__)
#define GAME_NAME						"ADoom3"		// appears in errors
#define CONFIG_FILE						"adoom3.cfg"
#else
#define GAME_NAME						"DUDE"			// appears in errors
#endif

// DUDE - Doom3 Unified Development Engine (fork of dhewm3 1.5.5)
#include "framework/DudeVersion.h"		// DUDE_VERSION, the number to bump for a release
#define ENGINE_VERSION					"DUDE " DUDE_VERSION	// printed in console, used for window title

// DUDE config-schema version. Bump this ONLY when a change makes the saved graphics /
// enhancement settings incompatible (e.g. a preset-table restructure, a renamed/retyped
// quality cvar) so that a stale value can no longer silently persist across an update. On
// launch, a saved config written against a lower schema has its graphics/enhancement group
// reset to defaults (keybinds, audio and resolution are preserved). Do NOT bump for routine
// releases - only when the settings schema itself changes. See idCommonLocal::CheckConfigSchema.
// 2 (2026-10-12): the ReSTIR DI defaults moved under the user (ReLAX denoiser, the R3a boost on at K 2 with the history
// trigger off, weapon-only forward rule) and archived values from the tuning sessions kept overriding them.
// 3 (2026-10-29, 0.9.7): the ReSTIR DI gradient / ReLAX / boost defaults were retuned (shadow smear fix) and
// 0.9.6 configs archive the old values; the renderer, GPU and VRR choices are kept from now on.
// 4 (2026-10-29): TARGETED step, no reset - r_rtReStirDIBoostHistory 4 -> 2 where a config still holds 0.9.7's default
// (~1.9 ms at Path Tracing for no visible gain). From 3 on, a bump may be such a step (CheckConfigSchema, from >= 3).
// 7 (2026-11-10): TARGETED step - r_decalLitHighlights is on by default, off on Potato (the faithful floor): a config
// already on the Potato preset gets it off, once.
// 8 (2026-11-10): TARGETED step - contact shadows retuned (strength 0.5, march length 4, occluder thickness 25; configs
// on the old defaults move) and now owned by the quality preset (off Potato / Low, on Medium+ with 2 / 4 / 6 / 8 steps):
// a config on a preset gets its tier's values, once.
// 9 (2026-11-10): TARGETED step - RT contact shadows (r_rtContactShadows) join the RT presets from High up: a config on
// such a tier with its ray tracing applied gets them on, once.
// 10 (2026-11-10): TARGETED step - RT shadow blur intensity / curve and RT contact shadow strength / length / softness
// retuned: configs on the old defaults move, once.
// 11 (2026-11-16): TARGETED step - screen-space contact shadow occluder thickness retuned 25 -> 23 alongside the new
// r_contactShadowSoftness (8 deg) and the between-steps hit: configs on the old default move, once.
// 12 (2026-11-22): TARGETED step - RT shadow blur retuned again (intensity 0.33, falloff curve 0.75) and Nightmare (RTX)
// skips the blur below 3 px instead of 2: configs on the old values move, once.
// 13 (2026-11-25): TARGETED step - textures uncompressed by default, compression opt-in: image_useCompression and
// image_usePrecompressedTextures move from 1 to 0, once (a BC7 2 stays).
#define DUDE_CONFIG_SCHEMA				15

#ifdef ID_REPRODUCIBLE_BUILD
	// for reproducible builds we hardcode values that would otherwise come from __DATE__ and __TIME__
	// NOTE: remember to update esp. the date for (pre-) releases and RCs and the like
	#define ID__DATE__  "Jun 08 2026"
	#define ID__TIME__  "13:37:42"

#else // not reproducible build, use __DATE__ and __TIME__ macros
	#define ID__DATE__  __DATE__
	#define ID__TIME__  __TIME__
#endif

// paths
// DOOM 3's base game folder. The engine asks the active game title for its base folder
// (GameTitle::Get().baseGameDir, framework/GameTitle.h); only Doom 3-specific code (CD-key
// files, the game libraries' own model-import tools) still uses this constant.
#define	BASE_GAMEDIR					"base"

// filenames
#ifndef CONFIG_FILE
#define CONFIG_FILE						"dude.cfg"
#endif

// base folder where the source code lives
#define SOURCE_CODE_BASE_FOLDER			"neo"


// default idnet host address
#ifndef IDNET_HOST
	#define IDNET_HOST					"idnet.ua-corp.com"
#endif

// default idnet master port
#ifndef IDNET_MASTER_PORT
	#define IDNET_MASTER_PORT			"27650"
#endif

// default network server port
#ifndef PORT_SERVER
	#define	PORT_SERVER					27666
#endif

// broadcast scan this many ports after PORT_SERVER so a single machine can run multiple servers
#define	NUM_SERVER_PORTS				4

// see ASYNC_PROTOCOL_VERSION
// use a different major for each game
#define ASYNC_PROTOCOL_MAJOR			1

// Savegame Version
// Update when you can no longer maintain compatibility with previous savegames
// NOTE: a seperate core savegame version and game savegame version could be useful
// 16: Doom v1.1
// 17: Doom v1.2 / D3XP. Can still read old v16 with defaults for new data
// 18: dhewm3 with CstDoom3 anchored window support - can still read v16 and v17, unless gamedata changed
#define SAVEGAME_VERSION				18

// DUDE's own savegame revision, kept apart from dhewm3's numbering above: DUDE writes it in the
// header's version int above bit 16 (SAVEGAME_VERSION in the low 16 bits), so the two never
// collide when dhewm3 bumps its version, and older engines (dhewm3, DUDE before revision 1) see a
// version they don't know and fall back to restarting the map with the persistent player data
// instead of misreading the file. Savegames from retail Doom 3, dhewm3 and older DUDE carry 0.
// 1 (2026-10-28): each GUI's saved state is length-prefixed (idUserInterfaceLocal::WriteToSaveGame)
#define DUDE_SAVEGAME_REVISION			1
#define DUDE_SAVEGAME_REVISION_SHIFT	16

// <= Doom v1.1: 1. no DS_VERSION token ( default )
// Doom v1.2: 2
#define RENDERDEMO_VERSION				2

// editor info
#define EDITOR_DEFAULT_PROJECT			"doom.qe4"
#define EDITOR_REGISTRY_KEY				"DOOMRadiant"
#define EDITOR_WINDOWTEXT				"DOOMEdit"

// win32 info
#define WIN32_CONSOLE_CLASS				"dhewm 3 WinConsole"

// Linux info
#ifndef LINUX_DEFAULT_PATH // allow overriding it from the build system with -DLINUX_DEFAULT_PATH="/bla/foo/whatever"
#define LINUX_DEFAULT_PATH				"/usr/local/games/doom3"
#endif

// CD Key file info
// goes into BASE_GAMEDIR whatever the fs_game is set to
// two distinct files for easier win32 installer job
#define CDKEY_FILE						"doomkey"
#define XPKEY_FILE						"xpkey"
#define CDKEY_TEXT						"\n// Do not give this file to ANYONE.\n" \
										"// id Software or Zenimax will NEVER ask you to send this file to them.\n"

#define CONFIG_SPEC						"config.spec"
