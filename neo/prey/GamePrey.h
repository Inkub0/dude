/*
===========================================================================
Doom 3 GPL Source Code (see ArbProgram.h for license header)
===========================================================================
*/

// DUDE: the Prey game library's interface (docs/prey-port.md 3.10, P5.3). Prey's game was
// written against a Doom 3 engine from before 1.3 (game API 7) with Human Head's additions. When
// the title is Prey the engine loads its game library with this import block - the engine's own
// systems where Prey asks the same of them as Doom 3 (with the methods Prey adds, appended), the
// Prey faces of the render and sound worlds where it asks differently - and drives the game
// through idGamePrey, which an engine-side adapter presents to the session as an idGame. Doom 3's
// game interface (framework/Game.h) and its ABI stay as they are.
//
// The Prey game code is compiled with its own names for these types (prey/GameNamesPrey.h maps
// them); here, and in the engine, they have names of their own.

#ifndef __GAMEPREY_H__
#define __GAMEPREY_H__

#include "idlib/Dict.h"
#include "idlib/BitMsg.h"
#include "framework/Common.h"
#include "framework/GameReturn.h"
#include "framework/UsercmdGen.h"
#include "framework/DeclFX.h"
#include "framework/DeclBeam.h"
#include "prey/RenderWorldPrey.h"
#include "prey/SoundWorldPrey.h"

class idSys;
class idCmdSystem;
class idCVarSystem;
class idFileSystem;
class idNetworkSystem;
class idRenderSystem;
class idSoundSystem;
class idRenderModelManager;
class idUserInterface;
class idUserInterfaceManager;
class idDeclManager;
class idAASFileManager;
class idCollisionModelManager;
class idEntity;
class idMD5Anim;
class idFile;

// Prey's user command buttons: Doom 3's first three, then a secondary attack, which moves the
// scores and mouse look buttons up a bit (the engine's user command generator sets them per title)
const int BUTTON_ATTACK_ALT_PREY		= BIT(3);
const int BUTTON_SCORES_PREY			= BIT(4);
const int BUTTON_MLOOK_PREY				= BIT(5);
const float USERCMD_ONE_OVER_HZ_PREY	= 1.0f / USERCMD_HZ;

// Prey's surface types: Doom 3's first eight, then its own (the engine stores these numbers in
// a material's surface type, from Prey's matter_* keywords)
const int SURFTYPE_TILE_PREY			= 8;
const int SURFTYPE_WALLWALK_PREY		= 9;
const int SURFTYPE_ALTMETAL_PREY		= 10;
const int SURFTYPE_FORCEFIELD_PREY		= 11;
const int SURFTYPE_PIPE_PREY			= 12;
const int SURFTYPE_SPIRIT_PREY			= 13;
const int SURFTYPE_CHAFF_PREY			= 14;
const int NUM_SURFACE_TYPES_PREY		= 15;

// how an FX action's effect is oriented (idDeclFX::PreyActionFor), as the game names it
enum fxAxis {
	AXIS_CURRENT		= FXAXIS_PREY_CURRENT,
	AXIS_NORMAL			= FXAXIS_PREY_NORMAL,
	AXIS_BOUNCE			= FXAXIS_PREY_BOUNCE,
	AXIS_INCOMING		= FXAXIS_PREY_INCOMING,
	AXIS_CUSTOMLOCAL	= FXAXIS_PREY_CUSTOMLOCAL
};

// the game's memory report: Doom 3's, and Prey's animation total
struct MemInfoPrey_t : public MemInfo_t {
	int						animAssetsTotal;
};

// a sound the game plays from an entity: Doom 3's, on Prey's emitters and parms
typedef struct {
	idSoundEmitterPrey *	referenceSound;			// the emitter, allocated when needed
	idVec3					origin;
	int						listenerId;				// SSF_PRIVATE_SOUND plays only for this listener
	const idSoundShader *	shader;
	float					diversity;				// 0..1, which sample of a multi-sample shader
	bool					waitfortrigger;			// not started at spawn
	soundShaderParmsPrey_t	parms;					// the shader's parms, overridden
} refSoundPrey_t;

/*
===============================================================================

	idGamePrey - the game, as the engine runs it

	Doom 3's game interface as of API 7, with Human Head's changes: no main-menu command hook
	and no map loading GUI query, connect without a GUID, prediction without the last-frame
	flag, the best game type as a string, and the memory report, deathwalk and time played.

===============================================================================
*/

class idGamePrey {
public:
	virtual						~idGamePrey( void ) {}

	virtual void				Init( void ) = 0;
	virtual void				Shutdown( void ) = 0;

	virtual void				SetLocalClient( int clientNum ) = 0;
	virtual const idDict *		SetUserInfo( int clientNum, const idDict &userInfo, bool isClient, bool canModify ) = 0;
	virtual const idDict *		GetUserInfo( int clientNum ) = 0;
	virtual void				ThrottleUserInfo( void ) = 0;
	virtual void				SetServerInfo( const idDict &serverInfo ) = 0;
	virtual const idDict &		GetPersistentPlayerInfo( int clientNum ) = 0;
	virtual void				SetPersistentPlayerInfo( int clientNum, const idDict &playerInfo ) = 0;

