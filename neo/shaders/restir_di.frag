// DUDE ReSTIR DI gather — fresh 1-spp (RTGI architecture, docs/rtx-restir-di.md). Per pixel: importance-sample
// ONE light from the in-range set by weighted reservoir sampling - over EVERY light in the buffer by default
// (exhaustive RIS: the pick's only randomness is the choice among the lights that really reach the pixel) or
// over M random candidates (r_rtReStirDICandidates > 0) - trace ONE visibility ray, and shade the unbiased
// direct irradiance rad(y)·W·vis. NO history,
// NO persistent reservoir, NO reprojection - like rtgi_ray.frag this traces fresh every frame and hands ALL
// temporal accumulation to NRD (+ the DI confidence pass for moving-light antilag). That is what kills the
// moving-object trails a hand-rolled reproject leaves.
//
// The weapon is NOT masked out here (unlike RTGI / RTAO / SSR): a moving hole in NRD's input left the world its
// silhouette uncovers each frame without history (a fried halo). Its pixels are shaded like any other and the
// apply / debug overlay mask them at display, so it never receives world DI on screen and never ghosts.
//
// Output is the 3-attachment NRD guide MRT (CreateRenderTargetRtgiMrt), exactly like rtgi_ray.frag so the
// shared REBLUR_DIFFUSE denoise (RtaoDenoise giMode) drops in unchanged:
//   loc 0 = NRD-YCoCg direct irradiance (rgb) + normalized hit distance (a)   [IN_DIFF_RADIANCE_HITDIST]
//   loc 1 = signed linear view z (negative) (.x), RG32F                       [IN_VIEWZ]   + R1: .y = gradient luminance
//           (full float: the gradient rebuilds last frame's sample point from it and must land on the shaded point exactly)
//   loc 2 = world normal, NRD encoding 2 (signed octahedron)                  [IN_NORMAL_ROUGHNESS]
//   loc 3 = SH mode: SH1 = direction * luminance (.xyz)                       [IN_DIFF_SH1] + R1: .w = chosen light ROW + 1
// R1 (Plan R1, restir_di_gradient.frag): the side data in loc 1.y / loc 3.w is what NEXT frame's gradient pass
// re-shades - the chosen light's row in THIS frame's light buffer (the ring keeps it alive a frame) and the fp16
// luminance of its shaded visible contribution (diGradientLuminance). The gradient pass runs BEFORE the gather
// overwrites this MRT, so no ping-pong is needed. 0 = no light chosen.
// The guides are written for EVERY pixel (incl. sky / weapon), the radiance is zeroed there - mirroring
// rtgi_ray.frag so NRD sees a valid guide field everywhere.
//
// Uniform packing (RB_RHI_ReStirDIPass):
//   u_modelViewMatrix     = inverse view (view -> world)
//   u_color.xy            = scene-light buffer device address (bit-cast lo/hi)
//   u_color.z             = light count
//   u_rtParms.xy          = scene TLAS device address (bit-cast lo/hi; 0 = no RT scene -> unshadowed)
//   u_rtParms.z           = shadow-ray origin offset along the surface normal (world units; + 5e-4 * view distance)
//   u_rtParms.w           = max shadow-ray length
//   u_contactParms2.xy    = the projection's shear terms (proj[8], proj[9]) = this frame's FSR2 jitter, for the
//                           jitter-exact unprojection of the ray origin (diSurfacePw)
//   u_localParam0         = ( 1/proj00, 1/proj11, candidate count M (0 = EVERY light: exhaustive RIS), hit-distance scale (NRD A = 0.5*this) )
//   u_localParam1.x       = frame index (RNG decorrelation)
//   u_localParam1.y       = r_pbr (apply mode: 1 = GGX metalness workflow as interaction.frag, 0 = Lambert only)
//   u_localParam1.z       = checkerboard parity (0 = off, 1 = even frame, 2 = odd; packs half the pixels left)
//   u_localParam1.w       = APPLY MODE (Stage D, r_rtReStirDIApply): shade with the G-buffer material (units 2/3)
//                           and write the DEMODULATED radiance (restir_di_common.glsl); 0 = irradiance, albedo 1
//   u_diffuseModifier     = apply mode: ( kd = 1 - r_pbrMetalDiffuse, r_pbrSpecScale, r_pbrFireflyClamp, r_pbrEnvScale )
//   u_screenCorrection.xy = 1 / viewSize        (gl_FragCoord -> [0,1] uv; normal buffer)
//   u_depthTexRecip.xy    = gl_FragCoord -> _currentDepth tc
//   u_windowCoord.x       = perforated casters: 1 = every visibility ray takes the grate-aware 0xFF walk (restir_di_shade.glsl), 0 = off
//   u_windowCoord.y       = perforated casters: their shadow strength (r_shadowMapPerforatedStrength)
//   u_windowCoord.z       = view-Y sign (-1 Vulkan top-down)
//   u_windowCoord.w       = r_rtLightTextures: 1 = attenuate with each light's real cookie + falloff textures
//   u_particleRadius.xy   = geometry-table device address (bit-cast; grate candidates -> coverage texture)
//   u_specularModifier.xy = soft grate shadows (r_rtShadowBlur parity, restir_di_shade.glsl traceVisibility): x = on, y =
//                           r_rtShadowBlurCurve; the per-light blur scale rides the light buffer (flags bits 16-31)
//   u_shadowFalloffS.x    = forward light scale (backEnd.lightScale): the DI term is scaled here, not at the apply
//   u_shadowFalloffS.y    = world size of one FULL-RES screen pixel per unit view depth (2/(proj00*viewW)): cookie LOD
//   u_shadowFalloffS.w    = R2 ReLAX MODE (DI is ReLAX-only since R6): loc 0 = LINEAR radiance + RAW hit distance (world units,
//                           RELAX_FrontEnd_PackRadianceAndHitDist) instead of YCoCg + normalized; SH1 is the same direction * luminance
//   u_shadowFalloffS.z    = SH MODE (r_rtReStirDISH): the per-light cosine N.L is NOT applied here; loc 3 carries SH1 =
//                           direction * luminance (NRD REBLUR_FrontEnd_PackSh) and the apply re-resolves the cosine
//                           against the FULL-res bump normal - the shading detail survives the denoise + reduced res
//   --- combined GI (r_rtgi on: the RTGI bounce folded into THIS buffer, one NRD denoise; rtgi_bounce.glsl) ---
//   u_specularParms       = ( combine: 0 off / 1 on / 2 on + SEPARATE, fog strength, fog coef (exp), skip fast lights in the bounce )
//                           [fog: rtgi_apply's r_rtgiFogAttenuate]. 2 = r_rtReStirDIGiSeparate: the bounce is NOT added to this
//                           buffer but stored in the side record ( [0..5] + its hit distance [10] ) for EVERY texel, which
//                           restir_di_gicopy.frag turns into the bounce's own NRD input (its own, longer history)
//   u_pbrParms            = ( gather radius, r_rtgiEmissive, r_rtgiEmissiveClamp, r_rtgiLightScale )
//   u_pbrParms2           = ( ambient floor, shadow-ray gate, eye pullback per unit depth, r_rtgiIntensity )
//   u_occlusionParms      = ( unused - was the IGN rotation, replaced by the per-fragment R2 sequence; the frame index for it rides u_localParam1.x )
//   --- EMISSIVE MODE (r_rtEmissiveLighting, docs/rtx-experimental-lighting.md E2 v3) ---
//   nothing extra: the emitters are DUDE_LIGHT_EMISSIVE rows of the light buffer (u_color.z counts EVERY row: placed
//   lights, fog rows - skipped by flag - and emitter rows), shaded by diShadeLight like any light (rtEmissiveShadeRow)
//   --- r_rtgiCache (the RT irradiance cache, docs/rtx-irradiance-cache.md; rtgi_cache.glsl's shared packing) ---
//   u_particleRadius.zw   = cache SLOT buffer device address (bit-cast; 0 = no cache)
//   u_channelMask         = ( accumulation buffer address lo, hi, slot mask, tan( cell angle / 2 ) )
//   u_skinParms           = ( cached-term scale, frame stamp, flags [1 update, 2 lookup, 4 gradient reset, 8 mover test, 16 TAIL], reset threshold )
//   u_contactParms        = ( evict age, per-sample clamp, albedo clamp, - )
//   --- R3a disocclusion boost (r_rtReStirDIBoost, docs/rtx-restir-di.md Plan R3) ---
//   u_tessParms           = ( K picks (0 = off), boost-ON NRD history (<= 0: trigger off), HOLD frames,
//                             LAST frame's checkerboard parity: 0 = off, 1 / 2 = parity, -1 = NO side data this frame )
//   u_prevMvpMatrix       = LAST frame's world -> view (the expected previous view z of this surface point)
//   u_texGen0T            = the boost's side record buffer ( address lo, hi, row stride, cells ), 0 = no boost (DI_BOOST_SIDE_FLOATS)
//   unit 10 = velocity at the gather res (currUV - prevUV, +Y-up)
//   unit 11 = THIS frame's young verdict ( reason / 4, age / 64 ), the gather's layout (restir_di_young.frag, which runs
//             BEFORE the gather and reads last frame's denoised DI / side copies on units 4 / 5 / 6 / 9 - restir_di_boost.glsl)
//   A YOUNG pixel - just revealed (a mover's wake, a screen edge while turning, a cut) or one whose history NRD still
//   counts short - gets K independent reservoir picks from the same candidate weights (the plain gather's one light loop) and K visibility
//   rays, averaged: 1/K the variance exactly where the denoiser would otherwise widen its filter and smear the adjacent
//   shadow across the wake for the whole refill. Hysteresis (the stored bit): once boosted, a pixel stays boosted until
//   its history reaches the OFF threshold, so the ray count never flips while the history hovers around the ON one
//   (the confidence clamp makes it hover). RTXDI / Remix: numDisocclusionBoostSamples, without neighbour reservoirs.
// DI_BOOST: the R3a disocclusion boost is a COMPILED VARIANT (restir_di_boost.frag = this file with DI_BOOST 1) and its own
// pass after the plain gather: the K picks' shading and rays compiled into the one gather cost ~2.5 ms on every pixel, boosted
// or not (2026-10-12). Since 2026-11-03 the PLAIN gather draws all K picks in its candidate loop (the young pass now runs
// before it) and records them in the side record (DI_BOOST_SIDE_FLOATS); the boost shades them without a candidate loop
// and without a bounce of its own.
#ifndef DI_BOOST
#define DI_BOOST 0
#endif
// DI_FULL_TARGET (restir_di_full.frag / restir_di_boost_full.frag): a cheap RIS target is OFF (r_rtReStirDICheapTarget 0 or
// r_rtEmissiveCheapTarget 0, the debug A/Bs) - the candidate loop shades with the material / the emitters' area samples. The
// default program (DI_FULL_TARGET 0) carries neither path: compiled into the one program the loop's emitter area shade set its
// register count for everybody (2026-11-03, ACO 144 -> 128 VGPRs without it), and its loop reads no material at all, so the
// material is read after the loop (diSurfaceMaterial) instead of staying live through it. The CPU picks the program.
#ifndef DI_FULL_TARGET
#define DI_FULL_TARGET 0
#endif
// DI_PROFILE (restir_di_prof.frag, DIAG r_rtDiGatherProfile): the default gather with pieces REMOVABLE by bits of
// u_texGen0S.z, to time each piece by what the gather costs without it (docs/benchmark.md "Frame trace"). A compiled
// variant the CPU loads only while the cvar is non-zero: the default program carries none of it (the DI_PROF_* macros
// below are empty there). Bits: 1 the whole GI block (bounce + cache update), 2 emitter rows at the bounce hit, 4 the
// tail serve (the hit never reads the cache), 8 the DI shadow ray, 16 every DI candidate but the first, 32 the cache
// update, 64 the placed lights at the bounce hit, 128 the bounce's dominant shadow ray; 256 removes nothing (the
// variant's own baseline, so an A/B compares like with like).
#ifndef DI_PROFILE
#define DI_PROFILE 0
#endif
#if DI_PROFILE
#define DI_PROF_KEEP( bit )	&& ( diProf & ( bit ) ) == 0u
#define DI_PROF_DROP( bit )	|| ( diProf & ( bit ) ) != 0u
#else
#define DI_PROF_KEEP( bit )
#define DI_PROF_DROP( bit )
#endif
#if !DI_FULL_TARGET
#define DI_CHEAP_TARGETS	// restir_di_shade.glsl diTargetLight: emitters always analytic, placed lights by diShadePlaced
#endif
#extension GL_EXT_buffer_reference_uvec2 : require	// build the light-buffer pointer from u_color.xy (uvec2)
#extension GL_EXT_ray_query : require				// one visibility ray for the chosen light
#extension GL_EXT_nonuniform_qualifier : require		// bindless light textures (rt_light_tex.glsl)
#if DI_BOOST
#extension GL_EXT_terminate_invocation : require		// terminateInvocation: a plain discard compiled to a DEMOTE here, and a demoted
														// invocation keeps running the light loop + rays as a helper (3.5 ms of nothing)
