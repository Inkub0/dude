/*
===========================================================================
Doom 3 GPL Source Code (see ArbProgram.h for license header)
===========================================================================
*/

// DUDE: the null game - a spectator-only game library (nullgame.so / nullgame.dll).
//
// It implements idGame with nothing but a free-flying camera: the session loads a map's
// render world as usual, and this library renders it, flies through it with the normal
// movement keys and places the sound listener. No entities are spawned, no scripts run,
// nothing collides; what the map's entities would show when they spawn (lights, models,
// MD5 models frozen on their start animation, GUIs) is added render-only by the map
// dressing (NullGameDressing.cpp, nullgame_dressing 0 for the world alone). That is exactly
// what is needed to bring up an engine-side feature
// (file loaders, decls, materials, GUIs, effects) for a game title whose own game code
// is not built yet, which is how Quake 4 support starts (docs/quake4-port.md section 5.7).
//
// Selected with  +set fs_game nullgame  (a missing title game library is a startup
// dialog and an error now, GameTitle::GameLibraryMissing - never this).
//
// Console commands: getviewpos, setviewpos x y z [yaw [pitch [roll]]], viewShot, listDressing.

#include "sys/platform.h"
#include "idlib/Lib.h"
#include "idlib/MapFile.h"
#include "idlib/math/Angles.h"
#include "framework/Common.h"
#include "framework/CmdSystem.h"
#include "framework/CVarSystem.h"
#include "framework/FileSystem.h"
#include "framework/DeclManager.h"
#include "framework/DeclEntityDef.h"
#include "framework/Game.h"
#include "cm/CollisionModel.h"
#include "tools/compilers/aas/AASFile.h"
#include "tools/compilers/aas/AASFileManager.h"
#include "renderer/RenderSystem.h"
#include "renderer/RenderWorld.h"
#include "sound/sound.h"
#include "nullgame/NullGameDressing.h"
#include "nullgame/NullGameSpeakers.h"

// interface pointers handed over by the engine in GetGameAPI
idSys *						sys = NULL;
idCommon *					common = NULL;
idCmdSystem *				cmdSystem = NULL;
idCVarSystem *				cvarSystem = NULL;
idFileSystem *				fileSystem = NULL;
idNetworkSystem *			networkSystem = NULL;
idRenderSystem *			renderSystem = NULL;
idSoundSystem *				soundSystem = NULL;
idRenderModelManager *		renderModelManager = NULL;
idUserInterfaceManager *	uiManager = NULL;
idDeclManager *				declManager = NULL;
idAASFileManager *			AASFileManager = NULL;
idCollisionModelManager *	collisionModelManager = NULL;
idCVar *					idCVar::staticVars = NULL;

// Game cvars the engine itself relies on. The settings menu (F10) reads the player name
// without checking that it exists, so register it as the Doom 3 game libraries do
// (gamesys/SysCvar.cpp).
idCVar ui_name( "ui_name", "Player", CVAR_GAME | CVAR_USERINFO | CVAR_ARCHIVE, "player name" );
// RoE's switch for the portal sky (d3xp gamesys/SysCvar.cpp), honoured for Quake 4's too
idCVar g_enablePortalSky( "g_enablePortalSky", "1", CVAR_GAME | CVAR_BOOL, "enables the portal sky" );

static const float	NULLGAME_FLY_SPEED		= 320.0f;	// units per second, doubled while running
static const float	NULLGAME_BASE_FOV		= 90.0f;	// horizontal at 4:3, widened for the screen aspect
static const int	NULLGAME_LISTENER_ID	= 1;

/*
===============================================================================

	idNullGame

===============================================================================
*/

class idNullGame : public idGame {
public:
						idNullGame( void );

