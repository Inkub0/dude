/*
===========================================================================
Doom 3 GPL Source Code (see ArbProgram.h for license header)
===========================================================================
*/

// DUDE: Prey (2006)'s subtitles and profanity filter, for the engine's own use - the game library's
// interface stays sound.h. Retail Prey's engine shows its sound shaders' subtitles itself (its game
// code never reads them): guis/subtitles.gui, over the game view. docs/prey-port.md 3.9, item 10.

#ifndef __SOUNDPREY_H__
#define __SOUNDPREY_H__

#include "sound/sound.h"

class idCVar;
class idStr;

extern idCVar	com_profanity;		// Common.cpp; 0: subtitle text and voice lines hide their profanity
extern idCVar	g_subtitles;		// Session.cpp; 1: the session shows the playing sounds' subtitles

// subtitles.gui's lines a sound shader can name: 1-3 for dialogue, 4 for combat lines (its fifth,
// mid-screen line is never filled)
const int		SND_PREY_SUBTITLE_SLOTS = 4;

// The #str key each line shows now ("" for none), from the sounds playing in the current sound
// world. Main thread.
void			Snd_PreySubtitleKeys( idStr keys[SND_PREY_SUBTITLE_SLOTS] );

// text with Prey's <PROFANITY>...</PROFANITY> marks resolved: with com_profanity 1 the marked words
// stay, with 0 each is replaced by #str_41028 ("!@#$")
void			Snd_PreyFilterProfanity( const char *text, idStr &out );

// Prey's game library (prey/SoundWorldPrey.cpp, its emitters' calls the engine interface has no
// room for): one channel's amplitude; the parms of the channel playing shader (NULL: any) on channel
// (SCHANNEL_ANY: any), the emitter's own when none plays; and a partial change of those channels'
// parms, the fields setBits names (PREY_PARM_*), a value of 0 included
const int		PREY_PARM_MINDISTANCE	= BIT( 0 );
const int		PREY_PARM_MAXDISTANCE	= BIT( 1 );
const int		PREY_PARM_VOLUME		= BIT( 2 );
const int		PREY_PARM_SHAKES		= BIT( 3 );
const int		PREY_PARM_FLAGS			= BIT( 4 );
float			Snd_PreyChannelAmplitude( idSoundEmitter *emitter, const s_channelType channel );
const soundShaderParms_t *Snd_PreyChannelParms( idSoundEmitter *emitter, const idSoundShader *shader, const s_channelType channel );
void			Snd_PreyModifyChannels( idSoundEmitter *emitter, const idSoundShader *shader, const s_channelType channel, const soundShaderParms_t &values, int setBits );

// Prey's locations (the game's RegisterLocation, from its info_location entities: each area takes the
// name of the location entity in it), for the reverb: an area plays the .efx effect named after its
// number, else after its location, else "default" (snd_world.cpp). The game registers them when a
// new map spawns, and only then: retail's loaded games played "default" everywhere. The game adapter
// clears them before every map and, after a savegame loads, rebuilds them as the game spreads them
// (Snd_PreyRebuildAreaLocations, from the map files: the level's and the appended one, "" for none).
void			Snd_PreySetAreaLocation( int area, const char *location );
void			Snd_PreyClearAreaLocations( void );
const char *	Snd_PreyAreaLocation( int area );	// NULL when the area has none
class idRenderWorld;
void			Snd_PreyRebuildAreaLocations( const idRenderWorld *world, const char *mapName, const char *appendedMapName );

#endif /* !__SOUNDPREY_H__ */
