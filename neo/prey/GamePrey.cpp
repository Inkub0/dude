/*
===========================================================================
Doom 3 GPL Source Code (see ArbProgram.h for license header)
===========================================================================
*/

// DUDE: the Prey game library as the engine runs it (docs/prey-port.md 3.10, P5.4). The session,
// the renderer and the tools talk to "the game" through Doom 3's idGame and idGameEdit; for Prey those
// are adapters onto the library's idGamePrey and idGameEditPrey, handing the game the Prey faces of
// the engine's render and sound worlds and converting what Prey describes differently (render
// entities, lights, sounds).
//
// Prey's game is Doom 3's at API 7: no main-menu command hook, no map loading GUI query (the session
// fills Prey's loading screen itself, P4), connect without a GUID, prediction without the last-frame
// flag. Multiplayer is P9: what converts is forwarded.

#include "sys/platform.h"
#include "framework/Common.h"
#include "framework/Game.h"
#include "framework/Session.h"
#include "framework/FileSystem.h"
#include "framework/async/NetworkSystem.h"
#include "renderer/RenderSystem.h"
#include "renderer/ModelManager.h"
#include "renderer/RenderWorld.h"
#include "sound/sound.h"
#include "sound/SoundPrey.h"
#include "renderer/PreyGamePortals.h"
#include "ui/UserInterface.h"
#include "cm/CollisionModel.h"
#include "tools/compilers/aas/AASFileManager.h"

#include "prey/EnginePrey.h"
#include "prey/GameLoaderPrey.h"

#ifdef __DOOM_DLL__

static idGamePrey *		gamePrey = NULL;
static idGameEditPrey *	gameEditPrey = NULL;

/*
===============================================================================

	idGameAdapterPrey - idGamePrey as the session's idGame

===============================================================================
*/

class idGameAdapterPrey : public idGame {
public:
	virtual void				Init( void ) { gamePrey->Init(); }
	virtual void				Shutdown( void ) { gamePrey->Shutdown(); }

	virtual void				SetLocalClient( int clientNum ) { gamePrey->SetLocalClient( clientNum ); }
	virtual const idDict *		SetUserInfo( int clientNum, const idDict &userInfo, bool isClient, bool canModify ) { return gamePrey->SetUserInfo( clientNum, userInfo, isClient, canModify ); }
	virtual const idDict *		GetUserInfo( int clientNum ) { return gamePrey->GetUserInfo( clientNum ); }
	virtual void				ThrottleUserInfo( void ) { gamePrey->ThrottleUserInfo(); }
	virtual void				SetServerInfo( const idDict &serverInfo ) { gamePrey->SetServerInfo( serverInfo ); }
	virtual const idDict &		GetPersistentPlayerInfo( int clientNum ) { return gamePrey->GetPersistentPlayerInfo( clientNum ); }
	virtual void				SetPersistentPlayerInfo( int clientNum, const idDict &playerInfo ) { gamePrey->SetPersistentPlayerInfo( clientNum, playerInfo ); }

	// the reverb's locations are the new map's to register (Snd_PreySetAreaLocation); after a savegame
	// they are rebuilt here, where retail's game registered none (Snd_PreyRebuildAreaLocations)
	virtual void				InitFromNewMap( const char *mapName, idRenderWorld *renderWorld, idSoundWorld *soundWorld, bool isServer, bool isClient, int randseed ) {
									Snd_PreyClearAreaLocations();
									gamePrey->InitFromNewMap( mapName, RenderWorldPrey( renderWorld ), SoundWorldPrey( soundWorld ), isServer, isClient, randseed );
								}
	virtual bool				InitFromSaveGame( const char *mapName, idRenderWorld *renderWorld, idSoundWorld *soundWorld, idFile *saveGameFile ) {
									Snd_PreyClearAreaLocations();
									const bool loaded = gamePrey->InitFromSaveGame( mapName, RenderWorldPrey( renderWorld ), SoundWorldPrey( soundWorld ), saveGameFile );
									if ( loaded ) {
										Snd_PreyRebuildAreaLocations( renderWorld, mapName, R_PreyAppendedMapName( renderWorld ) );
									}
									return loaded;
								}
	virtual void				SaveGame( idFile *saveGameFile ) { gamePrey->SaveGame( saveGameFile ); }
	virtual void				MapShutdown( void ) { gamePrey->MapShutdown(); }
	virtual void				CacheDictionaryMedia( const idDict *dict ) { gamePrey->CacheDictionaryMedia( dict ); }
	virtual void				SpawnPlayer( int clientNum ) { gamePrey->SpawnPlayer( clientNum ); }
	virtual gameReturn_t		RunFrame( const usercmd_t *clientCmds ) { return gamePrey->RunFrame( clientCmds ); }
	virtual bool				Draw( int clientNum ) { return gamePrey->Draw( clientNum ); }

