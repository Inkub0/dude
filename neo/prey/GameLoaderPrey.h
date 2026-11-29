/*
===========================================================================
Doom 3 GPL Source Code (see ArbProgram.h for license header)
===========================================================================
*/

// DUDE: what the engine's game library loader needs to load the Prey game library
// (docs/prey-port.md 3.10, P5.4), without the Prey interface types themselves.

#ifndef __GAMELOADERPREY_H__
#define __GAMELOADERPREY_H__

class idGame;
class idGameEdit;

// Hands the library's GetGameAPI the Prey import block and attaches its exports as the engine's game
// and gameEdit. False when the library is not a Prey game library of this interface version.
bool	GamePrey_Load( void *getGameAPI, idGame **game, idGameEdit **gameEdit );

// After the game's Shutdown, before the library is unloaded.
void	GamePrey_Unload( void );

// Whether the loaded Prey game's player is deathwalking (false without one). Retail's session asked
// it before saving (the game interface: "Check if we're deathwalking for game saves").
bool	GamePrey_PlayerIsDeathwalking( void );

#endif /* !__GAMELOADERPREY_H__ */
