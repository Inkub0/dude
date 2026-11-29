/*
===========================================================================
Doom 3 GPL Source Code (see ArbProgram.h for license header)
===========================================================================
*/

// DUDE: the Prey game library's sound worlds and emitters (docs/prey-port.md 3.10, P5.3). Prey's
// sound parms carry a subtitle line and a profanity mute (which sample, when, how long) past
// Doom 3's, its emitters take a partial parms change and report one channel's amplitude, and its
// worlds take named areas for reverb and the spirit-walk and voice-ducking effects. Its parms are
// their own type here, so emitters and worlds are faces of the engine's that convert them;
// Doom 3's soundShaderParms_t, which dhewm3 game libraries compile against, stays as it is. The
// game's sound system calls (SetMute) are the engine's own idSoundSystem's.
//
// Written from Prey's game code (the names it uses) and the engine's own sound interfaces.

#ifndef __SOUNDWORLDPREY_H__
#define __SOUNDWORLDPREY_H__

#include "sound/sound.h"

// Prey's sound shader flags past Doom 3's, as its game numbers them. The engine keeps Quake 4's at
// bits 10-16, so it stores these at 17-20 (SSF_PREY_*); the emitter face moves them.
const int SSF_VOICEAMPLITUDE_PREY		= BIT(10);	// counts in the voice amplitude (jaw flapping)
const int SSF_OMNI_WHEN_CLOSE_PREY		= BIT(11);	// omnidirectional within minDistance
const int SSF_NOREVERB_PREY				= BIT(12);	// no reverb
const int SSF_NOPORTALFLOW_PREY			= BIT(13);	// does not flow through game portals

// Prey's sound classes (FadeSoundClasses, soundShaderParms soundClass)
const int SOUNDCLASS_NORMAL_PREY		= 0;
const int SOUNDCLASS_VOICEDUCKER_PREY	= 1;
const int SOUNDCLASS_SPIRITWALK_PREY	= 2;
const int SOUNDCLASS_VOICE_PREY			= 3;
const int SOUNDCLASS_MUSIC_PREY			= 4;
const int SOUND_MAX_CLASSES_PREY		= 5;

typedef struct soundShaderParmsPrey_s {
	float					minDistance;
	float					maxDistance;
	float					volume;					// dB
	float					shakes;
	int						soundShaderFlags;		// SSF_* as Prey numbers them
	int						soundClass;
	int						subIndex;				// subtitle line
	int						profanityIndex;			// sample to mute for the profanity filter
	float					profanityDelay;
	float					profanityDuration;
} soundShaderParmsPrey_t;

// the shader's flags as Prey numbers them, from the engine's (SSF_PREY_* at bits 17-20)
ID_INLINE int S_SoundFlagsEngineToPrey( int flags ) {
	int prey = flags & ( BIT( 10 ) - 1 );		// Doom 3's bits 0-9 are the same in both
	if ( flags & SSF_PREY_VOICEAMPLITUDE ) { prey |= SSF_VOICEAMPLITUDE_PREY; }
	if ( flags & SSF_PREY_OMNI_WHEN_CLOSE ) { prey |= SSF_OMNI_WHEN_CLOSE_PREY; }
	if ( flags & SSF_PREY_NOREVERB ) { prey |= SSF_NOREVERB_PREY; }
	if ( flags & SSF_PREY_NOPORTALFLOW ) { prey |= SSF_NOPORTALFLOW_PREY; }
	return prey;
}

// and back: the game's flags as the engine stores them
ID_INLINE int S_SoundFlagsPreyToEngine( int flags ) {
	int engine = flags & ( BIT( 10 ) - 1 );
	if ( flags & SSF_VOICEAMPLITUDE_PREY ) { engine |= SSF_PREY_VOICEAMPLITUDE; }
	if ( flags & SSF_OMNI_WHEN_CLOSE_PREY ) { engine |= SSF_PREY_OMNI_WHEN_CLOSE; }
	if ( flags & SSF_NOREVERB_PREY ) { engine |= SSF_PREY_NOREVERB; }
	if ( flags & SSF_NOPORTALFLOW_PREY ) { engine |= SSF_PREY_NOPORTALFLOW; }
	return engine;
}

// a sound shader's parms in Prey's form (no subtitle line or profanity mute: those are the
// game's, per play)
ID_INLINE void idSoundShader::GetParms( soundShaderParmsPrey_s *out ) const {
	const soundShaderParms_t *p = GetParms();
	memset( out, 0, sizeof( *out ) );
	out->minDistance = p->minDistance;
	out->maxDistance = p->maxDistance;
	out->volume = p->volume;
	out->shakes = p->shakes;
	out->soundShaderFlags = S_SoundFlagsEngineToPrey( p->soundShaderFlags );
	out->soundClass = p->soundClass;
}

// a partial parms change: only the members set replace the channel's (idSoundEmitterPrey::ModifySound)
class idSoundShaderParmsModifierPrey {
public:
							idSoundShaderParmsModifierPrey( void ) {
								memset( &parms, 0, sizeof( parms ) );
								minDistanceIsSet = maxDistanceIsSet = volumeIsSet = shakesIsSet = soundShaderFlagsIsSet = false;
							}

	void					ModifyParms( soundShaderParmsPrey_t &parmsToModify ) const {
								if ( minDistanceIsSet ) { parmsToModify.minDistance = parms.minDistance; }
								if ( maxDistanceIsSet ) { parmsToModify.maxDistance = parms.maxDistance; }
								if ( volumeIsSet ) { parmsToModify.volume = parms.volume; }
								if ( shakesIsSet ) { parmsToModify.shakes = parms.shakes; }
								if ( soundShaderFlagsIsSet ) { parmsToModify.soundShaderFlags = parms.soundShaderFlags; }
							}

