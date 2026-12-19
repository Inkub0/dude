/*
===========================================================================
Doom 3 GPL Source Code (see ArbProgram.h for license header)
===========================================================================
*/

// DUDE: game title profile - see GameTitle.h.

#ifndef ID_DEDICATED
#include "sys/sys_sdl.h"	// before idlib, whose Str.h redefines the C string functions
#endif

#include "sys/platform.h"
#include "idlib/Str.h"
#include "framework/Common.h"
#include "framework/CVarSystem.h"
#include "framework/GameTitle.h"
#include "framework/FileSystem.h"
#include "framework/Licensee.h"
#include "framework/ModDownload.h"	// the game-library download
#include "framework/DudeVersion.h"
#include "sys/sys_public.h"
#ifndef ID_DEDICATED
void *GLimp_GetSDLWindow( void );	// renderer/tr_local.h
#endif

#include <stdio.h>
#include <string.h>
#ifndef _WIN32
#include <unistd.h>
#endif

// The game-library download writes next to the executable: only offered where that works. Tried with a real
// file, because on Windows a folder's access flags say nothing about UAC (a game under Program Files passes
// _access( dir, 2 ) but refuses the write).
static bool GameTitle_DirWritable( const char *dir ) {
	const idStr probe = idStr( dir ) + "/.dude-write-test";
	FILE *f = fopen( probe.c_str(), "wb" );
	if ( f == NULL ) {
		return false;
	}
	fclose( f );
	remove( probe.c_str() );
	return true;
}

idCVar com_title( "com_title", "", CVAR_SYSTEM | CVAR_INIT,
	"game title to run, chosen at startup: doom3, quake4, prey (empty = detect from fs_basepath)" );

