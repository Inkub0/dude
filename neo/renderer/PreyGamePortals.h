/*
===========================================================================
Doom 3 GPL Source Code (see ArbProgram.h for license header)
===========================================================================
*/

// DUDE: Prey's game portals as the sound world sees them (RenderWorld_portals.cpp
// RegisterPreyGamePortals keeps them). A small header so the sound code needs none of the
// renderer's internals.

#ifndef __PREYGAMEPORTALS_H__
#define __PREYGAMEPORTALS_H__

#include "idlib/math/Vector.h"

class idRenderWorld;

// a game portal leading out of an area: sound starting there flows from src, on this side, to dst
struct preyGamePortalFlow_t {
	int		toArea;
	int		blockingBits;	// PS_BLOCK_*, Prey's PS_BLOCK_SOUND = 8 (closed to sound)
	idVec3	src;
	idVec3	dst;
};

// the game portals leading out of areaNum (none for other titles): how many, up to max into out
int R_PreyGamePortalsFromArea( const idRenderWorld *world, int areaNum, preyGamePortalFlow_t *out, int max );

// the map the world has appended (Prey's deathwalk: "maps/game/deathwalk1"), "" for none
const char *R_PreyAppendedMapName( const idRenderWorld *world );

// whether some open-to-sound game portal could carry a sound at from to a listener at to within
// maxDistance (from to its source plus its destination to the listener, a lower bound): the
// sound world's straight-line shortcut must not drop such a sound
bool R_PreyGamePortalMayCarry( const idRenderWorld *world, const idVec3 &from, const idVec3 &to, float maxDistance );

#endif /* !__PREYGAMEPORTALS_H__ */
