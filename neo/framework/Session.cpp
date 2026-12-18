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

#include "sys/platform.h"
#include "idlib/hashing/CRC32.h"
#include "idlib/LangDict.h"
#include "idlib/MapFile.h"
#include "framework/async/AsyncNetwork.h"
#include "framework/Console.h"
#include "framework/Game.h"
#include "framework/EventLoop.h"
#include "renderer/ModelManager.h"
#include "renderer/FrameTrace.h"	// DUDE r_frameTrace (engine-internal)

#include "framework/Licensee.h"
#include "framework/GameTitle.h"
#include "quake4/GuiPatchesQ4.h"
#include "framework/LoadTiming.h"
#include "framework/Session_local.h"
#include "sound/SoundPrey.h"
#include "prey/GameLoaderPrey.h"

// DUDE: load-phase sub-timers (LoadTiming.h); reset at the top of ExecuteMapChange
loadTiming_t loadTiming;

void LoadTiming_Reset( void ) {
	memset( &loadTiming, 0, sizeof( loadTiming ) );
}

#if defined(__AROS__)
#define CDKEY_FILEPATH CDKEY_FILE
#define XPKEY_FILEPATH XPKEY_FILE
#else
#define CDKEY_FILEPATH "../" BASE_GAMEDIR "/" CDKEY_FILE
#define XPKEY_FILEPATH "../" BASE_GAMEDIR "/" XPKEY_FILE
#endif

idCVar	idSessionLocal::com_showAngles( "com_showAngles", "0", CVAR_SYSTEM | CVAR_BOOL, "" );
idCVar	idSessionLocal::com_minTics( "com_minTics", "1", CVAR_SYSTEM, "" );
idCVar	idSessionLocal::com_showTics( "com_showTics", "0", CVAR_SYSTEM | CVAR_BOOL, "" );
idCVar	idSessionLocal::com_fixedTic( "com_fixedTic", "0", CVAR_SYSTEM | CVAR_INTEGER | CVAR_ARCHIVE, "", -1, 10 );
extern idCVar com_interpolate; // declared in Common.cpp; when set, don't block waiting for the next game tic
// DUDE: Prey's subtitles setting (the Options menu's Subtitles choice writes it); retail's default, off
idCVar g_subtitles( "g_subtitles", "0", CVAR_SYSTEM | CVAR_BOOL | CVAR_ARCHIVE, "Prey: display subtitles" );
// DUDE: Prey's loading screens with DUDE's 21:9 recaptures of retail's loading pictures (user, 2026-11-29: on by
// default, on a screen wider than 4:3 only; retail's are 4:3)
idCVar com_preyWideLoading( "com_preyWideLoading", "1", CVAR_SYSTEM | CVAR_BOOL | CVAR_ARCHIVE,
	"Prey: on a screen wider than 4:3, a level loads over DUDE's 21:9 recapture of its loading picture, where one is "
	"installed (guis/assets/loading/wide/<map>, made by tools/prey/capture-wide-loading.sh): the same view, its 4:3 "
	"middle as retail's, widened to the screen's shape. A 4:3 screen keeps retail's picture. 0 = retail's 4:3 pictures "
	"everywhere" );
extern idCVar r_scaleMenusTo43;

// DUDE benchmark (docs/benchmark.md). Doom 3's timedemo consumed one 30 Hz demo frame per
// rendered frame, which fast-forwards the demo on anything quicker than 30 fps and, with
// rendering decoupled from the game tic in DUDE, no longer resembles play. Real-time mode
// keeps the demo on its recorded clock and renders as many frames as it can in between.
idCVar com_timeDemoRealTime( "com_timeDemoRealTime", "1", CVAR_SYSTEM | CVAR_BOOL | CVAR_ARCHIVE,
	"timeDemo plays the demo at its recorded speed (30 Hz demo clock) and renders as many frames as it can in between, like real gameplay. 0 = classic Doom 3 timedemo: one demo frame per rendered frame, so the demo fast-forwards on fast hardware" );
idCVar com_timeDemoLevelLoad( "com_timeDemoLevelLoad", "1", CVAR_SYSTEM | CVAR_BOOL | CVAR_ARCHIVE,
	"timeDemo loads the demo's map like a level load: the textures, models and derived height fields of the map, its entities and the player (with his weapons) load up front, as when the game loads a level, instead of on first sight inside the timed run (a render demo never does a level load). 0 = the old first-sight streaming. `twice` (a whole un-timed pass) still works on top" );
idCVar	idSessionLocal::com_showDemo( "com_showDemo", "0", CVAR_SYSTEM | CVAR_BOOL, "" );
idCVar	idSessionLocal::com_skipGameDraw( "com_skipGameDraw", "0", CVAR_SYSTEM | CVAR_BOOL, "" );
idCVar	idSessionLocal::com_aviDemoSamples( "com_aviDemoSamples", "16", CVAR_SYSTEM, "" );
idCVar	idSessionLocal::com_aviDemoWidth( "com_aviDemoWidth", "256", CVAR_SYSTEM, "" );
idCVar	idSessionLocal::com_aviDemoHeight( "com_aviDemoHeight", "256", CVAR_SYSTEM, "" );
idCVar	idSessionLocal::com_aviDemoTics( "com_aviDemoTics", "2", CVAR_SYSTEM | CVAR_INTEGER, "", 1, 60 );
idCVar	idSessionLocal::com_wipeSeconds( "com_wipeSeconds", "1", CVAR_SYSTEM, "" );
idCVar	idSessionLocal::com_guid( "com_guid", "", CVAR_SYSTEM | CVAR_ARCHIVE | CVAR_ROM, "" );

idCVar	idSessionLocal::com_numQuicksaves( "com_numQuicksaves", "4", CVAR_SYSTEM|CVAR_ARCHIVE|CVAR_INTEGER,
                                           "number of quicksaves to keep before overwriting the oldest", 1, 99 );
idCVar	idSessionLocal::com_disableAutoSaves( "com_disableAutoSaves", "0", CVAR_SYSTEM|CVAR_ARCHIVE|CVAR_BOOL,
                                              "Don't create Autosaves when entering a new map" );

idSessionLocal		sessLocal;
idSession			*session = &sessLocal;

// these must be kept up to date with window Levelshot in guis/mainmenu.gui
const int PREVIEW_X = 211;
const int PREVIEW_Y = 31;
const int PREVIEW_WIDTH = 398;
const int PREVIEW_HEIGHT = 298;

// DUDE: com_classicTics - serverinfo key a command demo recorded at Doom 3's original 62.5 Hz carries
static const char * const CMDDEMO_CLASSIC_TICS_KEY = "dude_classicTics";

void RandomizeStack( void ) {
	// attempt to force uninitialized stack memory bugs
	int		bytes = 4000000;
	byte	*buf = (byte *)_alloca( bytes );

	int	fill = rand()&255;
	for ( int i = 0 ; i < bytes ; i++ ) {
		buf[i] = fill;
	}
}

/*
=================
Session_RescanSI_f
=================
*/
void Session_RescanSI_f( const idCmdArgs &args ) {
	sessLocal.mapSpawnData.serverInfo = *cvarSystem->MoveCVarsToDict( CVAR_SERVERINFO );
	if ( game && idAsyncNetwork::server.IsActive() ) {
		game->SetServerInfo( sessLocal.mapSpawnData.serverInfo );
	}
}

#ifndef	ID_DEDICATED
/*
===============
Session_SetEntityFilter

DUDE: Quake 4 keeps more than one level in some .map files (process1, storage1): "map
game/process1 first" spawns the entities marked "filter_first" plus those that name no
filter_* key. The game reads the choice from serverinfo si_entityFilter - a console map
rebuilds serverinfo from the CVAR_SERVERINFO cvars, a game-issued map change keeps it - and
the session finds the level's mapDef as <map>_<filter> (FindMapDef). Always set, so one map's
filter never carries into the next; a title without entity filters (Doom 3) never gets it.
===============
*/
static void Session_SetEntityFilter( const char *filter ) {
	if ( !GameTitle::Get().entityFilters ) {
		return;
	}
	cvarSystem->SetCVarString( "si_entityFilter", filter, CVAR_SERVERINFO );
	sessLocal.mapSpawnData.serverInfo.Set( "si_entityFilter", filter );
}

/*
==================
Session_Map_f

Restart the server on a different map
==================
*/
static void Session_Map_f( const idCmdArgs &args ) {
	idStr		map, string;
	findFile_t	ff;
	idCmdArgs	rl_args;

	map = args.Argv(1);
	if ( !map.Length() ) {
		// DG: if the map command is called without any arguments, print the current map
		// TODO: could check whether we're currently in a game, otherwise the last loaded
		//       map is printed.. but OTOH, who cares
		const char* curmap = sessLocal.mapSpawnData.serverInfo.GetString( "si_map" );
		if ( curmap[0] != '\0' ) {
			common->Printf( "Current Map: %s\n", curmap );
		}
		return;
	}
	map.StripFileExtension();

	// make sure the level exists before trying to change, so that
	// a typo at the server console won't end the game
	// handle addon packs through reloadEngine
	sprintf( string, "maps/%s.map", map.c_str() );
	ff = fileSystem->FindFile( string, true );
	switch ( ff ) {
	case FIND_NO:
		common->Printf( "Can't find map %s\n", string.c_str() );
		return;
	case FIND_ADDON:
		common->Printf( "map %s is in an addon pak - reloading\n", string.c_str() );
		rl_args.AppendArg( "map" );
		rl_args.AppendArg( map );
		if ( GameTitle::Get().entityFilters && args.Argv( 2 )[0] != '\0' ) {
			rl_args.AppendArg( args.Argv( 2 ) );
		}
		cmdSystem->SetupReloadEngine( rl_args );
		return;
	default:
		break;
	}

	Session_SetEntityFilter( args.Argv( 2 ) );
	cvarSystem->SetCVarBool( "developer", false );
	sessLocal.StartNewGame( map, true );
}

/*
==================
Session_DevMap_f

Restart the server on a different map in developer mode
==================
*/
static void Session_DevMap_f( const idCmdArgs &args ) {
	idStr map, string;
	findFile_t	ff;
	idCmdArgs	rl_args;

	map = args.Argv(1);
	if ( !map.Length() ) {
		return;
	}
	map.StripFileExtension();

	// make sure the level exists before trying to change, so that
	// a typo at the server console won't end the game
	// handle addon packs through reloadEngine
	sprintf( string, "maps/%s.map", map.c_str() );
	ff = fileSystem->FindFile( string, true );
	switch ( ff ) {
	case FIND_NO:
		common->Printf( "Can't find map %s\n", string.c_str() );
		return;
	case FIND_ADDON:
		common->Printf( "map %s is in an addon pak - reloading\n", string.c_str() );
		rl_args.AppendArg( "devmap" );
		rl_args.AppendArg( map );
		if ( GameTitle::Get().entityFilters && args.Argv( 2 )[0] != '\0' ) {
			rl_args.AppendArg( args.Argv( 2 ) );
		}
		cmdSystem->SetupReloadEngine( rl_args );
		return;
	default:
		break;
	}

	Session_SetEntityFilter( args.Argv( 2 ) );
	cvarSystem->SetCVarBool( "developer", true );
	sessLocal.StartNewGame( map, true );
}

/*
==================
Session_TestMap_f
==================
*/
static void Session_TestMap_f( const idCmdArgs &args ) {
	idStr map, string;

	map = args.Argv(1);
	if ( !map.Length() ) {
		return;
	}
	map.StripFileExtension();

	cmdSystem->BufferCommandText( CMD_EXEC_NOW, "disconnect" );

	sprintf( string, "dmap maps/%s.map", map.c_str() );
	cmdSystem->BufferCommandText( CMD_EXEC_NOW, string );

	sprintf( string, "devmap %s", map.c_str() );
	cmdSystem->BufferCommandText( CMD_EXEC_NOW, string );
}
#endif

/*
==================
Sess_WritePrecache_f
==================
*/
static void Sess_WritePrecache_f( const idCmdArgs &args ) {
	if ( args.Argc() != 2 ) {
		common->Printf( "USAGE: writePrecache <execFile>\n" );
		return;
	}
	idStr	str = args.Argv(1);
	str.DefaultFileExtension( ".cfg" );
	idFile *f = fileSystem->OpenFileWrite( str, "fs_configpath" );
	declManager->WritePrecacheCommands( f );
	renderModelManager->WritePrecacheCommands( f );
	uiManager->WritePrecacheCommands( f );

	fileSystem->CloseFile( f );
}

/*
===============
idSessionLocal::MaybeWaitOnCDKey
===============
*/
bool idSessionLocal::MaybeWaitOnCDKey( void ) {
	if ( authEmitTimeout > 0 ) {
		authWaitBox = true;
		sessLocal.MessageBox( MSG_WAIT, common->GetLanguageDict()->GetString( "#str_07191" ), NULL, true, NULL, NULL, true );
		return true;
	}
	return false;
}

/*
===================
Session_PromptKey_f
===================
*/
static void Session_PromptKey_f( const idCmdArgs &args ) {
	const char	*retkey;
	bool		valid[ 2 ];
	static bool recursed = false;

	if ( recursed ) {
		common->Warning( "promptKey recursed - aborted" );
		return;
	}
	recursed = true;

	do {
		// in case we're already waiting for an auth to come back to us ( may happen exceptionally )
		if ( sessLocal.MaybeWaitOnCDKey() ) {
			if ( sessLocal.CDKeysAreValid( true ) ) {
				recursed = false;
				return;
			}
		}
		// the auth server may have replied and set an error message, otherwise use a default
		const char *prompt_msg = sessLocal.GetAuthMsg();
		if ( prompt_msg[ 0 ] == '\0' ) {
			prompt_msg = common->GetLanguageDict()->GetString( "#str_04308" );
		}
		retkey = sessLocal.MessageBox( MSG_CDKEY, prompt_msg, common->GetLanguageDict()->GetString( "#str_04305" ), true, NULL, NULL, true );
		if ( retkey ) {
			if ( sessLocal.CheckKey( retkey, false, valid ) ) {
				// if all went right, then we may have sent an auth request to the master ( unless the prompt is used during a net connect )
				bool canExit = true;
				if ( sessLocal.MaybeWaitOnCDKey() ) {
					// wait on auth reply, and got denied, prompt again
					if ( !sessLocal.CDKeysAreValid( true ) ) {
						// server says key is invalid - MaybeWaitOnCDKey was interrupted by a CDKeysAuthReply call, which has set the right error message
						// the invalid keys have also been cleared in the process
						sessLocal.MessageBox( MSG_OK, sessLocal.GetAuthMsg(), common->GetLanguageDict()->GetString( "#str_04310" ), true, NULL, NULL, true );
						canExit = false;
					}
				}
				if ( canExit ) {
					// make sure that's saved on file
					sessLocal.WriteCDKey();
					sessLocal.MessageBox( MSG_OK, common->GetLanguageDict()->GetString( "#str_04307" ), common->GetLanguageDict()->GetString( "#str_04305" ), true, NULL, NULL, true );
					break;
				}
			} else {
				// offline check sees key invalid
				// build a message about keys being wrong. do not attempt to change the current key state though
				// ( the keys may be valid, but user would have clicked on the dialog anyway, that kind of thing )
				idStr msg;
				idAsyncNetwork::BuildInvalidKeyMsg( msg, valid );
				sessLocal.MessageBox( MSG_OK, msg, common->GetLanguageDict()->GetString( "#str_04310" ), true, NULL, NULL, true );
			}
		} else if ( args.Argc() == 2 && idStr::Icmp( args.Argv(1), "force" ) == 0 ) {
			// cancelled in force mode
			cmdSystem->BufferCommandText( CMD_EXEC_APPEND, "quit\n" );
			cmdSystem->ExecuteCommandBuffer();
		}
	} while ( retkey );
	recursed = false;
}

/*
===============================================================================

SESSION LOCAL

===============================================================================
*/

/*
===============
idSessionLocal::Clear
===============
*/
void idSessionLocal::Clear() {

	insideUpdateScreen = false;
	insideExecuteMapChange = false;
	loadClickPending = false;

	loadingSaveGame = false;
	savegameFile = NULL;
	savegameVersion = 0;

	ultraNightmare = false;
	ultraNightmareSave.Clear();
	restartMenuUltraNightmare = false;
	restartMenuBannerSaved = false;
	menuShotPending = false;

	currentMapName.Clear();
	aviDemoShortName.Clear();
	msgFireBack[ 0 ].Clear();
	msgFireBack[ 1 ].Clear();

	timeHitch = 0;

	rw = NULL;
	sw = NULL;
	menuSoundWorld = NULL;
	readDemo = NULL;
	writeDemo = NULL;
	renderdemoVersion = 0;
	cmdDemoFile = NULL;
	mapClassicTics = false;
	cmdDemoClassicTics = -1;

	syncNextGameFrame = false;
	mapSpawned = false;
	objectiveFailed = false;
	guiActive = NULL;
	aviCaptureMode = false;
	timeDemo = TD_NO;
	timeDemoStats.frameMs.Clear();
	timeDemoStats.gpuMs.Clear();
	memset( &timeDemoStats, 0, sizeof( timeDemoStats ) ); // idLists: zeroed == empty
	timeDemoStats.lastFrameStart = -1.0;
	waitingOnBind = false;
	lastPacifierTime = 0;

	msgRunning = false;
	guiMsgRestore = NULL;
	msgIgnoreButtons = false;

	bytesNeededForMapLoad = 0;

#if ID_CONSOLE_LOCK
	emptyDrawCount = 0;
#endif
	ClearWipe();

	loadGameList.Clear();
	modsList.Clear();

	authEmitTimeout = 0;
	authWaitBox = false;

	authMsg.Clear();
}

/*
===============
idSessionLocal::idSessionLocal
===============
*/
idSessionLocal::idSessionLocal() {
	guiInGame = guiMainMenu = guiIntro \
		= guiRestartMenu = guiLoading = guiGameOver = guiActive \
		= guiTest = guiMsg = guiMsgRestore = guiTakeNotes = guiSubtitles = NULL;

	menuSoundWorld = NULL;

	demoversion=false;

	Clear();
}

/*
===============
idSessionLocal::~idSessionLocal
===============
*/
idSessionLocal::~idSessionLocal() {
}

/*
===============
idSessionLocal::Stop

called on errors and game exits
===============
*/
void idSessionLocal::Stop() {
	ClearWipe();

	// clear mapSpawned and demo playing flags
	UnloadMap();

	// disconnect async client
	idAsyncNetwork::client.DisconnectFromServer();

	// kill async server
	idAsyncNetwork::server.Kill();

	if ( sw ) {
		sw->StopAllSounds();
	}

	insideUpdateScreen = false;
	insideExecuteMapChange = false;

	// DUDE: a savegame load an error interrupted (an incomplete save, the game's own restore
	// errors) left its file open and loadingSaveGame set, which the next map start would take
	// for a load in progress
	if ( savegameFile != NULL ) {
		fileSystem->CloseFile( savegameFile );
		savegameFile = NULL;
	}
	loadingSaveGame = false;

	// drop all guis
	SetGUI( NULL, NULL );
}

/*
===============
idSessionLocal::Shutdown
===============
*/
void idSessionLocal::Shutdown() {
	int i;

	if ( aviCaptureMode ) {
		EndAVICapture();
	}

	if(timeDemo == TD_YES) {
		// else the game freezes when showing the timedemo results
		timeDemo = TD_YES_THEN_QUIT;
	}

	Stop();

	if ( rw ) {
		delete rw;
		rw = NULL;
	}

	if ( sw ) {
		delete sw;
		sw = NULL;
	}

	if ( menuSoundWorld ) {
		delete menuSoundWorld;
		menuSoundWorld = NULL;
	}

	mapSpawnData.serverInfo.Clear();
	mapSpawnData.syncedCVars.Clear();
	for ( i = 0; i < MAX_ASYNC_CLIENTS; i++ ) {
		mapSpawnData.userInfo[i].Clear();
		mapSpawnData.persistentPlayerInfo[i].Clear();
	}

	if ( guiMainMenu_MapList != NULL ) {
		guiMainMenu_MapList->Shutdown();
		uiManager->FreeListGUI( guiMainMenu_MapList );
		guiMainMenu_MapList = NULL;
	}

	Clear();
}

/*
===============
idSessionLocal::IsMultiplayer
===============
*/
bool	idSessionLocal::IsMultiplayer() {
	return idAsyncNetwork::IsActive();
}

/*
================
idSessionLocal::StartWipe

Draws and captures the current state, then starts a wipe with that image
================
*/
void idSessionLocal::StartWipe( const char *_wipeMaterial, bool hold ) {
	console->Close();

	// render the current screen into a texture for the wipe model
	renderSystem->CropRenderSize( 640, 480, true );

	Draw();

	renderSystem->CaptureRenderToImage( "_scratch");
	renderSystem->UnCrop();

	wipeMaterial = declManager->FindMaterial( _wipeMaterial, false );

	wipeStartTime = Sys_Milliseconds();
	wipeStopTime = wipeStartTime + com_wipeSeconds.GetFloat() * 1000.0f;
	wipeHold = hold;
}

/*
================
idSessionLocal::CompleteWipe
================
*/
void idSessionLocal::CompleteWipe() {
	if ( com_ticNumber == 0 ) {
		// if the tic counting hasn't started, we would hang here
		wipeStopTime = 0;
		UpdateScreen( true );
		return;
	}
	while ( Sys_Milliseconds() < wipeStopTime ) {
#if ID_CONSOLE_LOCK
		emptyDrawCount = 0;
#endif
		UpdateScreen( true );
	}
}


/*
================
idSessionLocal::ShowLoadingGui
================
*/
void idSessionLocal::ShowLoadingGui() {
	if ( com_ticNumber == 0 ) {
		return;
	}
	console->Close();

	// introduced in D3XP code. don't think it actually fixes anything, but doesn't hurt either
#if 1
	// Try and prevent the while loop from being skipped over (long hitch on the main thread?)
	int stop = Sys_Milliseconds() + 1000;
	int force = 10;
	while ( Sys_Milliseconds() < stop || force-- > 0 ) {
		Com_UpdateFrameTime(); // DG: put updating com_frameTime into a function
		session->Frame();
		session->UpdateScreen( false );
	}
#else
	int stop = com_ticNumber + 1000.0f / USERCMD_MSEC * 1.0f;
	while ( com_ticNumber < stop ) {
		com_frameTime = com_ticNumber * USERCMD_MSEC;
		session->Frame();
		session->UpdateScreen( false );
	}
#endif
}