static const gameTitleProfile_t titleProfiles[GAME_TITLE_COUNT] = {
	{
		GAME_TITLE_DOOM3, "doom3", "DOOM 3",
		"base", "pak000.pk4",
		NULL,							// gameLibrary: base.so
		NULL,							// userFolder
		"script/doom_main.script",		// mainScript
		true,							// doom3Layout
		false,							// recursiveDeclFolders: Doom 3 keeps its flat scan
		false,							// entityFilters
		1.0f,							// soundUnitsToMeters
		false,							// bareSampleNames: a Doom 3 path without .wav/.ogg stays an error (as shipped)
		NULL,							// voLanguagePrefix
		NULL,							// reverbPresets
		"textures/bigchars",
		"splashScreen",
		"guis/assets/white.tga",
		"ui/assets/",
		"guis/assets/",
		"fonts",						// resolves to fonts/<lang>/fontImage_<pt>.dat
		"fonts/bank",
		"guis/map/loading.gui",
		"guis/assets/blankLevelShot",
		"guis/assets/splash/pdtempa",
		NULL,							// fullGameFiles: no check (the GPL game code has no such terms)
		NULL, NULL, NULL,				// gameLibrary*: base.so ships with DUDE
		false,							// runByDefault: Doom 3 walks; always-run is MP only (in_allowAlwaysRunInSP)
		1.0f,							// defaultBrightness
		NULL,							// iconExe: the built-in Doom 3 icon
		false,							// splashEdgeFill: black bars beside the splash
		true,							// newGameIntro: guis/intro.gui
	},
	{
		GAME_TITLE_QUAKE4, "quake4", "Quake 4",
		"q4base", "pak001.pk4",
		NULL,							// gameLibrary: q4base.so
		NULL,							// userFolder
		"scripts/main.script",			// mainScript (Quake 4 SDK Game.h)
		false,							// doom3Layout
		true,							// recursiveDeclFolders: 34 of 96 .mtr files live in subfolders
		true,							// entityFilters: process1 and storage1 each hold a "first" and a "second" level
		0.0254f,						// soundUnitsToMeters: inches (DOOM_TO_METERS, SOUND_Q4_UNITS_TO_METERS), "maxDistance 1181" = 30 m
		true,							// bareSampleNames: sound/null plays sound/null.ogg
		"sound/vo_",					// voLanguagePrefix: sound/vo_english/...
		"efxs/default.efx",				// reverbPresets: 23 EAX presets, maps/<map>.reverb picks one per area
		"gfx/2d/bigchars",
		"gfx/splashScreen",
		"_white",						// Quake 4 ships no guis/assets/white.tga
		"gfx/guis/",
		"gfx/guis/",
		"fonts/chain",					// resolves to fonts/<lang>/chain_<pt>.fontdat
		"fonts/profont",				// Quake 4's BankGothic-style face, the counterpart of fonts/bank
		"guis/loading/generic.gui",
		"gfx/guis/loadscreens/generic",	// Quake 4 ships neither of Doom 3's placeholders
		"gfx/guis/loadscreens/generic",
		// fullGameFiles: the last two levels, from the two map paks (pak001, pak002) - no demo has them
		"maps/game/core2.proc maps/game/process2.proc",
		"https://github.com/Inkub0/dude-q4",
		"dude-q4",
		"It is built from Raven Software's Quake 4 SDK and is NOT under DUDE's licence (the GPL): "
		"it is under the Quake 4 SDK licence, included in the archive and binding on you - "
		"non-commercial use only, copies only free of charge and with that licence attached, "
		"and only with the full retail Quake 4.",
		true,							// runByDefault: retail in_alwaysRun "1", honoured in single player
		1.2f,							// defaultBrightness: retail Quake4.exe r_brightness "1.2"
		"Quake4.exe",					// iconExe: Steam and GOG installs ship it next to q4base/ (GitHub #19)
		true,							// splashEdgeFill: the splash's dark olive edges fill the bars
		true,							// newGameIntro: as before (guis/intro.gui)
	},
	{
		// Prey (2006), docs/prey-port.md. Human Head kept Doom 3's folder and asset layout:
		// base/, textures/bigchars, guis/assets/, fonts/<lang>/fontImage_<pt>.dat,
		// guis/map/loading.gui, per-map efxs/<map>.efx, flat decl folders.
		GAME_TITLE_PREY, "prey", "Prey",
		// probeFile: base/pak000.pk4 is Doom 3's probe too. The Windows executable next to base/
		// (retail, Steam), the Linux one (Icculus' port), or the 1.8 GB texture pak of this
		// install - none of them is in a Doom 3 or Quake 4 install
		"base", "../prey.exe ../prey.x86 pak101.pk4",
		"prey",							// gameLibrary: prey.so / prey.dll (docs/prey-port.md P5, dude-prey), never Doom 3's base.so
		"prey",							// userFolder: ~/.local/share/dude/prey/base/, ~/.config/dude/prey/base/
		"script/prey_main.script",		// mainScript (Prey SDK Game.h: SCRIPT_DEFAULT, SCRIPT_DEFAULTFUNC prey_main)
		false,							// doom3Layout: no d3xp/ or demo/
		false,							// recursiveDeclFolders: all 90 .mtr, .sndshd, .def, ... files are flat
		false,							// entityFilters
		1.0f,							// soundUnitsToMeters: P2 checks the sound shaders (only 2 of 181 set a distance)
		false,							// bareSampleNames: every sample name has its extension
		NULL,							// voLanguagePrefix
		NULL,							// reverbPresets: efxs/<map>.efx, as Doom 3
		"textures/bigchars",			// materials/gfx.mtr, as Doom 3
		"splashScreen",					// materials/gfx.mtr "splashscreen": guis/assets/loading/loading.tga
		"guis/assets/white.tga",
		"guis/assets/",					// guicursor_arrow/hand, scrollbarv, scrollbar_thumb (no ui/assets/ copy)
		"guis/assets/",
		"fonts",						// fonts/english/fontImage_<pt>.dat (menu/ and alien/ are the GUIs' own)
		"fonts/menu",					// no fonts/bank: the menu face is the closest condensed one
		"guis/map/loading.gui",
		"guis/assets/loading/loading",	// the generic loading picture (also the splash)
		"guis/assets/loading/loading",
		// fullGameFiles: the last level and its boss map, from pak000 - the 2006 demo stops long before
		"maps/game/spherebrain.proc maps/game/keeperfortress.proc",
		// gameLibrary*: the dude-prey release archive (since 0.9.11, an early build), built from the Prey SDK
		// under its EULA in its own repository (tools/prey/package-prey.sh); run-prey.sh still starts the
		// null game when it is missing
		"https://github.com/Inkub0/dude-prey",
		"dude-prey",
		"It is built from Human Head Studios' Prey SDK and is NOT under DUDE's licence (the GPL): "
		"it is under the Prey SDK licence, included in the archive and binding on you - "
		"non-commercial use only, copies only free of charge and with that licence attached, "
		"and only with Prey. Prey support is an early build.",
		false,							// runByDefault: P5 checks retail (default.cfg binds no run key)
		1.0f,							// defaultBrightness: retail preyconfig.cfg r_brightness "1"
		"prey.exe",						// iconExe
		false,							// splashEdgeFill
		false,							// newGameIntro: straight into the game (intro.gui is an empty desktop)
	},
};

