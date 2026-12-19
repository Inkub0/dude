#ifndef __MODDOWNLOAD_H__
#define __MODDOWNLOAD_H__

#include "framework/CVarSystem.h"
#include "framework/ModRegistry.h"

/*
===============================================================================

	Mod library auto-download.

	When fs_game names a mod listed in the registry whose game library is not
	installed, DUDE can fetch the library from its pinned GitHub release,
	verify it against the registry's SHA-256, and place it where the loader
	looks. This header exposes the user-consent gate; the orchestration and the
	game-library loader hook are added in a later step.
	See docs/mod-auto-download.md.

===============================================================================
*/

// 0 = never download (only report the missing library), 1 = ask the user and
// download on consent (default). Archived.
extern idCVar com_allowModDownload;

// Ask the user whether to download the given mod library. Shows a modal dialog
// naming the mod, its source release and licence, and the game data the user
// must still supply. Returns true only on an explicit yes; false if declined or
// if no display is available to ask on.
// replacing: an installed library is not the pinned one and would be replaced
// (the dialog then says "Update").
bool ModDownload_Confirm( const modRegistryMod_t &mod, const modRegistryAsset_t &asset, bool replacing );

// If fsGame is a registry mod whose library is missing and the user consents,
// download the library from its pinned release, verify it against the pinned
// SHA-256, and place it in fs_savepath/<fsGame>/ where the loader looks.
// Returns true only when a verified library is now present. Safe (returns
// false) for unknown mods, when disabled, or when there is no display to ask on.
bool ModDownload_EnsureLibrary( const char *fsGame );

// For a registry mod, make sure the library DUDE keeps in fs_savepath/<fsGame>/
// is exactly the pinned one: kept when its SHA-256 matches, otherwise (missing,
// an older release, any other build) downloaded or replaced on the user's
// consent. On success pathOut is that library and the caller loads it before
// any other copy. Returns false for mods the registry does not list, when
// disabled, declined or failed: the caller then searches as usual. The Windows
// loader uses it first because no dhewm3 mod DLL is 64-bit.
bool ModDownload_RegistryLibrary( const char *fsGame, idStr &pathOut );

// SHA-256 of a file on disk as lowercase hex; false on a read error. Also used by the DLSS library download
// (DlssDownload.cpp). Safe off the main thread (no engine calls).
bool ModDownload_HashFile( const char *path, idStr &hexOut );

// Title game libraries (Quake 4, Prey; docs/mod-auto-download.md "Title game libraries"): the pinned release
// archive of library ("dude-q4", "dude-prey") for this DUDE version and platform. False when downloads are off
// (com_allowModDownload 0) or nothing is pinned for this version / platform.
bool ModDownload_FindGameLibrary( const char *library, const char *version, const modRegistryMod_t **lib,
		const modRegistryAsset_t **asset );
// Download that archive, check its SHA-256, unpack it below its single top folder into destDir (the executable's
// folder) and remove the download. On failure err says why (for the dialog / fatal error); nothing half-placed
// is left in staging. Blocking (the game cannot start without the library anyway).
bool ModDownload_InstallGameLibrary( const modRegistryMod_t &lib, const modRegistryAsset_t &asset, const char *destDir,
		idStr &err );

// True when downloads are enabled and the registry lists fsGame.
bool ModDownload_IsRegistryMod( const char *fsGame );

#endif /* !__MODDOWNLOAD_H__ */