#endif

#include "renderparms.glsl"
#include "rt_light_eval.glsl"
#include "rt_light_tex.glsl"
// grates / fences as shadow casters (same recipe as interaction.frag's inline ray)
#include "rt_perforated.glsl"
#include "restir_di_common.glsl"
// EMISSIVE MODE (E2 v3): the emitter rows' shade (rt_emissive.glsl rtEmissiveShadeRow)
#include "rt_emissive.glsl"
// the surface reconstruction, per-light shade and visibility ray, shared with restir_di_gradient.frag (R1)
#include "restir_di_shade.glsl"
// rtgi_light_grid.glsl: L2 per-cell candidate list (docs/rtx-light-grid.md)
#include "rtgi_light_grid.glsl"
// the RT irradiance cache the bounce hit reads and the primary point feeds (docs/rtx-irradiance-cache.md)
#include "rt_hash_grid.glsl"
#include "rtgi_cache.glsl"
// the RTGI bounce (trace + hit shading), shared with rtgi_ray.frag, for the combined DI+GI buffer
#include "rtgi_bounce.glsl"

// RT irradiance cache mover test (rtgi_cache.glsl rtgiCacheIsMover): the velocity at the gather res, bound whenever the
// view has one; sampled only with cache flag 8
SAMPLER_BINDING(10) uniform sampler2D u_velocity;
// R3a: THIS frame's young pass output ( reason / 4, age / 64 ), laid out exactly like this MRT (restir_di_young.frag runs
// before the gather); black = nothing young. Read by both variants through diBoostCluster.
SAMPLER_BINDING(11) uniform sampler2D u_youngIn;

VARY(0) in vec2 var_TexCoord;