/*
================
idSessionLocal::ClearWipe
================
*/
void idSessionLocal::ClearWipe( void ) {
	wipeHold = false;
	wipeStopTime = 0;
	wipeStartTime = 16;
}

/*
================
Session_TestGUI_f
================
*/
static void Session_TestGUI_f( const idCmdArgs &args ) {
	sessLocal.TestGUI( args.Argv(1) );
}

/*
================
idSessionLocal::TestGUI
================
*/
void UI_CallStartup( idUserInterface *gui );		// UserInterface.cpp (DUDE: Prey's CallStartup)

void idSessionLocal::TestGUI( const char *guiName ) {
	if ( guiName && *guiName ) {
		guiTest = uiManager->FindGui( guiName, true, false, true );
		// DUDE: Prey's help screen (guis/help.gui) lists key bindings, which its game fills; show them here too
		if ( guiTest != NULL && GameTitle::Get().title == GAME_TITLE_PREY ) {
			guiTest->SetKeyBindingNames();
			UI_CallStartup( guiTest );		// as its game does (onStartup)
		}
	} else {
		guiTest = NULL;
	}
}

/*
================
FindUnusedFileName
================
*/
static idStr FindUnusedFileName( const char *format ) {
	int i;
	char	filename[1024];

	for ( i = 0 ; i < 999 ; i++ ) {
		sprintf( filename, format, i );
		int len = fileSystem->ReadFile( filename, NULL, NULL );
		if ( len <= 0 ) {
			return filename;	// file doesn't exist
		}
	}

	return filename;
}

/*
================
Session_DemoShot_f
================
*/
static void Session_DemoShot_f( const idCmdArgs &args ) {
	if ( args.Argc() != 2 ) {
		idStr filename = FindUnusedFileName( "demos/shot%03i.demo" );
		sessLocal.DemoShot( filename );
	} else {
		sessLocal.DemoShot( va( "demos/shot_%s.demo", args.Argv(1) ) );
	}
}

#ifndef	ID_DEDICATED
/*
================
Session_RecordDemo_f
================
*/
static void Session_RecordDemo_f( const idCmdArgs &args ) {
	if ( args.Argc() != 2 ) {
		idStr filename = FindUnusedFileName( "demos/demo%03i.demo" );
		sessLocal.StartRecordingRenderDemo( filename );
	} else {
		sessLocal.StartRecordingRenderDemo( va( "demos/%s.demo", args.Argv(1) ) );
	}
}

/*
================
Session_CompressDemo_f
================
*/
static void Session_CompressDemo_f( const idCmdArgs &args ) {
	if ( args.Argc() == 2 ) {
		sessLocal.CompressDemoFile( "2", args.Argv(1) );
	} else if ( args.Argc() == 3 ) {
		sessLocal.CompressDemoFile( args.Argv(2), args.Argv(1) );
	} else {
		common->Printf("use: CompressDemo <file> [scheme]\nscheme is the same as com_compressDemo, defaults to 2" );
	}
}

/*
================
Session_StopRecordingDemo_f
================
*/
static void Session_StopRecordingDemo_f( const idCmdArgs &args ) {
	sessLocal.StopRecordingRenderDemo();
}

/*
================
Session_PlayDemo_f
================
*/
static void Session_PlayDemo_f( const idCmdArgs &args ) {
	if ( args.Argc() >= 2 ) {
		sessLocal.StartPlayingRenderDemo( va( "demos/%s", args.Argv(1) ) );
	}
}

/*
================
Session_TimeDemo_f
================
*/
static void Session_TimeDemo_f( const idCmdArgs &args ) {
	if ( args.Argc() >= 2 ) {
		sessLocal.TimeRenderDemo( va( "demos/%s", args.Argv(1) ), ( args.Argc() > 2 ) );
	}
}

/*
================
Session_TimeDemoQuit_f
================
*/
static void Session_TimeDemoQuit_f( const idCmdArgs &args ) {
	// DUDE: `twice` as timeDemo takes it - an un-timed first pass precaches the demo's textures / models. A render demo does no
	// level load, so without it every texture loads on first sight INSIDE the timed pass: ~5 s of 400-800 ms stalls in demo1
	// (2026-11-02, r_hitchTrace) that a level load would have done up front - the benchmark measured loading, not play.
	sessLocal.TimeRenderDemo( va( "demos/%s", args.Argv(1) ), ( args.Argc() > 2 ) );
	if ( sessLocal.timeDemo == TD_YES ) {
		// this allows hardware vendors to automate some testing
		sessLocal.timeDemo = TD_YES_THEN_QUIT;
	}
}

/*
================
Session_AVIDemo_f
================
*/
static void Session_AVIDemo_f( const idCmdArgs &args ) {
	sessLocal.AVIRenderDemo( va( "demos/%s", args.Argv(1) ) );
}

/*
================
Session_AVIGame_f
================
*/
static void Session_AVIGame_f( const idCmdArgs &args ) {
	sessLocal.AVIGame( args.Argv(1) );
}

/*
================
Session_AVICmdDemo_f
================
*/
static void Session_AVICmdDemo_f( const idCmdArgs &args ) {
	sessLocal.AVICmdDemo( args.Argv(1) );
}

/*
================
Session_WriteCmdDemo_f
================
*/
static void Session_WriteCmdDemo_f( const idCmdArgs &args ) {
	if ( args.Argc() == 1 ) {
		idStr	filename = FindUnusedFileName( "demos/cmdDemo%03i.cdemo" );
		sessLocal.WriteCmdDemo( filename );
	} else if ( args.Argc() == 2 ) {
		sessLocal.WriteCmdDemo( va( "demos/%s.cdemo", args.Argv( 1 ) ) );
	} else {
		common->Printf( "usage: writeCmdDemo [demoName]\n" );
	}
}

/*
================
Session_PlayCmdDemo_f
================
*/
static void Session_PlayCmdDemo_f( const idCmdArgs &args ) {
	sessLocal.StartPlayingCmdDemo( args.Argv(1) );
}

/*
================
Session_TimeCmdDemo_f
================
*/
static void Session_TimeCmdDemo_f( const idCmdArgs &args ) {
	sessLocal.TimeCmdDemo( args.Argv(1) );
}
#endif

/*
================
Session_Disconnect_f
================
*/
static void Session_Disconnect_f( const idCmdArgs &args ) {
	sessLocal.Stop();
	sessLocal.StartMenu();
	if ( soundSystem ) {
		soundSystem->SetMute( false );
	}
}

#ifndef	ID_DEDICATED
/*
================
Session_ExitCmdDemo_f
================
*/
static void Session_ExitCmdDemo_f( const idCmdArgs &args ) {
	if ( !sessLocal.cmdDemoFile ) {
		common->Printf( "not reading from a cmdDemo\n" );
		return;
	}
	fileSystem->CloseFile( sessLocal.cmdDemoFile );
	common->Printf( "Command demo exited at logIndex %i\n", sessLocal.logIndex );
	sessLocal.cmdDemoFile = NULL;
}
#endif

/*
================
idSessionLocal::StartRecordingRenderDemo
================
*/
void idSessionLocal::StartRecordingRenderDemo( const char *demoName ) {
	if ( writeDemo ) {
		// allow it to act like a toggle
		StopRecordingRenderDemo();
		return;
	}

	if ( !demoName[0] ) {
		common->Printf( "idSessionLocal::StartRecordingRenderDemo: no name specified\n" );
		return;
	}

	console->Close();

	writeDemo = new idDemoFile;
	if ( !writeDemo->OpenForWriting( demoName ) ) {
		common->Printf( "error opening %s\n", demoName );
		delete writeDemo;
		writeDemo = NULL;
		return;
	}

	common->Printf( "recording to %s\n", writeDemo->GetName() );

	writeDemo->WriteInt( DS_VERSION );
	writeDemo->WriteInt( RENDERDEMO_VERSION );

	// if we are in a map already, dump the current state
	sw->StartWritingDemo( writeDemo );
	rw->StartWritingDemo( writeDemo );
}

/*
================
idSessionLocal::StopRecordingRenderDemo
================
*/
void idSessionLocal::StopRecordingRenderDemo() {
	if ( !writeDemo ) {
		common->Printf( "idSessionLocal::StopRecordingRenderDemo: not recording\n" );
		return;
	}
	sw->StopWritingDemo();
	rw->StopWritingDemo();

	writeDemo->Close();
	common->Printf( "stopped recording %s.\n", writeDemo->GetName() );
	delete writeDemo;
	writeDemo = NULL;
}

/*
================
idSessionLocal::StopPlayingRenderDemo

Reports timeDemo numbers and finishes any avi recording
================
*/
void idSessionLocal::StopPlayingRenderDemo() {
	if ( !readDemo ) {
		timeDemo = TD_NO;
		R_FrameTraceEnd( NULL );	// r_frameTrace: a stopped timeDemo writes nothing
		return;
	}

	// Record the stop time before doing anything that could be time consuming
	int timeDemoStopTime = Sys_Milliseconds();
	idStr demoName = readDemo->GetName();	// before Close() drops the file (and with it the name)

	EndAVICapture();

	readDemo->Close();

	sw->StopAllSounds();
	soundSystem->SetPlayingSoundWorld( menuSoundWorld );

	common->Printf( "stopped playing %s.\n", demoName.c_str() );
	delete readDemo;
	readDemo = NULL;

	if ( timeDemo ) {
		// report the stats (DUDE benchmark: TimeDemoReport prints the full report and
		// writes it under benchmarks/; the message box gets the summary)
		renderSystem->SetGpuTimerRequested( false );
		float	demoSeconds = ( timeDemoStopTime - timeDemoStartTime ) * 0.001f;
		idStr	message = TimeDemoReport( demoName, demoSeconds );

		common->Printf( "%s\n", message.c_str() );
		if ( timeDemo == TD_YES_THEN_QUIT ) {
			cmdSystem->BufferCommandText( CMD_EXEC_APPEND, "quit\n" );
		} else {
			soundSystem->SetMute( true );
			MessageBox( MSG_OK, message, "Time Demo Results", true );
			soundSystem->SetMute( false );
		}
		timeDemo = TD_NO;
	}
}

/*
================
idSessionLocal::DemoShot

A demoShot is a single frame demo
================
*/
void idSessionLocal::DemoShot( const char *demoName ) {
	StartRecordingRenderDemo( demoName );

	// force draw one frame
	UpdateScreen();

	StopRecordingRenderDemo();
}

/*
================
idSessionLocal::StartPlayingRenderDemo
================
*/
void idSessionLocal::StartPlayingRenderDemo( idStr demoName ) {
	if ( !demoName[0] ) {
		common->Printf( "idSessionLocal::StartPlayingRenderDemo: no name specified\n" );
		return;
	}

	// make sure localSound / GUI intro music shuts up
	sw->StopAllSounds();
	sw->PlayShaderDirectly( "", 0 );
	menuSoundWorld->StopAllSounds();
	menuSoundWorld->PlayShaderDirectly( "", 0 );

	// exit any current game
	Stop();

	// automatically put the console away
	console->Close();

	// bring up the loading screen manually, since demos won't
	// call ExecuteMapChange()
	guiLoading = uiManager->FindGui( GameTitle::Get().loadingGui, true, false, true );
	guiLoading->SetStateString( "demo", common->GetLanguageDict()->GetString( "#str_02087" ) );
	readDemo = new idDemoFile;
	demoName.DefaultFileExtension( ".demo" );
	if ( !readDemo->OpenForReading( demoName ) ) {
		common->Printf( "couldn't open %s\n", demoName.c_str() );
		delete readDemo;
		readDemo = NULL;
		Stop();
		StartMenu();
		soundSystem->SetMute( false );
		return;
	}

	insideExecuteMapChange = true;
	UpdateScreen();
	insideExecuteMapChange = false;
	guiLoading->SetStateString( "demo", "" );

	// setup default render demo settings
	// that's default for <= Doom3 v1.1
	renderdemoVersion = 1;
	savegameVersion = 16;

	AdvanceRenderDemo( true );

	numDemoFrames = 1;

	lastDemoTic = -1;
	timeDemoStartTime = Sys_Milliseconds();
}

// DUDE (com_timeDemoLevelLoad): the media a level load caches for the demo's map, the way ExecuteMapChange gets it - the
// game caches every map entity's spawnArgs and its class (idGameLocal's map precache), the player def ("player_doommarine":
// weapons, items, the flashlight) and, through each entity def's parse, everything their def* keys reference. A def's parse
// only precaches while a map is loaded or loading (DeclEntityDef.cpp: session->GetCurrentMapName()), never in a demo, so the
// def chain is walked here and each dict cached explicitly.
static void TimeDemo_PrecacheDict( const idDict *dict, idStrList &seen, int depth );
static void TimeDemo_PrecacheDef( const char *name, idStrList &seen, int depth ) {
	if ( name == NULL || name[0] == '\0' || depth > 16 || seen.FindIndex( name ) >= 0 ) {
		return;
	}
	seen.Append( name );
	const idDeclEntityDef *def = static_cast<const idDeclEntityDef *>( declManager->FindType( DECL_ENTITYDEF, name, false ) );
	if ( def != NULL ) {
		TimeDemo_PrecacheDict( &def->dict, seen, depth + 1 );
	}
}
static void TimeDemo_PrecacheDict( const idDict *dict, idStrList &seen, int depth ) {
	if ( dict == NULL || game == NULL ) {
		return;
	}
	game->CacheDictionaryMedia( dict );
	for ( const idKeyValue *kv = dict->MatchPrefix( "def" ); kv != NULL; kv = dict->MatchPrefix( "def", kv ) ) {
		TimeDemo_PrecacheDef( kv->GetValue().c_str(), seen, depth );
	}
}
static int TimeDemo_PrecacheMap( const char *mapName ) {
	if ( mapName == NULL || mapName[0] == '\0' || game == NULL ) {
		return -1;
	}
	idStrList seen;
	TimeDemo_PrecacheDef( "player_doommarine", seen, 0 );		// the player and his inventory (Doom 3 / RoE / LM; absent elsewhere)
	idMapFile mapFile;
	if ( !mapFile.Parse( mapName ) ) {
		return -1;
	}
	for ( int i = 0; i < mapFile.GetNumEntities(); i++ ) {
		const idMapEntity *ent = mapFile.GetEntity( i );
		TimeDemo_PrecacheDict( &ent->epairs, seen, 0 );
		TimeDemo_PrecacheDef( ent->epairs.GetString( "classname" ), seen, 0 );
	}
	return mapFile.GetNumEntities();
}

/*
================
idSessionLocal::TimeRenderDemo
================
*/
void idSessionLocal::TimeRenderDemo( const char *demoName, bool twice ) {
	idStr demo = demoName;

	// no sound in time demos
	soundSystem->SetMute( true );

	// DUDE (com_timeDemoLevelLoad): load the demo's map like a level load (ExecuteMapChange's bracket): media referenced
	// between Begin and End loads in EndLevelLoad - textures in parallel on Vulkan, the derived height fields with them - so
	// the timed run streams only what play would stream. Without it every texture of every entity, and of every surface the
	// flashlight or a fireball first lights, loaded synchronously on first sight inside the timed pass: ~5 s of 400-800 ms
	// stalls in demo1 (r_hitchTrace, 2026-11-02). The bracket must open BEFORE the demo's DC_LOADMAP (InitFromMap), or
	// EndLevelLoad would purge the world's own area models as unreferenced.
	extern const char *R_DemoMapName( void );
	extern void R_DemoClearMapName( void );
	extern void R_DemoRestoreMapSettings( void );
	const bool levelLoad = com_timeDemoLevelLoad.GetBool();
	int precachedEntities = -1;
	if ( levelLoad ) {
		R_DemoClearMapName();
		declManager->BeginLevelLoad();
		renderSystem->BeginLevelLoad();
		soundSystem->BeginLevelLoad();
	}

	StartPlayingRenderDemo( demo );

	if ( levelLoad ) {
		const int t0 = Sys_Milliseconds();
		if ( readDemo ) {
			precachedEntities = TimeDemo_PrecacheMap( R_DemoMapName() );
		}
		renderSystem->EndLevelLoad();
		soundSystem->EndLevelLoad( R_DemoMapName() );
		declManager->EndLevelLoad();
		R_DemoRestoreMapSettings();		// EndLevelLoad reset allowNoSpecular; the demo header set it (DC_LOADMAP)
		common->Printf( "timeDemo: %s loaded like a level (%d map entities + the player precached), %d ms\n",
			R_DemoMapName()[0] ? R_DemoMapName() : "(no map)", precachedEntities, Sys_Milliseconds() - t0 );
	}

	if ( twice && readDemo ) {
		// cycle through once to precache everything
		guiLoading->SetStateString( "demo", common->GetLanguageDict()->GetString( "#str_04852" ) );
		guiLoading->StateChanged( com_frameTime );
		while ( readDemo ) {
			insideExecuteMapChange = true;
			UpdateScreen();
			insideExecuteMapChange = false;
			AdvanceRenderDemo( true );
		}
		guiLoading->SetStateString( "demo", "" );
		StartPlayingRenderDemo( demo );
	}


	if ( !readDemo ) {
		return;
	}

	// DUDE benchmark (docs/benchmark.md): a render demo never does a level load, so the
	// occlusion-map precache in EndLevelLoad never runs for it; its models were streamed in
	// during the (twice) precache pass above. Touch their baked occlusion maps now, before
	// timing starts, so the timed pass doesn't hitch loading them on first sight. A no-op
	// without `twice` (no models loaded yet) and when occlusion / precache are off.
	extern void R_PrecacheAllOcclusionMaps( void );
	R_PrecacheAllOcclusionMaps();

	timeDemo = TD_YES;

	// DUDE benchmark: fresh sample set; the GPU timer starts now so its first samples
	// (which lag by the in-flight depth) belong to the demo, and any sample the backend
	// already holds from the loading frames is skipped by serial
	timeDemoStats.frameMs.Clear();
	timeDemoStats.gpuMs.Clear();
	memset( &timeDemoStats, 0, sizeof( timeDemoStats ) );
	timeDemoStats.lastFrameStart = -1.0;
	timeDemoStats.precached = twice;
	timeDemoStats.levelLoad = levelLoad && precachedEntities >= 0;
	renderSystem->SetGpuTimerRequested( true );
	R_FrameTraceBegin();		// r_frameTrace: one CSV row per timed frame (no-op when off)
	renderFrameStats_t fs;
	renderSystem->GetFrameStats( fs );
	timeDemoStats.lastGpuSerial = fs.gpuValid ? fs.gpuSerial : 0;
	common->Printf( "timeDemo: %s playback of %s\n",
		com_timeDemoRealTime.GetBool() ? "real-time" : "classic (one demo frame per rendered frame)", demo.c_str() );
}

/*
================
idSessionLocal::TimeDemoFrame

DUDE benchmark: called once per rendered frame while a timeDemo plays (before the demo
advances), samples the wall frame time and the renderer's last-frame statistics.
================
*/
void idSessionLocal::TimeDemoFrame() {
	timeDemoStats_t &st = timeDemoStats;
	const double now = Sys_MillisecondsPrecise();
	// the first frames of the demo carry one-time setup (render targets, FSR2 context, compute
	// shaders, pipelines: ~380 ms measured) that no later frame repeats; keep them out of the
	// frame-time statistics so the percentiles and the worst frame describe steady play
	const int WARMUP_FRAMES = 3;
	if ( st.lastFrameStart >= 0.0 && st.renderedFrames > WARMUP_FRAMES ) {
		const float ms = (float)( now - st.lastFrameStart );
		st.frameMs.Append( ms );
	}
	st.lastFrameStart = now;
	st.renderedFrames++;

	renderFrameStats_t fs;
	renderSystem->GetFrameStats( fs );
	st.frontEndMs += fs.frontEndMs;
	st.backEndMs += fs.backEndMs;
	st.statFrames++;
	// Scene counters describe the demo's content, so sample them once per demo frame: in
	// real-time mode a demo frame is re-rendered as often as the fps allows, and averaging
	// over rendered frames would weight cheap scenes (more re-renders) over heavy ones -
	// differently on each backend, making the numbers incomparable. The frame just rendered
	// was the first render of demo frame numDemoFrames when that changed since the last sample.
	if ( numDemoFrames != st.lastSceneDemoFrame ) {
		st.drawCalls += fs.drawCalls;
		st.tris += fs.drawTris;
		st.lights += fs.viewLights;
		st.entities += fs.viewEntities;
		st.views += fs.numViews;
		st.sceneFrames++;
		st.lastSceneDemoFrame = numDemoFrames;
	}
	if ( fs.gpuValid && fs.gpuSerial != st.lastGpuSerial ) {
		st.gpuMs.Append( (float)fs.gpuMs );
		st.lastGpuSerial = fs.gpuSerial;
	}
}

static int TimeDemo_SortFloat( const float *a, const float *b ) {
	return ( *a < *b ) ? -1 : ( *a > *b ) ? 1 : 0;
}

static float TimeDemo_Percentile( const idList<float> &sorted, float p ) {
	if ( !sorted.Num() ) {
		return 0.0f;
	}
	int i = (int)( p * ( sorted.Num() - 1 ) + 0.5f );
	i = idMath::ClampInt( 0, sorted.Num() - 1, i );
	return sorted[i];
}

// "name=value" for every listed cvar that exists and is non-zero
static void TimeDemo_ActiveCvars( idStr &out, const char * const *names, int count ) {
	for ( int i = 0; i < count; i++ ) {
		const char *v = cvarSystem->GetCVarString( names[i] );
		if ( !v[0] || !strcmp( v, "0" ) ) {
			continue;
		}
		if ( out.Length() ) {
			out += " ";
		}
		out += va( "%s=%s", names[i], v );
	}
}

