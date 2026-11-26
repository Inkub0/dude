/*
===========================================================================
Doom 3 GPL Source Code (see ArbProgram.h for license header)
===========================================================================
*/

// DUDE: null game map speakers - the sounds a map's entities start when they spawn.
//
// Every entity whose spawn args name a sound shader ("s_shader") and that does not wait for a
// trigger ("s_waitfortrigger") starts that sound as it spawns (idEntity::Spawn), from an emitter at
// its origin with the parms idGameEdit::ParseSpawnArgsToRefSound reads (s_volume, s_mindistance,
// s_maxdistance, s_omni, s_looping, s_occlusion, s_global, s_unclamped, s_soundClass,
// s_diversity). A speaker (idSound) with a "wait" plays again every wait +- random seconds.
// Prey's speakers (hhSound, as its SDK runs them) can instead start after a random delay and play
// again a random delay after that whenever they are not playing, at a random volume and from a
// random offset ("s_useRandomDelay", "s_useRandomVolume", "s_useRandomPosition").
//
// Nothing triggers: what waits for a trigger stays silent, and so does every sound a game's code
// or scripts start (monsters, weapons, doors, music cues).

#ifndef __NULLGAMESPEAKERS_H__
#define __NULLGAMESPEAKERS_H__

class idMapFile;
class idSoundWorld;

namespace NullGameSpeakers {

// Starts the map's speakers in soundWorld. Call once the map is loaded (idGame::InitFromNewMap).
// randSeed: the session's seed for this map; entityFilter: the serverinfo si_entityFilter.
void		Spawn( const idMapFile &mapFile, idSoundWorld *soundWorld, int gameTime, int randSeed, const char *entityFilter );

// One game tic: the speakers whose timers are due play again. gameTime: the null game's clock, in ms.
void		Think( int gameTime );

// Frees the speakers' emitters. With soundWorld NULL only the bookkeeping is dropped.
void		Clear( idSoundWorld *soundWorld );

}

#endif /* !__NULLGAMESPEAKERS_H__ */
