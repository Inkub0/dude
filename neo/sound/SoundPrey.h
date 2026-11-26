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

#endif /* !__SOUNDPREY_H__ */