	virtual escReply_t			HandleESC( idUserInterface **gui ) { return gamePrey->HandleESC( gui ); }
	virtual idUserInterface *	StartMenu( void ) { return gamePrey->StartMenu(); }
	virtual const char *		HandleGuiCommands( const char *menuCommand ) { return gamePrey->HandleGuiCommands( menuCommand ); }
	virtual void				HandleMainMenuCommands( const char *menuCommand, idUserInterface *gui ) {}	// API 7 has none

	virtual allowReply_t		ServerAllowClient( int numClients, const char *IP, const char *guid, const char *password, char reason[MAX_STRING_CHARS] ) {
									return gamePrey->ServerAllowClient( numClients, IP, guid, password, reason );
								}
	virtual void				ServerClientConnect( int clientNum, const char *guid ) { gamePrey->ServerClientConnect( clientNum ); }
	virtual void				ServerClientBegin( int clientNum ) { gamePrey->ServerClientBegin( clientNum ); }
	virtual void				ServerClientDisconnect( int clientNum ) { gamePrey->ServerClientDisconnect( clientNum ); }
	virtual void				ServerWriteInitialReliableMessages( int clientNum ) { gamePrey->ServerWriteInitialReliableMessages( clientNum ); }
	virtual void				ServerWriteSnapshot( int clientNum, int sequence, idBitMsg &msg, byte *clientInPVS, int numPVSClients ) {
									gamePrey->ServerWriteSnapshot( clientNum, sequence, msg, clientInPVS, numPVSClients );
								}
	virtual bool				ServerApplySnapshot( int clientNum, int sequence ) { return gamePrey->ServerApplySnapshot( clientNum, sequence ); }
	virtual void				ServerProcessReliableMessage( int clientNum, const idBitMsg &msg ) { gamePrey->ServerProcessReliableMessage( clientNum, msg ); }
	virtual void				ClientReadSnapshot( int clientNum, int sequence, const int gameFrame, const int gameTime, const int dupeUsercmds, const int aheadOfServer, const idBitMsg &msg ) {
									gamePrey->ClientReadSnapshot( clientNum, sequence, gameFrame, gameTime, dupeUsercmds, aheadOfServer, msg );
								}
	virtual bool				ClientApplySnapshot( int clientNum, int sequence ) { return gamePrey->ClientApplySnapshot( clientNum, sequence ); }
	virtual void				ClientProcessReliableMessage( int clientNum, const idBitMsg &msg ) { gamePrey->ClientProcessReliableMessage( clientNum, msg ); }
	virtual gameReturn_t		ClientPrediction( int clientNum, const usercmd_t *clientCmds, bool lastPredictFrame ) { return gamePrey->ClientPrediction( clientNum, clientCmds ); }

	virtual void				SelectTimeGroup( int timeGroup ) { gamePrey->SelectTimeGroup( timeGroup ); }
	virtual int					GetTimeGroupTime( int timeGroup ) { return gamePrey->GetTimeGroupTime( timeGroup ); }

	virtual void				GetBestGameType( const char *map, const char *gametype, char buf[ MAX_STRING_CHARS ] ) {
									const idStr best = gamePrey->GetBestGameType( map, gametype );
									idStr::Copynz( buf, best.c_str(), MAX_STRING_CHARS );
								}
	virtual void				GetClientStats( int clientNum, char *data, const int len ) { gamePrey->GetClientStats( clientNum, data, len ); }
	virtual void				SwitchTeam( int clientNum, int team ) { gamePrey->SwitchTeam( clientNum, team ); }
	virtual bool				DownloadRequest( const char *IP, const char *guid, const char *paks, char urls[ MAX_STRING_CHARS ] ) { return gamePrey->DownloadRequest( IP, guid, paks, urls ); }