static const gameTitleProfile_t *activeTitle = &titleProfiles[GAME_TITLE_DOOM3];

/*
================
GameTitle_FileExists

Raw OS probe: runs before the filesystem is up, so no VFS. fopen accepts forward
slashes on every target, including Windows.
================
*/
static bool GameTitle_FileExists( const char *path ) {
	FILE *f = fopen( path, "rb" );
	if ( f == NULL ) {
		return false;
	}
	fclose( f );
	return true;
}

/*
================
GameTitle::Find
================
*/
const gameTitleProfile_t *GameTitle::Find( const char *name ) {
	if ( name == NULL || name[0] == '\0' ) {
		return NULL;
	}
	for ( int i = 0; i < GAME_TITLE_COUNT; i++ ) {
		if ( idStr::Icmp( name, titleProfiles[i].name ) == 0 ) {
			return &titleProfiles[i];
		}
	}
	return NULL;
}

/*
================
GameTitle::Get
================
*/
const gameTitleProfile_t &GameTitle::Get( void ) {
	return *activeTitle;
}

/*
================
GameTitle_ProbeFound

The first of the title's probe files (space-separated, relative to its base folder) that is
in folder, as a path from folder (base/pak000.pk4, prey.exe); empty when none is.
================
*/
static idStr GameTitle_ProbeFound( const char *folder, const gameTitleProfile_t &title ) {
	const char *next = title.probeFile;
	while ( *next != '\0' ) {
		const char *end = strchr( next, ' ' );
		const idStr file( next, 0, end != NULL ? (int)( end - next ) : (int)strlen( next ) );
		next = ( end != NULL ) ? end + 1 : next + file.Length();
		if ( file.Length() == 0 ) {
			continue;
		}
		idStr probe = folder;
		probe.AppendPath( title.baseGameDir );
		probe.AppendPath( file );
		if ( GameTitle_FileExists( probe.c_str() ) ) {
			// as found from the install folder: base/pak000.pk4, prey.exe
			return ( file.Icmpn( "../", 3 ) == 0 ) ? file.Right( file.Length() - 3 ) : idStr( title.baseGameDir ) + "/" + file;
		}
	}
	return idStr();
}

/*
================
GameTitle::BaseGameLibrary
================
*/
const char *GameTitle::BaseGameLibrary( void ) {
	return ( activeTitle->gameLibrary != NULL ) ? activeTitle->gameLibrary : activeTitle->baseGameDir;
}

/*
================
GameTitle_TitlesIn

The titles whose probe file (a retail file of theirs) is in folder: a bit per title. A title
that keeps its data in Doom 3's base/ (Prey) also matches Doom 3's probe, base/pak000.pk4;
its own probe is the more specific one, so Doom 3 is dropped then.
================
*/
static int GameTitle_TitlesIn( const char *folder ) {
	int found = 0;
	for ( int i = 0; i < GAME_TITLE_COUNT; i++ ) {
		if ( GameTitle_ProbeFound( folder, titleProfiles[i] ).Length() > 0 ) {
			found |= 1 << i;
		}
	}
	for ( int i = 0; i < GAME_TITLE_COUNT; i++ ) {
		if ( i != GAME_TITLE_DOOM3 && ( found & ( 1 << i ) ) != 0
			 && idStr::Icmp( titleProfiles[i].baseGameDir, titleProfiles[GAME_TITLE_DOOM3].baseGameDir ) == 0 ) {
			found &= ~( 1 << GAME_TITLE_DOOM3 );
		}
	}
	return found;
}