	virtual void				Init( void );
	virtual void				Shutdown( void );
	virtual void				SetLocalClient( int clientNum );
	virtual const idDict *		SetUserInfo( int clientNum, const idDict &userInfo, bool isClient, bool canModify );
	virtual const idDict *		GetUserInfo( int clientNum );
	virtual void				ThrottleUserInfo( void ) {}
	virtual void				SetServerInfo( const idDict &serverInfo );
	virtual const idDict &		GetPersistentPlayerInfo( int clientNum );
	virtual void				SetPersistentPlayerInfo( int clientNum, const idDict &playerInfo );
	virtual void				InitFromNewMap( const char *mapName, idRenderWorld *renderWorld, idSoundWorld *soundWorld, bool isServer, bool isClient, int randseed );
	virtual bool				InitFromSaveGame( const char *mapName, idRenderWorld *renderWorld, idSoundWorld *soundWorld, idFile *saveGameFile );
	virtual void				SaveGame( idFile *saveGameFile );
	virtual void				MapShutdown( void );
	virtual void				CacheDictionaryMedia( const idDict *dict ) {}
	virtual void				SpawnPlayer( int clientNum ) {}
	virtual gameReturn_t		RunFrame( const usercmd_t *clientCmds );
	virtual bool				Draw( int clientNum );
	virtual escReply_t			HandleESC( idUserInterface **gui ) { return ESC_MAIN; }
	virtual idUserInterface *	StartMenu( void ) { return NULL; }
	virtual const char *		HandleGuiCommands( const char *menuCommand ) { return NULL; }
	virtual void				HandleMainMenuCommands( const char *menuCommand, idUserInterface *gui ) {}
	virtual allowReply_t		ServerAllowClient( int numClients, const char *IP, const char *guid, const char *password, char reason[MAX_STRING_CHARS] );
	virtual void				ServerClientConnect( int clientNum, const char *guid ) {}
	virtual void				ServerClientBegin( int clientNum ) {}
	virtual void				ServerClientDisconnect( int clientNum ) {}
	virtual void				ServerWriteInitialReliableMessages( int clientNum ) {}
	virtual void				ServerWriteSnapshot( int clientNum, int sequence, idBitMsg &msg, byte *clientInPVS, int numPVSClients ) {}
	virtual bool				ServerApplySnapshot( int clientNum, int sequence ) { return false; }
	virtual void				ServerProcessReliableMessage( int clientNum, const idBitMsg &msg ) {}
	virtual void				ClientReadSnapshot( int clientNum, int sequence, const int gameFrame, const int gameTime, const int dupeUsercmds, const int aheadOfServer, const idBitMsg &msg ) {}
	virtual bool				ClientApplySnapshot( int clientNum, int sequence ) { return false; }
	virtual void				ClientProcessReliableMessage( int clientNum, const idBitMsg &msg ) {}
	virtual gameReturn_t		ClientPrediction( int clientNum, const usercmd_t *clientCmds, bool lastPredictFrame );
	virtual void				SelectTimeGroup( int timeGroup ) {}
	virtual int					GetTimeGroupTime( int timeGroup ) { return gameTime; }
	virtual void				GetBestGameType( const char* map, const char* gametype, char buf[ MAX_STRING_CHARS ] );
	virtual void				GetClientStats( int clientNum, char *data, const int len );
	virtual void				SwitchTeam( int clientNum, int team ) {}
	virtual bool				DownloadRequest( const char *IP, const char *guid, const char *paks, char urls[ MAX_STRING_CHARS ] ) { return false; }
	virtual void				GetMapLoadingGUI( char gui[ MAX_STRING_CHARS ] ) {}	// keep the session's choice

	void						GetViewPos( idVec3 &origin, idAngles &angles ) const;
	void						SetViewPos( const idVec3 &origin, const idAngles &angles );
	// viewShot: the camera held at a pose, then a screenshot to file after delayMsec of game time,
	// then the command "then" (may be empty)
	void						StartViewShot( const idVec3 &origin, const idAngles &angles, int delayMsec, const char *file, const char *then );
	idSoundWorld *				SoundWorld( void ) const { return soundWorld; }

private:
	gameReturn_t				EmptyReturn( void ) const;
	void						FindPlayerStart( const idMapFile *mapFile, const char *mapName, const char *entityFilter );
	void						FindPortalSky( const idMapFile &mapFile );
	void						CheckAAS( const idMapFile &mapFile );
	idMat3						ViewAxis( void ) const;

	idRenderWorld *				renderWorld;
	idSoundWorld *				soundWorld;
	idDict						userInfo[MAX_ASYNC_CLIENTS];
	idDict						persistentPlayerInfo[MAX_ASYNC_CLIENTS];
	idDict						serverInfo;
	int							localClient;
	int							gameTime;
	idVec3						viewOrigin;
	idAngles					viewAngles;			// what is drawn
	idAngles					deltaViewAngles;	// view = usercmd angles + delta, so the start yaw sticks
	short						lastCmdAngles[3];

	int							viewShotTime;		// game time of the pending viewShot's screenshot, -1 none
	idStr						viewShotFile;
	idStr						viewShotThen;

	// the map's portal sky camera, handed to the renderer: RoE's idPortalSky (its portalSky
	// surfaces show the capture) or Quake 4's rvCameraPortalSky (its sky is where the world
	// draws nothing)
	bool						hasPortalSky;
	idVec3						portalSkyOrigin;
};

static idNullGame		nullGame;
static gameExport_t		gameExport;

/*
================
idNullGame::idNullGame
================
*/
idNullGame::idNullGame( void ) {
	renderWorld = NULL;
	soundWorld = NULL;
	localClient = 0;
	gameTime = 0;
	viewOrigin.Zero();
	viewAngles.Zero();
	deltaViewAngles.Zero();
	lastCmdAngles[0] = lastCmdAngles[1] = lastCmdAngles[2] = 0;
	viewShotTime = -1;
	hasPortalSky = false;
	portalSkyOrigin.Zero();
}

/*
================
NullGame_GetViewPos_f / NullGame_SetViewPos_f
================
*/
static void NullGame_GetViewPos_f( const idCmdArgs &args ) {
	idVec3 origin;
	idAngles angles;
	nullGame.GetViewPos( origin, angles );
	common->Printf( "(%s) %.1f %.1f\n", origin.ToString( 1 ), angles.yaw, angles.pitch );
}

static void NullGame_ListDressing_f( const idCmdArgs &args ) {
	NullGameDressing::List();
}

static void NullGame_SetViewPos_f( const idCmdArgs &args ) {
	if ( args.Argc() < 4 || args.Argc() > 7 ) {
		common->Printf( "usage: setviewpos <x> <y> <z> [yaw [pitch [roll]]]\n" );
		return;
	}
	idVec3 origin;
	idAngles angles;
	nullGame.GetViewPos( origin, angles );
	for ( int i = 0; i < 3; i++ ) {
		origin[i] = atof( args.Argv( i + 1 ) );
	}
	if ( args.Argc() >= 5 ) {
		angles.yaw = atof( args.Argv( 4 ) );
	}
	if ( args.Argc() >= 6 ) {
		angles.pitch = atof( args.Argv( 5 ) );
	}
	if ( args.Argc() == 7 ) {
		angles.roll = atof( args.Argv( 6 ) );
	}
	nullGame.SetViewPos( origin, angles );
}