/*
================
idSessionLocal::TimeDemoReport

DUDE benchmark: turns the samples into the report (printed to the console and written to
benchmarks/<demo>-<timestamp>.txt plus a row in benchmarks/history.csv under fs_savepath).
Returns the short summary shown in the results message box.
================
*/
idStr idSessionLocal::TimeDemoReport( const char *demoName, float demoSeconds ) {
	timeDemoStats_t &st = timeDemoStats;
	idStr report, summary;

	idStr base = demoName;
	base.StripPath();
	base.StripFileExtension();

	char stamp[32], stampFile[32];
	time_t now = time( NULL );
	strftime( stamp, sizeof( stamp ), "%Y-%m-%d %H:%M:%S", localtime( &now ) );
	strftime( stampFile, sizeof( stampFile ), "%Y%m%d-%H%M%S", localtime( &now ) );

	// ---- environment ----
	renderFrameStats_t fs;
	renderSystem->GetFrameStats( fs );
	static const char *presetNames[] = { "Potato", "Low", "Medium", "High", "Ultra", "Nightmare" };
	const int preset = cvarSystem->GetCVarInteger( "dude_preset" );
	const int presetCount = sizeof( presetNames ) / sizeof( presetNames[0] );
	const char *presetName = ( preset >= 0 && preset < presetCount ) ? presetNames[preset] : "custom";
	const int vsync = cvarSystem->GetCVarInteger( "r_swapInterval" );
	const int maxFps = cvarSystem->GetCVarInteger( "com_maxFPS" );

	report += va( "==== DUDE benchmark: %s ====\n", base.c_str() );
	report += va( "%s  |  %s\n", ENGINE_VERSION, stamp );
	report += va( "backend: %s  |  GPU: %s (driver %s)\n", cvarSystem->GetCVarString( "r_graphicsAPI" ),
		( fs.gpuName && fs.gpuName[0] ) ? fs.gpuName : "unknown", ( fs.gpuDriver && fs.gpuDriver[0] ) ? fs.gpuDriver : "?" );
	report += va( "display: %ix%i %s, vsync %s, com_maxFPS %i%s\n", renderSystem->GetScreenWidth(), renderSystem->GetScreenHeight(),
		renderSystem->IsFullScreen() ? "fullscreen" : "windowed", vsync ? "ON (caps the result)" : "off", maxFps,
		maxFps ? " (caps the result)" : "" );
	static const char * const featureCvars[] = {
		"r_multiSamples", "r_rhiAA", "r_fsr", "r_dlss", "r_dlssMode", "r_upscaleMipBias", "r_lowLatency", "r_hdr", "r_pbr", "r_ssao", "r_ssr", "r_shadowMapping", "r_volumetrics",
		"r_parallax", "r_tessellation", "r_gpuSkinning", "r_occlusionMaps", "r_skinShading", "r_dof", "r_useSoftParticles",
		"r_rtWorld", "r_rtAllLights", "r_rtSunShadows", "r_rtShadowBlur", "r_rtao", "r_rtgi", "r_rtReflections",
		"r_rtPerforatedShadows", "r_rtOpacityMicromaps"
	};
	idStr features;
	TimeDemo_ActiveCvars( features, featureCvars, sizeof( featureCvars ) / sizeof( featureCvars[0] ) );
	report += va( "preset: %s (%i)  |  active: %s\n", presetName, preset, features.Length() ? features.c_str() : "(none)" );

	// ---- playback ----
	// the demo's length on the clock it plays back on: one demo frame per USERCMD_PER_DEMO_FRAME
	// tics of the 60 Hz wall-clock tic timer (game time runs 16 ms/tic, 4% shorter, so the
	// renderView times would understate it)
	const float recordedSeconds = numDemoFrames * USERCMD_PER_DEMO_FRAME / (float)USERCMD_HZ;
	const bool realTime = com_timeDemoRealTime.GetBool();
	report += va( "playback: %s  |  demo: %i frames = %.1f s, played in %.1f s%s  |  precache: %s\n",
		realTime ? "real-time (30 Hz demo clock, rendering decoupled)" : "classic (one demo frame per rendered frame)",
		numDemoFrames, recordedSeconds, demoSeconds,
		( realTime && demoSeconds > recordedSeconds * 1.05f ) ? "  (slower than real time: frames were dropped to keep up)" : "",
		( st.levelLoad && st.precached ) ? "level load + an un-timed pass (twice)" : st.levelLoad ? "level load (com_timeDemoLevelLoad)"
			: st.precached ? "an un-timed pass (twice)" : "NONE - first-sight texture loads are inside the timed pass" );

	// ---- frame rate / frame time ----
	const int frames = st.renderedFrames;
	const float avgFps = ( demoSeconds > 0.0f ) ? frames / demoSeconds : 0.0f;
	report += va( "frames rendered: %i in %.1f s = %.1f fps\n", frames, demoSeconds, avgFps );

	idList<float> sorted = st.frameMs;
	sorted.Sort( TimeDemo_SortFloat );
	float p1Low = 0.0f, p01Low = 0.0f, median = 0.0f, hitchWorst = 0.0f;
	int hitches = 0;
	if ( sorted.Num() ) {
		double sum = 0.0;
		for ( int i = 0; i < sorted.Num(); i++ ) {
			sum += sorted[i];
		}
		median = TimeDemo_Percentile( sorted, 0.5f );
		const float p99 = TimeDemo_Percentile( sorted, 0.99f );
		const float p999 = TimeDemo_Percentile( sorted, 0.999f );
		p1Low = ( p99 > 0.0f ) ? 1000.0f / p99 : 0.0f;
		p01Low = ( p999 > 0.0f ) ? 1000.0f / p999 : 0.0f;
		const float hitchMs = Max( median * 2.5f, median + 5.0f );
		for ( int i = sorted.Num() - 1; i >= 0 && sorted[i] > hitchMs; i-- ) {
			hitches++;
		}
		hitchWorst = sorted[sorted.Num() - 1];
		report += va( "frame time (ms): avg %.2f  median %.2f  min %.2f  max %.2f  (first 3 frames excluded: one-time setup)\n",
			sum / sorted.Num(), median, sorted[0], hitchWorst );
		report += va( "1%% low: %.1f fps (99th percentile %.2f ms)   0.1%% low: %.1f fps (99.9th percentile %.2f ms)\n",
			p1Low, p99, p01Low, p999 );
		report += va( "hitches (frame > %.1f ms = max(2.5x median, median + 5 ms)): %i frames, worst %.1f ms\n", hitchMs, hitches, hitchWorst );
	}

	// ---- CPU / GPU split ----
	const float frameMedian = median; // the reference frame: robust to hitches
	if ( st.statFrames ) {
		const float fe = (float)( st.frontEndMs / st.statFrames );
		const float be = (float)( st.backEndMs / st.statFrames );
		report += va( "CPU renderer (ms/frame): frontend %.2f  backend %.2f  total %.2f%s\n", fe, be, fe + be,
			frameMedian > 0.0f ? va( " (%.0f%% of the median frame)", 100.0f * ( fe + be ) / frameMedian ) : "" );
	}
	float gpuAvg = 0.0f;
	if ( st.gpuMs.Num() ) {
		double sum = 0.0;
		float gmax = 0.0f;
		for ( int i = 0; i < st.gpuMs.Num(); i++ ) {
			sum += st.gpuMs[i];
			gmax = Max( gmax, st.gpuMs[i] );
		}
		gpuAvg = (float)( sum / st.gpuMs.Num() );
		const float share = frameMedian > 0.0f ? 100.0f * gpuAvg / frameMedian : 0.0f;
		report += va( "GPU (ms/frame): avg %.2f  max %.2f  (%.0f%% of the median frame%s)\n", gpuAvg, gmax, share,
			share >= 85.0f ? " -> GPU-bound" : share <= 60.0f ? " -> CPU-bound" : "" );
	} else {
		report += "GPU (ms/frame): n/a (frame timer needs the opengl3 or vulkan backend)\n";
	}
	if ( st.sceneFrames ) {
		report += va( "scene (per demo frame avg, %i sampled): %.0f draw calls, %.0fk triangles, %.1f lights, %.1f entities, %.1f views\n",
			st.sceneFrames, st.drawCalls / st.sceneFrames, st.tris / st.sceneFrames * 0.001, st.lights / st.sceneFrames,
			st.entities / st.sceneFrames, st.views / st.sceneFrames );
	}

	// ---- files ----
	idStr fileName = va( "benchmarks/%s-%s.txt", base.c_str(), stampFile );
	idFile *f = fileSystem->OpenFileWrite( fileName );
	bool reportSaved = false;
	if ( f ) {
		reportSaved = true;
		f->Write( report.c_str(), report.Length() );
		// the exact config for reproducing / diffing runs
		idStr cfg = "\n---- renderer + system cvars ----\n";
		f->Write( cfg.c_str(), cfg.Length() );
		cvarSystem->WriteFlaggedVariables( CVAR_RENDERER | CVAR_SYSTEM, "set", f );
		fileSystem->CloseFile( f );
		report += va( "report: %s (fs_savepath)\n", fileName.c_str() );
	}
	if ( g_frameTraceOn ) {
		// r_frameTrace: every frame's row, beside the report (tools/bench/frametrace_spikes.py reads it)
		const idStr traceName = va( "benchmarks/%s-%s-frames.csv", base.c_str(), stampFile );
		R_FrameTraceEnd( traceName.c_str() );
		report += va( "frame trace: %s (fs_savepath)\n", traceName.c_str() );
	} else {
		R_FrameTraceEnd( NULL );
	}
	const char *histName = "benchmarks/history.csv";
	idFile *probe = fileSystem->OpenFileRead( histName );
	const bool newHistory = ( probe == NULL );
	if ( probe ) {
		fileSystem->CloseFile( probe );
	}
	idFile *h = fileSystem->OpenFileAppend( histName, false, "fs_savepath" );
	if ( h ) {
		if ( newHistory ) {
			h->Printf( "date,demo,backend,preset,width,height,vsync,mode,frames,seconds,avg_fps,p1_low_fps,p01_low_fps,median_ms,cpu_ms,gpu_ms\n" );
		}
		h->Printf( "%s,%s,%s,%i,%i,%i,%i,%s,%i,%.2f,%.2f,%.2f,%.2f,%.3f,%.3f,%.3f\n",
			stamp, base.c_str(), cvarSystem->GetCVarString( "r_graphicsAPI" ), preset,
			renderSystem->GetScreenWidth(), renderSystem->GetScreenHeight(), vsync, realTime ? "realtime" : "classic",
			frames, demoSeconds, avgFps, p1Low, p01Low, median,
			st.statFrames ? ( st.frontEndMs + st.backEndMs ) / st.statFrames : 0.0, gpuAvg );
		fileSystem->CloseFile( h );
	}

	summary = va( "%s: %.1f fps average, 1%% low %.1f fps\n%i frames in %.1f s", base.c_str(), avgFps, p1Low, frames, demoSeconds );
	if ( gpuAvg > 0.0f ) {
		summary += va( ", GPU %.2f ms/frame", gpuAvg );
	}
	summary += reportSaved ? va( "\nfull report: console + %s", fileName.c_str() ) : "\nfull report in the console";
	return summary;
}


/*
================
idSessionLocal::BeginAVICapture
================
*/
void idSessionLocal::BeginAVICapture( const char *demoName ) {
	idStr name = demoName;
	name.ExtractFileBase( aviDemoShortName );
	aviCaptureMode = true;
	aviDemoFrameCount = 0;
	aviTicStart = 0;
	sw->AVIOpen( va( "demos/%s/", aviDemoShortName.c_str() ), aviDemoShortName.c_str() );
}

/*
================
idSessionLocal::EndAVICapture
================
*/
void idSessionLocal::EndAVICapture() {
	if ( !aviCaptureMode ) {
		return;
	}

	sw->AVIClose();

	// write a .roqParam file so the demo can be converted to a roq file
	idFile *f = fileSystem->OpenFileWrite( va( "demos/%s/%s.roqParam",
		aviDemoShortName.c_str(), aviDemoShortName.c_str() ) );
	f->Printf( "INPUT_DIR demos/%s\n", aviDemoShortName.c_str() );
	f->Printf( "FILENAME demos/%s/%s.RoQ\n", aviDemoShortName.c_str(), aviDemoShortName.c_str() );
	f->Printf( "\nINPUT\n" );
	f->Printf( "%s_*.tga [00000-%05i]\n", aviDemoShortName.c_str(), (int)( aviDemoFrameCount-1 ) );
	f->Printf( "END_INPUT\n" );
	delete f;

	common->Printf( "captured %i frames for %s.\n", ( int )aviDemoFrameCount, aviDemoShortName.c_str() );

	aviCaptureMode = false;
}


/*
================
idSessionLocal::AVIRenderDemo
================
*/
void idSessionLocal::AVIRenderDemo( const char *_demoName ) {
	idStr	demoName = _demoName;	// copy off from va() buffer

	StartPlayingRenderDemo( demoName );
	if ( !readDemo ) {
		return;
	}

	BeginAVICapture( demoName.c_str() ) ;

	// I don't understand why I need to do this twice, something
	// strange with the nvidia swapbuffers?
	UpdateScreen();
}

/*
================
idSessionLocal::AVICmdDemo
================
*/
void idSessionLocal::AVICmdDemo( const char *demoName ) {
	StartPlayingCmdDemo( demoName );

	BeginAVICapture( demoName ) ;
}

/*
================
idSessionLocal::AVIGame

Start AVI recording the current game session
================
*/
void idSessionLocal::AVIGame( const char *demoName ) {
	if ( aviCaptureMode ) {
		EndAVICapture();
		return;
	}

	if ( !mapSpawned ) {
		common->Printf( "No map spawned.\n" );
	}

	if ( !demoName || !demoName[0] ) {
		idStr filename = FindUnusedFileName( "demos/game%03i.game" );
		demoName = filename.c_str();

		// write a one byte stub .game file just so the FindUnusedFileName works,
		fileSystem->WriteFile( demoName, demoName, 1 );
	}

	BeginAVICapture( demoName ) ;
}

/*
================
idSessionLocal::CompressDemoFile
================
*/
void idSessionLocal::CompressDemoFile( const char *scheme, const char *demoName ) {
	idStr	fullDemoName = "demos/";
	fullDemoName += demoName;
	fullDemoName.DefaultFileExtension( ".demo" );
	idStr compressedName = fullDemoName;
	compressedName.StripFileExtension();
	compressedName.Append( "_compressed.demo" );

	int savedCompression = cvarSystem->GetCVarInteger("com_compressDemos");
	bool savedPreload = cvarSystem->GetCVarBool("com_preloadDemos");
	cvarSystem->SetCVarBool( "com_preloadDemos", false );
	cvarSystem->SetCVarInteger("com_compressDemos", atoi(scheme) );

	idDemoFile demoread, demowrite;
	if ( !demoread.OpenForReading( fullDemoName ) ) {
		common->Printf( "Could not open %s for reading\n", fullDemoName.c_str() );
		return;
	}
	if ( !demowrite.OpenForWriting( compressedName ) ) {
		common->Printf( "Could not open %s for writing\n", compressedName.c_str() );
		demoread.Close();
		cvarSystem->SetCVarBool( "com_preloadDemos", savedPreload );
		cvarSystem->SetCVarInteger("com_compressDemos", savedCompression);
		return;
	}
	common->SetRefreshOnPrint( true );
	common->Printf( "Compressing %s to %s...\n", fullDemoName.c_str(), compressedName.c_str() );

	static const int bufferSize = 65535;
	char buffer[bufferSize];
	int bytesRead;
	while ( 0 != (bytesRead = demoread.Read( buffer, bufferSize ) ) ) {
		demowrite.Write( buffer, bytesRead );
		common->Printf( "." );
	}

	demoread.Close();
	demowrite.Close();

	cvarSystem->SetCVarBool( "com_preloadDemos", savedPreload );
	cvarSystem->SetCVarInteger("com_compressDemos", savedCompression);

	common->Printf( "Done\n" );
	common->SetRefreshOnPrint( false );

}


/*
===============
idSessionLocal::StartNewGame
===============
*/
void idSessionLocal::StartNewGame( const char *mapName, bool devmap ) {
#ifdef	ID_DEDICATED
	common->Printf( "Dedicated servers cannot start singleplayer games.\n" );
	return;
#else
#if ID_ENFORCE_KEY
	// strict check. don't let a game start without a definitive answer
	if ( !CDKeysAreValid( true ) ) {
		bool prompt = true;
		if ( MaybeWaitOnCDKey() ) {
			// check again, maybe we just needed more time
			if ( CDKeysAreValid( true ) ) {
				// can continue directly
				prompt = false;
			}
		}
		if ( prompt ) {
			cmdSystem->BufferCommandText( CMD_EXEC_NOW, "promptKey force" );
			cmdSystem->ExecuteCommandBuffer();
		}
	}
#endif
	if ( idAsyncNetwork::server.IsActive() ) {
		common->Printf("Server running, use si_map / serverMapRestart\n");
		return;
	}
	if ( idAsyncNetwork::client.IsActive() ) {
		common->Printf("Client running, disconnect from server first\n");
		return;
	}

	// clear the userInfo so the player starts out with the defaults
	mapSpawnData.userInfo[0].Clear();
	mapSpawnData.persistentPlayerInfo[0].Clear();
	mapSpawnData.userInfo[0] = *cvarSystem->MoveCVarsToDict( CVAR_USERINFO );

	mapSpawnData.serverInfo.Clear();
	mapSpawnData.serverInfo = *cvarSystem->MoveCVarsToDict( CVAR_SERVERINFO );
	mapSpawnData.serverInfo.Set( "si_gameType", "singleplayer" );

	// set the devmap key so any play testing items will be given at
	// spawn time to set approximately the right weapons and ammo
	if(devmap) {
		mapSpawnData.serverInfo.Set( "devmap", "1" );
	}

	mapSpawnData.syncedCVars.Clear();
	mapSpawnData.syncedCVars = *cvarSystem->MoveCVarsToDict( CVAR_NETWORKSYNC );

	// DUDE: a new game started at g_skill 4 is an Ultra Nightmare run; anything else ends
	// whatever run state a previous game left behind.
	if ( cvarSystem->GetCVarInteger( "g_skill" ) >= 4 ) {
		BeginUltraNightmareRun();
	} else {
		EndUltraNightmareRun( false );
	}

	MoveToNewMap( mapName );
#endif
}

/*
===============
idSessionLocal::FindMapDef

DUDE: the mapDef of the level being played: <map>_<filter> when a Quake 4 entity filter picks
one of the levels the .map holds (Session_SetEntityFilter), else <map>.
===============
*/
const idDeclEntityDef *idSessionLocal::FindMapDef( const char *mapName ) const {
	const idDecl *mapDecl = NULL;
	const char *entityFilter = mapSpawnData.serverInfo.GetString( "si_entityFilter" );
	if ( GameTitle::Get().entityFilters && entityFilter[0] != '\0' ) {
		mapDecl = declManager->FindType( DECL_MAPDEF, va( "%s_%s", mapName, entityFilter ), false );
	}
	if ( mapDecl == NULL ) {
		mapDecl = declManager->FindType( DECL_MAPDEF, mapName, false );
	}
	return static_cast<const idDeclEntityDef *>( mapDecl );
}

/*
===============
idSessionLocal::GetAutoSaveName
===============
*/
idStr idSessionLocal::GetAutoSaveName( const char *mapName ) const {
	const idDeclEntityDef *mapDef = FindMapDef( mapName );
	if ( mapDef ) {
		mapName = common->GetLanguageDict()->GetString( mapDef->dict.GetString( "name", mapName ) );
	}
	// Fixme: Localization
	return va( "^3AutoSave:^0 %s", mapName );
}

/*
===============
idSessionLocal::GetUltraNightmareSaveName

DUDE: display name of an Ultra Nightmare checkpoint (the .txt description line)
===============
*/
idStr idSessionLocal::GetUltraNightmareSaveName( const char *mapName ) const {
	const idDeclEntityDef *mapDef = FindMapDef( mapName );
	if ( mapDef ) {
		mapName = common->GetLanguageDict()->GetString( mapDef->dict.GetString( "name", mapName ) );
	}
	return va( "^1Ultra Nightmare:^0 %s", mapName );
}

/*
===============
idSessionLocal::BeginUltraNightmareRun

DUDE: a fresh Ultra Nightmare run gets its own checkpoint slot, named after the
run's start time so two runs on one machine never overwrite each other.
===============
*/
void idSessionLocal::BeginUltraNightmareRun( void ) {
	time_t now = time( NULL );
	char stamp[32];
	strftime( stamp, sizeof( stamp ), "%Y%m%d_%H%M%S", localtime( &now ) );
	ultraNightmare = true;
	ultraNightmareSave = va( "UltraNightmare_%s", stamp );
	common->Printf( "Ultra Nightmare run started, checkpoint slot '%s'\n", ultraNightmareSave.c_str() );
}

/*
===============
idSessionLocal::EndUltraNightmareRun

DUDE: leaves Ultra Nightmare mode; on death the run's checkpoint is erased so the
playthrough cannot be resumed.
===============
*/
void idSessionLocal::EndUltraNightmareRun( bool wipeSave ) {
	if ( wipeSave && ultraNightmareSave.Length() ) {
		idStr slot = ultraNightmareSave;
		ScrubSaveGameFileName( slot );
		fileSystem->RemoveFile( va( "savegames/%s.save", slot.c_str() ) );
		fileSystem->RemoveFile( va( "savegames/%s.tga", slot.c_str() ) );
		fileSystem->RemoveFile( va( "savegames/%s.txt", slot.c_str() ) );
		common->Printf( "Ultra Nightmare run over, checkpoint '%s' erased\n", slot.c_str() );
	}
	ultraNightmare = false;
	ultraNightmareSave.Clear();
}