/*
================
GameTitle_InstallFolders

Where a game install is looked for when fs_basepath is not given, in the order the
platform code then looks for the base folder: next to the executable, its parent (the
repository layout keeps the binary in build/), and on Unix the working directory.
================
*/
static void GameTitle_InstallFolders( idStrList &folders ) {
	idStr exe;
	if ( Sys_GetPath( PATH_EXE, exe ) ) {
		exe.StripFilename();
		folders.Append( exe );
		idStr parent = exe;
		parent.StripFilename();
		if ( parent.Length() > 0 && parent != exe ) {
			folders.Append( parent );
		}
	}
#ifndef _WIN32
	// the Unix base-path search also tries the working directory (sys/linux/main.cpp)
	char cwd[ MAX_OSPATH ];
	if ( getcwd( cwd, sizeof( cwd ) ) != NULL ) {
		folders.AddUnique( idStr( cwd ) );
	}
#endif
}

/*
================
GameTitle_Quake4PakInDoom3Base

A Quake 4 pak in folder/base/: what a player gets by copying Quake 4's q4base/ paks into
Doom 3's (or DUDE's) base/. Doom 3 then runs on Quake 4's data and dies on the first Quake 4
material ("FindTypeWithoutParsing: bad type: 15"), so the title check names it instead. The
names are Quake 4's only: Doom 3 ships pak000-pak008 and game00-game03.
Returns the pak found, or NULL.
================
*/
static const char *GameTitle_Quake4PakInDoom3Base( const char *folder ) {
	static const char *quake4Only[] = {
		"pak010.pk4", "pak015.pk4", "pak020.pk4", "pak025.pk4", "game000.pk4", "zpak_english.pk4"
	};
	for ( int i = 0; i < (int)( sizeof( quake4Only ) / sizeof( quake4Only[0] ) ); i++ ) {
		idStr probe = folder;
		probe.AppendPath( titleProfiles[GAME_TITLE_DOOM3].baseGameDir );
		probe.AppendPath( quake4Only[i] );
		if ( GameTitle_FileExists( probe.c_str() ) ) {
			return quake4Only[i];
		}
	}
	return NULL;
}

/*
================
GameTitle::Select
================
*/
void GameTitle::Select( const char *basePath ) {
	const gameTitleProfile_t *chosen = NULL;
	idStr why;

	idStrList folders;
	if ( basePath != NULL && basePath[0] != '\0' ) {
		folders.Append( basePath );
	} else {
		GameTitle_InstallFolders( folders );
	}

	const char *requested = com_title.GetString();
	if ( requested[0] != '\0' ) {
		chosen = Find( requested );
		if ( chosen != NULL ) {
			why = "com_title";
		} else {
			idStr valid;
			for ( int i = 0; i < GAME_TITLE_COUNT; i++ ) {
				valid += ( i ? ", " : "" );
				valid += titleProfiles[i].name;
			}
			common->Warning( "com_title '%s' is not a known game title (valid: %s); detecting from fs_basepath",
				requested, valid.c_str() );
		}
	}

	// Detection: which titles' retail paks are there - in fs_basepath when it is given, else
	// in the first install folder that holds any. Both at once is not guessed: the player
	// names the one to run.
	if ( chosen == NULL ) {
		for ( int f = 0; f < folders.Num() && chosen == NULL; f++ ) {
			const int found = GameTitle_TitlesIn( folders[f] );
			if ( found == 0 ) {
				continue;
			}
			if ( ( found & ( found - 1 ) ) != 0 ) {
				idStr list, choices;
				for ( int i = 0; i < GAME_TITLE_COUNT; i++ ) {
					if ( found & ( 1 << i ) ) {
						list += va( "%s%s (%s)", list.Length() ? " and " : "", titleProfiles[i].displayName,
							GameTitle_ProbeFound( folders[f], titleProfiles[i] ).c_str() );
						choices += va( "%s+set com_title %s", choices.Length() ? " or " : "", titleProfiles[i].name );
					}
				}
				common->FatalError( "%s are both in %s - start with %s to choose one", list.c_str(),
					folders[f].c_str(), choices.c_str() );
			}
			for ( int i = 0; i < GAME_TITLE_COUNT; i++ ) {
				if ( found == ( 1 << i ) ) {
					chosen = &titleProfiles[i];
					why = va( "found %s in %s", GameTitle_ProbeFound( folders[f], titleProfiles[i] ).c_str(), folders[f].c_str() );
				}
			}
		}
	}

	if ( chosen == NULL ) {
		chosen = &titleProfiles[GAME_TITLE_DOOM3];
		why = "default";
	}

	// Quake 4's paks copied into base/: say so before Doom 3 runs on them
	if ( chosen->title == GAME_TITLE_DOOM3 ) {
		for ( int f = 0; f < folders.Num(); f++ ) {
			const char *pak = GameTitle_Quake4PakInDoom3Base( folders[f] );
			if ( pak == NULL ) {
				continue;
			}
			common->FatalError(
				"Quake 4 game data is in %s/%s/ (found %s).\n\n"
				"DUDE reads Quake 4 where it is installed, from its %s/ folder - nothing needs copying. "
				"Remove the Quake 4 paks from %s/, then put DUDE and the dude-q4 game library in your "
				"Quake 4 folder (the one that contains %s/) and start it there, or start DUDE with "
				"+set fs_basepath \"<your Quake 4 folder>\".\n\n"
				"If they were copied over Doom 3's %s/, Doom 3's own pak001-pak008 were replaced: "
				"restore them from your Doom 3 install (Steam: Properties > Installed Files > Verify integrity).",
				folders[f].c_str(), titleProfiles[GAME_TITLE_DOOM3].baseGameDir, pak,
				titleProfiles[GAME_TITLE_QUAKE4].baseGameDir, titleProfiles[GAME_TITLE_DOOM3].baseGameDir,
				titleProfiles[GAME_TITLE_QUAKE4].baseGameDir, titleProfiles[GAME_TITLE_DOOM3].baseGameDir );
		}
	}

	activeTitle = chosen;
	com_title.SetString( chosen->name );	// show the resolved title in the console
	common->Printf( "game title: %s (com_title %s) [%s]\n", chosen->displayName, chosen->name, why.c_str() );
}