/*
================
NullGame_ViewShot_f

"viewShot <delayMsec> <file> <x> <y> <z> <pitch> <yaw> <roll> [command ...]": puts the camera at
that pose and holds it there (input ignored), and once delayMsec of game time has passed takes
"screenshot <file>" of the window, then runs the command given after the pose (e.g. quit). The
delay lets the temporal passes (antialiasing, upscaling, ray-traced denoising) settle on the view,
as they do in play. tools/prey/capture-wide-loading.sh uses it for the 21:9 loading pictures.
================
*/
static void NullGame_ViewShot_f( const idCmdArgs &args ) {
	if ( args.Argc() < 9 ) {
		common->Printf( "usage: viewShot <delayMsec> <file> <x> <y> <z> <pitch> <yaw> <roll> [command ...]\n" );
		return;
	}
	const idVec3 origin( atof( args.Argv( 3 ) ), atof( args.Argv( 4 ) ), atof( args.Argv( 5 ) ) );
	const idAngles angles( atof( args.Argv( 6 ) ), atof( args.Argv( 7 ) ), atof( args.Argv( 8 ) ) );
	nullGame.StartViewShot( origin, angles, atoi( args.Argv( 1 ) ), args.Argv( 2 ), args.Args( 9 ) );
}

/*
================
NullGame_SpiritWalkMode_f / NullGame_DialogMode_f

Prey's game commands of these names (its SDK, sys_preycmds.cpp), for the sound they change: the
spirit world's (idGameLocal::SpiritWalkSoundMode: the normal class fades to -8 dB over 1 s and the
spirit muffle comes on; back to 0 dB over 0.5 s and off) and a dialogue's voice ducking
(hhPlayer::DialogStart with voice ducking / DialogStop). Nothing else of either mode exists here.
================
*/
static void NullGame_SpiritWalkMode_f( const idCmdArgs &args ) {
	if ( args.Argc() < 2 ) {
		common->Printf( "Usage: spiritwalkmode <1|0>\n" );
		return;
	}
	idSoundWorld *sw = nullGame.SoundWorld();
	if ( sw == NULL ) {
		return;
	}
	if ( atoi( args.Argv( 1 ) ) != 0 ) {
		sw->FadeSoundClasses( 0, -8.0f, 1.0f );
		sw->SetSpiritWalkEffect( true );
	} else {
		sw->FadeSoundClasses( 0, 0.0f, 0.5f );
		sw->SetSpiritWalkEffect( false );
	}
}

static void NullGame_DialogMode_f( const idCmdArgs &args ) {
	if ( args.Argc() < 2 ) {
		common->Printf( "Usage: dialogmode <1|0>\n" );
		return;
	}
	idSoundWorld *sw = nullGame.SoundWorld();
	if ( sw != NULL ) {
		sw->SetVoiceDucker( atoi( args.Argv( 1 ) ) != 0 );
	}
}

/*
================
idNullGame::Init
================
*/
void idNullGame::Init( void ) {
	idLib::Init();
	idCVar::RegisterStaticVars();

	common->Printf( "----- Initializing Null Game -----\n" );
	// a game library cannot call engine free functions (GameTitle::Get would leave an
	// undefined symbol and fail dlopen) - the resolved title is in the com_title cvar
	common->Printf( "spectator only: maps render with their lights and models, nothing moves or simulates (com_title %s)\n",
		cvarSystem->GetCVarString( "com_title" ) );

	// The decl types and folders a game library registers, so the engine's decl tools
	// (lintDecls, listEntityDefs ...) cover the title's game decls too. Model, export and
	// camera decls are kept as text: the map dressing reads the model defs it needs itself.
	const bool quake4 = idStr::Icmp( cvarSystem->GetCVarString( "com_title" ), "quake4" ) == 0;
	declManager->RegisterDeclType( "model",		DECL_MODELDEF,		idDeclAllocator<idDecl> );
	declManager->RegisterDeclType( "export",	DECL_MODELEXPORT,	idDeclAllocator<idDecl> );
	if ( quake4 ) {
		declManager->RegisterDeclType( "camera",	DECL_CAMERADEF,		idDeclAllocator<idDecl> );
	}
	declManager->RegisterDeclFolder( "def",		".def",		DECL_ENTITYDEF );
	declManager->RegisterDeclFolder( "af",		".af",		DECL_AF );
	if ( !quake4 ) {		// Doom 3's game-side effect decls (Quake 4's are the engine's BSE effects)
		declManager->RegisterDeclFolder( "fx",			".fx",		DECL_FX );
		declManager->RegisterDeclFolder( "particles",	".prt",		DECL_PARTICLE );
		declManager->RegisterDeclFolder( "newpdas",		".pda",		DECL_PDA );
	}

	cmdSystem->AddCommand( "getviewpos", NullGame_GetViewPos_f, CMD_FL_GAME, "prints the null game camera position and angles" );
	cmdSystem->AddCommand( "setviewpos", NullGame_SetViewPos_f, CMD_FL_GAME, "moves the null game camera: setviewpos x y z [yaw [pitch [roll]]]" );
	cmdSystem->AddCommand( "viewShot", NullGame_ViewShot_f, CMD_FL_GAME, "viewShot <delayMsec> <file> <x> <y> <z> <pitch> <yaw> <roll> [command]: holds the camera there, screenshots it after the delay, then runs the command" );
	cmdSystem->AddCommand( "listDressing", NullGame_ListDressing_f, CMD_FL_GAME, "lists the null game's dressed MD5 entities, their animation frame and heads" );
	if ( idStr::Icmp( cvarSystem->GetCVarString( "com_title" ), "prey" ) == 0 ) {
		cmdSystem->AddCommand( "spiritwalkmode", NullGame_SpiritWalkMode_f, CMD_FL_GAME | CMD_FL_CHEAT, "spiritwalk sound mode" );
		cmdSystem->AddCommand( "dialogmode", NullGame_DialogMode_f, CMD_FL_GAME | CMD_FL_CHEAT, "dialog sound mode" );
	}
}