/*
===============
idSessionLocal::MoveToNewMap

Leaves the existing userinfo and serverinfo
===============
*/
void idSessionLocal::MoveToNewMap( const char *mapName ) {
	mapSpawnData.serverInfo.Set( "si_map", mapName );

	ExecuteMapChange();

	if ( ultraNightmare ) {
		// DUDE: Ultra Nightmare — the map-start checkpoint is the run's only save and part of
		// the mode's rules, so it ignores com_disableAutoSaves. Every map start rewrites the
		// run's single slot, so a run never has more than one file on disk.
		if ( !mapSpawnData.serverInfo.GetBool( "devmap" ) ) {
			SaveGame( GetUltraNightmareSaveName( mapName ), true, ultraNightmareSave );
		}
	} else if ( !com_disableAutoSaves.GetBool() && !mapSpawnData.serverInfo.GetBool("devmap") ) {
		// Autosave at the beginning of the level - DG: unless disabled with "com_disableAutoSaves 1"

		// DG: set an explicit savename to avoid problems with autosave names
		//     (they were translated which caused problems like all alpha labs parts
		//      getting the same filename in spanish, probably because the strings contained
		//      dots and everything behind them was cut off as "file extension".. see #305)
		idStr saveFileName = "Autosave_";
		saveFileName += mapName;
		// DUDE: Quake 4's two levels in one .map need their own autosaves
		const char *entityFilter = mapSpawnData.serverInfo.GetString( "si_entityFilter" );
		if ( GameTitle::Get().entityFilters && entityFilter[0] != '\0' ) {
			saveFileName += "_";
			saveFileName += entityFilter;
		}
		SaveGame( GetAutoSaveName( mapName ), true, saveFileName );
	}

	SetGUI( NULL, NULL );
}

/*
==============
SaveCmdDemoFromFile
==============
*/
void idSessionLocal::SaveCmdDemoToFile( idFile *file ) {

	// DUDE: com_classicTics - note the tic the level ran at in the demo's copy of the serverinfo, so
	// playback runs the same one (the usercmds only replay in step on it)
	if ( mapClassicTics ) {
		idDict serverInfo = mapSpawnData.serverInfo;
		serverInfo.SetBool( CMDDEMO_CLASSIC_TICS_KEY, true );
		serverInfo.WriteToFileHandle( file );
	} else {
		mapSpawnData.serverInfo.WriteToFileHandle( file );
	}

	for ( int i = 0 ; i < MAX_ASYNC_CLIENTS ; i++ ) {
		mapSpawnData.userInfo[i].WriteToFileHandle( file );
		mapSpawnData.persistentPlayerInfo[i].WriteToFileHandle( file );
	}

	file->Write( &mapSpawnData.mapSpawnUsercmd, sizeof( mapSpawnData.mapSpawnUsercmd ) );

	if ( numClients < 1 ) {
		numClients = 1;
	}
	file->Write( loggedUsercmds, numClients * logIndex * sizeof( loggedUsercmds[0] ) );
}

/*
==============
idSessionLocal::LoadCmdDemoFromFile
==============
*/
bool idSessionLocal::LoadCmdDemoFromFile( idFile *file ) {

	mapSpawnData.serverInfo.ReadFromFileHandle( file );

	// DUDE: com_classicTics - the tic the demo was recorded at (SaveCmdDemoToFile); a demo without
	// the key ran at 60 Hz. Not passed on to the game.
	const bool classicTics = mapSpawnData.serverInfo.GetBool( CMDDEMO_CLASSIC_TICS_KEY );
	mapSpawnData.serverInfo.Delete( CMDDEMO_CLASSIC_TICS_KEY );

	for ( int i = 0 ; i < MAX_ASYNC_CLIENTS ; i++ ) {
		mapSpawnData.userInfo[i].ReadFromFileHandle( file );
		mapSpawnData.persistentPlayerInfo[i].ReadFromFileHandle( file );
	}
	file->Read( &mapSpawnData.mapSpawnUsercmd, sizeof( mapSpawnData.mapSpawnUsercmd ) );
	return classicTics;
}

/*
==============
idSessionLocal::WriteCmdDemo

Dumps the accumulated commands for the current level.
This should still work after disconnecting from a level
==============
*/
void idSessionLocal::WriteCmdDemo( const char *demoName, bool save ) {

	if ( !demoName[0] ) {
		common->Printf( "idSessionLocal::WriteCmdDemo: no name specified\n" );
		return;
	}

	idStr statsName;
	if (save) {
		statsName = demoName;
		statsName.StripFileExtension();
		statsName.DefaultFileExtension(".stats");
	}

	common->Printf( "writing save data to %s\n", demoName );

	idFile *cmdDemoFile = fileSystem->OpenFileWrite( demoName );
	if ( !cmdDemoFile ) {
		common->Printf( "Couldn't open for writing %s\n", demoName );
		return;
	}

	if ( save ) {
		cmdDemoFile->Write( &logIndex, sizeof( logIndex ) );
	}

	SaveCmdDemoToFile( cmdDemoFile );

	if ( save ) {
		idFile *statsFile = fileSystem->OpenFileWrite( statsName );
		if ( statsFile ) {
			statsFile->Write( &statIndex, sizeof( statIndex ) );
			statsFile->Write( loggedStats, numClients * statIndex * sizeof( loggedStats[0] ) );
			fileSystem->CloseFile( statsFile );
		}
	}

	fileSystem->CloseFile( cmdDemoFile );
}

/*
===============
idSessionLocal::FinishCmdLoad
===============
*/
void idSessionLocal::FinishCmdLoad() {
}

/*
===============
idSessionLocal::StartPlayingCmdDemo
===============
*/
void idSessionLocal::StartPlayingCmdDemo(const char *demoName) {
	// exit any current game
	Stop();

	idStr fullDemoName = "demos/";
	fullDemoName += demoName;
	fullDemoName.DefaultFileExtension( ".cdemo" );
	cmdDemoFile = fileSystem->OpenFileRead(fullDemoName);

	if ( cmdDemoFile == NULL ) {
		common->Printf( "Couldn't open %s\n", fullDemoName.c_str() );
		return;
	}

	guiLoading = uiManager->FindGui( GameTitle::Get().loadingGui, true, false, true );
	//cmdDemoFile->Read(&loadGameTime, sizeof(loadGameTime));

	const bool recordedClassicTics = LoadCmdDemoFromFile(cmdDemoFile);

	// start the map, at the game tic the demo was recorded at (DUDE: com_classicTics)
	cmdDemoClassicTics = recordedClassicTics ? 1 : 0;
	ExecuteMapChange();

	if ( mapClassicTics != recordedClassicTics ) {
		// its usercmds would replay out of step and the run would go differently
		common->Warning( "%s was recorded at Doom 3's original 62.5 Hz tic (com_classicTics), which this game can't run - not playing it", fullDemoName.c_str() );
		Stop();
		return;
	}

	cmdDemoFile = fileSystem->OpenFileRead(fullDemoName);

	// have to do this twice as the execmapchange clears the cmddemofile
	LoadCmdDemoFromFile(cmdDemoFile);

	// run one frame to get the view angles correct
	RunGameTic();
}

/*
===============
idSessionLocal::TimeCmdDemo
===============
*/
void idSessionLocal::TimeCmdDemo( const char *demoName ) {
	StartPlayingCmdDemo( demoName );
	ClearWipe();
	UpdateScreen();

	int		startTime = Sys_Milliseconds();
	int		count = 0;
	int		minuteStart, minuteEnd;
	float	sec;

	// run all the frames in sequence
	minuteStart = startTime;

	while( cmdDemoFile ) {
		RunGameTic();
		count++;

		if ( count / 3600 != ( count - 1 ) / 3600 ) {
			minuteEnd = Sys_Milliseconds();
			sec = ( minuteEnd - minuteStart ) / 1000.0;
			minuteStart = minuteEnd;
			common->Printf( "minute %i took %3.1f seconds\n", count / 3600, sec );
			UpdateScreen();
		}
	}

	int		endTime = Sys_Milliseconds();
	sec = ( endTime - startTime ) / 1000.0;
	common->Printf( "%i seconds of game, replayed in %5.1f seconds\n", count / 60, sec );
}

/*
===============
idSessionLocal::UnloadMap

Performs cleanup that needs to happen between maps, or when a
game is exited.
Exits with mapSpawned = false
===============
*/
void idSessionLocal::UnloadMap() {
	StopPlayingRenderDemo();

	// DUDE: com_classicTics - no map, so back to the 60 Hz tic (menus, render demos and timedemos
	// run on it); ExecuteMapChange latches the next map's
	Com_ResetGameTicRate();

	// end the current map in the game
	if ( game ) {
		game->MapShutdown();
	}

	if ( cmdDemoFile ) {
		fileSystem->CloseFile( cmdDemoFile );
		cmdDemoFile = NULL;
	}

	if ( writeDemo ) {
		StopRecordingRenderDemo();
	}

	mapSpawned = false;
	objectiveFailed = false;

	// DG: that state needs to be reset now
	Sys_SetInteractiveIngameGuiActive( false, NULL );
}

// DUDE: a TGA's width / height, from its header (bytes 12-15); fallback when unreadable
static float Prey_TgaAspect( const char *path, float fallback ) {
	idFile *f = fileSystem->OpenFileRead( path );
	if ( f == NULL ) {
		return fallback;
	}
	byte header[18];
	float aspect = fallback;
	if ( f->Read( header, sizeof( header ) ) == sizeof( header ) ) {
		const int w = header[12] | ( header[13] << 8 );
		const int h = header[14] | ( header[15] << 8 );
		if ( w > 0 && h > 0 ) {
			aspect = (float)w / (float)h;
		}
	}
	fileSystem->CloseFile( f );
	return aspect;
}

/*
===============
idSessionLocal::LoadLoadingGui
===============
*/
void idSessionLocal::LoadLoadingGui( const char *mapName ) {
	// load / program a gui to stay up on the screen while loading
	idStr stripped = mapName;
	stripped.StripFileExtension();
	stripped.StripPath();

	char guiMap[ MAX_STRING_CHARS ];
	idStr::Copynz( guiMap, va( "guis/map/%s.gui", stripped.c_str() ), MAX_STRING_CHARS );
	// give the gamecode a chance to override
	game->GetMapLoadingGUI( guiMap );

	// DUDE: a Quake 4 mapDef can name its own loading screen ("loadgui": airdefense1's
	// guis/loading/intro.gui); Doom 3's mapDefs have no such key
	const idDeclEntityDef *mapDef = FindMapDef( mapName );
	const char *mapDefGui = mapDef != NULL ? mapDef->dict.GetString( "loadgui" ) : "";

	if ( uiManager->CheckGui( guiMap ) ) {
		guiLoading = uiManager->FindGui( guiMap, true, false, true );
	} else if ( mapDefGui[0] != '\0' && uiManager->CheckGui( mapDefGui ) ) {
		guiLoading = uiManager->FindGui( mapDefGui, true, false, true );
	} else {
		guiLoading = uiManager->FindGui( GameTitle::Get().loadingGui, true, false, true );
	}
	guiLoading->SetStateFloat( "map_loading", 0.0f );
	// DUDE: Quake 4's loading screen (guis/loading/generic.gui) shows the level's picture and
	// name from its mapDef; Doom 3's mapDefs have no loadimage and its per-map GUIs carry both
	if ( mapDef != NULL && mapDef->dict.GetString( "loadimage" )[0] != '\0' ) {
		guiLoading->SetStateString( "loading_bkgnd", mapDef->dict.GetString( "loadimage" ) );
		guiLoading->SetStateString( "loading_levelname",
			common->GetLanguageDict()->GetString( mapDef->dict.GetString( "name", mapName ) ) );
	}
	// DUDE: Prey's one loading GUI (guis/map/loading.gui) draws "gui::image" behind the level's name,
	// "gui::friendlyname", and its engine fills both (retail PREY.exe 1.4 as openPREY reads it:
	// idSessionLocal::LoadLoadingGui, idFileSystemLocal::FindMapScreenshot). The picture: a loading
	// save's own screenshot, else guis/assets/loading/<map>, else the generic guis/assets/loading/loading
	// (retail also looks in addon paks not mounted yet; DUDE does not). The name: the mapDef's, localized,
	// else the map's.
	if ( GameTitle::Get().title == GAME_TITLE_PREY ) {
		idStr image;
		if ( loadingSaveGame && savegameFile != NULL ) {
			idStr shot = savegameFile->GetName();
			shot.SetFileExtension( ".tga" );
			if ( fileSystem->ReadFile( shot, NULL, NULL ) != -1 ) {
				image = shot;
				// DUDE: its shape, so the loading screen fills the screen with it (idWindow::DrawBackground)
				// instead of squeezing a widescreen capture into the 4:3 menu
				guiLoading->SetStateFloat( "imageAspect", Prey_TgaAspect( shot, 4.0f / 3.0f ) );
				// the same save name may hold a newer screenshot than the one already loaded
				const idMaterial *material = declManager->FindMaterial( image );
				if ( material != NULL ) {
					material->ReloadImages( false );
				}
			}
		}
		// DUDE (opt-in): the map's 21:9 recapture, drawn over the whole screen (idWindow::DrawBackground)
		// on a screen wider than 4:3 only, from the aspect where menus fit to 4:3 (idDeviceContext::SetMenuScaleFix,
		// as Quake 4's widescreen loading screen, Q4Gui_SetWidescreenVars): a 4:3 screen keeps retail's picture
		const int loadW = renderSystem->GetScreenWidth(), loadH = renderSystem->GetScreenHeight();
		const bool wideScreen = loadH > 0 && (float)loadW / (float)loadH > 1.4f;
		if ( image.IsEmpty() && com_preyWideLoading.GetBool() && wideScreen ) {
			const idStr wideShot = va( "guis/assets/loading/wide/%s", stripped.c_str() );
			idFile *f = fileSystem->OpenFileRead( wideShot + ".tga" );
			if ( f != NULL ) {
				// its shape: the screen crops it to that, whatever window the capture got
				fileSystem->CloseFile( f );
				image = wideShot;
				guiLoading->SetStateFloat( "imageAspect", Prey_TgaAspect( wideShot + ".tga", 21.0f / 9.0f ) );
			}
		}
		if ( image.IsEmpty() ) {
			const idStr mapShot = va( "guis/assets/loading/%s", stripped.c_str() );
			image = ( fileSystem->ReadFile( mapShot + ".tga", NULL, NULL ) != -1 ) ? mapShot : idStr( "guis/assets/loading/loading" );
		}
		guiLoading->SetStateString( "image", image );
		guiLoading->SetStateString( "friendlyname", mapDef != NULL ? common->GetLanguageDict()->GetString( mapDef->dict.GetString( "name", mapName ) ) : mapName );
		guiLoading->StateChanged( com_frameTime );
	}
	// DUDE: Quake 4's loading GUIs (guis/loading/*.gui) are 640x480 layouts with 4:3 art but,
	// unlike its menus and Doom 3's per-map loading GUIs, carry no "menugui 1", so they
	// stretched to the screen's width. Fit them to 4:3 like menus (r_scaleMenusTo43) through
	// the "scaleto43" state switch; this runs after uiManager->Reload, which resets the flags.
	if ( GameTitle::Get().title == GAME_TITLE_QUAKE4 ) {
		guiLoading->SetStateBool( "scaleto43", r_scaleMenusTo43.GetBool() );
		// DUDE's widescreen fill of the loading screens (quake4/GuiPatchesQ4.cpp)
		Q4Gui_SetWidescreenVars( guiLoading, r_scaleMenusTo43.GetBool() );
		guiLoading->StateChanged( com_frameTime );
	}
}

/*
===============
idSessionLocal::GetBytesNeededForMapLoad
===============
*/
int idSessionLocal::GetBytesNeededForMapLoad( const char *mapName ) {
	const idDeclEntityDef *mapDef = FindMapDef( mapName );
	if ( mapDef ) {
		return mapDef->dict.GetInt( va("size%d", Max( 0, com_machineSpec.GetInteger() ) ) );
	} else {
		if ( com_machineSpec.GetInteger() < 2 ) {
			return 200 * 1024 * 1024;
		} else {
			return 400 * 1024 * 1024;
		}
	}
}

/*
===============
idSessionLocal::SetBytesNeededForMapLoad
===============
*/
void idSessionLocal::SetBytesNeededForMapLoad( const char *mapName, int bytesNeeded ) {
	idDeclEntityDef *mapDef = const_cast<idDeclEntityDef *>( FindMapDef( mapName ) );

	if ( com_updateLoadSize.GetBool() && mapDef ) {
		// we assume that if com_updateLoadSize is true then the file is writable

		mapDef->dict.SetInt( va("size%d", com_machineSpec.GetInteger()), bytesNeeded );

		idStr declText = "\nmapDef ";
		declText += mapDef->GetName();
		declText += " {\n";
		for (int i=0; i<mapDef->dict.GetNumKeyVals(); i++) {
			const idKeyValue *kv = mapDef->dict.GetKeyVal( i );
			if ( kv && (kv->GetKey().Cmp("classname") != 0 ) ) {
				declText += "\t\"" + kv->GetKey() + "\"\t\t\"" + kv->GetValue() + "\"\n";
			}
		}
		declText += "}";
		mapDef->SetText( declText );
		mapDef->ReplaceSourceFileText();
	}
}

