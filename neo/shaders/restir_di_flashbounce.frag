// DUDE weapon-light bounce, step 2 of 2: GATHER the virtual point lights at every pixel (r_rtFlashBounce, docs/rtx-restir-di.md
// "Weapon-light bounce"; step 1 = restir_di_flashvpl.frag, whose header explains why: the flashlight's bounce, rebuilt every frame
// with no random sampling, so no denoiser and no lag).
//
// Runs at the DI gather resolution (rw x rh, never checkerboard-packed: one fragment = one gather-res pixel, sfrag =
// gl_FragCoord.xy), with the gather's own uniform packing and units 0-3, so diSurfaceAt rebuilds the very surface the gather
// shades. Writes the term the GI bounce would have added for these lights, in the bounce's own encoding (restir_di.frag, the
// combined-GI block): demodulated radiance + its SH1 (direction * luminance). The apply adds it to the DI beside the separate GI
// (restir_di_apply.frag u_aoParms.w), BEFORE the SH resolve, so the bump ratio, the specular re-shade, AO and the remodulation
// treat it exactly like the rest of the bounce.
//
// Per VPL (area A, normal n, light Li - restir_di_flashvpl.frag), at the receiver P with normal N:
//   (1/pi) * Li * cos(N, L) * cos(n, -L) * A / ( d^2 + A / pi )
// = the one-bounce irradiance a cosine-sampled bounce ray estimates (rtgi_bounce.glsl: E[Li] = (1/pi) Int Li cos), with the
// patch treated as a DISC of area A: its irradiance is L A / ( d^2 + R^2 ), R^2 = A / pi, which is the point formula far away and
// stays bounded right on top of the patch (instead of blowing up as 1/d^2 - the classic instant-radiosity singularity).
// No visibility between the VPL and P (v1): the VPLs are surfaces the light sees and the light sits at the camera, so most
// receivers see them too, but light can reach round a corner.
//
// Target = the RTGI MRT layout (CreateRenderTargetRtgiMrt), as restir_di_gicopy.frag:
//   loc 0 = the demodulated bounce radiance (linear), loc 1 = unused, loc 2 = SH1 (direction * luminance)
//
// Uniforms: the gather's (restir_di.frag header) - u_pbrParms2.w r_rtgiIntensity, u_specularParms.yz the fog fade,
// u_shadowFalloffS.z the SH / spec-reshade mode, u_diffuseModifier the demodulation inputs - plus
//   u_clipPlane      = ( VPL buffer address lo, hi (bit-cast), grid side N, light count 0..2 )
//   u_parallaxParms2 = ( -, -, r_rtFlashBounceScale, haze on (> 0): r_rtFlashBounceHaze, the beam's haze VPLs )

#extension GL_EXT_ray_query : require					// restir_di_shade.glsl's visibility helpers (not called here)
#extension GL_EXT_buffer_reference_uvec2 : require
#extension GL_EXT_nonuniform_qualifier : require

#include "renderparms.glsl"
#include "rt_light_eval.glsl"
#include "rt_light_tex.glsl"
#include "rt_perforated.glsl"
#include "restir_di_common.glsl"
// units 0-3 + diSurfaceAt, the gather's surface
#include "restir_di_shade.glsl"

VARY(0) in vec2 var_TexCoord;

layout(location = 0) out vec4 outSh0;
layout(location = 1) out vec4 outUnused;
layout(location = 2) out vec4 outSh1;

layout(buffer_reference, std430, buffer_reference_align = 4) readonly buffer FlashVplIn { float v[]; };
const uint FLASH_VPL_FLOATS = 12u;						// MUST match restir_di_flashvpl.frag
const uint FLASH_VPL_SLOT   = 1024u;
const uint FLASH_HAZE_BASE  = 2048u;					// MUST match restir_di_flashvpl.frag
const uint FLASH_HAZE_K     = 4u;

