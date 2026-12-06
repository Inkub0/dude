/*
===========================================================================
Doom 3 GPL Source Code (see ArbProgram.h for license header)
===========================================================================
*/

#ifndef __MATERIALIR_H__
#define __MATERIALIR_H__

// DUDE Material IR (docs/vulkan-port.md Phase 2.5) — Phase 3 Chunk D.
//
// Deliberately NOT a universal material system: idMaterial remains the
// authoritative description of a Doom 3 material (stages, registers,
// blend state, interaction classification — idTech4 semantics). The IR is
// a thin per-material cache of the decisions the RHI backends make once:
// which GLSL program draws each ambient stage, custom ARB programs
// resolved through the runtime transpiler, and skip/degrade verdicts.
// Everything runtime-dynamic (register evaluation, conditions, colors)
// keeps reading idMaterial directly at draw time.
//
// Interaction stages (SL_BUMP/SL_DIFFUSE/SL_SPECULAR) are not duplicated
// here — the Chunk E interaction path reads idMaterial's classification.

#include "idlib/containers/List.h"
#include "idlib/containers/HashIndex.h"
#include "renderer/rhi/RHI.h"

class idMaterial;

namespace rhi {

enum stageKind_t {
	SK_GENERIC,			// old-style stage through the generic program
	SK_CUSTOM_ARB,		// newStage drawn with its transpiled ARB program pair
	SK_BUILTIN_ARB,		// newStage drawn with a hand-translated builtin (Vulkan,
						// Phase 4 M5): the stock heatHaze/colorProcess programs
						// map to their crossdiff-verified GLSL translations
						// (RenderParams model) since there is no runtime SPIR-V
	SK_TEXGEN,			// fixed-function texgen (skybox/reflection/portal sky),
						// drawn through a dedicated program keyed by `texgen`
	SK_SKIP				// not renderable yet (reason logged once at IR build)
};

struct StageIR {
	int				stageNum;			// index into material->GetStage() — never a cached pointer
	stageKind_t		kind;
	ShaderHandle	program;			// generic, transpiled pair, or texgen program
	bool			needsCurrentRender;	// samples _currentRender (RC_COPY_RENDER, portal sky)
	int				texgen;				// texGen_t; TG_EXPLICIT unless kind == SK_TEXGEN, or TG_SCREEN for an
										// SK_GENERIC stage drawn by generic_screen (DUDE, MaterialIR.cpp)
};

struct MaterialIR {
	const idMaterial *	material;
	idList<StageIR>		surfaceStages;	// SL_AMBIENT stages, in material order
	// r_smokeDarkBlend heuristic, computed once from the material name (smoke/steam/dust/…)
	// instead of re-scanning the name per additive particle per frame. See RhiBackend.cpp.
	bool				particleSmoke = false;
	// r_smokeScatter: the narrower "sooty" sub-class (smoke/smog/fume/exhaust/soot) — an
	// absorbing, low-albedo medium that obscures the scene behind it rather than forward-
	// scattering a blurred image of it through (steam/fog/mist/vapor/dust stay scattering).
	bool				particleSooty = false;
	// Special-effect material classification by name, cached so RenderShaderPasses doesn't
	// strcmp every surface every frame: the berserk-vision overlay and the D3XP hell-time
	// bloodorb{1,2,3} materials (helltimeLevel 0/1/2, -1 = not hell-time; helltimeDraw = the
	// /cr_draw display pass vs the broken-recursion passes that are skipped).
	bool				berserkMaterial = false;
	signed char			helltimeLevel = -1;
	bool				helltimeDraw = false;
};

// lazy build + cache; pointers stay valid until IR_Purge
const MaterialIR *	IR_Get( const idMaterial *material );

// drops all IRs (reloadShaders, vid_restart) — rebuilt lazily
void				IR_Purge();

} // namespace rhi

#endif /* !__MATERIALIR_H__ */