/*
================
idNullGame::Shutdown
================
*/
void idNullGame::Shutdown( void ) {
	MapShutdown();
	collisionModelManager->FreeMap();		// as idGameLocal::Shutdown
	cmdSystem->RemoveFlaggedCommands( CMD_FL_GAME );
	// the dicts keep their keys and values in idDict's global string pools, which idLib::ShutDown
	// frees: empty them first, as idGameLocal::Clear does, or their destructors - run when the
	// engine unloads this library - hand strings back to freed pools (an assert on every quit)
	serverInfo.Clear();
	for ( int i = 0; i < MAX_ASYNC_CLIENTS; i++ ) {
		userInfo[i].Clear();
		persistentPlayerInfo[i].Clear();
	}
	idLib::ShutDown();
}

/*
================
idNullGame::SetLocalClient
================
*/
void idNullGame::SetLocalClient( int clientNum ) {
	localClient = clientNum;
}

/*
================
idNullGame::SetUserInfo / GetUserInfo / SetServerInfo / persistent info
================
*/
const idDict *idNullGame::SetUserInfo( int clientNum, const idDict &info, bool isClient, bool canModify ) {
	if ( clientNum < 0 || clientNum >= MAX_ASYNC_CLIENTS ) {
		return NULL;
	}
	userInfo[clientNum] = info;
	return NULL;	// NULL: the game did not modify the info
}

const idDict *idNullGame::GetUserInfo( int clientNum ) {
	if ( clientNum < 0 || clientNum >= MAX_ASYNC_CLIENTS ) {
		return NULL;
	}
	return &userInfo[clientNum];
}

void idNullGame::SetServerInfo( const idDict &info ) {
	serverInfo = info;
}

const idDict &idNullGame::GetPersistentPlayerInfo( int clientNum ) {
	static idDict empty;
	if ( clientNum < 0 || clientNum >= MAX_ASYNC_CLIENTS ) {
		return empty;
	}
	// the session refuses to save a "dead" player; the spectator is always alive
	persistentPlayerInfo[clientNum].SetInt( "health", 100 );
	return persistentPlayerInfo[clientNum];
}

void idNullGame::SetPersistentPlayerInfo( int clientNum, const idDict &info ) {
	if ( clientNum >= 0 && clientNum < MAX_ASYNC_CLIENTS ) {
		persistentPlayerInfo[clientNum] = info;
	}
}

/*
================
idNullGame::FindPlayerStart

Where to put the camera: the first info_player_start (or, failing that, any player
start) of the parsed .map, at the eye height of a standing player. mapFile is NULL when
the .map did not parse. A start of another level the .map holds is skipped (Quake 4's entity
filter).
================
*/
void idNullGame::FindPlayerStart( const idMapFile *mapFile, const char *mapName, const char *entityFilter ) {
	viewOrigin.Zero();
	idAngles start( 0.0f, 0.0f, 0.0f );

	if ( mapFile == NULL ) {
		common->Warning( "null game: couldn't parse %s - camera starts at the origin", mapName );
	} else {
		const idMapEntity *best = NULL;
		for ( int i = 0; i < mapFile->GetNumEntities() && best == NULL; i++ ) {
			const idMapEntity *ent = mapFile->GetEntity( i );
			if ( idStr::Icmp( ent->epairs.GetString( "classname" ), "info_player_start" ) == 0
				 && !NullGameDressing::EntityFilteredOut( ent->epairs, entityFilter ) ) {
				best = ent;
			}
		}
		for ( int i = 0; i < mapFile->GetNumEntities() && best == NULL; i++ ) {
			const idMapEntity *ent = mapFile->GetEntity( i );
			if ( idStr::Icmpn( ent->epairs.GetString( "classname" ), "info_player_", 12 ) == 0
				 && !NullGameDressing::EntityFilteredOut( ent->epairs, entityFilter ) ) {
				best = ent;
			}
		}
		if ( best != NULL ) {
			viewOrigin = best->epairs.GetVector( "origin" ) + idVec3( 0.0f, 0.0f, 68.0f );
			start.yaw = best->epairs.GetFloat( "angle" );
			common->Printf( "null game: camera at %s (%s)\n", viewOrigin.ToString( 0 ), best->epairs.GetString( "classname" ) );
		} else {
			common->Printf( "null game: %s has no player start - camera starts at the origin\n", mapName );
		}
	}

	viewAngles = start;
	// the usercmd angles were reset for the new map; keep the start yaw on top of them
	deltaViewAngles = start;
	lastCmdAngles[0] = lastCmdAngles[1] = lastCmdAngles[2] = 0;
}

