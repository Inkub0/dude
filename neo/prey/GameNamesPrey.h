/*
===========================================================================
Doom 3 GPL Source Code (see ArbProgram.h for license header)
===========================================================================
*/

// DUDE: the names the Prey game code uses for its engine interface, mapped onto this interface's
// own (docs/prey-port.md 3.10, P5.3). Include it ONLY from the Prey game library, after every
// engine header and before any game code: Doom 3's types and constants that Prey reshaped or
// renumbered keep their names and values in DUDE's headers, so from here on the game's
// renderEntity_t is renderEntityPrey_t, its CONTENTS_AREAPORTAL is Prey's bit, and so on - and
// anything that would hand a Doom 3 struct where a Prey one is expected (or the reverse) fails to
// compile instead of corrupting memory.

#ifndef __GAMENAMESPREY_H__
#define __GAMENAMESPREY_H__

#include "prey/GamePrey.h"

// user commands
#define BUTTON_ATTACK_ALT				BUTTON_ATTACK_ALT_PREY
#define BUTTON_SCORES					BUTTON_SCORES_PREY
#define BUTTON_MLOOK					BUTTON_MLOOK_PREY
#define USERCMD_ONE_OVER_HZ				USERCMD_ONE_OVER_HZ_PREY

// render world
#define renderEntity_t					renderEntityPrey_t
#define renderEntity_s					renderEntityPrey_s
#define renderLight_t					renderLightPrey_t
#define renderLight_s					renderLightPrey_s
#define renderView_t					renderViewPrey_t
#define renderView_s					renderViewPrey_s
#define guiPoint_t						guiPointPrey_t
#define modelTrace_t					modelTracePrey_t
#define modelTrace_s					modelTracePrey_s
#define deferredEntityCallback_t		deferredEntityCallbackPrey_t
#define idRenderWorld					idRenderWorldPrey
#define hhBeamNodes_t					beamNodesPrey_t
#define MAX_BEAM_NODES					MAX_BEAM_NODES_PREY
#define MAX_ENTITY_SHADER_PARMS			MAX_ENTITY_SHADER_PARMS_PREY
#define MAX_GLOBAL_SHADER_PARMS			MAX_GLOBAL_SHADER_PARMS_PREY
#define NUM_PORTAL_ATTRIBUTES			NUM_PORTAL_ATTRIBUTES_PREY
#define PS_BLOCK_SOUND					( (portalConnection_t)PS_BLOCK_SOUND_PREY )
#define PS_BLOCK_ALL					( (portalConnection_t)PS_BLOCK_ALL_PREY )

// sound
#define soundShaderParms_t				soundShaderParmsPrey_t
#define refSound_t						refSoundPrey_t
#define idSoundEmitter					idSoundEmitterPrey
#define idSoundWorld					idSoundWorldPrey
#define hhSoundShaderParmsModifier		idSoundShaderParmsModifierPrey
#define SSF_VOICEAMPLITUDE				SSF_VOICEAMPLITUDE_PREY
#define SSF_OMNI_WHEN_CLOSE				SSF_OMNI_WHEN_CLOSE_PREY
#define SSF_NOREVERB					SSF_NOREVERB_PREY
#define SSF_NOPORTALFLOW				SSF_NOPORTALFLOW_PREY
#define SOUNDCLASS_NORMAL				SOUNDCLASS_NORMAL_PREY
#define SOUNDCLASS_VOICEDUCKER			SOUNDCLASS_VOICEDUCKER_PREY
#define SOUNDCLASS_SPIRITWALK			SOUNDCLASS_SPIRITWALK_PREY
#define SOUNDCLASS_VOICE				SOUNDCLASS_VOICE_PREY
#define SOUNDCLASS_MUSIC				SOUNDCLASS_MUSIC_PREY
#define SOUND_MAX_CLASSES				SOUND_MAX_CLASSES_PREY

