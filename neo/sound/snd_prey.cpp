/*
===========================================================================
Doom 3 GPL Source Code (see ArbProgram.h for license header)
===========================================================================
*/

// DUDE: Prey (2006)'s subtitles and profanity bleeps (see SoundPrey.h) and its voice amplitude. Behaviour after openPREY's
// reading of retail Prey (docs/prey-port.md 3.9 item 10); DUDE's own code.

#include "sys/platform.h"
#include "framework/Common.h"
#include "framework/CVarSystem.h"
#include "framework/CmdSystem.h"
#include "framework/DeclManager.h"
#include "idlib/LangDict.h"

#include "sound/snd_local.h"
#include "sound/SoundPrey.h"
#include "idlib/MapFile.h"
#include "renderer/RenderWorld.h"

/*
===============
idSoundWorldLocal::PreySubtitleKeys

Every sound playing in this world whose shader has subtitles shows its last line whose time has
come, on that line's slot: a line lasts until the next one's time, the last one until the sound
ends. Looping sounds show none. Where two sounds name the same slot, the later emitter's wins.
===============
*/
void idSoundWorldLocal::PreySubtitleKeys( idStr *keys, int numKeys ) {
	const int now = soundSystemLocal.GetCurrent44kHzTime();
	// the mixer thread stops and starts channels
	Sys_EnterCriticalSection();
	for ( int e = 0; e < emitters.Num(); e++ ) {
		const idSoundEmitterLocal *emitter = emitters[e];
		if ( emitter == NULL ) {
			continue;
		}
		for ( int c = 0; c < SOUND_MAX_CHANNELS; c++ ) {
			const idSoundChannel &chan = emitter->channels[c];
			const idSoundShader *shader = chan.soundShader;
			const idSoundSample *sample = chan.leadinSample;
			if ( !chan.triggerState || shader == NULL || sample == NULL || shader->preySubtitles.Num() == 0
				|| ( chan.parms.soundShaderFlags & SSF_LOOPING ) != 0 ) {
				continue;
			}
			// its time since it started (its first block plays a block after the start), up to its
			// sample's end; a stereo sample's length counts both channels
			const int played = now - chan.trigger44kHzTime;
			const int length = sample->LengthIn44kHzSamples() / Max( 1, (int)sample->objectInfo.nChannels );
			if ( played < 0 || played >= length ) {
				continue;
			}
			const float seconds = played / (float)PRIMARYFREQ;
			const soundPreySubtitle_t *shown = NULL;
			for ( int i = 0; i < shader->preySubtitles.Num() && shader->preySubtitles[i].time <= seconds; i++ ) {
				shown = &shader->preySubtitles[i];
			}
			if ( shown != NULL && shown->slot >= 0 && shown->slot < numKeys ) {
				keys[shown->slot] = shown->text;
			}
		}
	}
	Sys_LeaveCriticalSection();
}

/*
===============
idSoundWorldLocal::PreyBleepSilences

With com_profanity 0, a shader's "bleep" silences its entry from the delay for the duration. OpenAL
takes a channel's gain once per mix block, so every block that overlaps the window is silent: the
word never shows through, and up to one block (93 ms) on either side of it goes too.
===============
*/
bool idSoundWorldLocal::PreyBleepSilences( const idSoundChannel *chan, int current44kHz ) const {
	const idSoundShader *shader = chan->soundShader;
	if ( shader == NULL || shader->preyBleepDuration <= 0.0f || com_profanity.GetBool() ) {
		return false;
	}
	const int entry = shader->preyBleepSample;
	if ( entry < 0 || entry >= shader->numEntries ) {
		return false;
	}
	const idSoundSample *sample = ( shader->leadins[entry] != NULL ) ? shader->leadins[entry] : shader->entries[entry];
	if ( chan->leadinSample != sample ) {
		return false;
	}
	const int from = chan->trigger44kHzTime + idMath::Ftoi( Max( 0.0f, shader->preyBleepDelay ) * PRIMARYFREQ );
	const int to = from + idMath::Ftoi( shader->preyBleepDuration * PRIMARYFREQ );
	return current44kHz < to && current44kHz + MIXBUFFER_SAMPLES > from;
}

/*
===============
Snd_PreySubtitleKeys
===============
*/
void Snd_PreySubtitleKeys( idStr keys[SND_PREY_SUBTITLE_SLOTS] ) {
	for ( int i = 0; i < SND_PREY_SUBTITLE_SLOTS; i++ ) {
		keys[i].Empty();
	}
	if ( soundSystemLocal.currentSoundWorld != NULL ) {
		soundSystemLocal.currentSoundWorld->PreySubtitleKeys( keys, SND_PREY_SUBTITLE_SLOTS );
	}
}