/*
================
idNullGame::InitFromNewMap
================
*/
void idNullGame::InitFromNewMap( const char *mapName, idRenderWorld *rw, idSoundWorld *sw, bool isServer, bool isClient, int randseed ) {
	// the session has already loaded the new map into rw, which dropped anything added to
	// it before: forget the old dressing's handles without freeing them
	NullGameDressing::Clear( NULL );
	NullGameSpeakers::Clear( NULL );		// MapShutdown freed their emitters
	renderWorld = rw;
	soundWorld = sw;
	gameTime = 0;

	idMapFile mapFile;
	const bool parsed = mapFile.Parse( mapName );
	// Quake 4: which of the levels the .map holds ("map game/process1 first")
	const char *entityFilter = serverInfo.GetString( "si_entityFilter" );
	if ( entityFilter[0] != '\0' ) {
		common->Printf( "null game: entity filter '%s'\n", entityFilter );
	}
	FindPlayerStart( parsed ? &mapFile : NULL, mapName, entityFilter );
	hasPortalSky = false;
	if ( parsed ) {
		// the collision map, as the Doom 3 game loads it (idGameLocal::LoadMap): nothing here
		// traces against it yet, but loading it runs every map's .cm through the loader and
		// prints its statistics; the manager drops the previous map's when the map changes
		collisionModelManager->LoadMap( &mapFile );
		CheckAAS( mapFile );
		FindPortalSky( mapFile );
		NullGameDressing::Spawn( mapFile, renderWorld, gameTime, entityFilter );
		NullGameSpeakers::Spawn( mapFile, soundWorld, gameTime, randseed, entityFilter );
	}
}

/*
================
idNullGame::CheckAAS

Loads the map's navigation files the way the Doom 3 game does (idGameLocal::LoadMap: one per
"type" of the aas_types entityDef, with the map's geometry CRC), reports each and frees it:
nothing routes in the null game, but every map's files go through the loader. Quake 4 lists
five sizes; a size the map has no use for is a dummy file (settings, no areas).
================
*/
void idNullGame::CheckAAS( const idMapFile &mapFile ) {
	const idDecl *decl = declManager->FindType( DECL_ENTITYDEF, "aas_types", false );
	if ( decl == NULL ) {
		return;
	}
	const idDict &types = static_cast<const idDeclEntityDef *>( decl )->dict;
	for ( const idKeyValue *kv = types.MatchPrefix( "type" ); kv != NULL; kv = types.MatchPrefix( "type", kv ) ) {
		idStr fileName = mapFile.GetName();
		fileName.SetFileExtension( kv->GetValue() );
		idAASFile *file = AASFileManager->LoadAAS( fileName, mapFile.GetGeometryCRC() );
		if ( file == NULL ) {
			common->Printf( "null game: %s did not load\n", fileName.c_str() );
			continue;
		}
		if ( file->IsDummyFile() ) {
			common->Printf( "null game: %s is a dummy (no areas)\n", fileName.c_str() );
		} else {
			common->Printf( "null game: %s: %d areas, %d clusters, %d tactical features\n", fileName.c_str(),
				file->GetNumAreas(), file->GetNumClusters(), file->GetNumFeatures() );
		}
		AASFileManager->FreeAAS( file );
	}
}

/*
================
idNullGame::FindPortalSky

RoE: an idPortalSky (info_portalSky) without "triggered" makes itself the sky after it
spawns, so the last such one wins. Quake 4: a single rvCameraPortalSky
(func_camera_portalsky). Prey: a func_skybox_portal (hhSkybox) brush shows the view from its
"cameraTarget" entity; its surfaces draw the captured sky (Material.cpp, skyboxPortal). A map's
skybox portals nearly always share one target; retail renders the first one a view sees, here
the first that is not hidden.
================
*/
void idNullGame::FindPortalSky( const idMapFile &mapFile ) {
	for ( int i = 1; i < mapFile.GetNumEntities(); i++ ) {
		const idDict &epairs = mapFile.GetEntity( i )->epairs;
		const char *spawnclass = epairs.GetString( "spawnclass" );
		if ( spawnclass[0] == '\0' ) {
			const idDecl *decl = declManager->FindType( DECL_ENTITYDEF, epairs.GetString( "classname" ), false );
			if ( decl != NULL ) {
				spawnclass = static_cast<const idDeclEntityDef *>( decl )->dict.GetString( "spawnclass" );
			}
		}
		const bool roe = idStr::Icmp( spawnclass, "idPortalSky" ) == 0;
		if ( roe && epairs.GetBool( "triggered" ) ) {
			continue;		// RoE: inactive until a trigger makes it current
		}
		if ( roe || idStr::Icmp( spawnclass, "rvCameraPortalSky" ) == 0 ) {
			hasPortalSky = true;
			portalSkyOrigin = epairs.GetVector( "origin" );
		}
		if ( idStr::Icmp( spawnclass, "hhSkybox" ) == 0 && !hasPortalSky && !epairs.GetBool( "hide" ) ) {
			const char *targetName = epairs.GetString( "cameraTarget" );
			for ( int t = 1; t < mapFile.GetNumEntities() && targetName[0] != '\0'; t++ ) {
				const idDict &target = mapFile.GetEntity( t )->epairs;
				if ( idStr::Icmp( target.GetString( "name" ), targetName ) == 0 ) {
					hasPortalSky = true;
					portalSkyOrigin = target.GetVector( "origin" );
					break;
				}
			}
		}
	}
	if ( hasPortalSky ) {
		common->Printf( "null game: portal sky camera at %s\n", portalSkyOrigin.ToString( 0 ) );
	}
}

