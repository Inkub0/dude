/*
===========================================================================
Doom 3 GPL Source Code (see ArbProgram.h for license header)
===========================================================================
*/

// DUDE: null game map speakers - see NullGameSpeakers.h.

#include "sys/platform.h"
#include "idlib/MapFile.h"
#include "idlib/math/Random.h"
#include "framework/Common.h"
#include "framework/CVarSystem.h"
#include "framework/DeclManager.h"
#include "framework/DeclEntityDef.h"
#include "sound/sound.h"
#include "nullgame/NullGameDressing.h"
#include "nullgame/NullGameSpeakers.h"

namespace {

struct speaker_t {
	idSoundEmitter *		emitter;
	const idSoundShader *	shader;
	soundShaderParms_t		parms;			// the s_* spawn args
	idVec3					origin;
	int						listenerId;
	float					diversity;		// < 0: a random one on every start
	float					wait;			// idSound: > 0 plays again every wait +- random seconds
	float					random;
	bool					prey;			// a Prey entity (hhSound's starts: the channel stops first)
	bool					randomDelay;	// Prey's s_useRandomDelay: starts s_minDelay..s_maxDelay seconds apart
	float					minDelay;
	float					maxDelay;
	bool					randomVolume;	// Prey's s_useRandomVolume: s_minVolume..s_maxVolume dB on each start
	float					minVolume;
	float					maxVolume;
	bool					randomPosition;	// Prey's s_useRandomPosition: s_minRadius..s_maxRadius off its origin
	float					minRadius;
	float					maxRadius;
	idVec3					offset;			// the random offset the next start plays from
	int						nextTime;		// game time of the next timed start (ms), -1 for none
};

idList<speaker_t>	speakers;
idRandom			rng;

/*
================
RandomRange

Prey's hhSound::RandomRange: a uniform value between min and max.
================
*/
float RandomRange( float min, float max ) {
	return min + ( max - min ) * rng.RandomFloat();
}

/*
================
RandomOffset

Prey's hhSound::DeterminePositionOffset: hhUtils::RandomVector (each axis -1..1, not
normalised) times a radius between s_minRadius and s_maxRadius.
================
*/
idVec3 RandomOffset( const speaker_t &s ) {
	if ( !s.randomPosition ) {
		return vec3_zero;
	}
	const float radius = RandomRange( s.minRadius, s.maxRadius );
	idVec3 v;
	v.x = rng.CRandomFloat();
	v.y = rng.CRandomFloat();
	v.z = rng.CRandomFloat();
	return v * radius;
}

/*
================
Play

idEntity::StartSoundShader on the speaker's emitter: its parms and origin (UpdateSound), then
the sound on any channel with its diversity, or a random one. Prey's random volume, applied
there right after the start (HH_SetSoundVolume), is set as the emitter's volume before it,
which the started channel takes the same way.
================
*/
void Play( speaker_t &s ) {
	soundShaderParms_t parms = s.parms;
	if ( s.randomVolume ) {
		parms.volume = RandomRange( s.minVolume, s.maxVolume );
	}
	s.emitter->UpdateEmitter( s.origin + s.offset, s.listenerId, &parms );
	s.emitter->StartSound( s.shader, SCHANNEL_ANY, s.diversity < 0.0f ? rng.RandomFloat() : s.diversity, 0 );
}

/*
================
Start

A start as the entity's class makes it. Prey's hhSound::StartSoundShader: a new random offset,
then with s_useRandomDelay the first start waits for a random delay (StartDelayedSoundShader),
else the channel stops and the sound starts at once. Every other entity: idEntity's start.
================
*/
void Start( speaker_t &s, int gameTime ) {
	if ( !s.prey ) {
		Play( s );
		return;
	}
	s.offset = RandomOffset( s );
	if ( s.randomDelay ) {
		s.nextTime = gameTime + SEC2MS( RandomRange( s.minDelay, s.maxDelay ) );
		return;
	}
	s.emitter->StopSound( SCHANNEL_ANY );
	Play( s );
}

}	// namespace

