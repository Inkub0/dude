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
//   u_parallaxParms2 = ( -, F = r_rtFlashBounceRes, r_rtFlashBounceScale, haze on (> 0): r_rtFlashBounceHaze )

#extension GL_EXT_buffer_reference_uvec2 : require

#include "renderparms.glsl"

SAMPLER_BINDING(0) uniform sampler2D u_currentDepth;
SAMPLER_BINDING(1) uniform sampler2D u_normalBuffer;   // xyz = view-space normal, a = weapon/AO mask

VARY(0) in vec2 var_TexCoord;

layout(location = 0) out vec4 outBounce;
layout(location = 1) out vec4 outUnused1;
layout(location = 2) out vec4 outUnused2;

#define depth_consts DUDE_DEPTH_CONSTS()

// FlashVplIn + the gather (the sum over every VPL)
#include "flash_gather.glsl"

// the world point under screen pixel sf, as main reconstructs its own
vec3 flashPwAt( vec2 sf ) {
	const float r  = texture( u_currentDepth, sf * u_depthTexRecip.xy ).x;
	const float vz = 1.0 / ( min( r, 0.9994 ) * depth_consts.x + depth_consts.y );
	const vec2  nd = sf * ( u_screenCorrection.xy * 2.0 ) - 1.0;
	return ( u_modelViewMatrix * vec4( nd.x * -vz * u_localParam0.x, nd.y * u_windowCoord.z * -vz * u_localParam0.y, vz, 1.0 ) ).xyz;
}

void main() {
	outBounce = vec4( 0.0 );	outUnused1 = vec4( 0.0 );	outUnused2 = vec4( 0.0 );
	const uvec2 ba = floatBitsToUint( u_clipPlane.xy );
	const uint N     = uint( u_clipPlane.z + 0.5 );
	const uint nSlot = min( uint( u_clipPlane.w + 0.5 ), 2u );
	if ( ( ba.x | ba.y ) == 0u || N == 0u || nSlot == 0u ) { return; }

	// the pixel, rebuilt as rtgi_ray.frag rebuilds it (its resScale path: sfrag = gl_FragCoord)
	// r_rtFlashBounceRes F > 1: this pass runs at 1/F per axis and shades the centre pixel of its F x F block of the gather grid
	// (flash_upsample.frag rebuilds the grid); F = 1 = one fragment per grid pixel
	const float F     = max( floor( u_parallaxParms2.y + 0.5 ), 1.0 );
	const vec2  sfrag = min( floor( gl_FragCoord.xy ) * F + floor( F * 0.5 ) + 0.5, 1.0 / u_screenCorrection.xy - 0.5 );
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

	// the geometric facing (flash_gather.glsl): the four neighbouring pixels' world points; u_parallaxParms2.x = 0 = off
	vec3 Ng = vec3( 0.0 );
	if ( u_parallaxParms2.x > 0.5 ) {
		Ng = flashGeomNormal( Pw, flashPwAt( sfrag - vec2( 1.0, 0.0 ) ), flashPwAt( sfrag + vec2( 1.0, 0.0 ) ),
			flashPwAt( sfrag - vec2( 0.0, 1.0 ) ), flashPwAt( sfrag + vec2( 0.0, 1.0 ) ), u_modelViewMatrix[3].xyz );
	}
	FlashVplIn b = FlashVplIn( ba );
	vec3 rad = vec3( 0.0 );
	vec3 shUnused = vec3( 0.0 );
	flashGather( b, N, nSlot, u_parallaxParms2.w > 0.0, Pw, Nw, Ng, vec3( 0.0 ), rad, shUnused );
	rad *= max( u_parallaxParms2.z, 0.0 ) * 0.31830988618;	// r_rtFlashBounceScale, 1 / pi (the cosine-weighted mean)
	if ( any( isnan( rad ) ) ) { return; }
	outBounce = vec4( min( rad, vec3( 65000.0 ) ), 0.0 );
}