/*
===============
Snd_PreyFilterProfanity

Retail Prey marks 46 English lines this way and keeps its stand-in, "!@#$", as #str_41028. A mark
left open keeps the rest of the text as it is.
===============
*/
void Snd_PreyFilterProfanity( const char *text, idStr &out ) {
	static const char openMark[] = "<PROFANITY>";
	static const char closeMark[] = "</PROFANITY>";
	const int openLength = sizeof( openMark ) - 1;
	const int closeLength = sizeof( closeMark ) - 1;

	out.Empty();
	const char *cursor = text;
	for ( ;; ) {
		const char *open = strstr( cursor, openMark );
		const char *close = ( open != NULL ) ? strstr( open + openLength, closeMark ) : NULL;
		if ( close == NULL ) {
			break;
		}
		out.Append( cursor, (int)( open - cursor ) );
		if ( com_profanity.GetBool() ) {
			out.Append( open + openLength, (int)( close - ( open + openLength ) ) );
		} else {
			const char *standIn = common->GetLanguageDict()->FindString( "#str_41028" );
			out += ( standIn != NULL ) ? standIn : "!@#$";
		}
		cursor = close + closeLength;
	}
	out += cursor;
}

/*
===============
idSoundEmitterLocal::CurrentVoiceAmplitude

Prey's jaw flapping (hhAnimatedEntity::JawFlap): its game reads this for the voice channel of a
speaker's head, then of its body, every frame, and turns the speaker's jaw bones by it past each
bone's threshold. The measure is CurrentAmplitude's - the raw sample, volume and distance aside,
its peak-to-peak range over the next 512 samples (11.6 ms) put through atan, so 0 for silence and
1 for a peak-to-peak of half the full range - over the channels whose shader is flagged "jawFlap"
(204 Prey shaders: its people's and creatures' lines).
===============
*/
float idSoundEmitterLocal::CurrentVoiceAmplitude( const s_channelType channel ) {
	if ( removeStatus > REMOVE_STATUS_WAITSAMPLEFINISHED ) {
		return 0.0f;
	}
	return soundWorld->FindAmplitude( this, soundSystemLocal.GetCurrent44kHzTime(), NULL, channel, false, SSF_PREY_VOICEAMPLITUDE );
}

/*
===============
testVoiceAmplitude

"testVoiceAmplitude <sound shader>": plays it as testSound does (the world's own emitter) and
prints its voice amplitude every 0.1 s while it plays - a bar per line, so a line's words and gaps
show as its jaw would follow them. A shader without "jawFlap" reads 0 throughout.
===============
*/
static struct {
	idSoundWorldLocal *		world;			// NULL: no readout
	int						startMsec;
	int						nextMsec;
} voiceAmplitudeTest;

void Snd_TestVoiceAmplitude_f( const idCmdArgs &args ) {
	if ( args.Argc() != 2 ) {
		common->Printf( "Usage: testVoiceAmplitude <sound shader>\n" );
		return;
	}
	idSoundWorldLocal *world = soundSystemLocal.currentSoundWorld;
	const idSoundShader *shader = static_cast<const idSoundShader *>( declManager->FindType( DECL_SOUND, args.Argv( 1 ), false ) );
	if ( world == NULL || shader == NULL ) {
		common->Printf( "testVoiceAmplitude: no sound shader '%s'\n", args.Argv( 1 ) );
		return;
	}
	if ( ( shader->GetParms()->soundShaderFlags & SSF_PREY_VOICEAMPLITUDE ) == 0 ) {
		common->Printf( "testVoiceAmplitude: '%s' has no jawFlap, so its voice amplitude stays 0\n", shader->GetName() );
	}
	world->PlayShaderDirectly( shader->GetName() );
	voiceAmplitudeTest.world = world;
	voiceAmplitudeTest.startMsec = Sys_Milliseconds();
	voiceAmplitudeTest.nextMsec = voiceAmplitudeTest.startMsec;
	common->Printf( "testVoiceAmplitude '%s':\n", shader->GetName() );
}

void Snd_PreyVoiceAmplitudeTick( idSoundWorldLocal *world ) {
	if ( voiceAmplitudeTest.world != world ) {
		return;
	}
	const int now = Sys_Milliseconds();
	if ( now < voiceAmplitudeTest.nextMsec ) {
		return;
	}
	voiceAmplitudeTest.nextMsec += 100;
	const int elapsed = now - voiceAmplitudeTest.startMsec;
	idSoundEmitterLocal *emitter = world->localSound;
	// its start reaches the mixer a block later; give it a quarter second before calling it over
	if ( emitter == NULL || ( elapsed > 250 && !emitter->CurrentlyPlaying() ) || elapsed > 60000 ) {
		common->Printf( "testVoiceAmplitude: done\n" );
		voiceAmplitudeTest.world = NULL;
		return;
	}
	const float amplitude = emitter->CurrentVoiceAmplitude( SCHANNEL_ANY );
	char bar[41];
	const int length = idMath::ClampInt( 0, 40, idMath::Ftoi( amplitude * 30.0f ) );
	memset( bar, '#', length );
	bar[length] = '\0';
	common->Printf( "%5.1f s  %4.2f  %s\n", elapsed * 0.001f, amplitude, bar );
}