/*
================
GameTitle::RequireFullGame
================
*/
void GameTitle::RequireFullGame( void ) {
	const gameTitleProfile_t &title = Get();
	if ( title.fullGameFiles == NULL ) {
		return;
	}
	const char *next = title.fullGameFiles;
	while ( *next != '\0' ) {
		const char *end = strchr( next, ' ' );
		const idStr file( next, 0, end != NULL ? (int)( end - next ) : (int)strlen( next ) );
		next = ( end != NULL ) ? end + 1 : next + file.Length();
		if ( file.Length() > 0 && fileSystem->ReadFile( file.c_str(), NULL, NULL ) < 0 ) {
			common->FatalError( "This %s install is not the full game: %s is missing.\n"
				"DUDE runs the full retail %s only (Steam, GOG or disc); the %s demo is not supported.",
				title.displayName, file.c_str(), title.displayName, title.displayName );
		}
	}
}

/*
================
GameTitle_Wrap

Word-wraps text for a message box (the X11 one does not wrap, it widens). Lines that
start with spaces (a file name, an address) are kept whole.
================
*/
static idStr GameTitle_Wrap( const char *text, int width ) {
	idStr out;
	const char *line = text;
	while ( *line != '\0' ) {
		const char *end = strchr( line, '\n' );
		const int length = ( end != NULL ) ? (int)( end - line ) : (int)strlen( line );
		if ( line[0] == ' ' ) {
			out.Append( idStr( line, 0, length ) );
		} else {
			int column = 0;
			int i = 0;
			while ( i < length ) {
				int wordEnd = i;
				while ( wordEnd < length && line[wordEnd] != ' ' ) {
					wordEnd++;
				}
				const int wordLength = wordEnd - i;
				if ( wordLength == 0 ) {	// a run of spaces
					i = wordEnd + 1;
					continue;
				}
				if ( column > 0 && column + 1 + wordLength > width ) {
					out.Append( '\n' );
					column = 0;
				} else if ( column > 0 ) {
					out.Append( ' ' );
					column++;
				}
				out.Append( idStr( line, i, wordEnd ) );
				column += wordLength;
				i = wordEnd + 1;
			}
		}
		if ( end == NULL ) {
			break;
		}
		out.Append( '\n' );
		line = end + 1;
	}
	return out;
}

#if !defined( ID_DEDICATED ) && SDL_VERSION_ATLEAST( 2, 0, 0 )
enum gameLibraryChoice_t { GLC_NONE, GLC_QUIT, GLC_OPEN, GLC_DOWNLOAD };