void main() {
	outSh0 = vec4( 0.0 );	outUnused = vec4( 0.0 );	outSh1 = vec4( 0.0 );
	const uvec2 ba = floatBitsToUint( u_clipPlane.xy );
	const uint N     = uint( u_clipPlane.z + 0.5 );
	const uint nSlot = min( uint( u_clipPlane.w + 0.5 ), 2u );
	if ( ( ba.x | ba.y ) == 0u || N == 0u || nSlot == 0u ) { return; }

	const vec2 sfrag = gl_FragCoord.xy;
	DiSurface S;
	float raw;
	vec4  nt;
	if ( !diSurfaceAt( sfrag, true, u_localParam1.y > 0.5, S, raw, nt ) ) { return; }	// sky / degenerate normal
	if ( nt.a < 0.5 ) { return; }						// the view weapon: lit by its forward draws, the apply masks it

	// the bounce's finishing factors (restir_di.frag): r_rtgiIntensity, this feature's scale, the view's fog fade, and the same
	// demodulation as the GI term (spec re-shade: 1 / ( 1 - metal kd ); else albedo / B)
	vec3 gscale = vec3( u_pbrParms2.w * u_parallaxParms2.z );
	if ( u_specularParms.y > 0.0 ) { gscale *= pow( exp( S.d * u_specularParms.z ), u_specularParms.y ); }
	gscale *= ( u_shadowFalloffS.z > 1.5 ) ? vec3( 1.0 / max( 1.0 - S.metal * S.kd, 0.05 ) ) : S.albedo / S.B;
	gscale *= 0.31830988618;							// 1 / pi: the cosine-weighted mean (see the header)
	if ( !( gscale.r + gscale.g + gscale.b > 0.0 ) ) { return; }

	FlashVplIn b = FlashVplIn( ba );
	const vec3 P  = S.Pw;
	const vec3 Nw = S.Nw;
	vec3 rad = vec3( 0.0 );
	vec3 sh  = vec3( 0.0 );
	for ( uint slot = 0u; slot < nSlot; slot++ ) {
		for ( uint j = 0u; j < N; j++ ) {
			const uint row = ( slot * FLASH_VPL_SLOT + j * 32u ) * FLASH_VPL_FLOATS;
			for ( uint i = 0u; i < N; i++ ) {
				const uint o = row + i * FLASH_VPL_FLOATS;
				if ( b.v[ o + 7u ] < 0.5 ) { continue; }	// no VPL here (the same slot for every pixel: no divergence)
				const vec3  x  = vec3( b.v[ o + 0u ], b.v[ o + 1u ], b.v[ o + 2u ] );
				const vec3  v  = x - P;
				const float d2 = dot( v, v );
				if ( !( d2 > 1e-4 ) ) { continue; }
				const vec3  L  = v * inversesqrt( d2 );
				const float cp = dot( Nw, L );
				if ( !( cp > 0.0 ) ) { continue; }		// behind the receiver
				const vec3  n  = vec3( b.v[ o + 4u ], b.v[ o + 5u ], b.v[ o + 6u ] );
				const float cv = -dot( n, L );
				if ( !( cv > 0.0 ) ) { continue; }		// the VPL faces away
				const float A  = b.v[ o + 3u ];
				const vec3  Li = vec3( b.v[ o + 8u ], b.v[ o + 9u ], b.v[ o + 10u ] );
				const vec3  c  = Li * ( cp * cv * A / ( d2 + A * 0.31830988618 ) ) * gscale;
				rad += c;
				sh  += L * dot( c, DI_LUM );
			}
		}
	}
	// the haze VPLs along the beam (r_rtFlashBounceHaze; restir_di_flashvpl.frag): point sources, no normal - the receiver's
	// cosine, the haze's Henyey-Greenstein phase toward the receiver (normalized so isotropic = 1, as vol_scatter.glsl), and the
	// segment's own size softening the distance
	if ( u_parallaxParms2.w > 0.0 ) {
		const uint M = ( N + 1u ) >> 1u;
		for ( uint slot = 0u; slot < nSlot; slot++ ) {
			for ( uint q = 0u; q < M * M; q++ ) {
				const uint bo = ( FLASH_HAZE_BASE + slot * FLASH_VPL_SLOT + ( ( q / M ) * 16u + ( q % M ) ) * FLASH_HAZE_K ) * FLASH_VPL_FLOATS;
				for ( uint k = 0u; k < FLASH_HAZE_K; k++ ) {
					const uint o = bo + k * FLASH_VPL_FLOATS;
					if ( b.v[ o + 7u ] < 1.5 ) { continue; }
					const vec3  x  = vec3( b.v[ o + 0u ], b.v[ o + 1u ], b.v[ o + 2u ] );
					const vec3  v  = x - P;
					const float d2 = dot( v, v );
					if ( !( d2 > 1e-4 ) ) { continue; }
					const vec3  L  = v * inversesqrt( d2 );
					const float cp = dot( Nw, L );
					if ( !( cp > 0.0 ) ) { continue; }
					const vec3  bd = vec3( b.v[ o + 4u ], b.v[ o + 5u ], b.v[ o + 6u ] );
					const float g  = b.v[ o + 11u ];
					const float g2 = g * g;
					const float hd = max( 1.0 + g2 + 2.0 * g * dot( bd, L ), 1e-4 );	// cos theta = dot( beam, x -> P ) = -dot( bd, L )
					const float ph = ( 1.0 - g2 ) / ( hd * sqrt( hd ) );
					const vec3  W  = vec3( b.v[ o + 8u ], b.v[ o + 9u ], b.v[ o + 10u ] );
					const vec3  c  = W * ( cp * ph / ( d2 + b.v[ o + 3u ] ) ) * gscale;
					rad += c;
					sh  += L * dot( c, DI_LUM );
				}
			}
		}
	}
	if ( any( isnan( rad ) ) || any( isnan( sh ) ) ) { return; }
	outSh0 = vec4( min( rad, vec3( 65000.0 ) ), 0.0 );
	outSh1 = vec4( clamp( sh, vec3( -65000.0 ), vec3( 65000.0 ) ), 0.0 );
}
