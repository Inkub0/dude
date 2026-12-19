/*
===========================================================================
Doom 3 GPL Source Code (see ArbProgram.h for license header)
===========================================================================
*/

// DUDE: game title profile - one executable for every supported idTech4 title.
//
// DUDE runs more than one game from the same binary (docs/quake4-port.md, decision 1;
// docs/prey-port.md, decision 1).
// The title is chosen once at startup, before the filesystem comes up, from
// +set com_title <name> or by looking at what fs_basepath contains. Everything
// in the engine that used to assume Doom 3 - the base game folder, the base game
// library, the console charset, GUI cursor art, the default GUI font, the loading
// screen - asks the active profile instead. The Doom 3 profile reproduces the
// historical constants exactly, so a Doom 3 run is unchanged.
//
// Game code never sees this: a game library is selected BY the profile (its stem
// is the profile's game library or base game folder, e.g. base.so / q4base.so /
// prey.so), so nothing here crosses the GetGameAPI boundary.

#ifndef __GAME_TITLE_H__
#define __GAME_TITLE_H__

typedef enum {
	GAME_TITLE_DOOM3 = 0,
	GAME_TITLE_QUAKE4,
	GAME_TITLE_PREY,
	GAME_TITLE_COUNT
} gameTitle_t;

typedef struct gameTitleProfile_s {
	gameTitle_t		title;
	const char *	name;				// com_title value: "doom3", "quake4", "prey"
	const char *	displayName;		// "DOOM 3", "Quake 4", "Prey"
	const char *	baseGameDir;		// base game folder under fs_basepath
	// Files only this title ships, relative to baseGameDir, space-separated, any one of them
	// identifies it (autodetection). "../" reaches the install folder (an executable). A title
	// whose baseGameDir is Doom 3's (Prey: base/) wins over Doom 3 when both are found: Doom 3's
	// probe, base/pak000.pk4, is in its folder too.
	const char *	probeFile;
	// Stem of the base game library (<stem>.so / <stem>.dll); NULL = baseGameDir (base.so for
	// Doom 3, q4base.so for Quake 4). A title whose baseGameDir is Doom 3's needs its own, or it
	// would load Doom 3's base.so.
	const char *	gameLibrary;
	// Subfolder of DUDE's per-user save and config folders (~/.local/share/dude/<this>/,
	// ~/.config/dude/<this>/) for a title whose baseGameDir is Doom 3's: config and saves live in
	// <user folder>/<game folder>/, so without it Prey would read Doom 3's dude.cfg and list Doom
	// 3's saves. NULL = none (Doom 3, Quake 4: their game folders already differ).
	const char *	userFolder;
	// The script the game library compiles first (its SCRIPT_DEFAULT; the function it runs is the
	// file's stem: doom_main, prey_main). The engine compiles no scripts; it only needs the name
	// to know where a program-compile cycle begins (FileSystem's mod-compat include dedup).
	const char *	mainScript;
	bool			doom3Layout;		// base/ + d3xp/ + demo/ conventions: RoE detection, demo fallback, mod list
	bool			recursiveDeclFolders;	// decl files also live in subfolders (Quake 4: materials/effects/...)
	bool			entityFilters;		// "map <map> <filter>" picks one of the levels a .map holds (Quake 4: si_entityFilter, mapDef <map>_<filter>)

	// sound
	float			soundUnitsToMeters;	// sound shader min/maxDistance units: Doom 3 authors metres, Quake 4 map units
	bool			bareSampleNames;	// sound shaders name samples by path without .wav/.ogg (Quake 4: 4805 of 6952)
	const char *	voLanguagePrefix;	// "sound/vo/x" plays <prefix><sys_lang>/x (Quake 4: sound/vo_english/); NULL = Doom 3's sound/vo/<lang>/ for non-English only
	const char *	reverbPresets;		// EFX preset library picked per area by maps/<map>.reverb; NULL = Doom 3's efxs/<map>.efx keyed by area

	// engine-owned assets whose names differ per title
	const char *	charsetMaterial;	// console / small-string bitmap font
	const char *	splashMaterial;		// startup splash screen
	const char *	guiWhiteMaterial;	// GUI solid fills
	const char *	guiArtPrefix;		// GUI cursor + scrollbar art: <prefix>guicursor_arrow.tga, <prefix>scrollbarh.tga, ...
	const char *	guiListArtPrefix;	// list/edit window scrollbar art (Doom 3 keeps a second copy under guis/assets/)
	const char *	defaultFont;		// first font every GUI device context registers
	const char *	overlayFont;		// FPS / stats overlay font
	const char *	loadingGui;			// map loading screen
	const char *	noLevelShot;		// load / server menu picture when a save or map has none
	const char *	noMapLevelShot;		// the map browser's picture when a map has none

	// files only the full game ships (space-separated VFS paths), or NULL for no check: without
	// them the title refuses to start - the Quake 4 game library's licence (the SDK EULA)
	// allows the full retail game only, not the demo
	const char *	fullGameFiles;

	// The title's game library when it is not part of DUDE's own download (Quake 4's is built
	// from the SDK, under the SDK's licence, so it is a separate project and archive). NULL
	// project = the library ships with DUDE, and a missing one is a plain fatal error.
	const char *	gameLibraryProject;	// project page; release pages at <project>/releases/tag/v<version>
	const char *	gameLibraryArchive;	// release archive stem: <stem>-<version>-<platform>
	const char *	gameLibraryTerms;	// what the player must know before using it: whose code, which licence

	// The player runs by default and the run button walks, in single player too (Quake 4: its
	// in_alwaysRun defaulted to 1 and worked in SP; Doom 3 walks by default, always-run MP only)
	bool			runByDefault;

	// The retail game's r_brightness default (Doom 3 1, Quake 4 1.2): the starting point of the
	// LDR brightness (an HDR tonemap curve replaces r_brightness / r_gamma when it is on)
	float			defaultBrightness;

	// The retail executable, under fs_basepath, whose program icon the game window shows
	// (read from the player's own install, so DUDE ships none of the title's artwork).
	// NULL, or no such file / icon: DUDE's built-in Doom 3 icon.
	const char *	iconExe;

	// The startup splash on a screen of another shape (r_scaleMenusTo43): the bars beside it carry
	// on its edge columns (Quake 4's splash is one flat colour at its edges), else black (Doom 3's
	// edges vary from top to bottom: carried on, they would streak)
	bool			splashEdgeFill;

	// After the main menu starts a new game, the session shows guis/intro.gui until that GUI sends
	// "startGame" (Doom 3's intro). Prey's intro.gui is an empty black desktop that never does: its
	// engine went straight into the game, so without this a new game stayed on a black screen.
	bool			newGameIntro;
} gameTitleProfile_t;