/*
================
NullGameSpeakers::Spawn
================
*/
void NullGameSpeakers::Spawn( const idMapFile &mapFile, idSoundWorld *soundWorld, int gameTime, int randSeed, const char *entityFilter ) {
	Clear( NULL );
	if ( soundWorld == NULL ) {
		return;
	}
	rng.SetSeed( randSeed );
	// a game library cannot ask GameTitle; the resolved title is in com_title
	const bool prey = idStr::Icmp( cvarSystem->GetCVarString( "com_title" ), "prey" ) == 0;

	int timed = 0;
	for ( int i = 1; i < mapFile.GetNumEntities(); i++ ) {		// 0 is worldspawn
		// the spawn args the game sees: the map's keys over the entity def's; an entity whose
		// classname has no def does not spawn (idGameLocal::SpawnEntityDef)
		idDict args = mapFile.GetEntity( i )->epairs;
		const idDeclEntityDef *def = static_cast<const idDeclEntityDef *>( declManager->FindType( DECL_ENTITYDEF, args.GetString( "classname" ), false ) );
		if ( def == NULL ) {
			continue;
		}
		args.SetDefaults( &def->dict );
		if ( NullGameDressing::EntityFilteredOut( args, entityFilter ) ) {
			continue;
		}
		// idGameEdit::ParseSpawnArgsToRefSound
		const char *shaderName = args.GetString( "s_shader" );
		if ( shaderName[0] == '\0' || args.GetBool( "s_waitfortrigger" ) ) {
			continue;
		}
		speaker_t s;
		memset( &s.parms, 0, sizeof( s.parms ) );
		s.shader = declManager->FindSound( shaderName );
		if ( s.shader == NULL ) {
			continue;
		}
		s.parms.minDistance = args.GetFloat( "s_mindistance" );
		s.parms.maxDistance = args.GetFloat( "s_maxdistance" );
		s.parms.volume = args.GetFloat( "s_volume" );
		s.parms.shakes = args.GetFloat( "s_shakes" );
		if ( args.GetBool( "s_omni" ) ) {
			s.parms.soundShaderFlags |= SSF_OMNIDIRECTIONAL;
		}
		if ( args.GetBool( "s_looping" ) ) {
			s.parms.soundShaderFlags |= SSF_LOOPING;
		}
		if ( args.GetBool( "s_occlusion" ) ) {
			s.parms.soundShaderFlags |= SSF_NO_OCCLUSION;
		}
		if ( args.GetBool( "s_global" ) ) {
			s.parms.soundShaderFlags |= SSF_GLOBAL;
		}
		if ( args.GetBool( "s_unclamped" ) ) {
			s.parms.soundShaderFlags |= SSF_UNCLAMPED;
		}
		s.parms.soundClass = args.GetInt( "s_soundClass" );
		s.diversity = args.GetFloat( "s_diversity", "-1" );
		s.origin = args.GetVector( "origin" );
		// the game's listener id for an entity (entityNumber + 1); its entities are numbered from
		// MAX_CLIENTS on, past the null game's own listener
		s.listenerId = MAX_ASYNC_CLIENTS + i;

		// idSound::Spawn: a speaker's timer; a random of wait or more is cut to just under it
		s.wait = 0.0f;
		s.random = 0.0f;
		if ( idStr::Icmp( args.GetString( "spawnclass" ), "idSound" ) == 0 || idStr::Icmp( args.GetString( "spawnclass" ), "hhSound" ) == 0 ) {
			s.wait = args.GetFloat( "wait" );
			s.random = args.GetFloat( "random" );
			if ( s.wait > 0.0f && s.random >= s.wait ) {
				s.random = s.wait - 0.001f;
			}
		}
		// Prey's hhSound
		s.prey = prey && idStr::Icmp( args.GetString( "spawnclass" ), "hhSound" ) == 0;
		s.randomDelay = s.prey && args.GetBool( "s_useRandomDelay" );
		s.minDelay = args.GetFloat( "s_minDelay" );
		s.maxDelay = args.GetFloat( "s_maxDelay" );
		s.randomVolume = s.prey && args.GetBool( "s_useRandomVolume" );
		s.minVolume = args.GetInt( "s_minVolume" );		// whole dB, as its SDK reads them
		s.maxVolume = args.GetInt( "s_maxVolume" );
		s.randomPosition = s.prey && args.GetBool( "s_useRandomPosition" );
		s.minRadius = args.GetFloat( "s_minRadius" );
		s.maxRadius = args.GetFloat( "s_maxRadius" );
		s.offset.Zero();
		s.nextTime = -1;

		s.emitter = soundWorld->AllocSoundEmitter();
		if ( s.emitter == NULL ) {
			break;
		}
		// idEntity::Spawn: the auto-start; then idSound::Spawn's first timed start
		Start( s, gameTime );
		if ( s.wait > 0.0f && !s.randomDelay ) {
			s.nextTime = gameTime + SEC2MS( s.wait + rng.CRandomFloat() * s.random );
		}
		if ( s.nextTime >= 0 ) {
			timed++;
		}
		speakers.Append( s );
	}
	if ( speakers.Num() > 0 ) {
		common->Printf( "null game: %d speakers started (%d of them play again on a timer); sounds that wait for a trigger stay silent\n",
			speakers.Num(), timed );
	}
}

/*
================
NullGameSpeakers::Think
================
*/
void NullGameSpeakers::Think( int gameTime ) {
	for ( int i = 0; i < speakers.Num(); i++ ) {
		speaker_t &s = speakers[i];
		if ( s.nextTime < 0 || gameTime < s.nextTime ) {
			continue;
		}
		if ( s.randomDelay ) {
			// hhSound::Event_StartDelayedSoundShader: a start when the emitter is quiet, then the
			// next check a random delay later (its sound length is idEntity::StartSoundShader's
			// boolean result, so it adds 1 ms, not the sound's length)
			if ( !s.emitter->CurrentlyPlaying() ) {
				Play( s );
				s.offset = RandomOffset( s );
			}
			s.nextTime = gameTime + 1 + SEC2MS( RandomRange( s.minDelay, s.maxDelay ) );
		} else {
			// idSound::Event_Timer
			Start( s, gameTime );
			s.nextTime = gameTime + SEC2MS( s.wait + rng.CRandomFloat() * s.random );
		}
	}
}

/*
================
NullGameSpeakers::Clear
================
*/
void NullGameSpeakers::Clear( idSoundWorld *soundWorld ) {
	if ( soundWorld != NULL ) {
		for ( int i = 0; i < speakers.Num(); i++ ) {
			speakers[i].emitter->Free( true );
		}
	}
	speakers.Clear();
}