	// the session fills Prey's loading screen itself (Session.cpp LoadLoadingGui)
	virtual void				GetMapLoadingGUI( char gui[ MAX_STRING_CHARS ] ) {}
};

/*
===============================================================================

	idGameEditAdapterPrey - idGameEditPrey as the engine's idGameEdit

	A subclass: the engine defines Doom 3's idGameEdit bodies once, for Quake 4 (GameQ4.cpp).

===============================================================================
*/

class idGameEditAdapterPrey : public idGameEdit {
public:
	virtual void				ParseSpawnArgsToRenderLight( const idDict *args, renderLight_t *renderLight ) {
									renderLightPrey_t light;
									memset( &light, 0, sizeof( light ) );
									gameEditPrey->ParseSpawnArgsToRenderLight( args, &light );
									R_RenderLightPreyToEngine( light, *renderLight );
								}
	virtual void				ParseSpawnArgsToRenderEntity( const idDict *args, renderEntity_t *renderEntity ) {
									renderEntityPrey_t entity;
									memset( &entity, 0, sizeof( entity ) );
									gameEditPrey->ParseSpawnArgsToRenderEntity( args, &entity );
									R_RenderEntityPreyToEngine( entity, *renderEntity );
									renderEntity->referenceSound = SoundEmitterEnginePrey( entity.referenceSound );
								}
	virtual void				ParseSpawnArgsToRefSound( const idDict *args, refSound_t *refSound ) {
									refSoundPrey_t sound;
									memset( &sound, 0, sizeof( sound ) );
									gameEditPrey->ParseSpawnArgsToRefSound( args, &sound );
									memset( refSound, 0, sizeof( *refSound ) );
									refSound->referenceSound = SoundEmitterEnginePrey( sound.referenceSound );
									refSound->origin = sound.origin;
									refSound->listenerId = sound.listenerId;
									refSound->shader = sound.shader;
									refSound->diversity = sound.diversity;
									refSound->waitfortrigger = sound.waitfortrigger;
									S_SoundParmsPreyToEngine( sound.parms, refSound->parms );
								}

	virtual idRenderModel *		ANIM_GetModelFromEntityDef( const char *classname ) { return gameEditPrey->ANIM_GetModelFromEntityDef( classname ); }
	virtual const idVec3 &		ANIM_GetModelOffsetFromEntityDef( const char *classname ) { return gameEditPrey->ANIM_GetModelOffsetFromEntityDef( classname ); }
	virtual idRenderModel *		ANIM_GetModelFromEntityDef( const idDict *args ) { return gameEditPrey->ANIM_GetModelFromEntityDef( args ); }
	virtual idRenderModel *		ANIM_GetModelFromName( const char *modelName ) { return gameEditPrey->ANIM_GetModelFromName( modelName ); }
	virtual const idMD5Anim *	ANIM_GetAnimFromEntityDef( const char *classname, const char *animname ) { return gameEditPrey->ANIM_GetAnimFromEntityDef( classname, animname ); }
	virtual int					ANIM_GetNumAnimsFromEntityDef( const idDict *args ) { return gameEditPrey->ANIM_GetNumAnimsFromEntityDef( args ); }
	virtual const char *		ANIM_GetAnimNameFromEntityDef( const idDict *args, int animNum ) { return gameEditPrey->ANIM_GetAnimNameFromEntityDef( args, animNum ); }
	virtual const idMD5Anim *	ANIM_GetAnim( const char *fileName ) { return gameEditPrey->ANIM_GetAnim( fileName ); }
	virtual int					ANIM_GetLength( const idMD5Anim *anim ) { return gameEditPrey->ANIM_GetLength( anim ); }
	virtual int					ANIM_GetNumFrames( const idMD5Anim *anim ) { return gameEditPrey->ANIM_GetNumFrames( anim ); }
	virtual void				ANIM_CreateAnimFrame( const idRenderModel *model, const idMD5Anim *anim, int numJoints, idJointMat *frame, int time, const idVec3 &offset, bool remove_origin_offset ) {
									gameEditPrey->ANIM_CreateAnimFrame( model, anim, numJoints, frame, time, offset, remove_origin_offset );
								}
	virtual idRenderModel *		ANIM_CreateMeshForAnim( idRenderModel *model, const char *classname, const char *animname, int frame, bool remove_origin_offset ) {
									return gameEditPrey->ANIM_CreateMeshForAnim( model, classname, animname, frame, remove_origin_offset );
								}