// collision: Prey's content bits from 16 on (the engine reads Prey's data with these)
#define CONTENTS_FORCEFIELD				PREY_CONTENTS_FORCEFIELD
#define CONTENTS_SPIRITBRIDGE			PREY_CONTENTS_SPIRITBRIDGE
#define CONTENTS_AREAPORTAL				PREY_CONTENTS_AREAPORTAL
#define CONTENTS_NOCSG					PREY_CONTENTS_NOCSG
#define CONTENTS_BLOCK_RADIUSDAMAGE		PREY_CONTENTS_BLOCK_RADIUSDAMAGE
#define CONTENTS_SHOOTABLE				PREY_CONTENTS_SHOOTABLE
#define CONTENTS_DEATHVOLUME			PREY_CONTENTS_DEATHVOLUME
#define CONTENTS_VEHICLECLIP			PREY_CONTENTS_VEHICLECLIP
#define CONTENTS_OWNER_TO_OWNER			PREY_CONTENTS_OWNER_TO_OWNER
#define CONTENTS_GAME_PORTAL			PREY_CONTENTS_GAME_PORTAL
#define CONTENTS_SHOOTABLEBYARROW		PREY_CONTENTS_SHOOTABLEBYARROW
#define CONTENTS_HUNTERCLIP				PREY_CONTENTS_HUNTERCLIP
#define CONTENTS_REMOVE_UTIL			PREY_CONTENTS_REMOVE_UTIL

// materials: Prey's surface types past Doom 3's first eight
#define SURFTYPE_TILE					( (surfTypes_t)SURFTYPE_TILE_PREY )
#define SURFTYPE_WALLWALK				( (surfTypes_t)SURFTYPE_WALLWALK_PREY )
#define SURFTYPE_ALTMETAL				( (surfTypes_t)SURFTYPE_ALTMETAL_PREY )
#define SURFTYPE_FORCEFIELD				( (surfTypes_t)SURFTYPE_FORCEFIELD_PREY )
#define SURFTYPE_PIPE					( (surfTypes_t)SURFTYPE_PIPE_PREY )
#define SURFTYPE_SPIRIT					( (surfTypes_t)SURFTYPE_SPIRIT_PREY )
#define SURFTYPE_CHAFF					( (surfTypes_t)SURFTYPE_CHAFF_PREY )
#define NUM_SURFACE_TYPES				NUM_SURFACE_TYPES_PREY

// decls: Human Head's beam decl is the engine's (framework/DeclBeam.h); its game runs the beam
// commands itself, by these names
#define hhDeclBeam						idDeclBeam
#define MAX_BEAMS						BEAM_MAX_BEAMS
#define beamCmd_t						beamCommand_t
#define beamCmdTypes_t					beamCommandType_t
#define BEAMCMD_SplineLinearToTarget	BEAMCMD_SPLINE_LINEAR_TO_TARGET
#define BEAMCMD_SplineArcToTarget		BEAMCMD_SPLINE_ARC_TO_TARGET
#define BEAMCMD_SplineAdd				BEAMCMD_SPLINE_ADD
#define BEAMCMD_SplineAddSin			BEAMCMD_SPLINE_ADD_SIN
#define BEAMCMD_SplineAddSinTim			BEAMCMD_SPLINE_ADD_SIN_TIME
#define BEAMCMD_SplineAddSinTimeScaled	BEAMCMD_SPLINE_ADD_SIN_TIME_SCALED
#define BEAMCMD_ConvertSplineToNodes	BEAMCMD_CONVERT_SPLINE_TO_NODES
#define BEAMCMD_NodeLinearToTarget		BEAMCMD_NODE_LINEAR_TO_TARGET
#define BEAMCMD_NodeElectric			BEAMCMD_NODE_ELECTRIC

// the game interface
#define idGame							idGamePrey
#define idGameEdit						idGameEditPrey
#define gameImport_t					gameImportPrey_t
#define gameExport_t					gameExportPrey_t
#define GetGameAPI_t					GetGameAPIPrey_t
#define GAME_API_VERSION				GAME_API_VERSION_PREY
#define MemInfo_t						MemInfoPrey_t

#endif /* !__GAMENAMESPREY_H__ */