	virtual void				InitFromNewMap( const char *mapName, idRenderWorldPrey *renderWorld, idSoundWorldPrey *soundWorld, bool isServer, bool isClient, int randseed ) = 0;
	virtual bool				InitFromSaveGame( const char *mapName, idRenderWorldPrey *renderWorld, idSoundWorldPrey *soundWorld, idFile *saveGameFile ) = 0;
	virtual void				SaveGame( idFile *saveGameFile ) = 0;
	virtual void				MapShutdown( void ) = 0;
	virtual void				CacheDictionaryMedia( const idDict *dict ) = 0;
	virtual void				SpawnPlayer( int clientNum ) = 0;
	virtual gameReturn_t		RunFrame( const usercmd_t *clientCmds ) = 0;
	virtual bool				Draw( int clientNum ) = 0;
	virtual escReply_t			HandleESC( idUserInterface **gui ) = 0;
	virtual idUserInterface *	StartMenu( void ) = 0;
	virtual const char *		HandleGuiCommands( const char *menuCommand ) = 0;

	// multiplayer
	virtual allowReply_t		ServerAllowClient( int numClients, const char *IP, const char *guid, const char *password, char reason[MAX_STRING_CHARS] ) = 0;
	virtual void				ServerClientConnect( int clientNum ) = 0;
	virtual void				ServerClientBegin( int clientNum ) = 0;
	virtual void				ServerClientDisconnect( int clientNum ) = 0;
	virtual void				ServerWriteInitialReliableMessages( int clientNum ) = 0;
	virtual void				ServerWriteSnapshot( int clientNum, int sequence, idBitMsg &msg, byte *clientInPVS, int numPVSClients ) = 0;
	virtual bool				ServerApplySnapshot( int clientNum, int sequence ) = 0;
	virtual void				ServerProcessReliableMessage( int clientNum, const idBitMsg &msg ) = 0;
	virtual void				ClientReadSnapshot( int clientNum, int sequence, const int gameFrame, const int gameTime, const int dupeUsercmds, const int aheadOfServer, const idBitMsg &msg ) = 0;
	virtual bool				ClientApplySnapshot( int clientNum, int sequence ) = 0;
	virtual void				ClientProcessReliableMessage( int clientNum, const idBitMsg &msg ) = 0;
	virtual gameReturn_t		ClientPrediction( int clientNum, const usercmd_t *clientCmds ) = 0;

	// divergent time lines (TIME_GROUP1 / TIME_GROUP2)
	virtual void				SelectTimeGroup( int timeGroup ) = 0;
	virtual int					GetTimeGroupTime( int timeGroup ) = 0;
	virtual idStr				GetBestGameType( const char *map, const char *gametype ) = 0;

	// the game's memory use
	virtual void				PrintMemInfo( MemInfoPrey_t *mi ) = 0;

	virtual void				GetClientStats( int clientNum, char *data, const int len ) = 0;
	virtual void				SwitchTeam( int clientNum, int team ) = 0;
	virtual bool				DownloadRequest( const char *IP, const char *guid, const char *paks, char urls[ MAX_STRING_CHARS ] ) = 0;

	// whether the player is in the spirit world after dying (a save then keeps the deathwalk)
	virtual bool				PlayerIsDeathwalking( void ) = 0;
	// game time played, for the save game list
	virtual unsigned int		GetTimePlayed( void ) = 0;
	virtual void				ClearTimePlayed( void ) = 0;
};

/*
===============================================================================

	idGameEditPrey - the game's editing and tool interface

	Implemented by the game library (as Doom 3's idGameEdit is); Prey adds an animation lookup
	by spawn args.

===============================================================================
*/

class idGameEditPrey {
public:
	virtual						~idGameEditPrey( void ) {}

	virtual void				ParseSpawnArgsToRenderLight( const idDict *args, renderLightPrey_t *renderLight );
	virtual void				ParseSpawnArgsToRenderEntity( const idDict *args, renderEntityPrey_t *renderEntity );
	virtual void				ParseSpawnArgsToRefSound( const idDict *args, refSoundPrey_t *refSound );