/*
===============
idSessionLocal::ExecuteMapChange

Performs the initialization of a game based on mapSpawnData, used for both single
player and multiplayer, but not for renderDemos, which don't
create a game at all.
Exits with mapSpawned = true
===============
*/
void idSessionLocal::ExecuteMapChange( bool noFadeWipe ) {
	int		i;
	bool	reloadingSameMap;

	// close console and remove any prints from the notify lines
	console->Close();

	// DUDE: a loading screen still waiting for its click (a map started from its console) is done
	loadClickPending = false;
	if ( guiActive != NULL && guiActive == guiLoading ) {
		guiActive = NULL;
	}

	if ( IsMultiplayer() ) {
		// make sure the mp GUI isn't up, or when players get back in the
		// map, mpGame's menu and the gui will be out of sync.
		SetGUI( NULL, NULL );
	}

	// mute sound
	soundSystem->SetMute( true );

	// clear all menu sounds
	menuSoundWorld->ClearAllSoundEmitters();

	// unpause the game sound world
	// NOTE: we UnPause again later down. not sure this is needed
	if ( sw->IsPaused() ) {
		sw->UnPause();
	}

	if ( !noFadeWipe ) {
		// capture the current screen and start a wipe
		StartWipe( "wipeMaterial", true );

		// immediately complete the wipe to fade out the level transition
		// run the wipe to completion
		CompleteWipe();
	}

	// extract the map name from serverinfo
	idStr mapString = mapSpawnData.serverInfo.GetString( "si_map" );

	idStr fullMapName = "maps/";
	fullMapName += mapString;
	fullMapName.StripFileExtension();

	// shut down the existing game if it is running
	UnloadMap();

	// don't do the deferred caching if we are reloading the same map
	if ( fullMapName == currentMapName ) {
		reloadingSameMap = true;
	} else {
		reloadingSameMap = false;
		currentMapName = fullMapName;
	}

	// note which media we are going to need to load
	if ( !reloadingSameMap ) {
		declManager->BeginLevelLoad();
		renderSystem->BeginLevelLoad();
		soundSystem->BeginLevelLoad();
	}

	uiManager->BeginLevelLoad();
	uiManager->Reload( true );

	// set the loading gui that we will wipe to
	LoadLoadingGui( mapString );

	// cause prints to force screen updates as a pacifier,
	// and draw the loading gui instead of game draws
	insideExecuteMapChange = true;

	// if this works out we will probably want all the sizes in a def file although this solution will
	// work for new maps etc. after the first load. we can also drop the sizes into the default.cfg
	fileSystem->ResetReadCount();
	if ( !reloadingSameMap  ) {
		bytesNeededForMapLoad = GetBytesNeededForMapLoad( mapString.c_str() );
	} else {
		bytesNeededForMapLoad = 30 * 1024 * 1024;
	}

	ClearWipe();

	// let the loading gui spin for 1 second to animate out
	ShowLoadingGui();

	// note any warning prints that happen during the load process
	common->ClearWarnings( mapString );

	// release the mouse cursor
	// before we do this potentially long operation
	Sys_GrabMouseCursor( false );

	// if net play, we get the number of clients during mapSpawnInfo processing
	if ( !idAsyncNetwork::IsActive() ) {
		numClients = 1;
	}

	int start = Sys_Milliseconds();
	LoadTiming_Reset();		// DUDE: load phase timing

	common->Printf( "----- Map Initialization -----\n" );
	common->Printf( "Map: %s\n", mapString.c_str() );

	// DUDE: com_classicTics - the game tic this map runs at: the cvar's, or the one a command demo
	// being started was recorded at. Latched before the game initializes the map, which asks for
	// it (FT_GameTicMSec), and kept until the next map load.
	const bool wantClassicTics = ( cmdDemoClassicTics >= 0 ) ? ( cmdDemoClassicTics != 0 ) : com_classicTics.GetBool();
	cmdDemoClassicTics = -1;
	mapClassicTics = Com_LatchGameTicRate( wantClassicTics, idAsyncNetwork::IsActive() );

	// DUDE: Prey's deathwalk (DEATHWALK_AUTOLOAD, docs/prey-port.md 3.10 P5.5). Retail's session put
	// "shouldappendlevel" and "deathwalkmap" in the server info from the level's mapDef ("deathwalkmap"
	// "maps/game/deathwalk1", or "none"); the game then appends the spirit world's collision and
	// entities, and the render world gets its .proc here. Only when its .map and .proc exist: the game
	// would otherwise find no "dw_worldMap" to link.
	idStr appendMap;
	if ( GameTitle::Get().title == GAME_TITLE_PREY ) {
		idStr defName = mapString;
		defName.StripFileExtension();
		const idDeclEntityDef *mapDef = FindMapDef( defName );
		if ( mapDef != NULL ) {
			appendMap = mapDef->dict.GetString( "deathwalkmap", "none" );
			appendMap.StripFileExtension();
			if ( appendMap.Length() && appendMap.Icmp( "none" ) ) {
				if ( fileSystem->ReadFile( appendMap + ".map", NULL ) <= 0 || fileSystem->ReadFile( appendMap + "." PROC_FILE_EXT, NULL ) <= 0 ) {
					common->Warning( "%s: deathwalk map %s not found, the level loads without it", mapString.c_str(), appendMap.c_str() );
					appendMap.Clear();
				}
			} else {
				appendMap.Clear();
			}
		}
		mapSpawnData.serverInfo.SetBool( "shouldappendlevel", appendMap.Length() > 0 );
		if ( appendMap.Length() ) {
			mapSpawnData.serverInfo.Set( "deathwalkmap", appendMap );
		} else {
			mapSpawnData.serverInfo.Delete( "deathwalkmap" );
		}
	}
	rw->SetAppendedMap( appendMap );

	// let the renderSystem load all the geometry
	if ( !rw->InitFromMap( fullMapName ) ) {
		common->Error( "couldn't load %s", fullMapName.c_str() );
	}

	int t_proc = Sys_Milliseconds();		// DUDE: load phase timing (see breakdown below)

	// for the synchronous networking we needed to roll the angles over from
	// level to level, but now we can just clear everything
	usercmdGen->InitForNewMap();
	memset( &mapSpawnData.mapSpawnUsercmd, 0, sizeof( mapSpawnData.mapSpawnUsercmd ) );

	// set the user info
	for ( i = 0; i < numClients; i++ ) {
		game->SetUserInfo( i, mapSpawnData.userInfo[i], idAsyncNetwork::client.IsActive(), false );
		game->SetPersistentPlayerInfo( i, mapSpawnData.persistentPlayerInfo[i] );
	}

	// load and spawn all other entities ( from a savegame possibly )
	if ( loadingSaveGame && savegameFile ) {
		if ( game->InitFromSaveGame( fullMapName + ".map", rw, sw, savegameFile ) == false ) {
			// If the loadgame failed, restart the map with the player persistent data
			loadingSaveGame = false;
			fileSystem->CloseFile( savegameFile );
			savegameFile = NULL;

			common->Warning( "WARNING: Loading savegame failed, will restart the map with the player persistent data!" );

			game->SetServerInfo( mapSpawnData.serverInfo );
			game->InitFromNewMap( fullMapName + ".map", rw, sw, idAsyncNetwork::server.IsActive(), idAsyncNetwork::client.IsActive(), Sys_Milliseconds() );
		}
	} else {
		game->SetServerInfo( mapSpawnData.serverInfo );
		game->InitFromNewMap( fullMapName + ".map", rw, sw, idAsyncNetwork::server.IsActive(), idAsyncNetwork::client.IsActive(), Sys_Milliseconds() );
	}

	if ( !idAsyncNetwork::IsActive() && !loadingSaveGame ) {
		// spawn players
		for ( i = 0; i < numClients; i++ ) {
			game->SpawnPlayer( i );
		}
	}

	int t_game = Sys_Milliseconds();		// DUDE: load phase timing

	// actually purge/load the media
	if ( !reloadingSameMap ) {
		renderSystem->EndLevelLoad();
		soundSystem->EndLevelLoad( mapString.c_str() );
		declManager->EndLevelLoad();
		SetBytesNeededForMapLoad( mapString.c_str(), fileSystem->GetReadCount() );
	}
	uiManager->EndLevelLoad();

	int t_media = Sys_Milliseconds();		// DUDE: load phase timing

	if ( !idAsyncNetwork::IsActive() && !loadingSaveGame ) {
		// run a few frames to allow everything to settle
		for ( i = 0; i < 10; i++ ) {
			game->RunFrame( mapSpawnData.mapSpawnUsercmd );
		}
	}

	int	msec = Sys_Milliseconds() - start;
	common->Printf( "%6d msec to load %s\n", msec, mapString.c_str() );
	// DUDE: per-phase breakdown to target load-time work. proc = renderSystem geometry
	// (.proc); game = collision/AAS/entity spawn/script (InitFromNewMap); media =
	// model/image/sound EndLevelLoad; settle = the 10 warm-up RunFrame()s.
	common->Printf( "  load phases (msec): proc=%d game=%d media=%d settle=%d\n",
		t_proc - start, t_game - t_proc, t_media - t_game, msec - ( t_media - start ) );
	// DUDE: the asset-parse work a binary cache would attack, totalled over the whole load --
	// render-model parse (any trigger), EXCLUSIVE collision conversion, .aas parse.
	// modelGeom is EXCLUSIVE of the decl first-parse a model triggers (next line) -- pure geometry.
	common->Printf( "  asset parse (msec): modelGeom=%.0f (%d) [static=%.0f/%d md5=%.0f/%d other=%.0f/%d] cmConvert=%.0f (%d) aasLoad=%.0f (%d)\n",
		loadTiming.modelParseMs, loadTiming.modelParseCount,
		loadTiming.modelStaticMs, loadTiming.modelStaticCount,
		loadTiming.modelMd5Ms, loadTiming.modelMd5Count,
		loadTiming.modelOtherMs, loadTiming.modelOtherCount,
		loadTiming.cmConvertMs, loadTiming.cmConvertCount,
		loadTiming.aasLoadMs, loadTiming.aasLoadCount );
	// DUDE: the material/decl TEXT parse triggered on first reference -- what modelGeom excludes
	{
		const double matMs = loadTiming.declParseTypeMs[DECL_MATERIAL];
		const int matCount = loadTiming.declParseTypeCount[DECL_MATERIAL];
		common->Printf( "  decl parse (msec): all=%.0f (%d) material=%.0f (%d) other=%.0f (%d)\n",
			loadTiming.declParseMs, loadTiming.declParseCount, matMs, matCount,
			loadTiming.declParseMs - matMs, loadTiming.declParseCount - matCount );
		// and the rest by type, so the next lever is visible without another instrumentation pass
		idStr byType;
		for ( int t = 0; t < LOADTIMING_DECL_TYPES; t++ ) {
			if ( t == DECL_MATERIAL || loadTiming.declParseTypeCount[t] == 0 ) {
				continue;
			}
			// a slot only accrues when a decl of that (registered) type parsed, so the name lookup is safe
			const char *typeName = ( t < LOADTIMING_DECL_TYPES - 1 ) ? declManager->GetDeclNameFromType( (declType_t)t ) : "?";
			byType += va( " %s=%.0f/%d", typeName, loadTiming.declParseTypeMs[t], loadTiming.declParseTypeCount[t] );
		}
		if ( byType.Length() ) {
			common->Printf( "  decl by type (msec):%s\n", byType.c_str() );
		}
	}
	// DUDE: search-path walks (serial phases only) -- how much of the decl/sound cost is just probing
	common->Printf( "  fs opens (msec): %.0f (%d opens, %d misses)\n",
		loadTiming.fsOpenMs, loadTiming.fsOpenCount, loadTiming.fsOpenMisses );
	// DUDE: inside the md5 bucket -- the remainder is the text lex + joints + weights + bounds
	common->Printf( "  md5 split (msec): deformInfo=%.0f (%d) gpuSkinBake=%.0f (%d) tessBake=%.0f (%d)\n",
		loadTiming.md5DeformInfoMs, loadTiming.md5DeformInfoCount,
		loadTiming.md5GpuSkinMs, loadTiming.md5GpuSkinCount,
		loadTiming.md5TessMs, loadTiming.md5TessCount );
	common->Printf( "  bmodel cache: %d hits, %d misses, %.0f msec writing %d\n",
		loadTiming.bmodelHits, loadTiming.bmodelMisses, loadTiming.bmodelWriteMs, loadTiming.bmodelWrites );

	// let the renderSystem generate interactions now that everything is spawned
	rw->GenerateAllInteractions();

	common->PrintWarnings();

	if ( guiLoading && bytesNeededForMapLoad ) {
		float pct = guiLoading->State().GetFloat( "map_loading" );
		if ( pct < 0.0f ) {
			pct = 0.0f;
		}
		while ( pct < 1.0f ) {
			guiLoading->SetStateFloat( "map_loading", pct );
			guiLoading->StateChanged( com_frameTime );
			Sys_GenerateEvents();
			UpdateScreen();
			pct += 0.05f;
		}
	}

	// DUDE: Quake 4 keeps a new map's loading screen up until the player clicks: its loading GUIs
	// turn "loading" into "click to continue" on a FinishedLoading event and send "close" from a
	// full-screen button. A loaded savegame goes straight in, as in retail. The fade into the game
	// starts with the click (HandleLoadingCommands).
	const bool clickToContinue = GameTitle::Get().title == GAME_TITLE_QUAKE4 && guiLoading != NULL &&
		!loadingSaveGame && !idAsyncNetwork::IsActive() && cvarSystem->GetCVarBool( "com_clickToContinue" );

	if ( !clickToContinue ) {
		// capture the current screen and start a wipe
		StartWipe( "wipe2Material" );
	}

	usercmdGen->Clear();

	// start saving commands for possible writeCmdDemo usage
	logIndex = 0;
	statIndex = 0;
	lastSaveIndex = 0;

	// don't bother spinning over all the tics we spent loading
	lastGameTic = latchedTicNumber = com_ticNumber;

	// remove any prints from the notify lines
	console->ClearNotifyLines();

	// stop drawing the laoding screen
	insideExecuteMapChange = false;

	Sys_SetPhysicalWorkMemory( -1, -1 );

	if ( clickToContinue ) {
		// the loading screen's sounds play until the click; the game's wait, paused
		soundSystem->SetPlayingSoundWorld( menuSoundWorld );
		if ( !sw->IsPaused() ) {
			sw->Pause();
		}
		loadClickPending = true;		// the next frame shows it (callers clear the active GUI first)
	} else {
		// set the game sound world for playback
		soundSystem->SetPlayingSoundWorld( sw );

		// when loading a save game the sound is paused
		if ( sw->IsPaused() ) {
			// unpause the game sound world
			sw->UnPause();
		}
	}

	// restart entity sound playback
	soundSystem->SetMute( false );

	// we are valid for game draws now
	mapSpawned = true;
	Sys_ClearEvents();
}

/*
===============
idSessionLocal::HandleLoadingCommands

What Quake 4's loading screen sends once the map is in: "play <sound>" (its own sounds),
"unmute" and "close" - the player clicked: back to the game's sounds, and fade into the game.
===============
*/
static const char *HandleLoadingGuiCommand( const char *menuCommand ) {
	sessLocal.HandleLoadingCommands( menuCommand );
	return "";		// handled
}

void idSessionLocal::HandleLoadingCommands( const char *menuCommand ) {
	idCmdArgs args;
	args.TokenizeString( menuCommand, false );
	for ( int i = 0; i < args.Argc(); ) {
		const char *cmd = args.Argv( i++ );
		if ( !idStr::Icmp( cmd, "play" ) ) {
			if ( i < args.Argc() ) {
				// the loading screen's own sound world until the click, the game's after it
				idSoundWorld *world = guiActive == guiLoading ? menuSoundWorld : sw;
				world->PlayShaderDirectly( args.Argv( i++ ) );
			}
		} else if ( !idStr::Icmp( cmd, "unmute" ) || !idStr::Icmp( cmd, "close" ) ) {
			if ( guiActive == guiLoading ) {
				ExitMenu();		// the game's sounds, unpaused
				StartWipe( "wipe2Material" );
			}
		}
	}
}

/*
===============
LoadGame_f
===============
*/
void LoadGame_f( const idCmdArgs &args ) {
	console->Close();
	if ( args.Argc() < 2 || idStr::Icmp(args.Argv(1), "quick" ) == 0 ) {
		sessLocal.QuickLoad();
	} else {
		sessLocal.LoadGame( args.Argv(1) );
	}
}

/*
===============
SaveGame_f
===============
*/
void SaveGame_f( const idCmdArgs &args ) {
	if ( args.Argc() < 2 || idStr::Icmp( args.Argv(1), "quick" ) == 0 ) {
		sessLocal.QuickSave();
	} else {
		if ( sessLocal.SaveGame( args.Argv(1) ) ) {
			common->Printf( "Saved %s\n", args.Argv(1) );
		}
	}
}

/*
===============
TakeViewNotes_f
===============
*/
void TakeViewNotes_f( const idCmdArgs &args ) {
	const char *p = ( args.Argc() > 1 ) ? args.Argv( 1 ) : "";
	sessLocal.TakeNotes( p );
}

/*
===============
TakeViewNotes2_f
===============
*/
void TakeViewNotes2_f( const idCmdArgs &args ) {
	const char *p = ( args.Argc() > 1 ) ? args.Argv( 1 ) : "";
	sessLocal.TakeNotes( p, true );
}

/*
===============
idSessionLocal::TakeNotes
===============
*/
void idSessionLocal::TakeNotes( const char *p, bool extended ) {
	if ( !mapSpawned ) {
		common->Printf( "No map loaded!\n" );
		return;
	}

	if ( extended ) {
		guiTakeNotes = uiManager->FindGui( "guis/takeNotes2.gui", true, false, true );

#if 0
		const char *people[] = {
			"Nobody", "Adam", "Brandon", "David", "PHook", "Jay", "Jake",
				"PatJ", "Brett", "Ted", "Darin", "Brian", "Sean"
		};
#else
		const char *people[] = {
			"Tim", "Kenneth", "Robert",
			"Matt", "Mal", "Jerry", "Steve", "Pat",
			"Xian", "Ed", "Fred", "James", "Eric", "Andy", "Seneca", "Patrick", "Kevin",
			"MrElusive", "Jim", "Brian", "John", "Adrian", "Nobody"
		};
#endif
		const int numPeople = sizeof( people ) / sizeof( people[0] );

		idListGUI * guiList_people = uiManager->AllocListGUI();
		guiList_people->Config( guiTakeNotes, "person" );
		for ( int i = 0; i < numPeople; i++ ) {
			guiList_people->Push( people[i] );
		}
		uiManager->FreeListGUI( guiList_people );

	} else {
		guiTakeNotes = uiManager->FindGui( "guis/takeNotes.gui", true, false, true );
	}

	SetGUI( guiTakeNotes, NULL );
	guiActive->SetStateString( "note", "" );
	guiActive->SetStateString( "notefile", p );
	guiActive->SetStateBool( "extended", extended );
	guiActive->Activate( true, com_frameTime );
}

/*
===============
Session_Hitch_f
===============
*/
void Session_Hitch_f( const idCmdArgs &args ) {
	idSoundWorld *sw = soundSystem->GetPlayingSoundWorld();
	if ( sw ) {
		soundSystem->SetMute(true);
		sw->Pause();
		Sys_EnterCriticalSection();
	}
	if ( args.Argc() == 2 ) {
		Sys_Sleep( atoi(args.Argv(1)) );
	} else {
		Sys_Sleep( 100 );
	}
	if ( sw ) {
		Sys_LeaveCriticalSection();
		sw->UnPause();
		soundSystem->SetMute(false);
	}
}

/*
===============
idSessionLocal::ScrubSaveGameFileName

Turns a bad file name into a good one or your money back
===============
*/
void idSessionLocal::ScrubSaveGameFileName( idStr &saveFileName ) const {
	int i;
	idStr inFileName;

	inFileName = saveFileName;
	inFileName.RemoveColors();
	inFileName.StripFileExtension();

	saveFileName.Clear();

	int len = inFileName.Length();
	for ( i = 0; i < len; i++ ) {
		if ( strchr( "',.~!@#$%^&*()[]{}<>\\|/=?+;:-\'\"", inFileName[i] ) ) {
			// random junk
			saveFileName += '_';
		} else if ( (const unsigned char)inFileName[i] >= 128 ) {
			// high ascii chars
			saveFileName += '_';
		} else if ( inFileName[i] == ' ' ) {
			saveFileName += '_';
		} else {
			saveFileName += inFileName[i];
		}
	}
}

/*
===============
idSessionLocal::SaveGame
===============
*/
/*
===============
savegame end marker

DUDE: a save ends with SAVEGAME_END_MAGIC and the offset it starts at, and its header says so
(persistent player info key "dude_saveEnd", taken out before the game library sees it, as the
Ultra Nightmare tag is). Loading checks it before the level loads: a save cut short has lost its
end and is refused up front. Stopping a load once the game library is restoring the level is too
late: tearing down a half-restored level crashes in the game's own code (Prey's player). Other
engines and older DUDE builds read the header key as an unknown one and stop before the marker.
===============
*/
static const int SAVEGAME_END_MAGIC = 0x444e4553;		// "SEND"
static const char *SAVEGAME_END_KEY = "dude_saveEnd";

static bool SaveGameEndIntact( idFile *file ) {
	const int resume = file->Tell();
	const int length = file->Length();
	bool intact = false;
	if ( length >= 8 && resume <= length - 8 && file->Seek( length - 8, FS_SEEK_SET ) == 0 ) {
		int magic = 0, start = -1;
		if ( file->Read( &magic, 4 ) == 4 && file->Read( &start, 4 ) == 4 ) {
			intact = LittleInt( magic ) == SAVEGAME_END_MAGIC && LittleInt( start ) == length - 8;
		}
	}
	file->Seek( resume, FS_SEEK_SET );
	return intact;
}

/*
===============
SaveGameCommit

DUDE: a savegame written to its temporary file (<name>.save.tmp) takes the old save's place once
the whole of it is on disk: its length there must be what was written (a full disk cuts it short),
then the platform moves it over the old one in one step. Anything wrong keeps the old save and
drops the temporary file.
===============
*/
static bool SaveGameCommit( const idStr &tmpOSPath, int savedLength ) {
	idFile *check = fileSystem->OpenExplicitFileRead( tmpOSPath );
	const int onDisk = check != NULL ? check->Length() : -1;
	if ( check != NULL ) {
		fileSystem->CloseFile( check );
	}
	idStr finalOSPath = tmpOSPath;
	finalOSPath.CapLength( finalOSPath.Length() - 4 );		// drop ".tmp"
	bool ok = onDisk == savedLength && savedLength > 0;
	if ( !ok ) {
		common->Warning( "Savegame '%s' was not written completely (%d of %d bytes); the previous save is kept", finalOSPath.c_str(), onDisk, savedLength );
	} else if ( !Sys_ReplaceFile( tmpOSPath, finalOSPath ) ) {
		common->Warning( "Could not move the new savegame into place at '%s'; the previous save is kept", finalOSPath.c_str() );
		ok = false;
	}
	if ( !ok ) {
		remove( tmpOSPath.c_str() );
	}
	fileSystem->ClearDirCache();
	return ok;
}

/*
===============
idFile_SaveGameRead

DUDE: the savegame as the session and the game library read it. A read that comes back short means
the file ends early - written by a build that crashed while saving, or copied in part - and the
data the game would read in its place is whatever its buffer held, which it then trusts as object
counts, class names and pointers. Such a read stops the load at once with an error instead: the
session drops back to the menu (Stop() closes this file), before anything was built from garbage.
Every game library reads its save through this, so it covers mods as well.
===============
*/
class idFile_SaveGameRead : public idFile {
public:
							idFile_SaveGameRead( idFile *file ) : file( file ) {}
	virtual					~idFile_SaveGameRead() { fileSystem->CloseFile( file ); }
	virtual const char *	GetName( void ) { return file->GetName(); }
	virtual const char *	GetFullPath( void ) { return file->GetFullPath(); }
	virtual int				Read( void *buffer, int len ) {
		const int got = file->Read( buffer, len );
		if ( len > 0 && got < len ) {
			const int kept = got > 0 ? got : 0;
			memset( static_cast<byte *>( buffer ) + kept, 0, len - kept );
			common->Error( "The savegame '%s' is incomplete: it ends after %d bytes, probably cut short by a crash while saving. Load an earlier save.",
			               file->GetName(), file->Length() );
		}
		return got;
	}
	virtual int				Length( void ) { return file->Length(); }
	virtual ID_TIME_T		Timestamp( void ) { return file->Timestamp(); }
	virtual int				Tell( void ) { return file->Tell(); }
	virtual int				Seek( long offset, fsOrigin_t origin ) { return file->Seek( offset, origin ); }

private:
	idFile *				file;
};