/*
===============
Snd_PreyChannelAmplitude, Snd_PreyChannelParms, Snd_PreyModifyChannels

DUDE: Prey's game library's emitter calls (prey/SoundWorldPrey.cpp): one channel's amplitude (its
lights and jukebox follow a sound), the parms of a playing channel (its entities read their volume),
and a partial change of them (they set one field, 0 dB included, which ModifySound's overrides skip).
===============
*/
float Snd_PreyChannelAmplitude( idSoundEmitter *emitter, const s_channelType channel ) {
	idSoundEmitterLocal *local = static_cast<idSoundEmitterLocal *>( emitter );
	if ( local == NULL || local->removeStatus > REMOVE_STATUS_WAITSAMPLEFINISHED || local->soundWorld == NULL ) {
		return 0.0f;
	}
	if ( idSoundSystemLocal::s_constantAmplitude.GetFloat() >= 0.0f ) {
		return idSoundSystemLocal::s_constantAmplitude.GetFloat();
	}
	return local->soundWorld->FindAmplitude( local, soundSystemLocal.GetCurrent44kHzTime(), NULL, channel, false );
}

const soundShaderParms_t *Snd_PreyChannelParms( idSoundEmitter *emitter, const idSoundShader *shader, const s_channelType channel ) {
	idSoundEmitterLocal *local = static_cast<idSoundEmitterLocal *>( emitter );
	if ( local == NULL ) {
		return NULL;
	}
	for ( int i = 0; i < SOUND_MAX_CHANNELS; i++ ) {
		const idSoundChannel *chan = &local->channels[i];
		if ( !chan->triggerState ) {
			continue;
		}
		if ( channel != SCHANNEL_ANY && chan->triggerChannel != channel ) {
			continue;
		}
		if ( shader != NULL && chan->soundShader != shader ) {
			continue;
		}
		return &chan->parms;
	}
	return &local->parms;
}

void Snd_PreyModifyChannels( idSoundEmitter *emitter, const idSoundShader *shader, const s_channelType channel, const soundShaderParms_t &values, int setBits ) {
	idSoundEmitterLocal *local = static_cast<idSoundEmitterLocal *>( emitter );
	if ( local == NULL ) {
		return;
	}
	for ( int i = 0; i < SOUND_MAX_CHANNELS; i++ ) {
		idSoundChannel *chan = &local->channels[i];
		if ( !chan->triggerState ) {
			continue;
		}
		if ( channel != SCHANNEL_ANY && chan->triggerChannel != channel ) {
			continue;
		}
		if ( shader != NULL && chan->soundShader != shader ) {
			continue;
		}
		if ( setBits & PREY_PARM_MINDISTANCE ) { chan->parms.minDistance = values.minDistance; }
		if ( setBits & PREY_PARM_MAXDISTANCE ) { chan->parms.maxDistance = values.maxDistance; }
		if ( setBits & PREY_PARM_VOLUME ) { chan->parms.volume = values.volume; }
		if ( setBits & PREY_PARM_SHAKES ) { chan->parms.shakes = values.shakes; }
		if ( setBits & PREY_PARM_FLAGS ) { chan->parms.soundShaderFlags = values.soundShaderFlags; }
	}
}

/*
===============
Snd_PreySetAreaLocation / Snd_PreyClearAreaLocations / Snd_PreyAreaLocation

DUDE: see SoundPrey.h. Main thread (the game's calls, PlaceListener's reverb choice).
===============
*/
static idStrList preyAreaLocations;

void Snd_PreySetAreaLocation( int area, const char *location ) {
	if ( area < 0 || location == NULL ) {
		return;
	}
	while ( preyAreaLocations.Num() <= area ) {
		preyAreaLocations.Append( "" );
	}
	preyAreaLocations[area] = location;
}

void Snd_PreyClearAreaLocations( void ) {
	preyAreaLocations.Clear();
}

const char *Snd_PreyAreaLocation( int area ) {
	if ( area < 0 || area >= preyAreaLocations.Num() || preyAreaLocations[area].Length() == 0 ) {
		return NULL;
	}
	return preyAreaLocations[area].c_str();
}