/*
================
GameTitle_DownloadDialog

A message box with the text and up to three buttons: "Download" (offerDownload: DUDE fetches the pinned release
archive itself, ModDownload_InstallGameLibrary), "Open download page" (opens url in the browser) and quitLabel
("Quit", or "Keep this one" for an outdated library that still loads).
GLC_NONE when no dialog could be shown (no display). The game window is hidden while it is up.
================
*/
static gameLibraryChoice_t GameTitle_DownloadDialog( const char *caption, const char *text, const char *url, bool offerDownload,
		const char *quitLabel = "Quit", bool isError = true ) {
	if ( !SDL_WasInit( SDL_INIT_VIDEO ) ) {
		return GLC_NONE;
	}
	// the game window is up by now: a fullscreen one would cover the dialog
	SDL_Window *window = (SDL_Window *)GLimp_GetSDLWindow();
	if ( window != NULL ) {
		SDL_HideWindow( window );
	}

	SDL_MessageBoxButtonData buttons[3];
	int numButtons = 0;
	if ( offerDownload ) {
		const SDL_MessageBoxButtonData dl = { SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT, GLC_DOWNLOAD, "Download" };
		buttons[numButtons++] = dl;
	}
#if SDL_VERSION_ATLEAST( 2, 0, 14 )	// SDL_OpenURL
	const SDL_MessageBoxButtonData open = { offerDownload ? 0u : (unsigned)SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT, GLC_OPEN, "Open download page" };
	buttons[numButtons++] = open;
#endif
	const SDL_MessageBoxButtonData quit = { SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, GLC_QUIT, quitLabel };
	buttons[numButtons++] = quit;

	const SDL_MessageBoxData box = { ( offerDownload || !isError ) ? SDL_MESSAGEBOX_INFORMATION : SDL_MESSAGEBOX_ERROR, NULL, caption, text,
		numButtons, buttons, NULL };
	int choice = GLC_QUIT;
#if SDL_VERSION_ATLEAST( 3, 0, 0 )
	if ( !SDL_ShowMessageBox( &box, &choice ) ) {
		return GLC_NONE;
	}
#else
	if ( SDL_ShowMessageBox( &box, &choice ) != 0 ) {
		return GLC_NONE;
	}
#endif
#if SDL_VERSION_ATLEAST( 2, 0, 14 )
	if ( choice == GLC_OPEN ) {
		SDL_OpenURL( url );
	}
#endif
	return (gameLibraryChoice_t)choice;
}

static void GameTitle_ShowGameWindow( void ) {
	SDL_Window *window = (SDL_Window *)GLimp_GetSDLWindow();
	if ( window != NULL ) {
		SDL_ShowWindow( window );
	}
}
#endif

// What the missing / outdated library dialogs and the download share: the release for this DUDE version, the archive
// for this platform, where it goes, and its registry pin (when there is one and downloading can work)
struct gameLibraryRelease_t {
	idStr						releasePage;
	idStr						archive;			// empty: no ready-made archive for this platform
	idStr						exeDir;
	const modRegistryMod_t *	pinned;
	const modRegistryAsset_t *	pinnedAsset;
	bool						canDownload;
};

// the download is offered once per run, whichever dialog offers it; the one chosen waits here for InstallGameLibrary
static bool							gameLibraryDownloadOffered = false;
static const modRegistryMod_t *		gameLibraryPendingLib = NULL;
static const modRegistryAsset_t *	gameLibraryPendingAsset = NULL;

static void GameTitle_ReleaseFor( const gameTitleProfile_t &title, gameLibraryRelease_t &r ) {
#if defined( _WIN64 )
	const char *platform = "win64", *archiveType = ".zip";
#elif defined( __linux__ ) && defined( __x86_64__ )
	const char *platform = "linux-x86_64", *archiveType = ".tar.gz";
#else
	const char *platform = NULL, *archiveType = "";
#endif
	r.releasePage = va( "%s/releases/tag/v%s", title.gameLibraryProject, DUDE_VERSION );
	r.archive = ( platform != NULL ) ? va( "%s-%s-%s%s", title.gameLibraryArchive, DUDE_VERSION, platform, archiveType ) : "";
	r.exeDir.Clear();
	if ( Sys_GetPath( PATH_EXE, r.exeDir ) ) {
		r.exeDir.StripFilename();
	}
	// DUDE can fetch the archive itself (docs/mod-auto-download.md, "Title game libraries"): pinned per DUDE version
	// in the game-library registry, checked by SHA-256, unpacked next to the executable. Offered on a platform with a
	// pin, when downloads are allowed (com_allowModDownload) and the folder can be written to
	r.pinned = NULL;
	r.pinnedAsset = NULL;
	r.canDownload = !gameLibraryDownloadOffered && r.exeDir.Length() > 0 && title.gameLibraryArchive != NULL
		&& ModDownload_FindGameLibrary( title.gameLibraryArchive, DUDE_VERSION, &r.pinned, &r.pinnedAsset )
		&& GameTitle_DirWritable( r.exeDir.c_str() );
}