/*
================
idNullGame::InitFromSaveGame / SaveGame
================
*/
bool idNullGame::InitFromSaveGame( const char *mapName, idRenderWorld *rw, idSoundWorld *sw, idFile *saveGameFile ) {
	common->Warning( "the null game has no save games" );
	return false;
}

void idNullGame::SaveGame( idFile *saveGameFile ) {
	common->Warning( "the null game has no save games; nothing was saved" );
}

/*
================
idNullGame::MapShutdown
================
*/
void idNullGame::MapShutdown( void ) {
	viewShotTime = -1;
	NullGameDressing::Clear( renderWorld );		// the render world still holds the dressing here
	NullGameSpeakers::Clear( soundWorld );
	renderWorld = NULL;
	soundWorld = NULL;
}

/*
================
idNullGame::EmptyReturn
================
*/
gameReturn_t idNullGame::EmptyReturn( void ) const {
	gameReturn_t ret;
	memset( &ret, 0, sizeof( ret ) );
	ret.health = 100;
	return ret;
}

/*
================
idNullGame::ViewAxis
================
*/
idMat3 idNullGame::ViewAxis( void ) const {
	return viewAngles.ToMat3();
}

/*
================
idNullGame::RunFrame

One 60 Hz tic of free flight. Forward follows the full view direction (pitch included),
strafe stays horizontal, up/down is world up.
================
*/
gameReturn_t idNullGame::RunFrame( const usercmd_t *clientCmds ) {
	gameTime += USERCMD_MSEC;

	// a pending viewShot holds the camera where it put it
	if ( viewShotTime >= 0 ) {
		if ( gameTime >= viewShotTime ) {
			viewShotTime = -1;
			cmdSystem->BufferCommandText( CMD_EXEC_APPEND, va( "screenshot \"%s\"\n", viewShotFile.c_str() ) );
			if ( !viewShotThen.IsEmpty() ) {
				cmdSystem->BufferCommandText( CMD_EXEC_APPEND, va( "%s\n", viewShotThen.c_str() ) );
			}
		}
	} else if ( clientCmds != NULL && localClient >= 0 && localClient < MAX_ASYNC_CLIENTS ) {
		const usercmd_t &cmd = clientCmds[localClient];

		for ( int i = 0; i < 3; i++ ) {
			lastCmdAngles[i] = cmd.angles[i];
		}
		viewAngles.pitch	= SHORT2ANGLE( cmd.angles[PITCH] ) + deltaViewAngles.pitch;
		viewAngles.yaw		= SHORT2ANGLE( cmd.angles[YAW] ) + deltaViewAngles.yaw;
		viewAngles.roll		= deltaViewAngles.roll;		// only setviewpos / viewShot roll the view
		viewAngles.pitch	= idMath::ClampFloat( -89.0f, 89.0f, viewAngles.pitch );
		viewAngles.Normalize360();

		idVec3 forward, right;
		viewAngles.ToVectors( &forward, &right, NULL );
		idVec3 flatRight = right;
		flatRight.z = 0.0f;
		flatRight.Normalize();

		float speed = NULLGAME_FLY_SPEED * ( ( cmd.buttons & BUTTON_RUN ) ? 2.0f : 1.0f );
		float dt = USERCMD_MSEC * 0.001f;
		idVec3 move = forward * ( cmd.forwardmove / 127.0f )
					+ flatRight * ( cmd.rightmove / 127.0f )
					+ idVec3( 0.0f, 0.0f, 1.0f ) * ( cmd.upmove / 127.0f );
		viewOrigin += move * speed * dt;
	}

	if ( soundWorld != NULL ) {
		soundWorld->PlaceListener( viewOrigin, ViewAxis(), NULLGAME_LISTENER_ID, gameTime, "" );
	}

	NullGameDressing::Think( renderWorld, gameTime );		// Prey's beams
	NullGameSpeakers::Think( gameTime );

	return EmptyReturn();
}

/*
================
idNullGame::ClientPrediction
================
*/
gameReturn_t idNullGame::ClientPrediction( int clientNum, const usercmd_t *clientCmds, bool lastPredictFrame ) {
	return EmptyReturn();
}