/*
===============
Snd_PreyRebuildAreaLocations

DUDE: Prey's game registers its locations only when a new map spawns (idGameLocal::
RegisterLocationsWithSoundWorld after SpreadLocations), so in retail a loaded game played the "default"
reverb in every room until the next level: a bug that shipped. After a savegame loads, the game adapter
rebuilds the table as SpreadLocations builds it: each info_location, in spawn order (the level's
entities, then the appended deathwalk map's), takes the area at its origin unless an earlier one holds
it, and every area reached from there without crossing a location boundary. The boundaries are the
portals the map's info_locationSeparator entities close at spawn (idLocationSeparatorEntity: the portal
a 32 unit box at its origin touches, PS_BLOCK_LOCATION), which a savegame does not restore (the class
saves nothing), and any portal still blocking PS_BLOCK_LOCATION (vacuum separators restore theirs). The
location is the entity's name (Human Head left out its location key).
===============
*/
void Snd_PreyRebuildAreaLocations( const idRenderWorld *world, const char *mapName, const char *appendedMapName ) {
	Snd_PreyClearAreaLocations();
	if ( world == NULL ) {
		return;
	}
	idRenderWorld *rw = const_cast<idRenderWorld *>( world );
	const int numAreas = rw->NumAreas();
	if ( numAreas <= 0 ) {
		return;
	}

	idMapFile mapFiles[2];
	bool parsed[2] = { false, false };
	const char *files[2] = { mapName, appendedMapName };
	for ( int f = 0; f < 2; f++ ) {
		if ( files[f] != NULL && files[f][0] != '\0' ) {
			idStr path = files[f];
			path.SetFileExtension( "map" );
			parsed[f] = mapFiles[f].Parse( path );
		}
	}

	// the location boundaries the separators drew at spawn
	idList<qhandle_t> boundaries;
	for ( int f = 0; f < 2; f++ ) {
		for ( int e = 0; parsed[f] && e < mapFiles[f].GetNumEntities(); e++ ) {
			const idDict &args = mapFiles[f].GetEntity( e )->epairs;
			if ( !idStr::Icmp( args.GetString( "classname" ), "info_locationSeparator" ) ) {
				const qhandle_t portal = rw->FindPortal( idBounds( args.GetVector( "origin" ) ).Expand( 16.0f ) );
				if ( portal != 0 ) {
					boundaries.AddUnique( portal );
				}
			}
		}
	}

	idList<int> owner;			// per area: the index into names of its location, -1 none
	owner.SetNum( numAreas );
	for ( int i = 0; i < numAreas; i++ ) {
		owner[i] = -1;
	}
	idStrList names;
	idList<int> queue;
	idList<bool> seen;
	seen.SetNum( numAreas );
	for ( int f = 0; f < 2; f++ ) {
		for ( int e = 0; parsed[f] && e < mapFiles[f].GetNumEntities(); e++ ) {
			const idDict &args = mapFiles[f].GetEntity( e )->epairs;
			if ( idStr::Icmp( args.GetString( "classname" ), "info_location" ) ) {
				continue;
			}
			const int area = rw->PointInArea( args.GetVector( "origin" ) );
			if ( area < 0 || area >= numAreas || owner[area] >= 0 ) {
				continue;		// as SpreadLocations: no area, or an earlier location overlaps it
			}
			const int index = names.Append( args.GetString( "name" ) );
			// flood from its area, stopping at the boundaries
			for ( int i = 0; i < numAreas; i++ ) {
				seen[i] = false;
			}
			queue.SetNum( 0, false );
			queue.Append( area );
			seen[area] = true;
			for ( int q = 0; q < queue.Num(); q++ ) {
				const int a = queue[q];
				owner[a] = index;
				const int numPortals = rw->NumPortalsInArea( a );
				for ( int p = 0; p < numPortals; p++ ) {
					const exitPortal_t portal = rw->GetPortal( a, p );
					if ( ( portal.blockingBits & PS_BLOCK_LOCATION ) || boundaries.FindIndex( portal.portalHandle ) >= 0 ) {
						continue;
					}
					const int next = portal.areas[0] == a ? portal.areas[1] : portal.areas[0];
					if ( next >= 0 && next < numAreas && !seen[next] ) {
						seen[next] = true;
						queue.Append( next );
					}
				}
			}
		}
	}
	for ( int i = 0; i < numAreas; i++ ) {
		if ( owner[i] >= 0 ) {
			Snd_PreySetAreaLocation( i, names[owner[i]] );
		}
	}
	common->DPrintf( "reverb: %d locations rebuilt after the load (%d boundaries)\n", names.Num(), boundaries.Num() );
}
