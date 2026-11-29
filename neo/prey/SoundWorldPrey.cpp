/*
===========================================================================
Doom 3 GPL Source Code (see ArbProgram.h for license header)
===========================================================================
*/

// DUDE: the Prey game's sound worlds and emitters (prey/SoundWorldPrey.h) over the engine's
// (docs/prey-port.md 3.10, P5.4). Prey's sound parms become the engine's (its four flags past Doom
// 3's are stored at bits 17-20, SSF_PREY_*); an emitter's face is kept per engine emitter, so the
// game's emitter pointers and EmitterForIndex agree. The subtitle line and profanity mute in Prey's
// parms are the game's own choice per play: the engine shows a shader's subtitles itself (P4).
//
// Not carried over yet: the local reference sound (stubs: never playing). Area locations go to the
// engine's reverb choice (Snd_PreySetAreaLocation).

#include "sys/platform.h"
#include "framework/Common.h"
#include "sound/sound.h"
#include "sound/SoundPrey.h"

#include "prey/EnginePrey.h"

/*
===============
S_SoundParmsPreyToEngine
===============
*/
void S_SoundParmsPreyToEngine( const soundShaderParmsPrey_t &src, soundShaderParms_t &dst ) {
	memset( &dst, 0, sizeof( dst ) );
	dst.minDistance = src.minDistance;
	dst.maxDistance = src.maxDistance;
	dst.volume = src.volume;
	dst.shakes = src.shakes;
	dst.soundShaderFlags = S_SoundFlagsPreyToEngine( src.soundShaderFlags );
	dst.soundClass = src.soundClass;
}

static void S_SoundParmsEngineToPrey( const soundShaderParms_t &src, soundShaderParmsPrey_t &dst ) {
	memset( &dst, 0, sizeof( dst ) );
	dst.minDistance = src.minDistance;
	dst.maxDistance = src.maxDistance;
	dst.volume = src.volume;
	dst.shakes = src.shakes;
	dst.soundShaderFlags = S_SoundFlagsEngineToPrey( src.soundShaderFlags );
	dst.soundClass = src.soundClass;
}

/*
===============================================================================

	idSoundEmitterPreyLocal

===============================================================================
*/

class idSoundEmitterPreyLocal : public idSoundEmitterPrey {
public:
							idSoundEmitterPreyLocal( idSoundEmitter *emitter ) : emitter( emitter ) { memset( &parmsCopy, 0, sizeof( parmsCopy ) ); }

	virtual void			Free( bool immediate ) { emitter->Free( immediate ); }
	virtual void			UpdateEmitter( const idVec3 &origin, int listenerId, const soundShaderParmsPrey_t *parms ) {
								if ( parms == NULL ) {
									emitter->UpdateEmitter( origin, listenerId, NULL );
									return;
								}
								soundShaderParms_t engineParms;
								S_SoundParmsPreyToEngine( *parms, engineParms );
								emitter->UpdateEmitter( origin, listenerId, &engineParms );
							}
	virtual int				StartSound( const idSoundShader *shader, const s_channelType channel, float diversity, int shaderFlags, bool allowSlow ) {
								return emitter->StartSound( shader, channel, diversity, S_SoundFlagsPreyToEngine( shaderFlags ), allowSlow );
							}
	virtual void			ModifySound( const s_channelType channel, const soundShaderParmsPrey_t *parms ) {
								soundShaderParms_t engineParms;
								S_SoundParmsPreyToEngine( *parms, engineParms );
								emitter->ModifySound( channel, &engineParms );
							}
	virtual void			StopSound( const s_channelType channel ) { emitter->StopSound( channel ); }
	virtual void			FadeSound( const s_channelType channel, float to, float over ) { emitter->FadeSound( channel, to, over ); }