static idStr GameTitle_DownloadOfferText( const gameTitleProfile_t &title, const gameLibraryRelease_t &r ) {
	return va( "DUDE can download it for you from that release, check it against a known checksum and unpack it "
		"next to the DUDE executable, in\n    %s\nThe licence above applies to the downloaded library; read it at\n    %s\n"
		"(its file, EULA.Development Kit.rtf, is placed next to the library).",
		r.exeDir.c_str(), r.pinned->licenseUrl.IsEmpty() ? title.gameLibraryProject : r.pinned->licenseUrl.c_str() );
}

/*
================
GameTitle::GameLibraryMissing
================
*/
bool GameTitle::GameLibraryMissing( const char *libraryName, bool incompatible ) {
	const gameTitleProfile_t &title = Get();
	if ( title.gameLibraryProject == NULL ) {
		if ( incompatible ) {
			common->FatalError( "'%s' is not a %s game library for this engine", libraryName, title.displayName );
		}
		common->FatalError( "couldn't load game dynamic library '%s'", libraryName );
		return false;
	}

	gameLibraryRelease_t r;
	GameTitle_ReleaseFor( title, r );

	idStr text;
	if ( incompatible ) {
		text = va( "The %s game library, %s, is not the one for this version of DUDE (%s).\n\n",
			title.displayName, libraryName, DUDE_VERSION );
	} else {
		text = va( "DUDE found %s, but not its game library, %s.\n\n", title.displayName, libraryName );
	}
	if ( r.archive.Length() > 0 ) {
		text += va( "The game library is a separate download, from a separate project. For this version of DUDE it is\n"
			"    %s\nfrom the release page\n    %s\n\n", r.archive.c_str(), r.releasePage.c_str() );
	} else {
		text += va( "The game library is a separate project, with no ready-made download for this platform: "
			"build it from its source,\n    %s\n\n", title.gameLibraryProject );
	}
	text += title.gameLibraryTerms;
	text += "\n\n";
	if ( r.canDownload ) {
		text += GameTitle_DownloadOfferText( title, r );
	} else if ( r.exeDir.Length() > 0 ) {
		text += va( "Extract the archive next to the DUDE executable, in\n    %s\nand start DUDE again.", r.exeDir.c_str() );
	} else {
		text += "Extract the archive next to the DUDE executable and start DUDE again.";
	}
	text = GameTitle_Wrap( text.c_str(), 72 );
	common->Printf( "\n%s\n\n", text.c_str() );

#if !defined( ID_DEDICATED ) && SDL_VERSION_ATLEAST( 2, 0, 0 )
	const idStr caption = va( incompatible ? "%s game library: wrong version" : "%s game library missing", title.displayName );
	if ( GameTitle_DownloadDialog( caption.c_str(), text.c_str(), r.releasePage.c_str(), r.canDownload ) == GLC_DOWNLOAD ) {
		gameLibraryDownloadOffered = true;
		gameLibraryPendingLib = r.pinned;
		gameLibraryPendingAsset = r.pinnedAsset;
		if ( InstallGameLibrary() ) {
			return true;		// the caller loads it again
		}
	}
#endif

	if ( r.archive.Length() > 0 ) {
		common->FatalError( "%s game library %s %s - download %s from %s", title.displayName, libraryName,
			incompatible ? "is for another DUDE version" : "is missing", r.archive.c_str(), r.releasePage.c_str() );
	}
	common->FatalError( "%s game library %s %s - build it from %s", title.displayName, libraryName,
		incompatible ? "is for another DUDE version" : "is missing", title.gameLibraryProject );
	return false;
}