	void					SetMinDistance( const float minDistance ) { parms.minDistance = minDistance; minDistanceIsSet = true; }
	void					SetMaxDistance( const float maxDistance ) { parms.maxDistance = maxDistance; maxDistanceIsSet = true; }
	void					SetVolume( const float volume ) { parms.volume = volume; volumeIsSet = true; }
	void					SetShakes( const float shakes ) { parms.shakes = shakes; shakesIsSet = true; }
	void					SetSoundShaderFlags( const int soundShaderFlags ) { parms.soundShaderFlags = soundShaderFlags; soundShaderFlagsIsSet = true; }

	bool					MinDistanceIsSet( void ) const { return minDistanceIsSet; }
	bool					MaxDistanceIsSet( void ) const { return maxDistanceIsSet; }
	bool					VolumeIsSet( void ) const { return volumeIsSet; }
	bool					ShakesIsSet( void ) const { return shakesIsSet; }
	bool					SoundShaderFlagsIsSet( void ) const { return soundShaderFlagsIsSet; }

protected:
	soundShaderParmsPrey_t	parms;
	bool					minDistanceIsSet;
	bool					maxDistanceIsSet;
	bool					volumeIsSet;
	bool					shakesIsSet;
	bool					soundShaderFlagsIsSet;
};

/*
===============================================================================

	idSoundEmitterPrey - a sound emitter as Prey's game sees it

===============================================================================
*/

class idSoundEmitterPrey {
public:
	virtual					~idSoundEmitterPrey( void ) {}

	virtual void			Free( bool immediate ) = 0;
	virtual void			UpdateEmitter( const idVec3 &origin, int listenerId, const soundShaderParmsPrey_t *parms ) = 0;
	virtual int				StartSound( const idSoundShader *shader, const s_channelType channel, float diversity = 0, int shaderFlags = 0, bool allowSlow = true ) = 0;
	virtual void			ModifySound( const s_channelType channel, const soundShaderParmsPrey_t *parms ) = 0;
	virtual void			StopSound( const s_channelType channel ) = 0;
	virtual void			FadeSound( const s_channelType channel, float to, float over ) = 0;

	// the members a modifier sets, on the channel playing shader
	virtual void			ModifySound( idSoundShader *shader, const s_channelType channel, const idSoundShaderParmsModifierPrey &parmModifier ) = 0;
	// the parms of the channel playing shader (NULL when it is not): the game may change them
	virtual soundShaderParmsPrey_t *GetSoundParms( idSoundShader *shader, const s_channelType channel ) = 0;
	// one channel's amplitude, and its voice (jaw flapping) amplitude
	virtual float			CurrentAmplitude( const s_channelType channel ) = 0;
	virtual float			CurrentVoiceAmplitude( const s_channelType channel ) = 0;

	virtual bool			CurrentlyPlaying( void ) const = 0;
	virtual float			CurrentAmplitude( void ) = 0;
	virtual int				Index( void ) const = 0;
};

/*
===============================================================================

	idSoundWorldPrey - a sound world as Prey's game sees it

===============================================================================
*/

class idSoundWorldPrey {
public:
	virtual					~idSoundWorldPrey( void ) {}

	virtual void			ClearAllSoundEmitters( void ) = 0;
	virtual void			StopAllSounds( void ) = 0;
	virtual idSoundEmitterPrey *AllocSoundEmitter( void ) = 0;
	virtual idSoundEmitterPrey *EmitterForIndex( int index ) = 0;
	virtual float			CurrentShakeAmplitudeForPosition( const int time, const idVec3 &listenerPosition ) = 0;
	virtual void			PlaceListener( const idVec3 &origin, const idMat3 &axis, const int listenerId, const int gameTime, const idStr &areaName ) = 0;
	virtual void			FadeSoundClasses( const int soundClass, const float to, const float over ) = 0;
	virtual void			PlayShaderDirectly( const char *name, int channel = -1 ) = 0;
	virtual void			StopShaderDirectly( void ) = 0;

	// the local reference sound (retail: a sound the listener carries)
	virtual float			GetLocalRefSoundVolume( void ) = 0;
	virtual void			SetLocalRefSoundVolume( float volume ) = 0;
	virtual void			FadeLocalRefSound( float to, float over ) = 0;
	virtual bool			LocalRefSoundIsPlaying( void ) = 0;

	// a map location's name for an area (its reverb); cleared with the map
	virtual void			RegisterLocation( int area, const char *locationName ) = 0;
	virtual void			ClearAreaLocations( void ) = 0;

	virtual void			StartWritingDemo( idDemoFile *demo ) = 0;
	virtual void			StopWritingDemo( void ) = 0;
	virtual void			ProcessDemoCommand( idDemoFile *demo ) = 0;
	virtual void			Pause( void ) = 0;
	virtual void			UnPause( void ) = 0;
	virtual bool			IsPaused( void ) = 0;
	virtual void			AVIOpen( const char *path, const char *name ) = 0;
	virtual void			AVIClose( void ) = 0;
	virtual void			WriteToSaveGame( idFile *savefile ) = 0;
	virtual void			ReadFromSaveGame( idFile *savefile ) = 0;
	virtual void			SetSlowmo( bool active ) = 0;
	virtual void			SetSlowmoSpeed( float speed ) = 0;
	virtual void			SetEnviroSuit( bool active ) = 0;
	virtual void			SetSpiritWalkEffect( bool active ) = 0;
	virtual void			SetVoiceDucker( bool active ) = 0;
};

#endif /* !__SOUNDWORLDPREY_H__ */
