// DUDE ReSTIR DI - the SEPARATE bounce's NRD input (r_rtReStirDIGiSeparate, docs/rtx-restir-di.md "Separate GI denoise").
//
// With r_rtgi on, the RTGI one-bounce rides the DI gather (rtgi_bounce.glsl). Folded into the DI buffer it was denoised with
// DI's history, which is kept SHORT on purpose (flickering lights must respond); the bounce is sparse - a floor pixel's ray
// lands on the bright patch around a strong light on some frames and misses it on others - and that short history left it
// boiling under strong lights in emissive mode (user bisect 2026-12-12: r_rtgi 0 / r_rtgiLightScale 0 clear it, a 2 s DI
// history calms it). Separate, the gather stores the bounce in its side record (restir_di.frag [0..5] + [10], every texel)
// and this pass lays it out as a second ReLAX SH input, denoised with its own, longer history (RB_RHI_ReStirDIDenoise).
//
// Target = the RTGI MRT layout (CreateRenderTargetRtgiMrt: RGBA16F + R16F + RGBA16F, its own pass class):
//   loc 0 = IN_DIFF_SH0: the demodulated bounce radiance (LINEAR, ReLAX) + its RAW hit distance
//   loc 1 = unused (0)
//   loc 2 = IN_DIFF_SH1: its direction * luminance
// Texel for texel with the gather (same size, the same checkerboard packing): the untraced right half under checkerboard is
// written BLACK explicitly - a fresh target's memory there is not guaranteed clear (R3b's ghost, 2026-10-13).
//
//   u_texGen0T    = the side record ( address lo, hi, row stride, cells ), bit-cast; restir_di.frag DI_BOOST_SIDE_FLOATS
//   u_localParam0 = ( checkerboard on (1) / off (0), 1 / target width, -, - )

#extension GL_EXT_buffer_reference_uvec2 : require	// the side record pointer from u_texGen0T.xy

#include "renderparms.glsl"

layout(buffer_reference, std430, buffer_reference_align = 4) readonly buffer DiGiSide { float v[]; };
const uint DI_BOOST_SIDE_FLOATS = 11u;		// MUST match restir_di.frag

VARY(0) in vec2 var_TexCoord;

layout(location = 0) out vec4 outSh0;
layout(location = 1) out vec4 outUnused;
layout(location = 2) out vec4 outSh1;

void main() {
	vec2 frag = gl_FragCoord.xy;
	outSh0 = vec4( 0.0 );	outUnused = vec4( 0.0 );	outSh1 = vec4( 0.0 );
	if ( u_localParam0.x > 0.5 && frag.x * u_localParam0.y >= 0.5 ) { return; }	// checkerboard: the untraced half
	const uvec4 bs   = floatBitsToUint( u_texGen0T );
	const uint  cell = uint( frag.y ) * bs.z + uint( frag.x );
	if ( ( bs.x | bs.y ) == 0u || bs.z == 0u || cell >= bs.w ) { return; }
	DiGiSide b = DiGiSide( bs.xy );
	const uint o = cell * DI_BOOST_SIDE_FLOATS;
	const vec3 rad = vec3( b.v[ o + 0u ], b.v[ o + 1u ], b.v[ o + 2u ] );
	const vec3 sh  = vec3( b.v[ o + 3u ], b.v[ o + 4u ], b.v[ o + 5u ] );
	const float hd = b.v[ o + 10u ];
	if ( any( isnan( rad ) ) || any( isnan( sh ) ) || isnan( hd ) ) { return; }	// never hand NRD a NaN (its history keeps it)
	outSh0 = vec4( max( rad, vec3( 0.0 ) ), clamp( hd, 0.0, 65504.0 ) );
	outSh1 = vec4( sh, 0.0 );
}
