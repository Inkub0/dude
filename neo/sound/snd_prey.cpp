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