	virtual idRenderModel *		ANIM_GetModelFromEntityDef( const char *classname );
	virtual const idVec3 &		ANIM_GetModelOffsetFromEntityDef( const char *classname );
	virtual idRenderModel *		ANIM_GetModelFromEntityDef( const idDict *args );
	virtual idRenderModel *		ANIM_GetModelFromName( const char *modelName );
	virtual const idMD5Anim *	ANIM_GetAnimFromEntityDef( const char *classname, const char *animname );
	virtual int					ANIM_GetNumAnimsFromEntityDef( const idDict *args );
	virtual const char *		ANIM_GetAnimNameFromEntityDef( const idDict *args, int animNum );
	virtual const idMD5Anim *	ANIM_GetAnim( const char *fileName );
	virtual int					ANIM_GetLength( const idMD5Anim *anim );
	virtual int					ANIM_GetNumFrames( const idMD5Anim *anim );
	virtual void				ANIM_CreateAnimFrame( const idRenderModel *model, const idMD5Anim *anim, int numJoints, idJointMat *frame, int time, const idVec3 &offset, bool remove_origin_offset );
	virtual idRenderModel *		ANIM_CreateMeshForAnim( idRenderModel *model, const char *classname, const char *animname, int frame, bool remove_origin_offset );
	virtual const idMD5Anim *	ANIM_GetAnimFromArgs( const idDict *args, const char *animname );

	virtual bool				AF_SpawnEntity( const char *fileName );
	virtual void				AF_UpdateEntities( const char *fileName );
	virtual void				AF_UndoChanges( void );
	virtual idRenderModel *		AF_CreateMesh( const idDict &args, idVec3 &meshOrigin, idMat3 &meshAxis, bool &poseIsSet );

	virtual void				ClearEntitySelection( void );
	virtual int					GetSelectedEntities( idEntity *list[], int max );
	virtual void				AddSelectedEntity( idEntity *ent );
	virtual void				TriggerSelected( void );

	virtual const idDict *		FindEntityDefDict( const char *name, bool makeDefault = true ) const;
	virtual void				SpawnEntityDef( const idDict &args, idEntity **ent );
	virtual idEntity *			FindEntity( const char *name ) const;
	virtual const char *		GetUniqueEntityName( const char *classname ) const;

	virtual void				EntityGetOrigin( idEntity *ent, idVec3 &org ) const;
	virtual void				EntityGetAxis( idEntity *ent, idMat3 &axis ) const;
	virtual void				EntitySetOrigin( idEntity *ent, const idVec3 &org );
	virtual void				EntitySetAxis( idEntity *ent, const idMat3 &axis );
	virtual void				EntityTranslate( idEntity *ent, const idVec3 &org );
	virtual const idDict *		EntityGetSpawnArgs( idEntity *ent ) const;
	virtual void				EntityUpdateChangeableSpawnArgs( idEntity *ent, const idDict *dict );
	virtual void				EntityChangeSpawnArgs( idEntity *ent, const idDict *newArgs );
	virtual void				EntityUpdateVisuals( idEntity *ent );
	virtual void				EntitySetModel( idEntity *ent, const char *val );
	virtual void				EntityStopSound( idEntity *ent );
	virtual void				EntityDelete( idEntity *ent );
	virtual void				EntitySetColor( idEntity *ent, const idVec3 color );

	virtual bool				PlayerIsValid( void ) const;
	virtual void				PlayerGetOrigin( idVec3 &org ) const;
	virtual void				PlayerGetAxis( idMat3 &axis ) const;
	virtual void				PlayerGetViewAngles( idAngles &angles ) const;
	virtual void				PlayerGetEyePosition( idVec3 &org ) const;

	virtual const idDict *		MapGetEntityDict( const char *name ) const;
	virtual void				MapSave( const char *path = NULL ) const;
	virtual void				MapSetEntityKeyVal( const char *name, const char *key, const char *val ) const;
	virtual void				MapCopyDictToEntity( const char *name, const idDict *dict ) const;
	virtual int					MapGetUniqueMatchingKeyVals( const char *key, const char *list[], const int max ) const;
	virtual void				MapAddEntity( const idDict *dict ) const;
	virtual int					MapGetEntitiesMatchingClassWithString( const char *classname, const char *match, const char *list[], const int max ) const;
	virtual void				MapRemoveEntity( const char *name ) const;
	virtual void				MapEntityTranslate( const char *name, const idVec3 &v ) const;
};

/*
===============================================================================

	The Prey game API

===============================================================================
*/

const int GAME_API_VERSION_PREY			= 1;		// DUDE's own numbering: this interface is DUDE's

struct gameImportPrey_t {
	int							version;				// GAME_API_VERSION_PREY
	idSys *						sys;
	idCommon *					common;
	idCmdSystem *				cmdSystem;
	idCVarSystem *				cvarSystem;
	idFileSystem *				fileSystem;
	idNetworkSystem *			networkSystem;
	idRenderSystem *			renderSystem;
	idSoundSystem *				soundSystem;
	idRenderModelManager *		renderModelManager;
	idUserInterfaceManager *	uiManager;
	idDeclManager *				declManager;
	idAASFileManager *			AASFileManager;
	idCollisionModelManager *	collisionModelManager;
};

struct gameExportPrey_t {
	int							version;				// GAME_API_VERSION_PREY
	idGamePrey *				game;
	idGameEditPrey *			gameEdit;
};

extern "C" {
typedef gameExportPrey_t * ( *GetGameAPIPrey_t )( gameImportPrey_t *import );
}

#endif /* !__GAMEPREY_H__ */