bool idSessionLocal::SaveGame( const char *saveName, bool autosave, const char* saveFileName ) {
#ifdef	ID_DEDICATED
	common->Printf( "Dedicated servers cannot save games.\n" );
	return false;
#else
	int i;
	idStr previewFile, descriptionFile, mapName;
	// DG: support setting an explicit savename to avoid problems with autosave names
	idStr gameFile = (saveFileName != NULL) ? saveFileName : saveName;

	if ( !mapSpawned ) {
		common->Printf( "Not playing a game.\n" );
		return false;
	}

	if ( IsMultiplayer() ) {
		common->Printf( "Can't save during net play.\n" );
		return false;
	}

	if ( game->GetPersistentPlayerInfo( 0 ).GetInt( "health" ) <= 0 ) {
		MessageBox( MSG_OK, common->GetLanguageDict()->GetString ( "#str_04311" ), common->GetLanguageDict()->GetString ( "#str_04312" ), true );
		common->Printf( "You must be alive to save the game\n" );
		return false;
	}

	// DUDE: Prey - nor while deathwalking, as retail's session asked the game ("Check if we're
	// deathwalking for game saves"): the game saves none of the place to return to (hhPlayer's
	// deathwalkLast*), so a deathwalk save came back with garbage and crashed on return
	if ( GameTitle::Get().title == GAME_TITLE_PREY && GamePrey_PlayerIsDeathwalking() ) {
		MessageBox( MSG_OK, common->GetLanguageDict()->GetString ( "#str_04311" ), common->GetLanguageDict()->GetString ( "#str_04312" ), true );
		common->Printf( "You must be alive to save the game (deathwalking)\n" );
		return false;
	}

	// DUDE: Ultra Nightmare — nothing but the session's own map-start checkpoint may be written
	// (covers the menu, the savegame command and quicksaves alike).
	if ( objectiveFailed ) {
		common->Printf( "Can't save after failing an objective\n" );
		return false;
	}

	if ( ultraNightmare && !autosave ) {
		MessageBox( MSG_OK, "Ultra Nightmare has no manual saves. The run is checkpointed only at the start of each map.", "Unable to save", true );
		common->Printf( "Saving is disabled in Ultra Nightmare\n" );
		return false;
	}

	if ( Sys_GetDriveFreeSpace( cvarSystem->GetCVarString( "fs_savepath" ) ) < 25 ) {
		MessageBox( MSG_OK, common->GetLanguageDict()->GetString ( "#str_04313" ), common->GetLanguageDict()->GetString ( "#str_04314" ), true );
		common->Printf( "Not enough drive space to save the game\n" );
		return false;
	}

	idSoundWorld *pauseWorld = soundSystem->GetPlayingSoundWorld();
	if ( pauseWorld ) {
		pauseWorld->Pause();
		soundSystem->SetPlayingSoundWorld( NULL );
	}

	// setup up filenames and paths
	ScrubSaveGameFileName( gameFile );

	gameFile = "savegames/" + gameFile;
	gameFile.SetFileExtension( ".save" );

	previewFile = gameFile;
	previewFile.SetFileExtension( ".tga" );

	descriptionFile = gameFile;
	descriptionFile.SetFileExtension( ".txt" );

	// Open savegame file
	// DUDE: written to <name>.save.tmp and moved over the old save only once complete
	// (SaveGameCommit), so a crash or a full disk while saving keeps the previous save
	const idStr tmpFile = gameFile + ".tmp";
	idFile *fileOut = fileSystem->OpenFileWrite( tmpFile );
	if ( fileOut == NULL ) {
		common->Warning( "Failed to open save file '%s'\n", tmpFile.c_str() );
		if ( pauseWorld ) {
			soundSystem->SetPlayingSoundWorld( pauseWorld );
			pauseWorld->UnPause();
		}
		return false;
	}

	// Write SaveGame Header:
	// Game Name / Version / Map Name / Persistant Player Info

	// game
	const char *gamename = GAME_NAME;
	fileOut->WriteString( gamename );

	// version (DUDE: our own revision above dhewm3's number, see DUDE_SAVEGAME_REVISION)
	fileOut->WriteInt( SAVEGAME_VERSION | ( DUDE_SAVEGAME_REVISION << DUDE_SAVEGAME_REVISION_SHIFT ) );

	// map
	mapName = mapSpawnData.serverInfo.GetString( "si_map" );
	fileOut->WriteString( mapName );

	// persistent player info
	for ( i = 0; i < MAX_ASYNC_CLIENTS; i++ ) {
		mapSpawnData.persistentPlayerInfo[i] = game->GetPersistentPlayerInfo( i );
		if ( i == 0 && ultraNightmare ) {
			// DUDE: tag the header so loading this file re-enters Ultra Nightmare mode without
			// needing anything from the game DLL (the tag never reaches the game's own copy)
			mapSpawnData.persistentPlayerInfo[i].Set( "dude_ultraNightmare", "1" );
		}
		if ( i == 0 ) {
			mapSpawnData.persistentPlayerInfo[i].Set( SAVEGAME_END_KEY, "1" );	// DUDE: ends with the marker
		}
		mapSpawnData.persistentPlayerInfo[i].WriteToFileHandle( fileOut );
	}
	mapSpawnData.persistentPlayerInfo[0].Delete( "dude_ultraNightmare" );
	mapSpawnData.persistentPlayerInfo[0].Delete( SAVEGAME_END_KEY );

	// let the game save its state
	game->SaveGame( fileOut );

	// DUDE: the end marker (SaveGameEndIntact)
	const int stateEnd = fileOut->Tell();
	fileOut->WriteInt( SAVEGAME_END_MAGIC );
	fileOut->WriteInt( stateEnd );

	// close the sava game file, and put it in the old one's place
	const int savedLength = fileOut->Tell();
	const idStr tmpOSPath = fileOut->GetFullPath();
	fileSystem->CloseFile( fileOut );
	if ( !SaveGameCommit( tmpOSPath, savedLength ) ) {
		if ( pauseWorld ) {
			soundSystem->SetPlayingSoundWorld( pauseWorld );
			pauseWorld->UnPause();
		}
		return false;
	}

	// Write screenshot
	if ( !autosave ) {
		renderSystem->CropRenderSize( 320, 240, false );
		game->Draw( 0 );
		renderSystem->CaptureRenderToFile( previewFile, true );
		renderSystem->UnCrop();
	}

	// Write description, which is just a text file with
	// the unclean save name on line 1, map name on line 2, screenshot on line 3
	idFile *fileDesc = fileSystem->OpenFileWrite( descriptionFile );
	if ( fileDesc == NULL ) {
		common->Warning( "Failed to open description file '%s'\n", descriptionFile.c_str() );
		if ( pauseWorld ) {
			soundSystem->SetPlayingSoundWorld( pauseWorld );
			pauseWorld->UnPause();
		}
		return false;
	}

	idStr description = saveName;
	description.Replace( "\\", "\\\\" );
	description.Replace( "\"", "\\\"" );

	const idDeclEntityDef *mapDef = static_cast<const idDeclEntityDef *>(declManager->FindType( DECL_MAPDEF, mapName, false ));
	if ( mapDef ) {
		mapName = common->GetLanguageDict()->GetString( mapDef->dict.GetString( "name", mapName ) );
	}

	fileDesc->Printf( "\"%s\"\n", description.c_str() );
	fileDesc->Printf( "\"%s\"\n", mapName.c_str());

	if ( autosave ) {
		idStr sshot = mapSpawnData.serverInfo.GetString( "si_map" );
		sshot.StripPath();
		sshot.StripFileExtension();
		fileDesc->Printf( "\"guis/assets/autosave/%s\"\n", sshot.c_str() );
	} else {
		fileDesc->Printf( "\"\"\n" );
	}

	fileSystem->CloseFile( fileDesc );

	if ( pauseWorld ) {
		soundSystem->SetPlayingSoundWorld( pauseWorld );
		pauseWorld->UnPause();
	}

	syncNextGameFrame = true;


	return true;
#endif
}

/*
===============
idSessionLocal::LoadGame
===============
*/
bool idSessionLocal::LoadGame( const char *saveName ) {
#ifdef	ID_DEDICATED
	common->Printf( "Dedicated servers cannot load games.\n" );
	return false;
#else
	int i;
	idStr in, loadFile, saveMap, gamename;

	if ( IsMultiplayer() ) {
		common->Printf( "Can't load during net play.\n" );
		return false;
	}

	//Hide the dialog box if it is up.
	StopBox();

	loadFile = saveName;
	ScrubSaveGameFileName( loadFile );
	loadFile.SetFileExtension( ".save" );

	in = "savegames/";
	in += loadFile;

	// Open savegame file
	// only allow loads from the game directory because we don't want a base game to load
	idStr game = cvarSystem->GetCVarString( "fs_game" );
	savegameFile = fileSystem->OpenFileRead( in, true, game.Length() ? game : NULL );

	if ( savegameFile == NULL ) {
		common->Warning( "Couldn't open savegame file %s", in.c_str() );
		return false;
	}
	savegameFile = new idFile_SaveGameRead( savegameFile );	// DUDE: a save that ends early fails cleanly

	loadingSaveGame = true;

	// Read in save game header
	// Game Name / Version / Map Name / Persistant Player Info

	// game
	savegameFile->ReadString( gamename );

	// if this isn't a savegame for the correct game, abort loadgame
	// DUDE: the header names the engine that wrote it - retail Doom 3 and RoE ("DOOM 3"),
	// dhewm3 ("dhewm 3", "ADoom3" on AROS) and DUDE; the game state after it is the same format
	if ( ! ( gamename == GAME_NAME || gamename == "DUDE" || gamename == "DOOM 3" || gamename == "dhewm 3" || gamename == "ADoom3" ) ) {
		common->Warning( "Attempted to load an invalid savegame: %s", in.c_str() );

		loadingSaveGame = false;
		fileSystem->CloseFile( savegameFile );
		savegameFile = NULL;
		return false;
	}

	// version
	savegameFile->ReadInt( savegameVersion );

	// DUDE: our own revision rides above dhewm3's number (0 for every other engine's savegames);
	// the rest of the engine sees dhewm3's version, so its >= 17 / >= 18 checks hold
	const int dudeRevision = savegameVersion >> DUDE_SAVEGAME_REVISION_SHIFT;
	savegameVersion &= ( 1 << DUDE_SAVEGAME_REVISION_SHIFT ) - 1;

	// map
	savegameFile->ReadString( saveMap );

	// persistent player info
	for ( i = 0; i < MAX_ASYNC_CLIENTS; i++ ) {
		mapSpawnData.persistentPlayerInfo[i].ReadFromFileHandle( savegameFile );
	}

	// DUDE: an Ultra Nightmare checkpoint carries a header tag (see SaveGame); loading one
	// resumes that run and makes this file its slot again, so later map starts overwrite it
	// and dying erases it. Loading anything else leaves Ultra Nightmare mode.
	{
		const bool un = mapSpawnData.persistentPlayerInfo[0].GetBool( "dude_ultraNightmare" );
		mapSpawnData.persistentPlayerInfo[0].Delete( "dude_ultraNightmare" );
		ultraNightmare = un;
		ultraNightmareSave.Clear();
		if ( un ) {
			ultraNightmareSave = loadFile;
			ultraNightmareSave.StripFileExtension();
			common->Printf( "Resuming Ultra Nightmare run, checkpoint slot '%s'\n", ultraNightmareSave.c_str() );
		}
	}

	// DUDE: a save whose header promises the end marker but has lost it was cut short: refused
	// here, before the level loads (SaveGameEndIntact)
	{
		const bool promisesEnd = mapSpawnData.persistentPlayerInfo[0].GetBool( SAVEGAME_END_KEY );
		mapSpawnData.persistentPlayerInfo[0].Delete( SAVEGAME_END_KEY );
		if ( promisesEnd && !SaveGameEndIntact( savegameFile ) ) {
			common->Warning( "The savegame '%s' is incomplete (%d bytes), probably cut short while it was written: not loaded", in.c_str(), savegameFile->Length() );
			loadingSaveGame = false;
			fileSystem->CloseFile( savegameFile );
			savegameFile = NULL;
			MessageBox( MSG_OK, "This savegame is incomplete, probably cut short while it was written. Load an earlier save.", "Unable to load", true );
			return false;
		}
	}

	// check the version, if it doesn't match, cancel the loadgame,
	// but still load the map with the persistant playerInfo from the header
	// so that the player doesn't lose too much progress.
	if ( savegameVersion < 16 || savegameVersion > SAVEGAME_VERSION || dudeRevision < 0 || dudeRevision > DUDE_SAVEGAME_REVISION ) { // DUDE supports savegames with v16 - v18
		common->Warning( "Savegame Version mismatch: aborting loadgame and starting level with persistent data" );
		loadingSaveGame = false;
		fileSystem->CloseFile( savegameFile );
		savegameFile = NULL;
	}

	common->Printf( "loading a v%d savegame written by %s (DUDE revision %d)\n", savegameVersion, gamename.c_str(), dudeRevision );

	if ( saveMap.Length() > 0 ) {

		// Start loading map
		mapSpawnData.serverInfo.Clear();

		mapSpawnData.serverInfo = *cvarSystem->MoveCVarsToDict( CVAR_SERVERINFO );
		mapSpawnData.serverInfo.Set( "si_gameType", "singleplayer" );

		mapSpawnData.serverInfo.Set( "si_map", saveMap );

		mapSpawnData.syncedCVars.Clear();
		mapSpawnData.syncedCVars = *cvarSystem->MoveCVarsToDict( CVAR_NETWORKSYNC );

		mapSpawnData.mapSpawnUsercmd[0] = usercmdGen->TicCmd( latchedTicNumber );
		// make sure no buttons are pressed
		mapSpawnData.mapSpawnUsercmd[0].buttons = 0;

		ExecuteMapChange();

		SetGUI( NULL, NULL );
	}

	if ( loadingSaveGame ) {
		fileSystem->CloseFile( savegameFile );
		loadingSaveGame = false;
		savegameFile = NULL;
	}

	return true;
#endif
}

bool idSessionLocal::QuickSave()
{
	idStr saveName = common->GetLanguageDict()->GetString( "#str_07178" );

	idStr saveFilePathBase = saveName;
	ScrubSaveGameFileName( saveFilePathBase );
	saveFilePathBase = "savegames/" + saveFilePathBase;

	const char* game = cvarSystem->GetCVarString( "fs_game" );
	if ( game != NULL && game[0] == '\0' ) {
		game = NULL;
	}

	const int maxNum = com_numQuicksaves.GetInteger();
	int indexToUse = 1;
	ID_TIME_T oldestTime = 0;
	for( int i = 1; i <= maxNum; ++i ) {
		idStr saveFilePath = saveFilePathBase;
		if ( i > 1 ) {
			// the first one is just called "QuickSave" without a number, like before.
			// the others are called "QuickSave2" "QuickSave3" etc
			saveFilePath += i;
		}
		saveFilePath.SetFileExtension( ".save" );

		idFile *f = fileSystem->OpenFileRead( saveFilePath, true, game );
		if ( f == NULL ) {
			// this savegame doesn't exist yet => we can use this index for the name
			indexToUse = i;
			break;
		} else {
			ID_TIME_T ts = f->Timestamp();
			assert( ts != 0 );
			if ( ts < oldestTime || oldestTime == 0 ) {
				// this is the oldest quicksave we found so far => a candidate to be overwritten
				indexToUse = i;
				oldestTime = ts;
			}
			delete f;
		}
	}

	if ( indexToUse > 1 ) {
		saveName += indexToUse;
	}

	if ( SaveGame( saveName ) ) {
		common->Printf( "%s\n", saveName.c_str() );
		return true;
	}
	return false;
}

bool idSessionLocal::QuickLoad()
{
	idStr saveName = common->GetLanguageDict()->GetString( "#str_07178" );

	idStr saveFilePathBase = saveName;
	ScrubSaveGameFileName( saveFilePathBase );
	saveFilePathBase = "savegames/" + saveFilePathBase;

	const char* game = cvarSystem->GetCVarString( "fs_game" );
	if ( game != NULL && game[0] == '\0' ) {
		game = NULL;
	}

	// find the newest QuickSave (or QuickSave2, QuickSave3, ...)
	const int maxNum = com_numQuicksaves.GetInteger();
	int indexToUse = 1;
	ID_TIME_T newestTime = 0;
	for( int i = 1; i <= maxNum; ++i ) {
		idStr saveFilePath = saveFilePathBase;
		if ( i > 1 ) {
			// the first one is just called "QuickSave" without a number, like before.
			// the others are called "QuickSave2" "QuickSave3" etc
			saveFilePath += i;
		}
		saveFilePath.SetFileExtension( ".save" );

		idFile *f = fileSystem->OpenFileRead( saveFilePath, true, game );
		if ( f != NULL ) {
			ID_TIME_T ts = f->Timestamp();
			assert( ts != 0 );
			if ( ts > newestTime ) {
				indexToUse = i;
				newestTime = ts;
			}
			delete f;
		}
	}

	if ( indexToUse > 1 ) {
		saveName += indexToUse;
	}

	return sessLocal.LoadGame( saveName );
}

/*
===============
idSessionLocal::ProcessEvent
===============
*/
bool idSessionLocal::ProcessEvent( const sysEvent_t *event ) {
	// hitting escape anywhere brings up the menu
	// DG: but shift-escape should bring up console instead so ignore that
	if ( !guiActive && event->evType == SE_KEY && event->evValue2 == 1
			&& event->evValue == K_ESCAPE && !idKeyInput::IsDown( K_SHIFT ) ) {
		console->Close();
		if ( game ) {
			idUserInterface	*gui = NULL;
			escReply_t		op;
			op = game->HandleESC( &gui );
			if ( op == ESC_IGNORE ) {
				return true;
			} else if ( op == ESC_GUI ) {
				SetGUI( gui, NULL );
				return true;
			}
		}
		StartMenu();
		return true;
	}

	// let the pull-down console take it if desired
	if ( console->ProcessEvent( event, false ) ) {
		return true;
	}

	// if we are testing a GUI, send all events to it
	if ( guiTest ) {
		// hitting escape exits the testgui
		if ( event->evType == SE_KEY && event->evValue2 == 1 && event->evValue == K_ESCAPE ) {
			guiTest = NULL;
			return true;
		}

		static const char *cmd;
		cmd = guiTest->HandleEvent( event, com_frameTime );
		if ( cmd && cmd[0] ) {
			common->Printf( "testGui event returned: '%s'\n", cmd );
		}
		return true;
	}

	// menus / etc
	if ( guiActive ) {
		MenuEvent( event );
		return true;
	}

	// if we aren't in a game, force the console to take it
	if ( !mapSpawned ) {
		console->ProcessEvent( event, true );
		return true;
	}

	// in game, exec bindings for all key downs
	if ( event->evType == SE_KEY && event->evValue2 == 1 ) {
		idKeyInput::ExecKeyBinding( event->evValue );
		return true;
	}

	return false;
}

/*
===============
idSessionLocal::DrawWipeModel

Draw the fade material over everything that has been drawn
===============
*/
void	idSessionLocal::DrawWipeModel() {
	unsigned now = Sys_Milliseconds();

	if (  wipeStartTime >= wipeStopTime ) {
		return;
	}

	if ( !wipeHold && now > wipeStopTime ) {
		return;
	}

	float fade = ( float )( now - wipeStartTime ) / ( wipeStopTime - wipeStartTime );
	renderSystem->SetColor4( 1, 1, 1, fade );
	renderSystem->DrawStretchPic( 0, 0, 640, 480, 0, 0, 1, 1, wipeMaterial );
}

/*
===============
idSessionLocal::AdvanceRenderDemo
===============
*/
void idSessionLocal::AdvanceRenderDemo( bool singleFrameOnly ) {
	if ( lastDemoTic == -1 ) {
		lastDemoTic = latchedTicNumber - 1;
	}

	int skipFrames = 0;

	// DUDE benchmark: a real-time timeDemo advances on the tic clock like normal playback
	// (skipFrames < 0 = no demo frame due yet, the current view is rendered again), so the
	// demo runs at its recorded speed however fast or slow the frames come
	const bool realTimeDemo = ( timeDemo != TD_NO ) && com_timeDemoRealTime.GetBool();

	if ( !aviCaptureMode && ( !timeDemo || realTimeDemo ) && !singleFrameOnly ) {
		skipFrames = ( (latchedTicNumber - lastDemoTic) / USERCMD_PER_DEMO_FRAME ) - 1;
		// never skip too many frames, just let it go into slightly slow motion
		// (not for the benchmark: it stays on the demo's clock and drops frames instead)
		if ( skipFrames > 4 && !realTimeDemo ) {
			skipFrames = 4;
		}
		lastDemoTic = latchedTicNumber - latchedTicNumber % USERCMD_PER_DEMO_FRAME;
	} else {
		// always advance a single frame with avidemo and classic timedemo
		lastDemoTic = latchedTicNumber;
	}

	while( skipFrames > -1 ) {
		int		ds = DS_FINISHED;

		readDemo->ReadInt( ds );
		if ( ds == DS_FINISHED ) {
			if ( numDemoFrames != 1 ) {
				// if the demo has a single frame (a demoShot), continuously replay
				// the renderView that has already been read
				Stop();
				StartMenu();
			}
			break;
		}
		if ( ds == DS_RENDER ) {
			if ( rw->ProcessDemoCommand( readDemo, &currentDemoRenderView, &demoTimeOffset ) ) {
				// a view is ready to render
				skipFrames--;
				numDemoFrames++;
			}
			continue;
		}
		if ( ds == DS_SOUND ) {
			sw->ProcessDemoCommand( readDemo );
			continue;
		}
		// appears in v1.2, with savegame format 17
		if ( ds == DS_VERSION ) {
			readDemo->ReadInt( renderdemoVersion );
			common->Printf( "reading a v%d render demo\n", renderdemoVersion );
			// set the savegameVersion to current for render demo paths that share the savegame paths
			savegameVersion = SAVEGAME_VERSION;
			continue;
		}
		common->Error( "Bad render demo token" );
	}

	if ( com_showDemo.GetBool() ) {
		common->Printf( "frame:%i DemoTic:%i latched:%i skip:%i\n", numDemoFrames, lastDemoTic, latchedTicNumber, skipFrames );
	}

}

/*
===============
idSessionLocal::DrawCmdGraph

Graphs yaw angle for testing smoothness
===============
*/
static const int	ANGLE_GRAPH_HEIGHT = 128;
static const int	ANGLE_GRAPH_STRETCH = 3;
void idSessionLocal::DrawCmdGraph() {
	if ( !com_showAngles.GetBool() ) {
		return;
	}
	renderSystem->SetColor4( 0.1f, 0.1f, 0.1f, 1.0f );
	renderSystem->DrawStretchPic( 0, 480-ANGLE_GRAPH_HEIGHT, MAX_BUFFERED_USERCMD*ANGLE_GRAPH_STRETCH, ANGLE_GRAPH_HEIGHT, 0, 0, 1, 1, whiteMaterial );
	renderSystem->SetColor4( 0.9f, 0.9f, 0.9f, 1.0f );
	for ( int i = 0 ; i < MAX_BUFFERED_USERCMD-4 ; i++ ) {
		usercmd_t	cmd = usercmdGen->TicCmd( latchedTicNumber - (MAX_BUFFERED_USERCMD-4) + i );
		int h = cmd.angles[1];
		h >>= 8;
		h &= (ANGLE_GRAPH_HEIGHT-1);
		renderSystem->DrawStretchPic( i* ANGLE_GRAPH_STRETCH, 480-h, 1, h, 0, 0, 1, 1, whiteMaterial );
	}
}

/*
===============
idSessionLocal::PacifierUpdate
===============
*/
void idSessionLocal::PacifierUpdate() {
	if ( !insideExecuteMapChange ) {
		return;
	}

	// never do pacifier screen updates while inside the
	// drawing code, or we can have various recursive problems
	if ( insideUpdateScreen ) {
		return;
	}

	int	time = eventLoop->Milliseconds();

	if ( time - lastPacifierTime < 100 ) {
		return;
	}
	lastPacifierTime = time;

	if ( guiLoading && bytesNeededForMapLoad ) {
		float n = fileSystem->GetReadCount();
		float pct = ( n / bytesNeededForMapLoad );
		// pct = idMath::ClampFloat( 0.0f, 100.0f, pct );
		guiLoading->SetStateFloat( "map_loading", pct );
		guiLoading->StateChanged( com_frameTime );
	}

	Sys_GenerateEvents();

	UpdateScreen();

	idAsyncNetwork::client.PacifierUpdate();
	idAsyncNetwork::server.PacifierUpdate();
}

