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
//   u_parallaxParms2 = ( -, F = r_rtFlashBounceRes, r_rtFlashBounceScale, haze on (> 0): r_rtFlashBounceHaze )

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

// FlashVplIn + the gather (the sum over every VPL)
#include "flash_gather.glsl"

// the world point under screen pixel sf, exactly as diSurfaceAt places one (its nearest depth texel, diSurfacePw)
vec3 flashPwAt( vec2 sf ) {
	const ivec2 dsz = textureSize( u_currentDepth, 0 );
	const float r = texelFetch( u_currentDepth, clamp( ivec2( floor( sf * u_depthTexRecip.xy * vec2( dsz ) ) ), ivec2( 0 ), dsz - 1 ), 0 ).x;
	return diSurfacePw( sf, -1.0 / ( min( r, 0.9994 ) * depth_consts.x + depth_consts.y ) );
}

void main() {
	outSh0 = vec4( 0.0 );	outUnused = vec4( 0.0 );	outSh1 = vec4( 0.0 );
	const uvec2 ba = floatBitsToUint( u_clipPlane.xy );
	const uint N     = uint( u_clipPlane.z + 0.5 );
	const uint nSlot = min( uint( u_clipPlane.w + 0.5 ), 2u );
	if ( ( ba.x | ba.y ) == 0u || N == 0u || nSlot == 0u ) { return; }

	// r_rtFlashBounceRes F > 1: this pass runs at 1/F per axis and shades the centre pixel of its F x F block of the gather grid
	// (flash_upsample.frag rebuilds the grid); F = 1 = one fragment per grid pixel
	const float F     = max( floor( u_parallaxParms2.y + 0.5 ), 1.0 );
	const vec2  sfrag = min( floor( gl_FragCoord.xy ) * F + floor( F * 0.5 ) + 0.5, 1.0 / u_screenCorrection.xy - 0.5 );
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

	// the geometric facing (flash_gather.glsl): the four neighbouring depth texels' world points; u_parallaxParms2.x = 0 = off
	vec3 Ng = vec3( 0.0 );
	if ( u_parallaxParms2.x > 0.5 ) {
		Ng = flashGeomNormal( S.Pw, flashPwAt( sfrag - vec2( 1.0, 0.0 ) ), flashPwAt( sfrag + vec2( 1.0, 0.0 ) ),
			flashPwAt( sfrag - vec2( 0.0, 1.0 ) ), flashPwAt( sfrag + vec2( 0.0, 1.0 ) ), u_modelViewMatrix[3].xyz );
	}

	FlashVplIn b = FlashVplIn( ba );
	vec3 rad = vec3( 0.0 );
	vec3 sh  = vec3( 0.0 );
	// unscaled sum; SH1 weighs each contribution's luminance AFTER the per-pixel scale (dot( c * gscale, DI_LUM ))
	flashGather( b, N, nSlot, u_parallaxParms2.w > 0.0, S.Pw, S.Nw, Ng, gscale * DI_LUM, rad, sh );
	rad *= gscale;
	if ( any( isnan( rad ) ) || any( isnan( sh ) ) ) { return; }
	outSh0 = vec4( min( rad, vec3( 65000.0 ) ), 0.0 );
	outSh1 = vec4( clamp( sh, vec3( -65000.0 ), vec3( 65000.0 ) ), 0.0 );
}
