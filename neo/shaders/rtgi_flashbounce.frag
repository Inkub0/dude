// DUDE weapon-light bounce, RT tier (dude_rtx 1): GATHER the virtual point lights at every pixel (r_rtFlashBounce,
// docs/rtx-restir-di.md "Weapon-light bounce"). The VPLs come from restir_di_flashvpl.frag, shared with the Path Tracing tier;
// this is the RT tier's twin of restir_di_flashbounce.frag.
//
// On the RT tier the weapon lights' bounce comes from the RT GI gather and so goes through its denoiser history, trailing the
// beam. With r_rtFlashBounce the gather skips them (rtgi_ray.frag u_particleRadius.x) and this pass rebuilds their bounce every
// frame with no random sampling: nothing to denoise, nothing to lag. rtgi_apply.frag adds it to the (decoded) GI, before the
// fog fade, r_rtgiIntensity and the receiver albedo, so it ends up in exactly the GI's units.
//
// Runs at the RT GI resolution (rw x rh, never checkerboard-packed: one fragment = one GI pixel, the size of the denoised GI
// the apply upscales) with rtgi_ray.frag's own uniform packing and units 0-1, so it rebuilds the very pixel the GI gather
// traces from.
//
// Per VPL (area A, normal n, light Li), at the receiver P with normal N (restir_di_flashbounce.frag's header has the why):
//   (1/pi) * Li * cos(N, L) * cos(n, -L) * A / ( d^2 + A / pi )
// = the GI gather's own estimate, E[Li] over a cosine-weighted hemisphere, for these lights. No VPL-to-P visibility (v1).
//
// Target = the RTGI MRT layout: loc 0 = the bounce radiance (LINEAR, not the GI's YCoCg), loc 1 / 2 unused.
//
// Uniforms: rtgi_ray.frag's (u_modelViewMatrix inverse view, u_localParam0.xy inverse projection, u_screenCorrection,
// u_depthTexRecip, u_windowCoord.z the view-Y sign, the depth consts) plus
//   u_clipPlane      = ( VPL buffer address lo, hi (bit-cast), grid side N, light count 0..2 )
//   u_parallaxParms2 = ( -, -, r_rtFlashBounceScale, haze on (> 0): r_rtFlashBounceHaze, the beam's haze VPLs )

#extension GL_EXT_buffer_reference_uvec2 : require

#include "renderparms.glsl"

SAMPLER_BINDING(0) uniform sampler2D u_currentDepth;
SAMPLER_BINDING(1) uniform sampler2D u_normalBuffer;   // xyz = view-space normal, a = weapon/AO mask

VARY(0) in vec2 var_TexCoord;

layout(location = 0) out vec4 outBounce;
layout(location = 1) out vec4 outUnused1;
layout(location = 2) out vec4 outUnused2;

#define depth_consts DUDE_DEPTH_CONSTS()

layout(buffer_reference, std430, buffer_reference_align = 4) readonly buffer FlashVplIn { float v[]; };
const uint FLASH_VPL_FLOATS = 12u;						// MUST match restir_di_flashvpl.frag
const uint FLASH_VPL_SLOT   = 1024u;
const uint FLASH_HAZE_BASE  = 2048u;					// MUST match restir_di_flashvpl.frag
const uint FLASH_HAZE_K     = 4u;

void main() {
	outBounce = vec4( 0.0 );	outUnused1 = vec4( 0.0 );	outUnused2 = vec4( 0.0 );
	const uvec2 ba = floatBitsToUint( u_clipPlane.xy );
	const uint N     = uint( u_clipPlane.z + 0.5 );
	const uint nSlot = min( uint( u_clipPlane.w + 0.5 ), 2u );
	if ( ( ba.x | ba.y ) == 0u || N == 0u || nSlot == 0u ) { return; }

	// the pixel, rebuilt as rtgi_ray.frag rebuilds it (its resScale path: sfrag = gl_FragCoord)
	const vec2 sfrag = gl_FragCoord.xy;
	const float raw  = texture( u_currentDepth, sfrag * u_depthTexRecip.xy ).x;
	if ( raw >= 0.9994 ) { return; }					// sky
	const vec4 nt = texture( u_normalBuffer, sfrag * u_screenCorrection.xy );
	if ( nt.a < 0.5 ) { return; }						// the view weapon (the apply skips it too)
	const float vz  = 1.0 / ( min( raw, 0.9994 ) * depth_consts.x + depth_consts.y );
	const vec2  ndc = sfrag * ( u_screenCorrection.xy * 2.0 ) - 1.0;
	const float d   = -vz;
	const vec3  P   = vec3( ndc.x * d * u_localParam0.x, ndc.y * u_windowCoord.z * d * u_localParam0.y, vz );
	const vec3  Nraw = nt.xyz * 2.0 - 1.0;
	const float nl2  = dot( Nraw, Nraw );
	if ( !( nl2 > 1e-4 ) ) { return; }
	const vec3 Pw = ( u_modelViewMatrix * vec4( P, 1.0 ) ).xyz;
	const vec3 Nw = normalize( mat3( u_modelViewMatrix ) * ( Nraw * inversesqrt( nl2 ) ) );

	FlashVplIn b = FlashVplIn( ba );
	vec3 rad = vec3( 0.0 );
	for ( uint slot = 0u; slot < nSlot; slot++ ) {
		for ( uint j = 0u; j < N; j++ ) {
			const uint row = ( slot * FLASH_VPL_SLOT + j * 32u ) * FLASH_VPL_FLOATS;
			for ( uint i = 0u; i < N; i++ ) {
				const uint o = row + i * FLASH_VPL_FLOATS;
				if ( b.v[ o + 7u ] < 0.5 ) { continue; }	// no VPL here (the same slot for every pixel: no divergence)
				const vec3  x  = vec3( b.v[ o + 0u ], b.v[ o + 1u ], b.v[ o + 2u ] );
				const vec3  v  = x - Pw;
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
				rad += Li * ( cp * cv * A / ( d2 + A * 0.31830988618 ) );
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
					const vec3  v  = x - Pw;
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
					const vec3  c  = W * ( cp * ph / ( d2 + b.v[ o + 3u ] ) );
					rad += c;
				}
			}
		}
	}
	rad *= max( u_parallaxParms2.z, 0.0 ) * 0.31830988618;	// r_rtFlashBounceScale, 1 / pi (the cosine-weighted mean)
	if ( any( isnan( rad ) ) ) { return; }
	outBounce = vec4( min( rad, vec3( 65000.0 ) ), 0.0 );
}