layout(location = 0) out vec4 fragColor;	// IN_DIFF_RADIANCE_HITDIST: NRD-YCoCg direct irradiance (rgb) + normHitDist (a)
layout(location = 1) out vec4 outViewZ;		// IN_VIEWZ: signed linear view z (negative) in .x; R1: .y = gradient luminance (RG32F)
layout(location = 2) out vec4 outNormal;	// IN_NORMAL_ROUGHNESS: world normal, NRD encoding 2 (signed octahedron), RGBA16F
layout(location = 3) out vec4 outSh1;		// SH mode: IN_DIFF_SH1 = incoming direction * luminance (.xyz); R1: .w = chosen light row + 1

// PCG hash; seed the stream, then draw successive [0,1) uniforms (advance-then-output).
float rnd( inout uint rng ) {
	rng = rng * 747796405u + 2891336453u;
	uint w = ( ( rng >> ( ( rng >> 28u ) + 4u ) ) ^ rng ) * 277803737u;
	w = ( w >> 22u ) ^ w;
	return float( w ) * ( 1.0 / 4294967296.0 );
}

// NRD REBLUR radiance encoding (REBLUR_FrontEnd_PackRadianceAndNormHitDist -> _NRD_LinearToYCoCg): the
// REBLUR_DIFFUSE filter works and OUTPUTS in YCoCg, so IN_DIFF_RADIANCE_HITDIST must be YCoCg too. The
// debug/apply decodes with the exact inverse (restir_di_debug.frag). Same as rtgi_ray.frag.
vec3 nrdLinearToYCoCg( vec3 c ) {
	return vec3( dot( c, vec3( 0.25, 0.5, 0.25 ) ), dot( c, vec3( 0.5, 0.0, -0.5 ) ), dot( c, vec3( -0.25, 0.5, -0.25 ) ) );
}

// world normal -> NRD normal/roughness encoding 2 (signed octahedron, z sign in roughness). Same as rtgi_ray.frag.
vec4 packNrdNormal( vec3 Nraw ) {
	float nl2 = dot( Nraw, Nraw );
	vec3  n;
	if ( !( nl2 > 1e-4 ) ) {
		n = vec3( 0.0, 0.0, 1.0 );
	} else {
		n = mat3( u_modelViewMatrix ) * ( Nraw * inversesqrt( nl2 ) );	// world-space (a rotation of a unit vector: no second normalize)
	}
	n /= abs( n.x ) + abs( n.y ) + abs( n.z );
	vec3 r;
	r.y = n.y * 0.5 + 0.5;
	r.x = n.x * 0.5 + r.y;
	r.y -= n.x * 0.5;
	float roughness = 1.0;										// can't be 0: z carries n.z's sign
	float s = n.z < 0.0 ? -roughness : roughness;
	r.z = s * 0.5 + 0.5;
	return vec4( r, 0.0 );										// w = materialID/3 = 0
}

// The R3a boost's SIDE RECORD per texel, written by the plain gather for CLUSTERED-YOUNG texels only and read back by the
// boost pass - and, with the bounce denoised SEPARATELY (u_specularParms.x 2, r_rtReStirDIGiSeparate), [0..5] + [10] for EVERY
// texel (zeroed on the early-outs), read by restir_di_gicopy.frag. u_texGen0T = ( address lo, hi, row stride, cells ), all 0 = no boost this frame; every index is checked
// against the cell count.
//   [0..5] the GI term the plain gather added (the demodulated radiance, its SH1 share): the boost adds the same numbers back,
//          bit-identical to re-tracing the bounce (which was 2.4 ms of a 3.8 ms boost in the demo1 timedemo, 2026-11-02);
//   [6]    the loop's RIS numerator wSum / (the candidate pdf normalisation): W = this / pHat for every pick;
//   [7]    its own pick (row + 1, 0 = none) - the boost re-targets it (deterministic: the value the loop weighed);
//   [8..9] the K - 1 EXTRA picks (rows + 1: two 16-bit halves, then one), drawn in the same loop from the same weights with
//          their own random numbers - independent picks, as the boost's own loop drew them. The boost no longer runs the
//          candidate loop, which was ~1.5 ms of its ~1.6 ms (demo1 timedemo, the 2026-11-02 profile).
//   [10]   separate bounce only: the bounce's RAW hit distance (world units; the gather radius on a miss) - ReLAX's IN_DIFF_SH0.w
layout(buffer_reference, std430, buffer_reference_align = 4) buffer DiBoostSide { float v[]; };
const uint DI_BOOST_SIDE_FLOATS = 11u;		// MUST match RB_RHI_ReStirDIBoostSide's allocation and restir_di_gicopy.frag
#define DI_BOOST_MAX 4

#if !DI_BOOST
// separate bounce (u_specularParms.x 2): an early-out leaves this texel's bounce record ZERO, not last frame's numbers - the copy
// pass reads every texel. The boost variant never writes it (the plain gather's record stands).
void diGiSepClear( vec2 frag ) {
	if ( u_specularParms.x < 1.5 ) { return; }
	const uvec4 bs   = floatBitsToUint( u_texGen0T );
	const uint  cell = uint( frag.y ) * bs.z + uint( frag.x );
	if ( ( bs.x | bs.y ) == 0u || bs.z == 0u || cell >= bs.w ) { return; }
	DiBoostSide bb = DiBoostSide( bs.xy );
	const uint  o  = cell * DI_BOOST_SIDE_FLOATS;
	for ( uint i = 0u; i < 6u; i++ ) { bb.v[ o + i ] = 0.0; }
	bb.v[ o + 10u ] = 0.0;
}
#else
#define diGiSepClear( f )
#endif

// An OPAQUE ZERO: u_texGen0S.w, always 0.0 (RB_RHI_ReStirDIPass) but unknown to the compiler. A value recomputed late through it
// (d + diOpaqueZero == d, sfrag + diOpaqueZero == sfrag, bit for bit) is not merged with the original by common-subexpression
// elimination, which would keep the original live in registers instead: how the gather re-derives its surface point and normal
// after the bounce rather than holding them through it (the register peak, 2026-11-03).
#define diOpaqueZero u_texGen0S.w

// R3a: the boost reason of a CLUSTERED young pixel - young AND at least 5 of its 3x3 neighbours young - else 0. Isolated
// specks (NRD's own edge resets, thin-geometry jitter) are never worth K rays, and - decisive for the cost - a warp with a
// single surviving lane still runs the rays for all 32 lanes' time, so scattered specks along every edge priced the pass at
// ~3 ms standing still (2026-10-12). Clusters (wakes, entry bands) keep whole warps alive together. The plain gather (it
// draws the extra picks) and the boost pass (it shades them) take this verdict from the same texels. The view weapon is
// never young (restir_di_young.frag): its DI is never displayed and its sway keeps its history short.
int diBoostCluster( vec2 frag ) {
	ivec2 ysz = textureSize( u_youngIn, 0 );
	ivec2 yp  = clamp( ivec2( floor( frag ) ), ivec2( 0 ), ysz - 1 );
	int   why = int( floor( texelFetch( u_youngIn, yp, 0 ).x * 4.0 + 0.5 ) );
	if ( why != 0 ) {
		int n = 0;
		for ( int dy = -1; dy <= 1; dy++ ) {
			for ( int dx = -1; dx <= 1; dx++ ) {
				ivec2 q = clamp( yp + ivec2( dx, dy ), ivec2( 0 ), ysz - 1 );
				if ( texelFetch( u_youngIn, q, 0 ).x > 0.125 ) { n++; }
			}
		}
		if ( n < 5 ) { why = 0; }
	}
	return why;
}

