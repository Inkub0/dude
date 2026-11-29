/*
===========================================================================
Doom 3 GPL Source Code (see ArbProgram.h for license header)
===========================================================================
*/

// DUDE: the engine's side of the Prey game interface (docs/prey-port.md 3.10, P5.4). The Prey game
// library is loaded with gameImportPrey_t; its render and sound worlds are faces of the engine's that
// convert Prey's descriptions, and the game reaches the session through an adapter that presents
// idGamePrey as an idGame.
//
// Engine-only: the game library never includes this.

#ifndef __ENGINEPREY_H__
#define __ENGINEPREY_H__

#include "prey/GamePrey.h"

class idRenderWorld;
class idSoundWorld;
class idSoundEmitter;

// the loaded Prey game library (NULL: none)
idGamePrey *				GamePrey( void );

// the Prey face of an engine render world: one per engine world, made on first use; all of them go
// with FreeRenderWorldsPrey (the game library's unload)
idRenderWorldPrey *			RenderWorldPrey( idRenderWorld *renderWorld );
void						FreeRenderWorldsPrey( void );

// the Prey face of an engine sound world (NULL for none), as above
idSoundWorldPrey *			SoundWorldPrey( idSoundWorld *soundWorld );
void						FreeSoundWorldsPrey( void );

// the engine emitter behind a Prey emitter (render entities' and lights' referenceSound), NULL for none
idSoundEmitter *			SoundEmitterEnginePrey( const idSoundEmitterPrey *emitter );

// the game's descriptions as the engine's, and the engine's view as the game's
void						S_SoundParmsPreyToEngine( const soundShaderParmsPrey_t &src, soundShaderParms_t &dst );
void						R_RenderLightPreyToEngine( const renderLightPrey_t &src, renderLight_t &dst );
void						R_RenderViewEngineToPrey( const renderView_t &src, renderViewPrey_t &dst );

#endif /* !__ENGINEPREY_H__ */