	virtual bool				AF_SpawnEntity( const char *fileName ) { return gameEditPrey->AF_SpawnEntity( fileName ); }
	virtual void				AF_UpdateEntities( const char *fileName ) { gameEditPrey->AF_UpdateEntities( fileName ); }
	virtual void				AF_UndoChanges( void ) { gameEditPrey->AF_UndoChanges(); }
	virtual idRenderModel *		AF_CreateMesh( const idDict &args, idVec3 &meshOrigin, idMat3 &meshAxis, bool &poseIsSet ) { return gameEditPrey->AF_CreateMesh( args, meshOrigin, meshAxis, poseIsSet ); }

	virtual void				ClearEntitySelection( void ) { gameEditPrey->ClearEntitySelection(); }
	virtual int					GetSelectedEntities( idEntity *list[], int max ) { return gameEditPrey->GetSelectedEntities( list, max ); }
	virtual void				AddSelectedEntity( idEntity *ent ) { gameEditPrey->AddSelectedEntity( ent ); }
	virtual void				TriggerSelected( void ) { gameEditPrey->TriggerSelected(); }

	virtual const idDict *		FindEntityDefDict( const char *name, bool makeDefault = true ) const { return gameEditPrey->FindEntityDefDict( name, makeDefault ); }
	virtual void				SpawnEntityDef( const idDict &args, idEntity **ent ) { gameEditPrey->SpawnEntityDef( args, ent ); }
	virtual idEntity *			FindEntity( const char *name ) const { return gameEditPrey->FindEntity( name ); }
	virtual const char *		GetUniqueEntityName( const char *classname ) const { return gameEditPrey->GetUniqueEntityName( classname ); }

	virtual void				EntityGetOrigin( idEntity *ent, idVec3 &org ) const { gameEditPrey->EntityGetOrigin( ent, org ); }
	virtual void				EntityGetAxis( idEntity *ent, idMat3 &axis ) const { gameEditPrey->EntityGetAxis( ent, axis ); }
	virtual void				EntitySetOrigin( idEntity *ent, const idVec3 &org ) { gameEditPrey->EntitySetOrigin( ent, org ); }
	virtual void				EntitySetAxis( idEntity *ent, const idMat3 &axis ) { gameEditPrey->EntitySetAxis( ent, axis ); }
	virtual void				EntityTranslate( idEntity *ent, const idVec3 &org ) { gameEditPrey->EntityTranslate( ent, org ); }
	virtual const idDict *		EntityGetSpawnArgs( idEntity *ent ) const { return gameEditPrey->EntityGetSpawnArgs( ent ); }
	virtual void				EntityUpdateChangeableSpawnArgs( idEntity *ent, const idDict *dict ) { gameEditPrey->EntityUpdateChangeableSpawnArgs( ent, dict ); }
	virtual void				EntityChangeSpawnArgs( idEntity *ent, const idDict *newArgs ) { gameEditPrey->EntityChangeSpawnArgs( ent, newArgs ); }
	virtual void				EntityUpdateVisuals( idEntity *ent ) { gameEditPrey->EntityUpdateVisuals( ent ); }
	virtual void				EntitySetModel( idEntity *ent, const char *val ) { gameEditPrey->EntitySetModel( ent, val ); }
	virtual void				EntityStopSound( idEntity *ent ) { gameEditPrey->EntityStopSound( ent ); }
	virtual void				EntityDelete( idEntity *ent ) { gameEditPrey->EntityDelete( ent ); }
	virtual void				EntitySetColor( idEntity *ent, const idVec3 color ) { gameEditPrey->EntitySetColor( ent, color ); }