// R3a: is this pixel YOUNG - does it get the boosted picks this frame? (header: u_tessParms, u_prevMvpMatrix, units 4/5/6/9/10)
void main() {
#if DI_PROFILE
	const uint diProf = uint( u_texGen0S.z + 0.5 );		// DIAG r_rtDiGatherProfile bits (see DI_PROFILE above)
#endif
	vec2  frag = gl_FragCoord.xy;
	outSh1 = vec4( 0.0 );							// SH mode: no light -> no direction (every early-out below leaves this)

	// Checkerboard (r_rtReStirDICheckerboard, u_localParam1.z): trace only HALF the pixels at FULL res, packed
	// into the LEFT half of the buffer; NRD reconstructs the rest from the full-res guide pass + IN_MV. sfrag is
	// the SCREEN pixel this buffer cell stands for: 0 = off (sfrag == frag), 1 = even frame, 2 = odd (the traced
	// parity alternates each frame so every pixel refreshes every other frame). Mirrors rtgi_ray.frag.
	vec2  sfrag  = frag;
	int   cbMode = int( u_localParam1.z + 0.5 );
	if ( cbMode > 0 ) {
		float gx = floor( frag.x ), gy = floor( frag.y );
		float parity = mod( gy + float( cbMode - 1 ), 2.0 );
		sfrag = vec2( gx * 2.0 + parity + 0.5, gy + 0.5 );
	}
	// Surface reconstruction + (apply mode) material, shared with the gradient pass (restir_di_shade.glsl). The NRD
	// guides are written first, for EVERY pixel (mirrors rtgi_ray.frag) so the shared REBLUR_DIFFUSE denoise sees a
	// valid guide field even on sky / weapon / degenerate pixels (the radiance is zeroed there below). In
	// checkerboard mode these gather-written guides are ignored (NRD reads the full-res guide pass instead).
	const bool applyMode = u_localParam1.w > 0.5;
	const bool pbr       = u_localParam1.y > 0.5;
	// cheap RIS target (r_rtReStirDICheapTarget): weigh the ~38 candidates with the unshadowed irradiance (no GGX) and
	// full-shade only the winner. u_localParam1.w encodes it: 0 = debug/no-apply, 1 = apply + cheap target, 2 = apply + full.
#if DI_FULL_TARGET
	const bool cheapTarget = u_localParam1.w > 0.5 && u_localParam1.w < 1.5;
#else
	const bool cheapTarget = applyMode;			// the CPU loads this program only with the cheap targets on
#endif
	DiSurface S;
	float raw;
	vec4  nt;
	// the default program reads the material after the candidate loop (diSurfaceMaterial below): its loop weighs without it
	const bool surfaceOk = diSurfaceAt( sfrag, DI_FULL_TARGET != 0 && applyMode, pbr, S, raw, nt );
	outViewZ  = vec4( S.vz, 0.0, 0.0, 1.0 );						// .y (gradient luminance) filled at the end
	outNormal = packNrdNormal( nt.xyz * 2.0 - 1.0 );

	// checkerboard packs traced samples into the LEFT HALF; the right half traces nothing (NRD reconstructs it)
	if ( cbMode > 0 && frag.x * u_screenCorrection.x >= 0.5 ) { fragColor = vec4( 0.0, 0.0, 0.0, 1.0 ); return; }	// (the copy pass blacks this half itself)
	if ( !surfaceOk ) { diGiSepClear( frag ); fragColor = vec4( 0.0, 0.0, 0.0, 1.0 ); return; }	// sky / no geometry / degenerate normal
	// The view weapon (nt.a < 0.5) is NOT masked here: a moving hole in the denoiser's input leaves the world its
	// silhouette uncovers each frame with no history (fried halo). Its pixels get a DI of their own (depth-hacked,
	// never displayed) so NRD sees a continuous field; the apply and the debug overlay mask it at DISPLAY.
	vec3  Pw = S.Pw;
	vec3  Nw = S.Nw;
	float d  = S.d;

	RtLights lights = RtLights( uvec2( floatBitsToUint( u_color.x ), floatBitsToUint( u_color.y ) ) );
	uint nLights = uint( u_color.z );
	if ( nLights == 0u ) { diGiSepClear( frag ); fragColor = vec4( 0.0, 0.0, 0.0, 1.0 ); return; }

	// Candidate set (u_localParam0.z = r_rtReStirDICandidates): 0 (default) = EXHAUSTIVE - enumerate every light in
	// the buffer once (candidate pdf 1, RIS weight = pHat); M > 0 = draw M candidates uniformly WITH replacement
	// (pdf 1/nLights, weight pHat*nLights), the textbook RTXDI recipe for thousands of lights. With <= 256 lights,
	// the 16 B sphere cull and the exact box pre-reject in dudeLightAttenTex, enumeration costs about what the
	// bounce's light loop costs (rtgi_bounce.glsl) and removes the candidate variance entirely: 32 uniform draws
	// from a ~200-light buffer (a lit corridor) reached the dominant light at only ~15% of the pixels, as a ~6x
	// spike that NRD's anti-firefly then clipped - the skyway "sun" through the windows read noticeably dimmer
	// than forward (user, 2026-10-09). M >= nLights enumerates too (a draw with replacement never beats it).
	uint M = uint( max( u_localParam0.z, 0.0 ) + 0.5 );
	bool exhaustive = ( M == 0u ) || ( M >= nLights );
	uint draws = exhaustive ? nLights : M;

	// RNG seed: SCREEN pixel (sfrag, so a checkerboard cell is seeded by the pixel it represents) + frame,
	// forced odd so the first advance never degenerates
	uint rng = ( ( uint( sfrag.x ) * 1973u + uint( sfrag.y ) * 9277u )
	             ^ ( uint( u_localParam1.x ) * 26699u ) ) | 1u;

	// weighted reservoir sampling over the candidates: every light once (exhaustive, pdf 1 -> RIS weight pHat)
	// or M uniform draws (pdf 1/nLights -> weight pHat*nLights). pHat = luminance of the unshadowed contribution.
	// A cheap bounding-sphere cull skips lights that cannot reach the point. The reservoir is TRANSIENT
	// (this frame only) - NRD does the temporal accumulation downstream.
	const bool shMode = u_shadowFalloffS.z > 0.5;
	// R3a: how many independent picks (and visibility rays) this pixel gets - K where it is CLUSTERED young, else 1. The plain
	// gather draws them all and records them (DI_BOOST_SIDE_FLOATS); this program's DI_BOOST variant, a second pass over the
	// gather's targets (restir.di.boost), keeps only those pixels and shades the K picks - everyone else keeps the plain
	// gather's output.
	const uvec4 bSide   = floatBitsToUint( u_texGen0T );
	const uint  bCell   = uint( frag.y ) * bSide.z + uint( frag.x );
	const bool  bSideOn = ( bSide.x | bSide.y ) != 0u && bSide.z != 0u && bCell < bSide.w;
	const uint  bOfs    = bCell * DI_BOOST_SIDE_FLOATS;
	DiBoostSide bBuf    = DiBoostSide( bSide.xy );
	const int   boostWhy = ( bSideOn && u_tessParms.x > 1.5 ) ? diBoostCluster( frag ) : 0;
	const int   K        = ( boostWhy != 0 ) ? clamp( int( u_tessParms.x + 0.5 ), 2, DI_BOOST_MAX ) : 1;
#if DI_BOOST
	if ( boostWhy == 0 ) { terminateInvocation; }								// not (clustered) young: the plain gather's result stands
#endif
	uint  pick1 = 0u, pick2 = 0u, pick3 = 0u;	// the extra picks (rows + 1, 0 = none): named registers, an indexed array is local memory

	float wNum        = 0.0;					// the RIS weight's numerator: wSum / the candidate pdf normalisation (W = wNum / pHat)
	float pHatChosen  = 0.0;					// the TARGET (cheap irradiance or full shade) of the chosen, for the RIS weight W
	uint  rowChosen   = 0u;						// R1: chosen light's row + 1 (0 = none)
	// DUDE (2026-10-27): the chosen candidate's loop shade, kept so it is never shaded again. diShadeLight is
	// deterministic (an emitter's area samples are seeded by row, point and frame), so re-running it for the winner -
	// after the loop, and once more for the tail cache's E_dir - repeated the same work: for an emitter all
	// r_rtEmissiveSamples area samples, twice or three times per pixel.
	vec3  tgtChosen   = vec3( 0.0 );			// the loop's contrib: the TARGET when cheapTarget, else the full shade
	vec3  ldirLoop    = vec3( 0.0, 0.0, 1.0 );
	float dlLoop      = 0.0;
	float ndlLoop     = 0.0;
	vec3  visDirLoop  = vec3( 0.0, 0.0, 1.0 );	// an EMITTER winner's shadow-ray target: one of its area samples (rt_emissive.glsl g_rtEmVis*)
	float visDistLoop = 0.0;
	// RT light grid (docs/rtx-light-grid.md L2): when the grid is live and this point's cell holds candidates, enumerate
	// the cell's short list (its top-N lights by importance) instead of EVERY scene light - the gather's biggest cost.
	// Each stored light is a candidate with pdf 1, weight pHat: the exact exhaustive RIS, just a far shorter candidate set
	// (a cell holding all its in-range lights, <= slots, is exhaustive-equivalent). An empty cell or a point beyond the
	// grid leaves useGrid false and the exhaustive / uniform path runs unchanged (never wrong, only maybe slower).
	LgParms lgp    = lgParmsFromVec4( u_occlusionParms, u_modelViewMatrix[3].xyz );
#if !DI_BOOST
	float   wSum   = 0.0;
	LgGrid  lgGrid = LgGrid( lgp.gridAddr );
	int  lgBase = -1;
	uint lgN    = 0u;
	if ( lgPresent( lgp ) ) {
		lgBase = lgCellBaseJittered( lgp, S.Pw, rng );		// r_rtLightGridJitter: half-cell per-pixel jitter (cell steps -> noise)
		if ( lgBase >= 0 ) { lgN = lgCount( lgGrid, lgBase ); }
	}
	bool useGrid = lgN > 0u;
	if ( useGrid ) { draws = lgN; }
#if DI_PROFILE
	if ( ( diProf & 16u ) != 0u ) { draws = min( draws, 1u ); }	// DIAG: one candidate only
#endif
	bool pdfOne = exhaustive || useGrid;		// candidate pdf 1 (enumeration) vs the uniform-M draw's 1/nLights
	// the NEXT stored candidate is read while this one is weighed (software pipelining): its light row's loads then issue at
	// once instead of waiting a memory round trip on the grid slot - the same candidates in the same order
	uint liNext = useGrid ? lgSlotLight( lgGrid, lgBase, 0u ) : 0u;
	for ( uint i = 0u; i < draws; i++ ) {
		uint li;
		if ( useGrid ) {
			li = liNext;										// the cell's i-th stored candidate
			if ( i + 1u < draws ) { liNext = lgSlotLight( lgGrid, lgBase, i + 1u ); }
			if ( li >= nLights ) { continue; }				// a stale slot never walks past the buffer
		} else {
			li = i;
			if ( !exhaustive ) {
				li = uint( rnd( rng ) * float( nLights ) );
				if ( li >= nLights ) { li = nLights - 1u; }	// guard the rare rnd()==1.0
			}
		}
		vec3  ldir, contrib;
		float dl, ndl;
		float pHat = 0.0;
		// RIS TARGET only: the cheap unshadowed irradiance (no GGX material) when cheapTarget, else the full shade. The
		// winner is re-shaded at full material once AFTER the loop, so a pixel pays ~38 cheap targets + 1 full GGX instead
		// of ~38 full GGX evals. false = cannot reach (culled / forward-path / N.L <= 0).
		if ( diTargetLight( lights, li, S, contrib, ldir, dl, ndl, cheapTarget ) ) {
			pHat = dot( contrib, vec3( 0.2126, 0.7152, 0.0722 ) );		// luminance of the target
		}
		float w    = pdfOne ? pHat : pHat * float( nLights );	// pHat / candidate pdf (grid + exhaustive: pdf 1; uniform-M: 1/nLights)
		wSum += w;
		// keep it with probability w / wSum, decided as u * wSum < w: no division per candidate, and no draw at all for one
		// that cannot win (w = 0: culled, behind the surface, outside the light's box - often most of a cell's list)
		if ( w > 0.0 && rnd( rng ) * wSum < w ) {
			pHatChosen  = pHat;
			rowChosen   = li + 1u;
			tgtChosen   = contrib;
			ldirLoop    = ldir;
			dlLoop      = dl;
			ndlLoop     = ndl;
			visDirLoop  = g_rtEmVisDir;		// valid when this candidate's shade was an emitter's (the full-target loop)
			visDistLoop = g_rtEmVisDist;
		}
		// R3a: the boost's extra independent picks share the candidate weights (same wSum), each with its own random draws
		if ( K > 1 && w > 0.0 ) {
			if ( rnd( rng ) * wSum < w ) { pick1 = li + 1u; }
			if ( K > 2 && rnd( rng ) * wSum < w ) { pick2 = li + 1u; }
			if ( K > 3 && rnd( rng ) * wSum < w ) { pick3 = li + 1u; }
		}
	}
	wNum = wSum / ( pdfOne ? 1.0 : float( draws ) );
	if ( boostWhy != 0 ) {													// the boost pass's record (bSideOn: the verdict needed it)
		bBuf.v[ bOfs + 6u ] = wNum;
		bBuf.v[ bOfs + 7u ] = uintBitsToFloat( rowChosen );
		bBuf.v[ bOfs + 8u ] = uintBitsToFloat( pick1 | ( pick2 << 16u ) );
		bBuf.v[ bOfs + 9u ] = uintBitsToFloat( pick3 );
	}
#else
	// the plain gather's loop for this texel (its side record): the RIS numerator, its pick and the extra picks. Its pick is
	// re-targeted here exactly as the loop weighed it (deterministic: same surface, same row, same emitter seed); a row past
	// the buffer (never written as such) reads as no pick
	wNum      = bBuf.v[ bOfs + 6u ];
	rowChosen = floatBitsToUint( bBuf.v[ bOfs + 7u ] );
	{
		const uint p12 = floatBitsToUint( bBuf.v[ bOfs + 8u ] );
		pick1 = p12 & 0xFFFFu;	pick2 = p12 >> 16u;	pick3 = floatBitsToUint( bBuf.v[ bOfs + 9u ] );
		if ( pick1 > nLights ) { pick1 = 0u; }
		if ( pick2 > nLights ) { pick2 = 0u; }
		if ( pick3 > nLights ) { pick3 = 0u; }
	}
	if ( rowChosen > nLights ) { rowChosen = 0u; }
	if ( rowChosen != 0u ) {
		vec3  c, ld;
		float dl, ndl;
		if ( diTargetLight( lights, rowChosen - 1u, S, c, ld, dl, ndl, cheapTarget ) ) {
			pHatChosen  = dot( c, vec3( 0.2126, 0.7152, 0.0722 ) );
			tgtChosen   = c;
			ldirLoop    = ld;
			dlLoop      = dl;
			ndlLoop     = ndl;
			visDirLoop  = g_rtEmVisDir;		// valid when this shade was an emitter's (the full-target loop)
			visDistLoop = g_rtEmVisDist;
		}
		if ( !( pHatChosen > 0.0 ) ) { rowChosen = 0u;	pHatChosen = 0.0; }
	}
#endif

	if ( !( pHatChosen > 0.0 ) && u_specularParms.x < 0.5 ) {
		outSh1.w = 0.25 * float( boostWhy );											// view 7: an unlit young pixel still ran the loop
		fragColor = vec4( 0.0, 0.0, 0.0, 1.0 ); return;									// no reaching light (and no bounce to add)
	}

	// full-shade the WINNER once (targetOnly = false): its real GGX contribution drives the radiance + the gradient
	// luminance, and its ldir/dl the visibility ray. DUDE: from the loop's own shade - diShadeLight's full shade is its
	// target times diMaterialResponse in apply mode (cheapTarget implies apply mode), and the loop's shade itself when
	// the loop already shaded fully (full-target mode) or there is no material (not apply mode).
	vec3  radChosen     = vec3( 0.0 );
	vec3  contribChosen = vec3( 0.0 );			// R1: the chosen light's shaded contribution (with cosine), for the gradient luminance
	vec3  ldirChosen    = vec3( 0.0 );
	float dlChosen      = 0.0;
	uint  flagsChosen   = 0u;
	// an emitter weighed analytically (r_rtEmissiveCheapTarget) is area-sampled now, once: its shade in the loop's mode
	// (target-only when cheapTarget, else full) replaces the analytic value; pHatChosen stays the analytic target the RIS
	// weights used. ldir / dl / N.L are the same (toward the row's pos); a shade that draws no sample contributes 0.
	if ( pHatChosen > 0.0 && diTargetIsAnalytic( lights, rowChosen - 1u ) ) {
		vec3 ldS; float dlS, ndlS;
		if ( !diShadeLight( lights, rowChosen - 1u, S, tgtChosen, ldS, dlS, ndlS, cheapTarget ) ) { tgtChosen = vec3( 0.0 ); }
		visDirLoop  = g_rtEmVisDir;			// the winner's own area samples
		visDistLoop = g_rtEmVisDist;
	}
#if !DI_FULL_TARGET
	// the material from here on (the winner's response, the demodulation, the GI): read only now, after the loop AND after an
	// emitter winner's area shade above (target-only) - neither uses it, and held through them it set the register peak
	if ( applyMode ) { diSurfaceMaterial( sfrag, S ); }
#endif
	const vec3 albedo = S.albedo;
	const vec3 B      = S.B;
	if ( pHatChosen > 0.0 ) {
		ldirChosen    = ldirLoop;
		dlChosen      = dlLoop;
		contribChosen = cheapTarget ? tgtChosen * diMaterialResponse( S, ldirLoop, ndlLoop ) : tgtChosen;
		flagsChosen = lights.l[ rowChosen - 1u ].flags;
		radChosen   = contribChosen / B;	// IRRADIANCE (cosine IN), identical to the non-SH buffer; SH re-resolve is a bump RATIO in the apply, not a cosine removal (B = 1 outside apply mode)
	}

	// unbiased contribution weight W = (1/pHat(y))·(wSum/M): pHat is the TARGET (cheap or full), f(y) = the full shade
	// above, so rad(y)·W·vis stays unbiased. One visibility ray for the chosen light; NOSHADOWS lights skip it.
	float W   = ( pHatChosen > 0.0 ) ? wNum / pHatChosen : 0.0;
	float occDist = dlChosen;
	float vis = ( !( pHatChosen > 0.0 ) || ( flagsChosen & DUDE_LIGHT_NOSHADOWS ) != 0u DI_PROF_DROP( 8u ) )
		? 1.0 : ( ( flagsChosen & DUDE_LIGHT_EMISSIVE ) != 0u
			? ( ( visDistLoop > 0.0 ) ? traceVisibility( Pw, Nw, visDirLoop, visDistLoop, diLightBlurScale( flagsChosen ), occDist ) : 0.0 )	// an emitter: to its sampled point
			: traceVisibility( Pw, Nw, ldirChosen, dlChosen, diLightBlurScale( flagsChosen ), occDist ) );

	// the direct term, at the forward path's light scale (lightColor = lightScale * stage colour there)
	vec3 outRad = max( radChosen * ( W * vis * u_shadowFalloffS.x ), vec3( 0.0 ) );
	// R3a: average the extra picks' unbiased estimates with the first (each rad_k * W_k * vis_k is unbiased on its own);
	// shDirect = the averaged direct SH1 term (direction * luminance) the SH block below uses instead of the single pick's.
	// E2 v3: an EMITTER row's SH direction points at the emitter's CENTRE (the row's pos), not at the sampled point: the
	// sampled point differs per pixel, NRD aggregates those directions into a short vector and the apply's specular
	// re-shade reads a short vector as "no concentrated highlight" - the glossy floor went flat under the tiles
	// (user, 2026-10-20). The centre keeps the vector long and puts the highlight at the tile's mirror point. The shade
	// already returns that direction (rtEmissiveShadeRow aims at pos = the centroid).
	vec3 shDirect = ldirChosen * dot( outRad, vec3( 0.2126, 0.7152, 0.0722 ) );
#if DI_BOOST
	if ( K > 1 ) {
		vec3 sumRad = outRad;
		vec3 sumSh  = shDirect;
		for ( int k = 1; k < K; k++ ) {
			const uint pk = ( k == 1 ) ? pick1 : ( ( k == 2 ) ? pick2 : pick3 );
			if ( pk == 0u ) { continue; }
			uint lk = pk - 1u;
			vec3 c, ld; float dl, ndl;
			// the TARGET pHat (cheap or full, consistent with wSum) for Wk, then the full shade for the radiance
			if ( !diTargetLight( lights, lk, S, c, ld, dl, ndl, cheapTarget ) ) { continue; }
			// the main loop's target exactly (its wSum is shared): luminance with the cosine IN. DUDE (2026-10-27): this pick
			// still divided by N.L in SH mode - a leftover of the cosine-free SH target that 58aac0a4 removed everywhere else
			// ("direct + R3a boost + GI bounce") - so each extra pick's Wk came out N.L too small and boosted (young) pixels
			// read darker than the plain gather in SH mode, the default
			float pH = dot( c, vec3( 0.2126, 0.7152, 0.0722 ) );
			if ( !( pH > 0.0 ) ) { continue; }
			vec3  cF = c;	float ndlF = ndl;
			if ( cheapTarget || diTargetIsAnalytic( lights, lk ) ) {	// the full shade (an analytic emitter target is not one)
				vec3 ldF; float dlF;
				if ( !diShadeLight( lights, lk, S, cF, ldF, dlF, ndlF, false ) ) { cF = vec3( 0.0 ); }
			}
			vec3  rk = cF / B;	// irradiance (cosine in), as radChosen above
			float Wk = wNum / pH;
			float od;
			uint  flagsK = lights.l[ lk ].flags;
			const bool emK = ( flagsK & DUDE_LIGHT_EMISSIVE ) != 0u;		// an emitter: to the sampled point of its shade just above
			const vec3  vdK = emK ? g_rtEmVisDir : ld;
			const float vlK = emK ? g_rtEmVisDist : dl;
			float visK = ( ( flagsK & DUDE_LIGHT_NOSHADOWS ) != 0u ) ? 1.0 : ( ( vlK > 0.0 ) ? traceVisibility( Pw, Nw, vdK, vlK, diLightBlurScale( flagsK ), od ) : 0.0 );
			rk = max( rk * ( Wk * visK * u_shadowFalloffS.x ), vec3( 0.0 ) );
			sumRad += rk;
			sumSh  += ld * dot( rk, vec3( 0.2126, 0.7152, 0.0722 ) );
		}
		outRad   = sumRad / float( K );
		shDirect = sumSh / float( K );
	}
#endif
	float gradLum = 0.0;										// R1 (outViewZ.y, written at the end)
	// R1 side outputs for next frame's gradient pass: which light this pixel shaded (row + 1 in THIS frame's light
	// buffer) and how bright its visible contribution was (fp16, restir_di_shade.glsl). The RIS weight W is left out:
	// it multiplies both frames alike and cancels in the normalized gradient. R3a keeps its "boosted" bit in the row
	// id's fraction (+0.25 x reason; att3 is RGBA32F since E2 v3, so thousands of rows stay exact); readers floor it off.
	if ( pHatChosen > 0.0 ) {
		gradLum = diGradientLuminance( contribChosen, B, vis );
	}
	outSh1.w = float( rowChosen ) + 0.25 * float( boostWhy );			// fraction = the boost reason (0 = not boosted), row 0 = no light:
																		// recorded for UNLIT young pixels too (they ran the loop; view 7 must show them)
	vec3 shDir  = vec3( 0.0 );										// SH mode: accumulated direction * luminance

	// Combined GI (r_rtgi on): the ONE-bounce indirect term from the same pixel, folded into the same buffer so ONE
	// NRD denoise serves direct + indirect (the bounce's own pass stands down). Finished exactly as rtgi_apply.frag
	// would: albedo (the receiver's, 1 outside apply mode) * Li * r_rtgiIntensity, faded through the view's fog
	// (pow( exp( depth * coef ), strength )), then demodulated by the same B as the direct term so the apply's
	// remultiply is exact for both. Its own hit distance is NOT fed to NRD (the direct term's light distance
	// drives the blur radius for both - the shared-denoise compromise).
	if ( u_specularParms.x > 0.5 DI_PROF_KEEP( 1u ) ) {
		const bool giSep = u_specularParms.x > 1.5;					// r_rtReStirDIGiSeparate (SH mode only, RB_RHI_ReStirDIBounceParms)
		vec3 giRad = vec3( 0.0 );									// the bounce's demodulated contribution
		vec3 giSh  = vec3( 0.0 );									// its SH1 share (direction x luminance)
#if DI_BOOST
		// the plain gather's term for this texel (side record [0..5]): bit-identical to re-tracing the bounce, so this program
		// carries no bounce at all
		giRad = vec3( bBuf.v[ bOfs + 0u ], bBuf.v[ bOfs + 1u ], bBuf.v[ bOfs + 2u ] );
		giSh  = vec3( bBuf.v[ bOfs + 3u ], bBuf.v[ bOfs + 4u ], bBuf.v[ bOfs + 5u ] );
#else
		{
		RtgiBounceParms bp;
		bp.tlas           = uvec2( floatBitsToUint( u_rtParms.x ), floatBitsToUint( u_rtParms.y ) );
		bp.geoTable       = uvec2( floatBitsToUint( u_particleRadius.x ), floatBitsToUint( u_particleRadius.y ) );
		bp.lightAddr      = uvec2( floatBitsToUint( u_color.x ), floatBitsToUint( u_color.y ) );
		bp.nLights        = nLights;
		bp.realLights     = nLights > 0u;
		bp.gate           = true;
		bp.texturedLights = u_windowCoord.w > 0.5;
		bp.shadowRay      = u_pbrParms2.y > 0.5 DI_PROF_KEEP( 128u );
#if DI_PROFILE
		bp.profile        = diProf;
#endif
		bp.skipForwardLights = u_specularParms.w > 0.5;	// r_rtReStirDIDynamicForward: a fast light has NO bounce rather than a trailing one
		bp.radius         = u_pbrParms.x;
		bp.emissiveScale  = u_pbrParms.y;
		bp.emissiveClamp  = u_pbrParms.z;
		bp.lightScale     = u_pbrParms.w;
		bp.ambientRows    = floatBitsToUint( u_pbrParms2.x );	// r_rtgiAmbient fold: ( first row << 8 ) | count, 0 = none
		bp.eyePullback    = u_pbrParms2.z;
		bp.sampleFrame    = u_localParam1.x;				// frame index: advances the R2 bounce-direction sequence
		// the irradiance cache (r_rtgiCache): the hit reads its cell, this pixel then teaches its own cell what it saw
		bp.cache          = rtgiCacheParmsFromUniforms( uvec2( floatBitsToUint( u_particleRadius.z ), floatBitsToUint( u_particleRadius.w ) ) );
		const bool cacheOn = rtgiCachePresent( bp.cache );
		bp.cacheLookup    = cacheOn && bp.cache.lookup;
		bp.cacheTail      = cacheOn && bp.cache.tail;	// C6: the hit reads the stored L_out; the update below stores L_out at P
		bp.grid           = lgp;						// L3: the hit's light loop draws from its cell (lgp built above for the DI RIS)
		const vec3 eyeW   = u_modelViewMatrix[3].xyz;
		// formed BEFORE the bounce so their inputs (the winner's target, W, vis, the material) are dead across the ray and the
		// hit shading - the register peak sits in there (2026-11-03): the tail's direct term (the cache update below) and the
		// GI demodulation, the same expressions as before
		vec3 tailEdir = vec3( 0.0 );
		if ( pHatChosen > 0.0 ) {
			// the TARGET-only shade: the loop's own when it shaded target-only (cheapTarget) or there is no material (not apply
			// mode); only full-target apply mode still shades it here
			vec3 cTO = tgtChosen;
			if ( applyMode && !cheapTarget ) {
				vec3 ldTO; float dlTO, ndlTO;
				diShadeLight( lights, rowChosen - 1u, S, cTO, ldTO, dlTO, ndlTO, true );
			}
			tailEdir = cTO * ( W * vis * bp.lightScale );
		}
		// demodulated like the direct term: the apply multiplies by B (plain path) or by D = albedo * ( 1 - metal * kd )
		// (specReshade, B = 1), so albedo / D = 1 / ( 1 - metal * kd ) keeps rtgi_apply's albedo * gi without dividing by
		// a near-zero albedo (r_pbrMetalDiffuse >= 0 keeps 1 - metal * kd in [1 - kd, 1]; kd = 1 is clamped)
		const vec3 giDemod = ( u_shadowFalloffS.z > 1.5 ) ? vec3( 1.0 / max( 1.0 - S.metal * S.kd, 0.05 ) ) : albedo / B;
		// The bounce's LiCache (Li without the fast DIFORWARD lights) IS Li in this pass: bp.skipForwardLights = r_rtReStirDIDynamicForward,
		// and only that cvar flags rows DIFORWARD (RhiWorld.cpp diFast) - so they are skipped, or there are none. The gather reads
		// Li, and its direction is recomputed where the SH needs it (rtgiBounceDir): neither the cache copy nor the direction is
		// then held through the hit shading, where the program's register peak is (the emitter pick, 2026-11-03).
		vec3 Li; float thit; vec3 bounceDir; vec3 LiCache;
		const int hit = rtgiTraceBounce( bp, Pw, Nw, eyeW, d, sfrag, Li, thit, bounceDir, LiCache );
		// the surface point and normal again, for the cache update and the SH direction: re-derived through the opaque zero (the
		// same numbers) instead of held across the bounce, where the program's register peak is
		const vec3 PwH = diSurfacePw( sfrag, d + diOpaqueZero );
		const vec3 NwH = diSurfaceNw( diNormalTexel( sfrag + diOpaqueZero ) );
		// UPDATE at the primary point (docs/rtx-irradiance-cache.md): this pixel's bounce estimate joins P's cell; a miss
		// contributes 0 (open directions are part of the cell's cosine-lobe average); a hit on an unshadeable row (2: a
		// mover / prop without attributes) is UNKNOWN, not dark, and teaches nothing. (The boost variant carries no bounce
		// and teaches nothing: these pixels are taught here, once.) The view WEAPON (nt.a < 0.5: shaded
		// here only for the denoiser's continuity) and MOVERS (an NPC, a door, a platform: told from the camera's own
		// motion through the velocity) never teach - a moving mesh mints a thousand garbage world cells a frame.
		// A surface with NO diffuse stage (G-buffer albedo exactly black: a mirror, chrome, a visor) teaches nothing either:
		// its look is a subview / env stage, and the RT scene may not even hold it (the washroom mirror is noshadows, so
		// rays hit the wall behind it) - teaching its zero L_out darkened the wall's cells around it.
		const bool noDiffuseStage = all( equal( S.albedo, vec3( 0.0 ) ) );
		if ( cacheOn && bp.cache.update && hit != 2 && nt.a >= 0.5 && !noDiffuseStage DI_PROF_KEEP( 32u ) ) {
			bool mover = false;
			if ( bp.cache.moverTest ) {
				vec2 uvc = sfrag * u_screenCorrection.xy;
				vec2 vel = texture( u_velocity, uvc ).rg;
				vel.y = ( u_windowCoord.z < 0.0 ) ? -vel.y : vel.y;
				mover = rtgiCacheIsMover( uvc, vel, PwH, u_prevMvpMatrix, u_localParam0.xy, u_windowCoord.z, u_screenCorrection.xy );
			}
			if ( !mover ) {
				// indirect-only (C2): teach E_ind(P) = LiCache. TAIL (C6): teach the surface's OUTGOING radiance
				// L_out(P) = albedo(P) * ( E_dir(P) + E_ind(P) ), emissive EXCLUDED (a served hit re-adds the surface's own
				// emissive live). E_dir(P) = the chosen light's TARGET-ONLY irradiance (colour * atten * N.L, no albedo /
				// material) * W * vis at the BOUNCE's light scale - the convention of the hit shading the tail replaces, not
				// the DI forward scale - one extra shade of the winner, no ray; E_ind(P) = LiCache (the tail at H, served or
				// live). The recursion L_out = albedo (E_dir + mean L_out(H)) converges (albedo < 1; the per-sample clamp).
				vec3 teach;
				if ( bp.cache.tail ) {
					vec3 Eind = ( hit == 1 ) ? Li : vec3( 0.0 );					// LiCache == Li here (see the bounce call)
					teach = max( S.albedo * ( tailEdir + Eind ), vec3( 0.0 ) );		// tailEdir: formed before the bounce
				} else {
					teach = ( hit == 1 ) ? Li : vec3( 0.0 );
				}
				rtgiCacheUpdate( bp.cache, PwH, NwH, eyeW, teach );
			}
		}
		if ( hit == 1 ) {
			vec3 gi = Li * u_pbrParms2.w;
			if ( u_specularParms.y > 0.0 ) {
				gi *= pow( exp( d * u_specularParms.z ), u_specularParms.y );		// rtgi_apply's fog transmittance
			}
			giRad = max( gi * giDemod, vec3( 0.0 ) );						// giDemod: formed before the bounce
			// the bounce keeps its cosine in the radiance (= the irradiance convention of the direct term); only its
			// DIRECTION feeds SH1, so the apply's bump RATIO re-resolves the whole irradiance against the full-res normal
			giSh = rtgiBounceDir( bp, NwH, sfrag ) * dot( giRad, vec3( 0.2126, 0.7152, 0.0722 ) );
		}
		if ( boostWhy != 0 || ( giSep && bSideOn ) ) {				// for the boost pass / the separate bounce (a miss stores 0)
			bBuf.v[ bOfs + 0u ] = giRad.x;	bBuf.v[ bOfs + 1u ] = giRad.y;	bBuf.v[ bOfs + 2u ] = giRad.z;
			bBuf.v[ bOfs + 3u ] = giSh.x;	bBuf.v[ bOfs + 4u ] = giSh.y;	bBuf.v[ bOfs + 5u ] = giSh.z;
			if ( giSep ) { bBuf.v[ bOfs + 10u ] = ( hit == 1 ) ? thit : bp.radius; }	// ReLAX's raw hit distance (a miss: the ray length)
		}
		}
#endif
		if ( !giSep ) {												// separate: the bounce rides its own denoise (restir_di_gicopy.frag)
			if ( shMode ) { shDir += giSh; }
			outRad += giRad;
		}
	}
	if ( shMode ) {
		// NRD SH1 for the direct term: direction * luminance (REBLUR_FrontEnd_PackSh: c1 = direction * Y)
		shDir += shDirect;										// (R3a: the K-averaged term when boosted)
		outSh1.xyz = shDir;										// .w keeps the R1 row id
	}

	// NRD IN_DIFF_RADIANCE_HITDIST: the "hit distance" for direct lighting is the distance to the chosen
	// light - it drives ReBLUR's world-space blur radius (near light -> tight penumbra, far light -> wider),
	// the direct-lighting analogue of the gather-ray distance RTGI feeds. Normalized saturate( dl / (A + d*B) )
	// with A = 0.5 * u_localParam0.w, B = 0.1, MUST match the ReblurHitDistanceParameters in RB_RHI_ReStirDIPass.
	// occluder distance when shadowed (tight blur for near casters: grates, contact), light distance when lit
	float nhd = clamp( occDist / ( 0.5 * u_localParam0.w + d * 0.1 ), 0.0, 1.0 );
	// R2: ReLAX takes linear radiance + the raw hit distance (RELAX_FrontEnd_PackRadianceAndHitDist); ReBLUR YCoCg + normalized
	fragColor = ( u_shadowFalloffS.w > 0.5 ) ? vec4( outRad, min( occDist, 65504.0 ) ) : vec4( nrdLinearToYCoCg( outRad ), nhd );
	// the NRD guides again, as the top wrote them for the early-outs: formed here, not held in registers through the loop and
	// the bounce - the normal re-read from the same texel (bit-identical), the view z = -d (d = -vz exactly)
	outViewZ  = vec4( -d, gradLum, 0.0, 1.0 );
	outNormal = packNrdNormal( diNormalTexel( sfrag ).xyz * 2.0 - 1.0 );
}