/*
===============
Demo_FitViewToScreen

DUDE: a render demo carries the field of view of the display it was recorded on (demo1 is
4:3: fov_x 90, fov_y 73.7) and its view rect is mapped onto the whole current screen by
RenderViewToViewport, so on any other aspect ratio the projection comes out stretched. Keep
the recorded vertical fov and derive fov_x from the real pixel aspect of the viewport the
rect maps to - the same Hor+ rule the game applies in play (idGameLocal::CalcFov, auto mode).
A demo played at the aspect it was recorded on is unchanged.
===============
*/
static void Demo_FitViewToScreen( renderView_t &view ) {
	if ( view.width <= 0 || view.height <= 0 || view.fov_y <= 0.0f ) {
		return;
	}
	const float screenW = renderSystem->GetScreenWidth();
	const float screenH = renderSystem->GetScreenHeight();
	if ( screenW <= 0.0f || screenH <= 0.0f ) {
		return;
	}
	// the 640x480-virtual rect scales by (screenW/640, screenH/480) into pixels
	const float aspect = ( view.width * screenW / SCREEN_WIDTH ) / ( view.height * screenH / SCREEN_HEIGHT );
	const float halfY = tanf( DEG2RAD( view.fov_y ) * 0.5f );
	view.fov_x = RAD2DEG( 2.0f * atanf( halfY * aspect ) );
}

/*
===============
idSessionLocal::Draw
===============
*/
void idSessionLocal::Draw() {
	D3P_ScopedCPUSample(Session_Draw);
	bool fullConsole = false;

	// DUDE: Prey's menu opens over a still of the game (StartMenu asked for it). Captured here, inside the frame:
	// rendered before BeginFrame, the game's view reused the last frame's dynamic models, whose frame-temporary
	// vertices were already gone (the still's particles drew as long streaks). The game draws into the crop as
	// StartWipe draws it - the whole screen rounded down to powers of two, so the capture fills its texture -
	// then the menu draws over it
	if ( menuShotPending ) {
		menuShotPending = false;
		idUserInterface *menu = guiActive;
		guiActive = NULL;
		renderSystem->CropRenderSize( 640, 480, true );
		Draw();
		renderSystem->CaptureRenderToImage( "_menushot" );
		renderSystem->UnCrop();
		guiActive = menu;
	}

	if ( insideExecuteMapChange || loadClickPending ) {
		if ( guiLoading ) {
			guiLoading->Redraw( com_frameTime );
		}
		if ( guiActive == guiMsg ) {
			guiMsg->Redraw( com_frameTime );
		}
	} else if ( guiTest ) {
		// if testing a gui, clear the screen and draw it
		// clear the background, in case the tested gui is transparent
		// NOTE that you can't use this for aviGame recording, it will tick at real com_frameTime between screenshots..
		renderSystem->SetColor( colorBlack );
		renderSystem->DrawStretchPic( 0, 0, 640, 480, 0, 0, 1, 1, declManager->FindMaterial( "_white" ) );
		guiTest->Redraw( com_frameTime );
	} else if ( guiActive && !guiActive->State().GetBool( "gameDraw" ) ) {

		// draw the frozen gui in the background
		if ( guiActive == guiMsg && guiMsgRestore ) {
			guiMsgRestore->Redraw( com_frameTime );
		}

		// draw the menus full screen
		if ( guiActive == guiTakeNotes && !com_skipGameDraw.GetBool() ) {
			game->Draw( GetLocalClientNum() );
		}

		guiActive->Redraw( com_frameTime );
	} else if ( readDemo ) {
		// DUDE: fit the recorded view to this screen's aspect ratio instead of stretching it
		renderView_t view = currentDemoRenderView;
		Demo_FitViewToScreen( view );
		rw->RenderScene( &view );
		renderSystem->DrawDemoPics();
	} else if ( mapSpawned ) {
		bool gameDraw = false;
		// normal drawing for both single and multi player
		if ( !com_skipGameDraw.GetBool() && GetLocalClientNum() >= 0 ) {
			// draw the game view
			int	start = Sys_Milliseconds();
			gameDraw = game->Draw( GetLocalClientNum() );
			int end = Sys_Milliseconds();
			time_gameDraw += ( end - start );	// note time used for com_speeds
		}
		if ( !gameDraw ) {
			renderSystem->SetColor( colorBlack );
			renderSystem->DrawStretchPic( 0, 0, 640, 480, 0, 0, 1, 1, declManager->FindMaterial( "_white" ) );
		}

		// save off the 2D drawing from the game
		if ( writeDemo ) {
			renderSystem->WriteDemoPics();
		}

		DrawPreySubtitles();
	} else {
#if ID_CONSOLE_LOCK
		if ( com_allowConsole.GetBool() ) {
			console->Draw( true );
		} else {
			emptyDrawCount++;
			if ( emptyDrawCount > 5 ) {
				// it's best if you can avoid triggering the watchgod by doing the right thing somewhere else
				assert( false );
				common->Warning( "idSession: triggering mainmenu watchdog" );
				emptyDrawCount = 0;
				StartMenu();
			}
			renderSystem->SetColor4( 0, 0, 0, 1 );
			renderSystem->DrawStretchPic( 0, 0, SCREEN_WIDTH, SCREEN_HEIGHT, 0, 0, 1, 1, declManager->FindMaterial( "_white" ) );
		}
#else
		// draw the console full screen - this should only ever happen in developer builds
		console->Draw( true );
#endif
		fullConsole = true;
	}

#if ID_CONSOLE_LOCK
	if ( !fullConsole && emptyDrawCount ) {
		common->DPrintf( "idSession: %d empty frame draws\n", emptyDrawCount );
		emptyDrawCount = 0;
	}
	fullConsole = false;
#endif

	// draw the wipe material on top of this if it hasn't completed yet
	DrawWipeModel();

	// draw debug graphs
	DrawCmdGraph();

	// draw the half console / notify console on top of everything
	if ( !fullConsole ) {
		console->Draw( false );
	}
}

/*
===============
idSessionLocal::DrawPreySubtitles

DUDE: Prey. Its engine shows the subtitles of the sounds playing (their shaders' "subtitleN" lines)
over the game view, through guis/subtitles.gui: line N's text in "subtitleTextN", shown with
"subtitleAlphaN" 1. With g_subtitles 0 the lines empty. The text is the #str key's string, its
<PROFANITY> marks resolved by com_profanity.
===============
*/
void idSessionLocal::DrawPreySubtitles() {
	if ( guiSubtitles == NULL ) {
		return;
	}
	idStr keys[SND_PREY_SUBTITLE_SLOTS];
	if ( g_subtitles.GetBool() ) {
		Snd_PreySubtitleKeys( keys );
	}
	bool changed = false;
	bool any = false;
	for ( int i = 0; i < SND_PREY_SUBTITLE_SLOTS; i++ ) {
		any |= !keys[i].IsEmpty();
		if ( keys[i] == subtitleKeys[i] ) {
			continue;
		}
		subtitleKeys[i] = keys[i];
		idStr text;
		if ( !keys[i].IsEmpty() ) {
			Snd_PreyFilterProfanity( common->GetLanguageDict()->GetString( keys[i] ), text );
		}
		guiSubtitles->SetStateString( va( "subtitleText%d", i + 1 ), text );
		guiSubtitles->SetStateFloat( va( "subtitleAlpha%d", i + 1 ), keys[i].IsEmpty() ? 0.0f : 1.0f );
		changed = true;
	}
	if ( changed ) {
		guiSubtitles->StateChanged( com_frameTime );
	}
	if ( any ) {
		guiSubtitles->Redraw( com_frameTime );
	}
}

/*
===============
idSessionLocal::UpdateScreen
===============
*/
void idSessionLocal::UpdateScreen( bool outOfSequence ) {
	D3P_ScopedCPUSample(Session_UpdateScreen);
#ifdef _WIN32

	if ( com_editors ) {
		if ( !Sys_IsWindowVisible() ) {
			return;
		}
	}
#endif

	if ( insideUpdateScreen ) {
		return;
//		common->FatalError( "idSessionLocal::UpdateScreen: recursively called" );
	}

	insideUpdateScreen = true;

	// if this is a long-operation update and we are in windowed mode,
	// release the mouse capture back to the desktop
	if ( outOfSequence ) {
		Sys_GrabMouseCursor( false );
	}

	D3P_BeginCPUSample(Render_BeginFrame);
	renderSystem->BeginFrame( renderSystem->GetScreenWidth(), renderSystem->GetScreenHeight() );
	D3P_EndCPUSample(Render_BeginFrame);

	// draw everything
	Draw();

	D3P_BeginCPUSample(Render_EndFrame);
	if ( com_speeds.GetBool() ) {
		renderSystem->EndFrame( &time_frontend, &time_backend );
	} else {
		renderSystem->EndFrame( NULL, NULL );
	}
	D3P_EndCPUSample(Render_EndFrame);

	insideUpdateScreen = false;
}

/*
===============
idSessionLocal::Frame
===============
*/
extern bool CheckOpenALDeviceAndRecoverIfNeeded();
extern int g_screenshotFormat;
void idSessionLocal::Frame() {
	D3P_ScopedCPUSample(Session_Frame);

	if ( com_asyncSound.GetInteger() == 0 ) {
		soundSystem->AsyncUpdateWrite( Sys_Milliseconds() );
	}

	// DG: periodically check if sound device is still there and try to reset it if not
	//     (calling this from idSoundSystem::AsyncUpdate(), which runs in a separate thread
	//      by default, causes a deadlock when calling idCommon->Warning())
	CheckOpenALDeviceAndRecoverIfNeeded();

	// Editors that completely take over the game
	if ( com_editorActive && ( com_editors & ( EDITOR_RADIANT | EDITOR_GUI ) ) ) {
		return;
	}

#if 0 // handled via Sys_GenerateEvents() -> handleMouseGrab()
	// if the console is down, we don't need to hold
	// the mouse cursor
	if ( console->Active() || com_editorActive ) {
		Sys_GrabMouseCursor( false );
	} else {
		Sys_GrabMouseCursor( true );
	}
#endif

	// save the screenshot and audio from the last draw if needed
	if ( aviCaptureMode ) {
		idStr	name;

		name = va("demos/%s/%s_%05i.tga", aviDemoShortName.c_str(), aviDemoShortName.c_str(), aviTicStart );

		float ratio = 30.0f / ( 1000.0f / USERCMD_MSEC / com_aviDemoTics.GetInteger() );
		aviDemoFrameCount += ratio;
		if ( aviTicStart + 1 != ( int )aviDemoFrameCount ) {
			// skipped frames so write them out
			int c = aviDemoFrameCount - aviTicStart;
			while ( c-- ) {
				g_screenshotFormat = 0;
				renderSystem->TakeScreenshot( com_aviDemoWidth.GetInteger(), com_aviDemoHeight.GetInteger(), name, com_aviDemoSamples.GetInteger(), NULL );
				name = va("demos/%s/%s_%05i.tga", aviDemoShortName.c_str(), aviDemoShortName.c_str(), ++aviTicStart );
			}
		}
		aviTicStart = aviDemoFrameCount;

		// remove any printed lines at the top before taking the screenshot
		console->ClearNotifyLines();

		// this will call Draw, possibly multiple times if com_aviDemoSamples is > 1
		g_screenshotFormat = 0;
		renderSystem->TakeScreenshot( com_aviDemoWidth.GetInteger(), com_aviDemoHeight.GetInteger(), name, com_aviDemoSamples.GetInteger(), NULL );
	}

	// at startup, we may be backwards
	if ( latchedTicNumber > com_ticNumber ) {
		latchedTicNumber = com_ticNumber;
	}

	// se how many tics we should have before continuing
	int	minTic = latchedTicNumber + 1;
	if ( com_minTics.GetInteger() > 1 ) {
		minTic = lastGameTic + com_minTics.GetInteger();
	}

	if ( readDemo ) {
		if ( !timeDemo && numDemoFrames != 1 ) {
			minTic = lastDemoTic + USERCMD_PER_DEMO_FRAME;
		} else {
			// timedemos and demoshots will run as fast as they can, other demos
			// will not run more than 30 hz
			minTic = latchedTicNumber;
		}
	} else if ( writeDemo ) {
		minTic = lastGameTic + USERCMD_PER_DEMO_FRAME;		// demos are recorded at 30 hz
	}

	// fixedTic lets us run a forced number of usercmd each frame without timing
	if ( com_fixedTic.GetInteger() ) {
		minTic = latchedTicNumber;
	}

	// com_interpolate decouples rendering from the game tic rate: don't block waiting for the
	// next tic, just run however many tics are already due (often zero) and let the caller
	// render an interpolated frame. This is what lets us draw faster than USERCMD_HZ.
	if ( com_interpolate.GetBool() && !writeDemo && !readDemo && !com_fixedTic.GetInteger() ) {
		minTic = latchedTicNumber;
	}

	while( 1 ) {
		latchedTicNumber = com_ticNumber;
		if ( latchedTicNumber >= minTic ) {
			break;
		}
		D3P_ScopedCPUSample(WaitForNextFrameTime);
		Com_WaitForNextTicStart();
	}

	if ( authEmitTimeout ) {
		// waiting for a game auth
		if ( Sys_Milliseconds() > authEmitTimeout ) {
			// expired with no reply
			// means that if a firewall is blocking the master, we will let through
			common->DPrintf( "no reply from auth\n" );
			if ( authWaitBox ) {
				// close the wait box
				StopBox();
				authWaitBox = false;
			}
			if ( cdkey_state == CDKEY_CHECKING ) {
				cdkey_state = CDKEY_OK;
			}
			if ( xpkey_state == CDKEY_CHECKING ) {
				xpkey_state = CDKEY_OK;
			}
			// maintain this empty as it's set by auth denials
			authMsg.Empty();
			authEmitTimeout = 0;
			SetCDKeyGuiVars();
		}
	}

	// DUDE: a new Quake 4 map's loading screen, kept up for its click (ExecuteMapChange): the
	// GUI becomes the active one (no game tics run under it), then hears that loading finished -
	// after SetGUI, whose first event would swallow the sound the GUI starts then
	if ( loadClickPending ) {
		loadClickPending = false;
		if ( mapSpawned && guiActive == NULL && guiLoading != NULL ) {
			SetGUI( guiLoading, HandleLoadingGuiCommand );
			guiLoading->HandleNamedEvent( "FinishedLoading" );
		} else {
			// something else took the screen (a message box): the game's sounds back, straight in
			soundSystem->SetPlayingSoundWorld( sw );
			if ( sw->IsPaused() ) {
				sw->UnPause();
			}
			StartWipe( "wipe2Material" );
		}
	}

	// send frame and mouse events to active guis
	GuiFrameEvents();

	// advance demos
	if ( readDemo ) {
		if ( timeDemo ) {
			TimeDemoFrame();	// DUDE benchmark sample for the frame just rendered
		}
		AdvanceRenderDemo( false );
		return;
	}

	//------------ single player game tics --------------

	if ( !mapSpawned || guiActive ) {
		// early exit, won't do RunGameTic .. but still need to update mouse position for GUIs
		usercmdGen->GetDirectUsercmd();
	}

	if ( !mapSpawned ) {
		return;
	}

	if ( guiActive ) {
		lastGameTic = latchedTicNumber;
		return;
	}

	// in message box / GUIFrame, idSessionLocal::Frame is used for GUI interactivity
	// but we early exit to avoid running game frames
	if ( idAsyncNetwork::IsActive() ) {
		return;
	}

	// check for user info changes
	if ( cvarSystem->GetModifiedFlags() & CVAR_USERINFO ) {
		mapSpawnData.userInfo[0] = *cvarSystem->MoveCVarsToDict( CVAR_USERINFO );
		game->SetUserInfo( 0, mapSpawnData.userInfo[0], false, false );
		cvarSystem->ClearModifiedFlags( CVAR_USERINFO );
	}

	// see how many usercmds we are going to run
	int	numCmdsToRun = latchedTicNumber - lastGameTic;

	// don't let a long onDemand sound load unsync everything
	if ( timeHitch ) {
		int	skip = timeHitch / USERCMD_MSEC;
		lastGameTic += skip;
		numCmdsToRun -= skip;
		timeHitch = 0;
	}

	// don't get too far behind after a hitch
	if ( numCmdsToRun > 10 ) {
		lastGameTic = latchedTicNumber - 10;
	}

	// never use more than USERCMD_PER_DEMO_FRAME,
	// which makes it go into slow motion when recording
	if ( writeDemo ) {
		int fixedTic = USERCMD_PER_DEMO_FRAME;
		// we should have waited long enough
		if ( numCmdsToRun < fixedTic ) {
			common->Error( "idSessionLocal::Frame: numCmdsToRun < fixedTic" );
		}
		// we may need to dump older commands
		lastGameTic = latchedTicNumber - fixedTic;
	} else if ( com_fixedTic.GetInteger() > 0 ) {
		// this may cause commands run in a previous frame to
		// be run again if we are going at above the real time rate
		lastGameTic = latchedTicNumber - com_fixedTic.GetInteger();
	} else if (	aviCaptureMode ) {
		lastGameTic = latchedTicNumber - com_aviDemoTics.GetInteger();
	}

	// force only one game frame update this frame.  the game code requests this after skipping cinematics
	// so we come back immediately after the cinematic is done instead of a few frames later which can
	// cause sounds played right after the cinematic to not play.
	if ( syncNextGameFrame ) {
		lastGameTic = latchedTicNumber - 1;
		syncNextGameFrame = false;
	}

	// create client commands, which will be sent directly
	// to the game
	if ( com_showTics.GetBool() ) {
		common->Printf( "%i ", latchedTicNumber - lastGameTic );
	}

	int	gameTicsToRun = latchedTicNumber - lastGameTic;
	int i;
	for ( i = 0 ; i < gameTicsToRun ; i++ ) {
		RunGameTic();
		if ( !mapSpawned ) {
			// exited game play
			break;
		}
		if ( syncNextGameFrame ) {
			// long game frame, so break out and continue executing as if there was no hitch
			break;
		}
	}
}

/*
================
idSessionLocal::RunGameTic
================
*/
void idSessionLocal::RunGameTic() {
	D3P_ScopedCPUSample(Session_RunGameTic);
	logCmd_t	logCmd;
	usercmd_t	cmd;

	// if we are doing a command demo, read or write from the file
	if ( cmdDemoFile ) {
		if ( !cmdDemoFile->Read( &logCmd, sizeof( logCmd ) ) ) {
			common->Printf( "Command demo completed at logIndex %i\n", logIndex );
			fileSystem->CloseFile( cmdDemoFile );
			cmdDemoFile = NULL;
			if ( aviCaptureMode ) {
				EndAVICapture();
				Shutdown();
			}
			// we fall out of the demo to normal commands
			// the impulse and chat character toggles may not be correct, and the view
			// angle will definitely be wrong
		} else {
			cmd = logCmd.cmd;
			cmd.ByteSwap();
			logCmd.consistencyHash = LittleInt( logCmd.consistencyHash );
		}
	}

	// if we didn't get one from the file, get it locally
	if ( !cmdDemoFile ) {
		// get a locally created command
		cmd = usercmdGen->GetDirectUsercmd();
		lastGameTic++;
	}

	// run the game logic every player move
	int	start = Sys_Milliseconds();
	const double startF = Sys_MillisecondsPrecise();
	gameReturn_t	ret = game->RunFrame( &cmd );

	int end = Sys_Milliseconds();
	time_gameFrame += end - start;	// note time used for com_speeds
	time_gameFrameMs += Sys_MillisecondsPrecise() - startF;

	// check for constency failure from a recorded command
	if ( cmdDemoFile ) {
		if ( ret.consistencyHash != logCmd.consistencyHash ) {
			common->Printf( "Consistency failure on logIndex %i\n", logIndex );
			Stop();
			return;
		}
	}

	// save the cmd for cmdDemo archiving
	if ( logIndex < MAX_LOGGED_USERCMDS ) {
		loggedUsercmds[logIndex].cmd = cmd;
		// save the consistencyHash for demo playback verification
		loggedUsercmds[logIndex].consistencyHash = ret.consistencyHash;
		if (logIndex % 30 == 0 && statIndex < MAX_LOGGED_STATS) {
			loggedStats[statIndex].health = ret.health;
			loggedStats[statIndex].heartRate = ret.heartRate;
			loggedStats[statIndex].stamina = ret.stamina;
			loggedStats[statIndex].combat = ret.combat;
			statIndex++;
		}
		logIndex++;
	}

	syncNextGameFrame = ret.syncNextGameFrame;

	if ( ret.sessionCommand[0] ) {
		idCmdArgs args;

		args.TokenizeString( ret.sessionCommand, false );

		if ( !idStr::Icmp( args.Argv(0), "map" ) ) {
			// get current player states
			for ( int i = 0 ; i < numClients ; i++ ) {
				mapSpawnData.persistentPlayerInfo[i] = game->GetPersistentPlayerInfo( i );
			}
			// clear the devmap key on serverinfo, so player spawns
			// won't get the map testing items
			mapSpawnData.serverInfo.Delete( "devmap" );

			// go to the next map (Quake 4's target_endLevel adds the level's entity filter)
			Session_SetEntityFilter( args.Argv( 2 ) );
			MoveToNewMap( args.Argv(1) );
		} else if ( !idStr::Icmp( args.Argv(0), "devmap" ) ) {
			mapSpawnData.serverInfo.Set( "devmap", "1" );
			Session_SetEntityFilter( args.Argv( 2 ) );
			MoveToNewMap( args.Argv(1) );
		} else if ( !idStr::Icmp( args.Argv(0), "objectiveFailed" ) ) {
			// DUDE: Quake 4's failed objective ("objectiveFailed <title>"): the game fades out, shows
			// the title on its objective HUD and sends "died" itself; until then, no saving
			objectiveFailed = true;
		} else if ( !idStr::Icmp( args.Argv(0), "died" ) ) {
			// DUDE: Ultra Nightmare — death ends the run: erase its checkpoint. The player then gets
			// the very same restart menu as any other death, reduced to its Main Menu row.
			const bool ultraNightmareDeath = ultraNightmare;
			if ( ultraNightmareDeath ) {
				EndUltraNightmareRun( true );
			}
			// restart on the same map
			UnloadMap();
			ConfigureRestartMenu( ultraNightmareDeath );
			SetGUI(guiRestartMenu, NULL);
		} else if ( !idStr::Icmp( args.Argv(0), "disconnect" ) ) {
			cmdSystem->BufferCommandText( CMD_EXEC_INSERT, "stoprecording ; disconnect" );
		} else if ( !idStr::Icmp( args.Argv(0), "endOfGame" ) || !idStr::Icmp( args.Argv(0), "endOfDemo" ) ) {
			// DUDE: Quake 4's campaign end (target_endLevel "endOfGame"); Doom 3's game sends
			// "disconnect" for the same moment
			cmdSystem->BufferCommandText( CMD_EXEC_INSERT, "stoprecording ; disconnect" );
		}
	}
}