// Stem of the null game library (nullgame.so / nullgame.dll): a spectator-only idGame
// that loads and renders any title's maps without gameplay, on request with
// +set fs_game nullgame (a development tool; not in the release downloads).
#define GAME_NULL_LIBRARY		"nullgame"

namespace GameTitle {

// Resolve the active title. Called once from idFileSystemLocal::Init, after the
// fs_* startup variables and com_title have been read and before fs_basepath is
// auto-located, so basePath may be empty. Order: an explicit com_title; else the
// titles whose probe file (their retail pak) is in basePath, or - with no basePath -
// in the first of these folders that holds any: the executable's, its parent, the
// working directory. One title found: that one. Two: a fatal error naming both and
// how to choose. None: Doom 3.
void						Select( const char *basePath );

// After the filesystem is up: a fatal error when the active title's fullGameFiles are
// missing (the Quake 4 demo, or an incomplete install).
void						RequireFullGame( void );

// The active title's game library is missing (incompatible = it is there but built for
// another DUDE version). For a title whose library is a separate download
// (gameLibraryProject), shows a dialog naming the archive for this DUDE version and
// platform, its terms and where to put it, with buttons that download it (when the
// game-library registry pins this version: fetched, checked and unpacked next to the
// executable, docs/mod-auto-download.md) or open the release page in the browser.
// Returns true only when the library was just installed: the caller loads it again
// (offered once per run). Otherwise a fatal error, for every title: it never returns.
bool						GameLibraryMissing( const char *libraryName, bool incompatible );

// The active title's game library loaded but was built for another DUDE release (builtFor, its DUDE_VERSION), or
// before 0.9.12 when the libraries started recording one (builtFor empty). When this release's archive is pinned
// and downloading can work, asks the player (Download / Open download page / Keep this one; once per run) and
// returns true for Download: the caller unloads the library, calls InstallGameLibrary and loads again. Otherwise
// prints a warning and returns false: the library is used as it is.
bool						GameLibraryOutdated( const char *libraryPath, const char *builtFor );

// Install the archive GameLibraryOutdated's Download chose (ModDownload_InstallGameLibrary); a failure is shown in a
// dialog and leaves the old library in place. True when the new library is in place.
bool						InstallGameLibrary( void );

// The active profile. Doom 3 until Select() has run.
const gameTitleProfile_t &	Get( void );

// Stem of the active title's base game library: its gameLibrary, else its baseGameDir.
const char *				BaseGameLibrary( void );

// Profile by com_title name, or NULL.
const gameTitleProfile_t *	Find( const char *name );

}

#endif /* !__GAME_TITLE_H__ */
