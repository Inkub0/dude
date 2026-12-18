/*
===========================================================================
Doom 3 GPL Source Code (see ArbProgram.cpp for license header)
===========================================================================
*/

// DUDE Material IR — see MaterialIR.h for the design contract.
//
// Custom ARB resolution: newStage programs were recorded by name during
// material parse (R_FindARBProgram is upload-free on core profiles); here
// the glprogs/*.vfp source is read back, run through the in-engine
// ARB->GLSL transpiler (ArbProgram/ArbToGlsl — the same code arbtool and
// the Phase 2 validation corpus exercise), and compiled into the GL3
// program cache under "arb/<vp>+<fp>". On any failure the stage degrades
// to a plain generic textured stage (degrade, don't crash — the mod-compat
// policy in neo/shaders/README.md).

#include "sys/platform.h"
#include "renderer/tr_local.h"
#include "framework/FileSystem.h"
#include "renderer/ArbProgram.h"
#include "renderer/ArbToGlsl.h"
#include "renderer/rhi/RHI.h"
#include "renderer/rhi/GL3Local.h"
#include "renderer/rhi/MaterialIR.h"

namespace rhi {

static idList<MaterialIR *>	irList;
static idHashIndex			irHash;

// DUDE golden rule: on Vulkan, prefer the runtime ARB->GLSL->SPIR-V transpiler
// for stock custom-ARB newStages (heatHaze etc.) over the hand-written builtin
// shaders. The transpiler is the only path on GL3 (healthy at every preset), is
// numerically identical to the builtins (crossdiff 120/120), and measured far
// faster on Vulkan — the heatHaze builtin cost ~44ms GPU vs ~1.78ms transpiled
// on the same surface. This cvar (default 0) flips back to builtin-first only
// for debugging / a shaderc-less build; needs a vid_restart (the per-material IR
// is cached). No effect on GL3.
idCVar r_arbPreferBuiltin( "r_arbPreferBuiltin", "0", CVAR_RENDERER | CVAR_BOOL,
	"Vulkan: use hand-written builtin shaders for stock custom-ARB stages instead of the (faster) runtime transpiler. 0 = transpiler-first (default), 1 = builtin-first. Needs vid_restart" );

/*
=============
IR_TranspileSection

Extracts the !!ARBvp/!!ARBfp section from a glprogs file and transpiles it.
=============
*/
static bool IR_TranspileSection( const char *fileName, const char *header, std::string &glslOut, idStr &err ) {
	void *buf = NULL;
	int len = fileSystem->ReadFile( va( "glprogs/%s", fileName ), &buf, NULL );
	if ( len < 0 || !buf ) {
		err = va( "glprogs/%s not found", fileName );
		return false;
	}
	idStr text;
	text.Append( (const char *)buf, len );
	fileSystem->FreeFile( buf );

	const char *start = strstr( text.c_str(), header );
	if ( !start ) {
		err = va( "%s not found in glprogs/%s", header, fileName );
		return false;
	}

	arb::ParseResult parsed = arb::Parse( std::string( start ) );
	if ( !parsed.ok ) {
		err = va( "parse: %s", parsed.error.c_str() );
		return false;
	}
	arb::TranspileResult transpiled = arb::ToGlsl( parsed.program );
	if ( !transpiled.ok ) {
		err = va( "transpile: %s", transpiled.error.c_str() );
		return false;
	}
	glslOut = transpiled.glsl;
	return true;
}

/*
=============
IR_ResolveCustomArb

vp/fp glprogs file names -> linked program (cached), 0 on failure.

One path for both backends: the ARB assembly is transpiled to backend-neutral
GLSL (arb::ToGlsl) and handed to the RHI, which compiles it — GL3 through the
driver, Vulkan through shaderc (DUDE_HAVE_SHADERC). Vulkan without a runtime
compiler returns 0, and the caller degrades the stage (SK_SKIP).
=============
*/
static ShaderHandle IR_ResolveCustomArb( const char *vpFile, const char *fpFile, const char *materialName ) {
	std::string vertGlsl, fragGlsl;
	idStr err;

	if ( !IR_TranspileSection( vpFile, "!!ARBvp", vertGlsl, err ) ) {
		common->Warning( "IR: %s: vertex program %s: %s", materialName, vpFile, err.c_str() );
		return 0;
	}
	if ( !IR_TranspileSection( fpFile, "!!ARBfp", fragGlsl, err ) ) {
		common->Warning( "IR: %s: fragment program %s: %s", materialName, fpFile, err.c_str() );
		return 0;
	}

	return GetRHI()->CreateShaderFromGlsl( va( "arb/%s+%s", vpFile, fpFile ), vertGlsl.c_str(), fragGlsl.c_str() );
}

/*
=============
IR_VkBuiltinForArb

Phase 4 M5: the Vulkan backend has no runtime SPIR-V compiler, but the stock
custom-ARB programs were hand-translated to builtin GLSL during Phase 2 and
cross-verified against the transpiler output (scripts/crossdiff_shaders.py,
120/120 numeric matches) — map them to those builtins instead of skipping.
The remaining (d3xp/mod) customs still degrade to SK_SKIP until runtime
SPIR-V lands with the d3xp backend flip.
=============
*/
static const char *IR_VkBuiltinForArb( const char *vpFile, const char *fpFile ) {
	if ( vpFile == NULL || fpFile == NULL ) {
		return NULL;
	}
	// Two stock materials (textures/sfx/vppinch_bfgbolt, textures/sfx/vpsphere)
	// split the pair: the heatHazeWithMaskAndVertex.vfp *vertex* program with
	// the heatHazeWithMask.vfp *fragment* program. That has its own combined
	// builtin (maskvertex VS + mask FS, vertex color emitted but unread).
	if ( idStr::Icmp( vpFile, "heatHazeWithMaskAndVertex.vfp" ) == 0
	  && idStr::Icmp( fpFile, "heatHazeWithMask.vfp" ) == 0 ) {
		return "heathaze_maskvertex_mask";
	}
	if ( idStr::Icmp( vpFile, fpFile ) != 0 ) {
		return NULL;	// the remaining stock customs pair the same .vfp for both stages
	}
	if ( idStr::Icmp( vpFile, "heatHaze.vfp" ) == 0 ) {
		return "heathaze";
	}
	if ( idStr::Icmp( vpFile, "heatHazeWithMask.vfp" ) == 0 ) {
		return "heathaze_mask";
	}
	if ( idStr::Icmp( vpFile, "heatHazeWithMaskAndVertex.vfp" ) == 0 ) {
		return "heathaze_maskvertex";
	}
	if ( idStr::Icmp( vpFile, "colorProcess.vfp" ) == 0 ) {
		return "colorprocess";
	}
	return NULL;
}

/*
=============
IR_Build
=============
*/
// r_smokeDarkBlend: does this particle material read as smoke/steam/dust (dimmable)
// rather than a self-lit effect (fire/sparks/glares)? Doom 3 draws both additive, so only
// the material name tells them apart. Classified once here (cached on the IR) instead of
// re-scanning the name per additive particle per frame.
static bool IR_ParticleNameLooksLikeSmoke( const idMaterial *material ) {
	static const char * const kw[] = {
		"smoke", "steam", "dust", "fog", "mist", "vapor", "vapour",
		"haze", "smog", "cloud", "fume", "exhaust"
	};
	const char *name = material->GetName();
	for ( int i = 0; i < (int)( sizeof( kw ) / sizeof( kw[0] ) ); i++ ) {
		if ( idStr::FindText( name, kw[i], false ) != -1 ) {
			return true;
		}
	}
	return false;
}

// r_smokeScatter: within the smoke/steam class above, does this material read as DARK, absorbing
// smoke (soot) rather than a bright, scattering vapour (steam/fog/mist/vapor/haze/cloud/dust)?
// A soot medium obscures and darkens the scene behind it; it does not pass a blurred image of it
// through the way steam does (single-scattering albedo ~0.2-0.4 vs ~0.8-1.0). Name gates the
// sooty behaviour; the puff's own brightness modulates it per-fragment in softparticle.frag.
static bool IR_ParticleNameLooksLikeSooty( const idMaterial *material ) {
	static const char * const kw[] = {
		"smoke", "smog", "fume", "exhaust", "soot"
	};
	const char *name = material->GetName();
	for ( int i = 0; i < (int)( sizeof( kw ) / sizeof( kw[0] ) ); i++ ) {
		if ( idStr::FindText( name, kw[i], false ) != -1 ) {
			return true;
		}
	}
	return false;
}

// DUDE: a "texgen screen" stage (TG_SCREEN) that draws its own image rather than one the engine
// captures or renders this frame (_currentRender, a subview's render map, ...). See the stage loop.
static bool IR_ScreenMapStage( const shaderStage_t *stage ) {
	const textureStage_t &ts = stage->texture;
	if ( ts.texgen != TG_SCREEN || ts.dynamic != DI_STATIC || ts.image == NULL ) {
		return false;
	}
	const idImage *img = ts.image;
	return img != globalImages->currentRenderImage && img != globalImages->portalSkyImage
		&& img != globalImages->currentDepthImage && img != globalImages->scratchImage
		&& img != globalImages->scratchImage2 && img != globalImages->accumImage;
}

static MaterialIR *IR_Build( const idMaterial *material ) {
	MaterialIR *ir = new MaterialIR;
	ir->material = material;
	ir->particleSmoke = IR_ParticleNameLooksLikeSmoke( material );
	ir->particleSooty = IR_ParticleNameLooksLikeSooty( material );

	// Special-effect material names (berserk / D3XP hell-time), classified once instead of
	// strcmp'd per surface per frame in RenderShaderPasses.
	const char *nm = material->GetName();
	ir->berserkMaterial = ( idStr::Icmp( nm, "textures/decals/berserk" ) == 0 );
	if ( idStr::Cmpn( nm, "textures/smf/bloodorb", 21 ) == 0
	     && nm[21] >= '1' && nm[21] <= '3' && nm[22] == '/' ) {
		ir->helltimeLevel = (signed char)( nm[21] - '1' );			// '1'/'2'/'3' -> 0/1/2
		ir->helltimeDraw = ( idStr::Icmp( nm + 22, "/cr_draw" ) == 0 );	// the display pass
	}

	// backend-neutral (Phase 4 M2): LoadShader is GL3_FindProgram on the GL3
	// backend and the SPIR-V module cache on Vulkan
	ShaderHandle generic = GetRHI()->LoadShader( "generic" );

	for ( int i = 0; i < material->GetNumStages(); i++ ) {
		const shaderStage_t *stage = material->GetStage( i );
		if ( stage->lighting != SL_AMBIENT ) {
			continue;	// interaction stages: read from idMaterial in Chunk E
		}

		StageIR s;
		s.stageNum = i;
		s.kind = SK_GENERIC;
		s.program = generic;
		s.needsCurrentRender = false;
		s.texgen = TG_EXPLICIT;

		if ( stage->newStage ) {
			const newShaderStage_t *ns = stage->newStage;
			if ( ns->megaTexture ) {
				s.kind = SK_SKIP;
				common->Printf( "GL3 IR: %s: stage %d skipped (megaTexture)\n", material->GetName(), i );
			} else {
				const char *vpFile = R_ARBProgramName( ns->vertexProgram, GL_VERTEX_PROGRAM_ARB );
				const char *fpFile = R_ARBProgramName( ns->fragmentProgram, GL_FRAGMENT_PROGRAM_ARB );
				const bool vk = GetActiveBackendType() == BT_VULKAN;
				ShaderHandle prog = 0;

				// Golden rule (see r_arbPreferBuiltin): the runtime transpiler is
				// the primary path — faster than the Vulkan builtins and the same
				// path GL3 uses. Builtins are only tried first when explicitly
				// requested for debugging / a shaderc-less build.
				if ( vk && r_arbPreferBuiltin.GetBool() ) {
					const char *builtin = IR_VkBuiltinForArb( vpFile, fpFile );
					if ( builtin ) {
						prog = GetRHI()->LoadShader( builtin );
						if ( prog ) {
							s.kind = SK_BUILTIN_ARB;
						}
					}
				}
				if ( prog == 0 && vpFile && fpFile ) {
					prog = IR_ResolveCustomArb( vpFile, fpFile, material->GetName() );
					if ( prog ) {
						s.kind = SK_CUSTOM_ARB;
					}
				}
				if ( prog == 0 && vk ) {
					// transpiler unavailable (no shaderc) or the compile failed —
					// fall back to the verified builtin if one exists for this pair.
					const char *builtin = IR_VkBuiltinForArb( vpFile, fpFile );
					if ( builtin ) {
						prog = GetRHI()->LoadShader( builtin );
						if ( prog ) {
							s.kind = SK_BUILTIN_ARB;
						}
					}
				}
				if ( prog ) {
					s.program = prog;
					for ( int img = 0; img < ns->numFragmentProgramImages; img++ ) {
						if ( ns->fragmentProgramImages[img] == globalImages->currentRenderImage ) {
							s.needsCurrentRender = true;	// Chunk F: RC_COPY_RENDER
						}
					}
				} else if ( vk ) {
					// a newStage has no stage image (its textures live in
					// fragmentProgramImages), so the generic fallback comes out
					// solid white — skip the stage entirely. Reached only when
					// the runtime compiler is unavailable (built without
					// DUDE_HAVE_SHADERC) or a shaderc compile failed; invisible
					// beats a white square.
					s.kind = SK_SKIP;
					common->Printf( "VK IR: %s: stage %d custom ARB skipped (no builtin, runtime compile unavailable/failed)\n", material->GetName(), i );
				} else {
					// degrade, don't crash: draw as a plain generic stage
					common->Printf( "GL3 IR: %s: stage %d custom ARB degraded to generic\n", material->GetName(), i );
				}
			}
		} else if ( IR_ScreenMapStage( stage ) ) {
			// DUDE (docs/prey-port.md 3.8 step 6): a "texgen screen" stage drawing its own image - Prey's spirit
			// glow on the liquid Jen and grandfather, the shuttle cockpit's growth, the bow vision (Doom 3, RoE and
			// Quake 4 ship none). Doom 3's fixed-function texgen projected that image from clip space through the
			// stage texture matrix; generic_screen does the same inside the generic stage path, so the stage keeps
			// its colour, blend, alpha test, depth and the body's tessellation. The portal-sky program below
			// samples _currentRender at the far plane instead: right only for _currentRender.
			s.program = GetRHI()->LoadShader( "generic_screen" );
			s.texgen = TG_SCREEN;
			if ( !s.program ) {
				s.kind = SK_SKIP;
				common->Printf( "GL3 IR: %s: stage %d skipped (screen texgen, no generic_screen program)\n", material->GetName(), i );
			}
		} else if ( stage->texture.texgen != TG_EXPLICIT ) {
			// fixed-function texgens: each maps to a dedicated program the
			// backend drives (RB_RHI_RenderTexgenStage). The texcoord math the
			// old path baked (screen projection, cube directions, sky/wobble
			// vectors) is done in those shaders / the backend uniforms.
			s.texgen = stage->texture.texgen;
			const char *prog = NULL;
			switch ( stage->texture.texgen ) {
			case TG_SCREEN:
			case TG_SCREEN2:
				if ( stage->texture.dynamic == DI_MIRROR_RENDER || stage->texture.dynamic == DI_XRAY_RENDER
				     || stage->texture.image == globalImages->scratchImage2 ) {
					// mirrorRenderMap / xrayRenderMap, or a "screen" stage mapping _scratch2 (the xray
					// capture: RoE's x-ray screen, #45): project the stage's own subview capture
					// through the stage texture matrix, blended at the surface's depth (#34)
					prog = "mirrorrender";
					break;
				}
				// portal sky: blit the pre-rendered sky from _currentRender
				prog = "portalsky";
				s.needsCurrentRender = true;
				break;
			case TG_REFLECT_CUBE:
				// per-pixel cube reflection, bumped if the material has a bump stage
				prog = material->GetBumpStage() ? "bumpyenvironment" : "environment";
				break;
			case TG_SKYBOX_CUBE:
			case TG_WOBBLESKY_CUBE:
				prog = "skybox";
				break;
			case TG_DIFFUSE_CUBE:
				prog = "diffusecube";
				break;
			default:
				break;	// TG_GLASSWARP: needs scratch-image plumbing, degrade below
			}
			ShaderHandle prg = prog ? GetRHI()->LoadShader( prog ) : 0;
			if ( prg ) {
				s.kind = SK_TEXGEN;
				s.program = prg;
			} else {
				s.kind = SK_SKIP;
				common->Printf( "GL3 IR: %s: stage %d skipped (texgen %d, no program)\n", material->GetName(), i, stage->texture.texgen );
			}
		}

		ir->surfaceStages.Append( s );
	}

	return ir;
}

/*
=============
IR_Get
=============
*/
const MaterialIR *IR_Get( const idMaterial *material ) {
	int key = (int)( ( (uintptr_t)material >> 4 ) & 0x7fffffff );
	for ( int i = irHash.First( key ); i != -1; i = irHash.Next( i ) ) {
		if ( irList[i]->material == material ) {
			return irList[i];
		}
	}
	MaterialIR *ir = IR_Build( material );
	int index = irList.Append( ir );
	irHash.Add( key, index );
	return ir;
}

/*
=============
IR_Purge
=============
*/
void IR_Purge() {
	for ( int i = 0; i < irList.Num(); i++ ) {
		delete irList[i];
	}
	irList.Clear();
	irHash.Free();
}

} // namespace rhi