/*
================
idNullGame::Draw
================
*/
bool idNullGame::Draw( int clientNum ) {
	if ( renderWorld == NULL ) {
		return false;
	}

	renderView_t view;
	memset( &view, 0, sizeof( view ) );
	view.viewID = clientNum + 1;	// non-zero: a player view
	view.x = 0;
	view.y = 0;
	view.width = SCREEN_WIDTH;
	view.height = SCREEN_HEIGHT;

	// the base game's hor+ rule: the vertical fov of a 90 degree 4:3 view, widened to the screen
	float fovY = RAD2DEG( 2.0f * idMath::ATan( idMath::Tan( DEG2RAD( NULLGAME_BASE_FOV * 0.5f ) ) * ( 3.0f / 4.0f ) ) );
	float aspect = 4.0f / 3.0f;
	if ( renderSystem->GetScreenWidth() > 0 && renderSystem->GetScreenHeight() > 0 ) {
		aspect = (float)renderSystem->GetScreenWidth() / (float)renderSystem->GetScreenHeight();
	}
	view.fov_y = fovY;
	view.fov_x = RAD2DEG( 2.0f * idMath::ATan( idMath::Tan( DEG2RAD( fovY * 0.5f ) ) * aspect ) );

	view.vieworg = viewOrigin;
	view.viewaxis = ViewAxis();
	view.time = gameTime;
	view.globalMaterial = NULL;

	// the portal sky: the renderer draws it as a subview of this view and puts it behind the
	// world (idRenderWorld::SetPortalSkyCamera), as Quake 4's renderer does for RF_PORTAL_SKY -
	// a second top-level view here would feed the temporal and RT passes the sky camera
	renderWorld->SetPortalSkyCamera( hasPortalSky && g_enablePortalSky.GetBool(), portalSkyOrigin );

	renderWorld->RenderScene( &view );
	return true;
}

/*
================
idNullGame::ServerAllowClient / GetBestGameType / GetClientStats
================
*/
allowReply_t idNullGame::ServerAllowClient( int numClients, const char *IP, const char *guid, const char *password, char reason[MAX_STRING_CHARS] ) {
	reason[0] = '\0';
	return ALLOW_YES;
}

void idNullGame::GetBestGameType( const char* map, const char* gametype, char buf[ MAX_STRING_CHARS ] ) {
	idStr::Copynz( buf, gametype, MAX_STRING_CHARS );
}

void idNullGame::GetClientStats( int clientNum, char *data, const int len ) {
	if ( len > 0 ) {
		data[0] = '\0';
	}
}

/*
================
idNullGame::GetViewPos / SetViewPos
================
*/
void idNullGame::GetViewPos( idVec3 &origin, idAngles &angles ) const {
	origin = viewOrigin;
	angles = viewAngles;
}

void idNullGame::SetViewPos( const idVec3 &origin, const idAngles &angles ) {
	viewOrigin = origin;
	// re-base the delta so the next usercmd keeps this orientation
	deltaViewAngles.pitch	= angles.pitch - SHORT2ANGLE( lastCmdAngles[PITCH] );
	deltaViewAngles.yaw		= angles.yaw - SHORT2ANGLE( lastCmdAngles[YAW] );
	deltaViewAngles.roll	= angles.roll;
	viewAngles = angles;
}

void idNullGame::StartViewShot( const idVec3 &origin, const idAngles &angles, int delayMsec, const char *file, const char *then ) {
	SetViewPos( origin, angles );
	viewShotTime = gameTime + Max( 0, delayMsec );
	viewShotFile = file;
	viewShotThen = then;
	common->Printf( "viewShot: %s in %d ms from (%s) %.3f %.3f %.3f\n", file, delayMsec, origin.ToString( 3 ), angles.pitch, angles.yaw, angles.roll );
}

/*
===============================================================================

	idGameEdit

	The engine calls a few of these outside the editors (GUI renderDef windows, the
	worldspawn lookup at map load), so they must exist; with no entities and no
	animation system every query answers "nothing".

===============================================================================
*/

static idGameEdit		nullGameEdit;
idGameEdit *			gameEdit = &nullGameEdit;

void			idGameEdit::ParseSpawnArgsToRenderLight( const idDict *args, renderLight_t *renderLight ) { memset( renderLight, 0, sizeof( *renderLight ) ); }
void			idGameEdit::ParseSpawnArgsToRenderEntity( const idDict *args, renderEntity_t *renderEntity ) { memset( renderEntity, 0, sizeof( *renderEntity ) ); }
void			idGameEdit::ParseSpawnArgsToRefSound( const idDict *args, refSound_t *refSound ) { memset( refSound, 0, sizeof( *refSound ) ); }

idRenderModel *	idGameEdit::ANIM_GetModelFromEntityDef( const char *classname ) { return NULL; }
const idVec3 &	idGameEdit::ANIM_GetModelOffsetFromEntityDef( const char *classname ) { return vec3_origin; }
idRenderModel *	idGameEdit::ANIM_GetModelFromEntityDef( const idDict *args ) { return NULL; }
idRenderModel *	idGameEdit::ANIM_GetModelFromName( const char *modelName ) { return NULL; }
const idMD5Anim *idGameEdit::ANIM_GetAnimFromEntityDef( const char *classname, const char *animname ) { return NULL; }
int				idGameEdit::ANIM_GetNumAnimsFromEntityDef( const idDict *args ) { return 0; }
const char *	idGameEdit::ANIM_GetAnimNameFromEntityDef( const idDict *args, int animNum ) { return ""; }
const idMD5Anim *idGameEdit::ANIM_GetAnim( const char *fileName ) { return NULL; }
int				idGameEdit::ANIM_GetLength( const idMD5Anim *anim ) { return 0; }
int				idGameEdit::ANIM_GetNumFrames( const idMD5Anim *anim ) { return 0; }
void			idGameEdit::ANIM_CreateAnimFrame( const idRenderModel *model, const idMD5Anim *anim, int numJoints, idJointMat *frame, int time, const idVec3 &offset, bool remove_origin_offset ) {}
idRenderModel *	idGameEdit::ANIM_CreateMeshForAnim( idRenderModel *model, const char *classname, const char *animname, int frame, bool remove_origin_offset ) { return NULL; }