	virtual bool				PlayerIsValid( void ) const { return gameEditPrey->PlayerIsValid(); }
	virtual void				PlayerGetOrigin( idVec3 &org ) const { gameEditPrey->PlayerGetOrigin( org ); }
	virtual void				PlayerGetAxis( idMat3 &axis ) const { gameEditPrey->PlayerGetAxis( axis ); }
	virtual void				PlayerGetViewAngles( idAngles &angles ) const { gameEditPrey->PlayerGetViewAngles( angles ); }
	virtual void				PlayerGetEyePosition( idVec3 &org ) const { gameEditPrey->PlayerGetEyePosition( org ); }

	virtual const idDict *		MapGetEntityDict( const char *name ) const { return gameEditPrey->MapGetEntityDict( name ); }
	virtual void				MapSave( const char *path = NULL ) const { gameEditPrey->MapSave( path ); }
	virtual void				MapSetEntityKeyVal( const char *name, const char *key, const char *val ) const { gameEditPrey->MapSetEntityKeyVal( name, key, val ); }
	virtual void				MapCopyDictToEntity( const char *name, const idDict *dict ) const { gameEditPrey->MapCopyDictToEntity( name, dict ); }
	virtual int					MapGetUniqueMatchingKeyVals( const char *key, const char *list[], const int max ) const { return gameEditPrey->MapGetUniqueMatchingKeyVals( key, list, max ); }
	virtual void				MapAddEntity( const idDict *dict ) const { gameEditPrey->MapAddEntity( dict ); }
	virtual int					MapGetEntitiesMatchingClassWithString( const char *classname, const char *match, const char *list[], const int max ) const {
									return gameEditPrey->MapGetEntitiesMatchingClassWithString( classname, match, list, max );
								}
	virtual void				MapRemoveEntity( const char *name ) const { gameEditPrey->MapRemoveEntity( name ); }
	virtual void				MapEntityTranslate( const char *name, const idVec3 &v ) const { gameEditPrey->MapEntityTranslate( name, v ); }
};

static idGameAdapterPrey		gameAdapterPrey;
static idGameEditAdapterPrey	gameEditAdapterPrey;

/*
===============================================================================

	loading

===============================================================================
*/

bool GamePrey_Load( void *getGameAPI, idGame **game, idGameEdit **gameEdit ) {
	gameImportPrey_t import;
	memset( &import, 0, sizeof( import ) );
	import.version					= GAME_API_VERSION_PREY;
	import.sys						= ::sys;
	import.common					= ::common;
	import.cmdSystem				= ::cmdSystem;
	import.cvarSystem				= ::cvarSystem;
	import.fileSystem				= ::fileSystem;
	import.networkSystem			= ::networkSystem;
	import.renderSystem				= ::renderSystem;
	import.soundSystem				= ::soundSystem;
	import.renderModelManager		= ::renderModelManager;
	import.uiManager				= ::uiManager;
	import.declManager				= ::declManager;
	import.AASFileManager			= ::AASFileManager;
	import.collisionModelManager	= ::collisionModelManager;

	const gameExportPrey_t *exports = ( (GetGameAPIPrey_t)getGameAPI )( &import );
	if ( exports == NULL || exports->version != GAME_API_VERSION_PREY || exports->game == NULL || exports->gameEdit == NULL ) {
		return false;
	}
	gamePrey = exports->game;
	gameEditPrey = exports->gameEdit;
	*game = &gameAdapterPrey;
	*gameEdit = &gameEditAdapterPrey;
	return true;
}

void GamePrey_Unload( void ) {
	FreeRenderWorldsPrey();
	FreeSoundWorldsPrey();
	gamePrey = NULL;
	gameEditPrey = NULL;
}

idGamePrey *GamePrey( void ) {
	return gamePrey;
}

bool GamePrey_PlayerIsDeathwalking( void ) {
	return gamePrey != NULL && gamePrey->PlayerIsDeathwalking();
}

#else

idGamePrey *GamePrey( void ) {
	return NULL;
}

bool GamePrey_PlayerIsDeathwalking( void ) {
	return false;
}

#endif /* __DOOM_DLL__ */