/*
===============
idSessionLocal::Init

Called in an orderly fashion at system startup,
so commands, cvars, files, etc are all available
===============
*/
void idSessionLocal::Init() {

	common->Printf( "----- Initializing Session -----\n" );

	cmdSystem->AddCommand( "writePrecache", Sess_WritePrecache_f, CMD_FL_SYSTEM|CMD_FL_CHEAT, "writes precache commands" );

#ifndef	ID_DEDICATED
	cmdSystem->AddCommand( "map", Session_Map_f, CMD_FL_SYSTEM, "loads a map", idCmdSystem::ArgCompletion_MapName );
	cmdSystem->AddCommand( "devmap", Session_DevMap_f, CMD_FL_SYSTEM, "loads a map in developer mode", idCmdSystem::ArgCompletion_MapName );
	cmdSystem->AddCommand( "testmap", Session_TestMap_f, CMD_FL_SYSTEM, "tests a map", idCmdSystem::ArgCompletion_MapName );

	cmdSystem->AddCommand( "writeCmdDemo", Session_WriteCmdDemo_f, CMD_FL_SYSTEM, "writes a command demo" );
	cmdSystem->AddCommand( "playCmdDemo", Session_PlayCmdDemo_f, CMD_FL_SYSTEM, "plays back a command demo" );
	cmdSystem->AddCommand( "timeCmdDemo", Session_TimeCmdDemo_f, CMD_FL_SYSTEM, "times a command demo" );
	cmdSystem->AddCommand( "exitCmdDemo", Session_ExitCmdDemo_f, CMD_FL_SYSTEM, "exits a command demo" );
	cmdSystem->AddCommand( "aviCmdDemo", Session_AVICmdDemo_f, CMD_FL_SYSTEM, "writes AVIs for a command demo" );
	cmdSystem->AddCommand( "aviGame", Session_AVIGame_f, CMD_FL_SYSTEM, "writes AVIs for the current game" );

	cmdSystem->AddCommand( "recordDemo", Session_RecordDemo_f, CMD_FL_SYSTEM, "records a demo" );
	cmdSystem->AddCommand( "stopRecording", Session_StopRecordingDemo_f, CMD_FL_SYSTEM, "stops demo recording" );
	cmdSystem->AddCommand( "playDemo", Session_PlayDemo_f, CMD_FL_SYSTEM, "plays back a demo", idCmdSystem::ArgCompletion_DemoName );
	cmdSystem->AddCommand( "timeDemo", Session_TimeDemo_f, CMD_FL_SYSTEM, "benchmarks a demo (timeDemo demo1 [twice]): real-time playback, frame-time percentiles, CPU/GPU split; report in benchmarks/ (see com_timeDemoRealTime)", idCmdSystem::ArgCompletion_DemoName );
	cmdSystem->AddCommand( "timeDemoQuit", Session_TimeDemoQuit_f, CMD_FL_SYSTEM, "benchmarks a demo and quits (timeDemoQuit demo1 [twice]: twice = an un-timed precache pass first, as timeDemo)", idCmdSystem::ArgCompletion_DemoName );
	cmdSystem->AddCommand( "aviDemo", Session_AVIDemo_f, CMD_FL_SYSTEM, "writes AVIs for a demo", idCmdSystem::ArgCompletion_DemoName );
	cmdSystem->AddCommand( "compressDemo", Session_CompressDemo_f, CMD_FL_SYSTEM, "compresses a demo file", idCmdSystem::ArgCompletion_DemoName );
#endif

	cmdSystem->AddCommand( "disconnect", Session_Disconnect_f, CMD_FL_SYSTEM, "disconnects from a game" );

	cmdSystem->AddCommand( "demoShot", Session_DemoShot_f, CMD_FL_SYSTEM, "writes a screenshot for a demo" );
	cmdSystem->AddCommand( "testGUI", Session_TestGUI_f, CMD_FL_SYSTEM, "tests a gui" );

#ifndef	ID_DEDICATED
	cmdSystem->AddCommand( "saveGame", SaveGame_f, CMD_FL_SYSTEM|CMD_FL_CHEAT, "saves a game" );
	cmdSystem->AddCommand( "loadGame", LoadGame_f, CMD_FL_SYSTEM|CMD_FL_CHEAT, "loads a game", idCmdSystem::ArgCompletion_SaveGame );
#endif

	cmdSystem->AddCommand( "takeViewNotes", TakeViewNotes_f, CMD_FL_SYSTEM, "take notes about the current map from the current view" );
	cmdSystem->AddCommand( "takeViewNotes2", TakeViewNotes2_f, CMD_FL_SYSTEM, "extended take view notes" );

	cmdSystem->AddCommand( "rescanSI", Session_RescanSI_f, CMD_FL_SYSTEM, "internal - rescan serverinfo cvars and tell game" );

	cmdSystem->AddCommand( "promptKey", Session_PromptKey_f, CMD_FL_SYSTEM, "prompt and sets the CD Key" );

	cmdSystem->AddCommand( "hitch", Session_Hitch_f, CMD_FL_SYSTEM|CMD_FL_CHEAT, "hitches the game" );

	// the same idRenderWorld will be used for all games
	// and demos, insuring that level specific models
	// will be freed
	rw = renderSystem->AllocRenderWorld();
	sw = soundSystem->AllocSoundWorld( rw );

	menuSoundWorld = soundSystem->AllocSoundWorld( rw );

	// we have a single instance of the main menu
	guiMainMenu = uiManager->FindGui( "guis/mainmenu.gui", true, false, true );
	if (!guiMainMenu) {
		guiMainMenu = uiManager->FindGui( "guis/demo_mainmenu.gui", true, false, true );
		demoversion = (guiMainMenu != NULL);
	}
	guiMainMenu_MapList = uiManager->AllocListGUI();
	guiMainMenu_MapList->Config( guiMainMenu, "mapList" );
	idAsyncNetwork::client.serverList.GUIConfig( guiMainMenu, "serverList" );
	guiRestartMenu = uiManager->FindGui( "guis/restart.gui", true, false, true );
	// DUDE: a freshly loaded restart menu has all its rows where its file puts them
	restartMenuUltraNightmare = false;
	restartMenuBannerSaved = false;
	// DUDE: Prey ships no game-over GUI (nothing shows guiGameOver); not asked for, so no warning at every start
	guiGameOver = ( GameTitle::Get().title == GAME_TITLE_PREY ) ? NULL : uiManager->FindGui( "guis/gameover.gui", true, false, true );
	guiMsg = uiManager->FindGui( "guis/msg.gui", true, false, true );
	guiTakeNotes = uiManager->FindGui( "guis/takeNotes.gui", true, false, true );
	guiIntro = uiManager->FindGui( "guis/intro.gui", true, false, true );
	// DUDE: Prey's engine shows its sound shaders' subtitles through this GUI (DrawPreySubtitles)
	guiSubtitles = ( GameTitle::Get().title == GAME_TITLE_PREY ) ? uiManager->FindGui( "guis/subtitles.gui", true, false, true ) : NULL;
	for ( int i = 0; i < 4; i++ ) {
		subtitleKeys[i].Empty();
	}

	whiteMaterial = declManager->FindMaterial( "_white" );

	guiInGame = NULL;
	guiTest = NULL;

	guiActive = NULL;
	guiHandle = NULL;

	ReadCDKey();
}

/*
===============
idSessionLocal::GetLocalClientNum
===============
*/
int idSessionLocal::GetLocalClientNum() {
	if ( idAsyncNetwork::client.IsActive() ) {
		return idAsyncNetwork::client.GetLocalClientNum();
	} else if ( idAsyncNetwork::server.IsActive() ) {
		if ( idAsyncNetwork::serverDedicated.GetInteger() == 0 ) {
			return 0;
		} else if ( idAsyncNetwork::server.IsClientInGame( idAsyncNetwork::serverDrawClient.GetInteger() ) ) {
			return idAsyncNetwork::serverDrawClient.GetInteger();
		} else {
			return -1;
		}
	} else {
		return 0;
	}
}

/*
===============
idSessionLocal::SetPlayingSoundWorld
===============
*/
void idSessionLocal::SetPlayingSoundWorld() {
	if ( guiActive && ( guiActive == guiMainMenu || guiActive == guiIntro || guiActive == guiLoading || ( guiActive == guiMsg && !mapSpawned ) ) ) {
		soundSystem->SetPlayingSoundWorld( menuSoundWorld );
	} else {
		soundSystem->SetPlayingSoundWorld( sw );
	}
}

/*
===============
idSessionLocal::TimeHitch

this is used by the sound system when an OnDemand sound is loaded, so the game action
doesn't advance and get things out of sync
===============
*/
void idSessionLocal::TimeHitch( int msec ) {
	timeHitch += msec;
}

/*
=================
idSessionLocal::ReadCDKey
=================
*/
void idSessionLocal::ReadCDKey( void ) {
	idStr filename;
	idFile *f;
	char buffer[32];

	cdkey_state = CDKEY_UNKNOWN;

	filename = CDKEY_FILEPATH;
	f = fileSystem->OpenExplicitFileRead( fileSystem->RelativePathToOSPath( filename, "fs_configpath" ) );

	// try the install path, which is where the cd installer and steam put it
	if ( !f )
		f = fileSystem->OpenExplicitFileRead( fileSystem->RelativePathToOSPath( filename, "fs_basepath" ) );

	if ( !f ) {
		common->Printf( "Couldn't read %s.\n", filename.c_str() );
		cdkey[ 0 ] = '\0';
	} else {
		memset( buffer, 0, sizeof(buffer) );
		f->Read( buffer, CDKEY_BUF_LEN - 1 );
		fileSystem->CloseFile( f );
		idStr::Copynz( cdkey, buffer, CDKEY_BUF_LEN );
	}

	xpkey_state = CDKEY_UNKNOWN;

	filename = XPKEY_FILEPATH;
	f = fileSystem->OpenExplicitFileRead( fileSystem->RelativePathToOSPath( filename, "fs_configpath" ) );

	// try the install path, which is where the cd installer and steam put it
	if ( !f )
		f = fileSystem->OpenExplicitFileRead( fileSystem->RelativePathToOSPath( filename, "fs_basepath" ) );

	if ( !f ) {
		common->Printf( "Couldn't read %s.\n", filename.c_str() );
		xpkey[ 0 ] = '\0';
	} else {
		memset( buffer, 0, sizeof(buffer) );
		f->Read( buffer, CDKEY_BUF_LEN - 1 );
		fileSystem->CloseFile( f );
		idStr::Copynz( xpkey, buffer, CDKEY_BUF_LEN );
	}
}

/*
================
idSessionLocal::WriteCDKey
================
*/
void idSessionLocal::WriteCDKey( void ) {
	idStr filename;
	idFile *f;
	const char *OSPath;

	filename = CDKEY_FILEPATH;
	// OpenFileWrite advertises creating directories to the path if needed, but that won't work with a '..' in the path
	// occasionally on windows, but mostly on Linux and OSX, the fs_configpath/base may not exist in full
	OSPath = fileSystem->BuildOSPath( cvarSystem->GetCVarString( "fs_configpath" ), BASE_GAMEDIR, CDKEY_FILE );
	fileSystem->CreateOSPath( OSPath );
	f = fileSystem->OpenFileWrite( filename, "fs_configpath" );
	if ( !f ) {
		common->Printf( "Couldn't write %s.\n", filename.c_str() );
		return;
	}
	f->Printf( "%s%s", cdkey, CDKEY_TEXT );
	fileSystem->CloseFile( f );

	filename = XPKEY_FILEPATH;
	f = fileSystem->OpenFileWrite( filename, "fs_configpath" );
	if ( !f ) {
		common->Printf( "Couldn't write %s.\n", filename.c_str() );
		return;
	}
	f->Printf( "%s%s", xpkey, CDKEY_TEXT );
	fileSystem->CloseFile( f );
}

/*
===============
idSessionLocal::ClearKey
===============
*/
void idSessionLocal::ClearCDKey( bool valid[ 2 ] ) {
	if ( !valid[ 0 ] ) {
		memset( cdkey, 0, CDKEY_BUF_LEN );
		cdkey_state = CDKEY_UNKNOWN;
	} else if ( cdkey_state == CDKEY_CHECKING ) {
		// if a key was in checking and not explicitely asked for clearing, put it back to ok
		cdkey_state = CDKEY_OK;
	}
	if ( !valid[ 1 ] ) {
		memset( xpkey, 0, CDKEY_BUF_LEN );
		xpkey_state = CDKEY_UNKNOWN;
	} else if ( xpkey_state == CDKEY_CHECKING ) {
		xpkey_state = CDKEY_OK;
	}
	WriteCDKey( );
}

/*
================
idSessionLocal::GetCDKey
================
*/
const char *idSessionLocal::GetCDKey( bool xp ) {
	if ( !xp ) {
		return cdkey;
	}
	if ( xpkey_state == CDKEY_OK || xpkey_state == CDKEY_CHECKING ) {
		return xpkey;
	}
	return NULL;
}

// digits to letters table
#define CDKEY_DIGITS "TWSBJCGD7PA23RLH"

/*
===============
idSessionLocal::EmitGameAuth
we toggled some key state to CDKEY_CHECKING. send a standalone auth packet to validate
===============
*/
void idSessionLocal::EmitGameAuth( void ) {
	// make sure the auth reply is empty, we use it to indicate an auth reply
	authMsg.Empty();
	if ( idAsyncNetwork::client.SendAuthCheck( cdkey_state == CDKEY_CHECKING ? cdkey : NULL, xpkey_state == CDKEY_CHECKING ? xpkey : NULL ) ) {
		authEmitTimeout = Sys_Milliseconds() + CDKEY_AUTH_TIMEOUT;
		common->DPrintf( "authing with the master..\n" );
	} else {
		// net is not available
		common->DPrintf( "sendAuthCheck failed\n" );
		if ( cdkey_state == CDKEY_CHECKING ) {
			cdkey_state = CDKEY_OK;
		}
		if ( xpkey_state == CDKEY_CHECKING ) {
			xpkey_state = CDKEY_OK;
		}
	}
}

/*
================
idSessionLocal::CheckKey
the function will only modify keys to _OK or _CHECKING if the offline checks are passed
if the function returns false, the offline checks failed, and offline_valid holds which keys are bad
================
*/
bool idSessionLocal::CheckKey( const char *key, bool netConnect, bool offline_valid[ 2 ] ) {
	char lkey[ 2 ][ CDKEY_BUF_LEN ];
	char l_chk[ 2 ][ 3 ];
	char s_chk[ 3 ];
	int imax,i_key;
	unsigned int checksum, chk8;
	bool edited_key[ 2 ];

	// make sure have a right input string
	assert( strlen( key ) == ( CDKEY_BUF_LEN - 1 ) * 2 + 4 + 3 + 4 );

	edited_key[ 0 ] = ( key[0] == '1' );
	idStr::Copynz( lkey[0], key + 2, CDKEY_BUF_LEN );
	idStr::ToUpper( lkey[0] );
	idStr::Copynz( l_chk[0], key + CDKEY_BUF_LEN + 2, 3 );
	idStr::ToUpper( l_chk[0] );
	edited_key[ 1 ] = ( key[ CDKEY_BUF_LEN + 2 + 3 ] == '1' );
	idStr::Copynz( lkey[1], key + CDKEY_BUF_LEN + 7, CDKEY_BUF_LEN );
	idStr::ToUpper( lkey[1] );
	idStr::Copynz( l_chk[1], key + CDKEY_BUF_LEN * 2 + 7, 3 );
	idStr::ToUpper( l_chk[1] );

	if ( fileSystem->HasD3XP() ) {
		imax = 2;
	} else {
		imax = 1;
	}
	offline_valid[ 0 ] = offline_valid[ 1 ] = true;
	for( i_key = 0; i_key < imax; i_key++ ) {
		// check that the characters are from the valid set
		int i;
		for ( i = 0; i < CDKEY_BUF_LEN - 1; i++ ) {
			if ( !strchr( CDKEY_DIGITS, lkey[i_key][i] ) ) {
				offline_valid[ i_key ] = false;
				continue;
			}
		}

		if ( edited_key[ i_key ] ) {
			// verify the checksum for edited keys only
			checksum = CRC32_BlockChecksum( lkey[i_key], CDKEY_BUF_LEN - 1 );
			chk8 = ( checksum & 0xff ) ^ ( ( ( checksum & 0xff00 ) >> 8 ) ^ ( ( ( checksum & 0xff0000 ) >> 16 ) ^ ( ( checksum & 0xff000000 ) >> 24 ) ) );
			idStr::snPrintf( s_chk, 3, "%02X", chk8 );
			if ( idStr::Icmp( l_chk[i_key], s_chk ) != 0 ) {
				offline_valid[ i_key ] = false;
				continue;
			}
		}
	}

	if ( !offline_valid[ 0 ] || !offline_valid[1] ) {
		return false;
	}

	// offline checks passed, we'll return true and optionally emit key check requests
	// the function should only modify the key states if the offline checks passed successfully

	// set the keys, don't send a game auth if we are net connecting
	idStr::Copynz( cdkey, lkey[0], CDKEY_BUF_LEN );
	netConnect ? cdkey_state = CDKEY_OK : cdkey_state = CDKEY_CHECKING;
	if ( fileSystem->HasD3XP() ) {
		idStr::Copynz( xpkey, lkey[1], CDKEY_BUF_LEN );
		netConnect ? xpkey_state = CDKEY_OK : xpkey_state = CDKEY_CHECKING;
	} else {
		xpkey_state = CDKEY_NA;
	}
	if ( !netConnect ) {
		EmitGameAuth();
	}
	SetCDKeyGuiVars();

	return true;
}

/*
===============
idSessionLocal::CDKeysAreValid
checking that the key is present and uses only valid characters
if d3xp is installed, check for a valid xpkey as well
emit an auth packet to the master if possible and needed
===============
*/
bool idSessionLocal::CDKeysAreValid( bool strict ) {
	int i;
	bool emitAuth = false;

	if ( cdkey_state == CDKEY_UNKNOWN ) {
		if ( strlen( cdkey ) != CDKEY_BUF_LEN - 1 ) {
			cdkey_state = CDKEY_INVALID;
		} else {
			for ( i = 0; i < CDKEY_BUF_LEN-1; i++ ) {
				if ( !strchr( CDKEY_DIGITS, cdkey[i] ) ) {
					cdkey_state = CDKEY_INVALID;
					break;
				}
			}
		}
		if ( cdkey_state == CDKEY_UNKNOWN ) {
			cdkey_state = CDKEY_CHECKING;
			emitAuth = true;
		}
	}
	if ( xpkey_state == CDKEY_UNKNOWN ) {
		if ( fileSystem->HasD3XP() ) {
			if ( strlen( xpkey ) != CDKEY_BUF_LEN -1 ) {
				xpkey_state = CDKEY_INVALID;
			} else {
				for ( i = 0; i < CDKEY_BUF_LEN-1; i++ ) {
					if ( !strchr( CDKEY_DIGITS, xpkey[i] ) ) {
						xpkey_state = CDKEY_INVALID;
					}
				}
			}
			if ( xpkey_state == CDKEY_UNKNOWN ) {
				xpkey_state = CDKEY_CHECKING;
				emitAuth = true;
			}
		} else {
			xpkey_state = CDKEY_NA;
		}
	}
	if ( emitAuth ) {
		EmitGameAuth();
	}
	// make sure to keep the mainmenu gui up to date in case we made state changes
	SetCDKeyGuiVars();
	if ( strict ) {
		return cdkey_state == CDKEY_OK && ( xpkey_state == CDKEY_OK || xpkey_state == CDKEY_NA );
	} else {
		return ( cdkey_state == CDKEY_OK || cdkey_state == CDKEY_CHECKING ) && ( xpkey_state == CDKEY_OK || xpkey_state == CDKEY_CHECKING || xpkey_state == CDKEY_NA );
	}
}

/*
===============
idSessionLocal::WaitingForGameAuth
===============
*/
bool idSessionLocal::WaitingForGameAuth( void ) {
	return authEmitTimeout != 0;
}

/*
===============
idSessionLocal::CDKeysAuthReply
===============
*/
void idSessionLocal::CDKeysAuthReply( bool valid, const char *auth_msg ) {
	//assert( authEmitTimeout > 0 );
	if ( authWaitBox ) {
		// close the wait box
		StopBox();
		authWaitBox = false;
	}
	if ( !valid ) {
		common->DPrintf( "auth key is invalid\n" );
		authMsg = auth_msg;
		if ( cdkey_state == CDKEY_CHECKING ) {
			cdkey_state = CDKEY_INVALID;
		}
		if ( xpkey_state == CDKEY_CHECKING ) {
			xpkey_state = CDKEY_INVALID;
		}
	} else {
		common->DPrintf( "client is authed in\n" );
		if ( cdkey_state == CDKEY_CHECKING ) {
			cdkey_state = CDKEY_OK;
		}
		if ( xpkey_state == CDKEY_CHECKING ) {
			xpkey_state = CDKEY_OK;
		}
	}
	authEmitTimeout = 0;
	SetCDKeyGuiVars();
}

/*
===============
idSessionLocal::GetCurrentMapName
===============
*/
const char *idSessionLocal::GetCurrentMapName() {
	return currentMapName.c_str();
}

/*
===============
idSessionLocal::GetSaveGameVersion
===============
*/
int idSessionLocal::GetSaveGameVersion( void ) {
	return savegameVersion;
}

/*
===============
idSessionLocal::GetAuthMsg
===============
*/
const char *idSessionLocal::GetAuthMsg( void ) {
	return authMsg.c_str();
}