/*
================
GameTitle::GameLibraryOutdated
================
*/
bool GameTitle::GameLibraryOutdated( const char *libraryPath, const char *builtFor ) {
	const gameTitleProfile_t &title = Get();
	if ( title.gameLibraryProject == NULL || title.gameLibraryArchive == NULL || gameLibraryDownloadOffered ) {
		return false;
	}
	const idStr from = ( builtFor != NULL && builtFor[0] != '\0' ) ? idStr( va( "DUDE %s", builtFor ) )
		: idStr( "an older DUDE release (before 0.9.12)" );
	gameLibraryRelease_t r;
	GameTitle_ReleaseFor( title, r );
	if ( !r.canDownload ) {
		common->Warning( "%s game library %s is from %s, not DUDE %s; using it anyway (%s: %s)", title.displayName,
			libraryPath, from.c_str(), DUDE_VERSION, r.archive.Length() > 0 ? "get the matching one" : "build the matching one",
			r.archive.Length() > 0 ? va( "%s from %s", r.archive.c_str(), r.releasePage.c_str() ) : title.gameLibraryProject );
		return false;
	}

	idStr text = va( "The %s game library next to DUDE,\n    %s\nis from %s; this is DUDE %s.\n\n"
		"It still loads, but the library made for this release may fix bugs and match changes in the engine. It is\n"
		"    %s\nfrom the release page\n    %s\n\n", title.displayName, libraryPath, from.c_str(), DUDE_VERSION,
		r.archive.c_str(), r.releasePage.c_str() );
	text += title.gameLibraryTerms;
	text += "\n\n";
	text += GameTitle_DownloadOfferText( title, r );
	text += "\n\n\"Keep this one\" starts the game with the library you have.";
	text = GameTitle_Wrap( text.c_str(), 72 );
	common->Printf( "\n%s\n\n", text.c_str() );

	gameLibraryDownloadOffered = true;
#if !defined( ID_DEDICATED ) && SDL_VERSION_ATLEAST( 2, 0, 0 )
	const idStr caption = va( "%s game library: update available", title.displayName );
	const gameLibraryChoice_t choice = GameTitle_DownloadDialog( caption.c_str(), text.c_str(), r.releasePage.c_str(), true,
		"Keep this one", false );
	if ( choice == GLC_DOWNLOAD ) {
		gameLibraryPendingLib = r.pinned;
		gameLibraryPendingAsset = r.pinnedAsset;
		return true;
	}
	if ( choice != GLC_NONE ) {
		GameTitle_ShowGameWindow();
	}
#endif
	return false;
}

/*
================
GameTitle::InstallGameLibrary
================
*/
bool GameTitle::InstallGameLibrary( void ) {
	if ( gameLibraryPendingLib == NULL || gameLibraryPendingAsset == NULL ) {
		return false;
	}
	const modRegistryMod_t *lib = gameLibraryPendingLib;
	const modRegistryAsset_t *asset = gameLibraryPendingAsset;
	gameLibraryPendingLib = NULL;
	gameLibraryPendingAsset = NULL;

	const gameTitleProfile_t &title = Get();
	gameLibraryRelease_t r;
	GameTitle_ReleaseFor( title, r );
	idStr err;
	const bool ok = ModDownload_InstallGameLibrary( *lib, *asset, r.exeDir.c_str(), err );
#if !defined( ID_DEDICATED ) && SDL_VERSION_ATLEAST( 2, 0, 0 )
	if ( !ok ) {
		const idStr failed = GameTitle_Wrap( va( "The download did not work: %s.\n\nThe archive is %s on the release page\n    %s\n"
			"Extract it next to the DUDE executable, in\n    %s\nand start DUDE again.", err.c_str(), r.archive.c_str(),
			r.releasePage.c_str(), r.exeDir.c_str() ), 72 );
		common->Printf( "\n%s\n\n", failed.c_str() );
		GameTitle_DownloadDialog( va( "%s game library", title.displayName ), failed.c_str(), r.releasePage.c_str(), false,
			"Continue" );
	}
	GameTitle_ShowGameWindow();
#else
	if ( !ok ) {
		common->Warning( "game library download failed: %s", err.c_str() );
	}
#endif
	return ok;
}
