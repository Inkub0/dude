/*
===========================================================================

DUDE GPL Source Code
Copyright (C) 2026 Inkub0

This file is part of the DUDE GPL Source Code. Licensed under the GNU
General Public License version 3 or later; see COPYING.txt.

===========================================================================
*/

#ifndef __DUDEVERSION_H__
#define __DUDEVERSION_H__

/*
===============================================================================

	DUDE's release number, on its own so the title game libraries (dude-q4,
	dude-prey) can include it: their source trees carry the SDKs' own
	framework/licensee.h, which DUDE's Licensee.h would clash with.

	Bump DUDE_VERSION for a release (docs/releasing.md); ENGINE_VERSION
	(Licensee.h) is "DUDE " DUDE_VERSION.

	A title game library built against this checkout records the number:
	DUDE_DEFINE_GAME_LIBRARY_VERSION(), once, in one of its source files,
	exports DUDE_GameLibraryVersion(), which returns it. The engine compares
	it with its own when it loads the library (GameTitle::GameLibraryOutdated):
	a library from another DUDE version, or one without the symbol (built
	before 0.9.12), gets the download of the matching release offered.
	Nothing else about the game interface changes, so a library without the
	symbol still loads.

===============================================================================
*/

#define DUDE_VERSION						"0.9.11"

#define DUDE_GAME_LIBRARY_VERSION_SYMBOL	"DUDE_GameLibraryVersion"
// a library without the symbol is from this release or an older one: for a 0.9.11 engine (whose published libraries
// predate the symbol) it counts as matching, so downloading the same archive again is never offered
#define DUDE_LAST_UNVERSIONED_LIBRARY		"0.9.11"
typedef const char * ( *dudeGameLibraryVersion_t )( void );

// MinGW exports every symbol of a DLL that marks none dllexport (the title libraries rely on that for GetGameAPI),
// so Windows gets no attribute: one dllexport would hide everything else
#if defined( __GNUC__ ) && !defined( _WIN32 )
#define DUDE_GAME_LIBRARY_EXPORT			__attribute__((visibility("default")))
#else
#define DUDE_GAME_LIBRARY_EXPORT
#endif

#define DUDE_DEFINE_GAME_LIBRARY_VERSION() \
	extern "C" DUDE_GAME_LIBRARY_EXPORT const char *DUDE_GameLibraryVersion( void ) { return DUDE_VERSION; }

#endif /* !__DUDEVERSION_H__ */