	virtual void			ModifySound( idSoundShader *shader, const s_channelType channel, const idSoundShaderParmsModifierPrey &parmModifier ) {
								soundShaderParmsPrey_t set;
								memset( &set, 0, sizeof( set ) );
								parmModifier.ModifyParms( set );
								soundShaderParms_t engineParms;
								S_SoundParmsPreyToEngine( set, engineParms );
								int setBits = 0;
								if ( parmModifier.MinDistanceIsSet() ) { setBits |= PREY_PARM_MINDISTANCE; }
								if ( parmModifier.MaxDistanceIsSet() ) { setBits |= PREY_PARM_MAXDISTANCE; }
								if ( parmModifier.VolumeIsSet() ) { setBits |= PREY_PARM_VOLUME; }
								if ( parmModifier.ShakesIsSet() ) { setBits |= PREY_PARM_SHAKES; }
								if ( parmModifier.SoundShaderFlagsIsSet() ) { setBits |= PREY_PARM_FLAGS; }
								Snd_PreyModifyChannels( emitter, shader, channel, engineParms, setBits );
							}
	// a copy: the game reads it (its entities' volume); its changes do not reach the sound
	virtual soundShaderParmsPrey_t *GetSoundParms( idSoundShader *shader, const s_channelType channel ) {
								const soundShaderParms_t *parms = Snd_PreyChannelParms( emitter, shader, channel );
								if ( parms == NULL ) {
									memset( &parmsCopy, 0, sizeof( parmsCopy ) );
								} else {
									S_SoundParmsEngineToPrey( *parms, parmsCopy );
								}
								return &parmsCopy;
							}
	virtual float			CurrentAmplitude( const s_channelType channel ) { return Snd_PreyChannelAmplitude( emitter, channel ); }
	virtual float			CurrentVoiceAmplitude( const s_channelType channel ) { return emitter->CurrentVoiceAmplitude( channel ); }

	virtual bool			CurrentlyPlaying( void ) const { return emitter->CurrentlyPlaying(); }
	virtual float			CurrentAmplitude( void ) { return emitter->CurrentAmplitude(); }
	virtual int				Index( void ) const { return emitter->Index(); }

	idSoundEmitter *		emitter;

private:
	soundShaderParmsPrey_t	parmsCopy;			// GetSoundParms' answer
};

/*
===============================================================================

	idSoundWorldPreyLocal

===============================================================================
*/

class idSoundWorldPreyLocal : public idSoundWorldPrey {
public:
							idSoundWorldPreyLocal( idSoundWorld *soundWorld ) : soundWorld( soundWorld ) {}
	virtual					~idSoundWorldPreyLocal( void ) { emitters.DeleteContents( true ); }

	virtual void			ClearAllSoundEmitters( void ) { soundWorld->ClearAllSoundEmitters(); }
	virtual void			StopAllSounds( void ) { soundWorld->StopAllSounds(); }
	virtual idSoundEmitterPrey *AllocSoundEmitter( void ) { return Face( soundWorld->AllocSoundEmitter() ); }
	virtual idSoundEmitterPrey *EmitterForIndex( int index ) { return Face( soundWorld->EmitterForIndex( index ) ); }
	virtual float			CurrentShakeAmplitudeForPosition( const int time, const idVec3 &listenerPosition ) { return soundWorld->CurrentShakeAmplitudeForPosition( time, listenerPosition ); }
	virtual void			PlaceListener( const idVec3 &origin, const idMat3 &axis, const int listenerId, const int gameTime, const idStr &areaName ) {
								soundWorld->PlaceListener( origin, axis, listenerId, gameTime, areaName );
							}
	virtual void			FadeSoundClasses( const int soundClass, const float to, const float over ) { soundWorld->FadeSoundClasses( soundClass, to, over ); }
	virtual void			PlayShaderDirectly( const char *name, int channel ) { soundWorld->PlayShaderDirectly( name, channel ); }
	virtual void			StopShaderDirectly( void ) { soundWorld->PlayShaderDirectly( "", -1 ); }	// an empty name stops the local sounds