bool			idGameEdit::AF_SpawnEntity( const char *fileName ) { return false; }
void			idGameEdit::AF_UpdateEntities( const char *fileName ) {}
void			idGameEdit::AF_UndoChanges( void ) {}
idRenderModel *	idGameEdit::AF_CreateMesh( const idDict &args, idVec3 &meshOrigin, idMat3 &meshAxis, bool &poseIsSet ) { poseIsSet = false; return NULL; }

void			idGameEdit::ClearEntitySelection( void ) {}
int				idGameEdit::GetSelectedEntities( idEntity *list[], int max ) { return 0; }
void			idGameEdit::AddSelectedEntity( idEntity *ent ) {}
void			idGameEdit::TriggerSelected() {}

const idDict *	idGameEdit::FindEntityDefDict( const char *name, bool makeDefault ) const { return NULL; }
void			idGameEdit::SpawnEntityDef( const idDict &args, idEntity **ent ) { if ( ent != NULL ) { *ent = NULL; } }
idEntity *		idGameEdit::FindEntity( const char *name ) const { return NULL; }
const char *	idGameEdit::GetUniqueEntityName( const char *classname ) const { return ""; }

void			idGameEdit::EntityGetOrigin( idEntity *ent, idVec3 &org ) const { org.Zero(); }
void			idGameEdit::EntityGetAxis( idEntity *ent, idMat3 &axis ) const { axis.Identity(); }
void			idGameEdit::EntitySetOrigin( idEntity *ent, const idVec3 &org ) {}
void			idGameEdit::EntitySetAxis( idEntity *ent, const idMat3 &axis ) {}
void			idGameEdit::EntityTranslate( idEntity *ent, const idVec3 &org ) {}
const idDict *	idGameEdit::EntityGetSpawnArgs( idEntity *ent ) const { return NULL; }
void			idGameEdit::EntityUpdateChangeableSpawnArgs( idEntity *ent, const idDict *dict ) {}
void			idGameEdit::EntityChangeSpawnArgs( idEntity *ent, const idDict *newArgs ) {}
void			idGameEdit::EntityUpdateVisuals( idEntity *ent ) {}
void			idGameEdit::EntitySetModel( idEntity *ent, const char *val ) {}
void			idGameEdit::EntityStopSound( idEntity *ent ) {}
void			idGameEdit::EntityDelete( idEntity *ent ) {}
void			idGameEdit::EntitySetColor( idEntity *ent, const idVec3 color ) {}

bool			idGameEdit::PlayerIsValid( ) const { return false; }
void			idGameEdit::PlayerGetOrigin( idVec3 &org ) const { idAngles a; nullGame.GetViewPos( org, a ); }
void			idGameEdit::PlayerGetAxis( idMat3 &axis ) const { idVec3 o; idAngles a; nullGame.GetViewPos( o, a ); axis = a.ToMat3(); }
void			idGameEdit::PlayerGetViewAngles( idAngles &angles ) const { idVec3 o; nullGame.GetViewPos( o, angles ); }
void			idGameEdit::PlayerGetEyePosition( idVec3 &org ) const { idAngles a; nullGame.GetViewPos( org, a ); }

const idDict *	idGameEdit::MapGetEntityDict( const char *name ) const { return NULL; }
void			idGameEdit::MapSave( const char *path ) const {}
void			idGameEdit::MapSetEntityKeyVal( const char *name, const char *key, const char *val ) const {}
void			idGameEdit::MapCopyDictToEntity( const char *name, const idDict *dict ) const {}
int				idGameEdit::MapGetUniqueMatchingKeyVals( const char *key, const char *list[], const int max ) const { return 0; }
void			idGameEdit::MapAddEntity( const idDict *dict ) const {}
int				idGameEdit::MapGetEntitiesMatchingClassWithString( const char *classname, const char *match, const char *list[], const int max ) const { return 0; }
void			idGameEdit::MapRemoveEntity( const char *name ) const {}
void			idGameEdit::MapEntityTranslate( const char *name, const idVec3 &v ) const {}

/*
===========
GetGameAPI
===========
*/
extern "C" ID_GAME_API gameExport_t *GetGameAPI( gameImport_t *import ) {
	if ( import->version == GAME_API_VERSION ) {
		sys							= import->sys;
		common						= import->common;
		cmdSystem					= import->cmdSystem;
		cvarSystem					= import->cvarSystem;
		fileSystem					= import->fileSystem;
		networkSystem				= import->networkSystem;
		renderSystem				= import->renderSystem;
		soundSystem					= import->soundSystem;
		renderModelManager			= import->renderModelManager;
		uiManager					= import->uiManager;
		declManager					= import->declManager;
		AASFileManager				= import->AASFileManager;
		collisionModelManager		= import->collisionModelManager;
	}

	idLib::sys					= sys;
	idLib::common				= common;
	idLib::cvarSystem			= cvarSystem;
	idLib::fileSystem			= fileSystem;

	gameExport.version			= GAME_API_VERSION;
	gameExport.game				= &nullGame;
	gameExport.gameEdit			= gameEdit;
	return &gameExport;
}