	virtual float			GetLocalRefSoundVolume( void ) { return 0.0f; }
	virtual void			SetLocalRefSoundVolume( float volume ) {}
	virtual void			FadeLocalRefSound( float to, float over ) {}
	virtual bool			LocalRefSoundIsPlaying( void ) { return false; }

	virtual void			RegisterLocation( int area, const char *locationName ) { Snd_PreySetAreaLocation( area, locationName ); }
	virtual void			ClearAreaLocations( void ) { Snd_PreyClearAreaLocations(); }

	virtual void			StartWritingDemo( idDemoFile *demo ) { soundWorld->StartWritingDemo( demo ); }
	virtual void			StopWritingDemo( void ) { soundWorld->StopWritingDemo(); }
	virtual void			ProcessDemoCommand( idDemoFile *demo ) { soundWorld->ProcessDemoCommand( demo ); }
	virtual void			Pause( void ) { soundWorld->Pause(); }
	virtual void			UnPause( void ) { soundWorld->UnPause(); }
	virtual bool			IsPaused( void ) { return soundWorld->IsPaused(); }
	virtual void			AVIOpen( const char *path, const char *name ) { soundWorld->AVIOpen( path, name ); }
	virtual void			AVIClose( void ) { soundWorld->AVIClose(); }
	virtual void			WriteToSaveGame( idFile *savefile ) { soundWorld->WriteToSaveGame( savefile ); }
	virtual void			ReadFromSaveGame( idFile *savefile ) { soundWorld->ReadFromSaveGame( savefile ); }
	virtual void			SetSlowmo( bool active ) { soundWorld->SetSlowmo( active ); }
	virtual void			SetSlowmoSpeed( float speed ) { soundWorld->SetSlowmoSpeed( speed ); }
	virtual void			SetEnviroSuit( bool active ) { soundWorld->SetEnviroSuit( active ); }
	virtual void			SetSpiritWalkEffect( bool active ) { soundWorld->SetSpiritWalkEffect( active ); }
	virtual void			SetVoiceDucker( bool active ) { soundWorld->SetVoiceDucker( active ); }

	// the face of an engine emitter (NULL for none), one per emitter index for the world's lifetime
	idSoundEmitterPrey *	Face( idSoundEmitter *emitter ) {
								if ( emitter == NULL ) {
									return NULL;
								}
								const int index = emitter->Index();
								if ( index < 0 ) {
									return NULL;
								}
								if ( index >= emitters.Num() ) {
									const int oldNum = emitters.Num();
									emitters.SetNum( index + 1 );
									for ( int i = oldNum; i < emitters.Num(); i++ ) {
										emitters[i] = NULL;
									}
								}
								if ( emitters[index] == NULL ) {
									emitters[index] = new idSoundEmitterPreyLocal( emitter );
								} else {
									emitters[index]->emitter = emitter;
								}
								return emitters[index];
							}

	idSoundWorld *			soundWorld;

private:
	idList<idSoundEmitterPreyLocal *> emitters;	// by engine emitter index
};

/*
===============================================================================

	the faces, one per engine sound world

===============================================================================
*/

static idList<idSoundWorldPreyLocal *>	soundWorldsPrey;

idSoundWorldPrey *SoundWorldPrey( idSoundWorld *soundWorld ) {
	if ( soundWorld == NULL ) {
		return NULL;
	}
	for ( int i = 0; i < soundWorldsPrey.Num(); i++ ) {
		if ( soundWorldsPrey[i]->soundWorld == soundWorld ) {
			return soundWorldsPrey[i];
		}
	}
	idSoundWorldPreyLocal *face = new idSoundWorldPreyLocal( soundWorld );
	soundWorldsPrey.Append( face );
	return face;
}

void FreeSoundWorldsPrey( void ) {
	soundWorldsPrey.DeleteContents( true );
}

idSoundEmitter *SoundEmitterEnginePrey( const idSoundEmitterPrey *emitter ) {
	return emitter != NULL ? static_cast<const idSoundEmitterPreyLocal *>( emitter )->emitter : NULL;
}
