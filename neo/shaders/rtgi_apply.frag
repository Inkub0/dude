// DUDE RT GI apply (docs/rtx-rtgi.md H6c): add one bounce of indirect diffuse into the lit HDR scene,
// scene-wide. For each pixel: indirect = receiver albedo * gathered irradiance. The receiver albedo is
// the RTGI prepass's 4th attachment (gbuffer.frag out_Albedo); the irradiance is the denoised (H6b) /
// raw (H6a) gather (rtgi_ray.frag), which already returns the hemisphere-averaged incoming radiance
// (the 1/pi * pi of cosine sampling cancels). Additive (GLS_SRCBLEND_ONE|ONE) into the live rhiHdrRT,
// after world lighting and before FSR2/tonemap. VK + RT hardware only; drawn only when r_rtgi is on.
//
// Uniform packing (RB_RHI_RtgiApply):
//   u_localParam0.x       = r_rtgiIntensity
//   u_localParam0.y       = r_rtgiBilateralUpscale (0 = plain bilinear, 1 = depth+normal-aware upscale)
//   u_localParam0.zw      = 1 / GI buffer size (reduced-res texel, for the 2x2 bilateral footprint)
//   u_localParam1.x       = depth sensitivity (bigger = sharper depth cut); u_localParam1.y = normal power
//   u_screenCorrection.xy = 1 / viewSize   (gl_FragCoord -> [0,1] uv; the reduced-res GI buffer
//                           bilinear-upscales at this uv, the full-res albedo samples 1:1)
//   u_depthTexRecip.xy    = gl_FragCoord -> _currentDepth tc (sky skip)
//   u_color.x             = r_rtFlashBounce: 1 = add the weapon lights' bounce (unit 4, linear, the GI buffer's size;
//                           rtgi_flashbounce.frag) to the decoded GI, footprint for footprint

#include "renderparms.glsl"

SAMPLER_BINDING(0) uniform sampler2D u_gi;            // gathered indirect radiance (reduced res)
SAMPLER_BINDING(1) uniform sampler2D u_albedo;        // receiver albedo (RTGI prepass attachment 3), full res
SAMPLER_BINDING(2) uniform sampler2D u_currentDepth;
SAMPLER_BINDING(3) uniform sampler2D u_normalBuffer;  // full-res view-space normal (xyz), for the bilateral weight
SAMPLER_BINDING(4) uniform sampler2D u_flash;         // r_rtFlashBounce: the weapon lights' bounce (linear, GI res), u_color.x

VARY(0) in vec2 var_TexCoord;

layout(location = 0) out vec4 fragColor;

#define depth_consts DUDE_DEPTH_CONSTS()

// NRD REBLUR radiance decode (REBLUR_BackEnd_UnpackRadianceAndNormHitDist -> _NRD_YCoCgToLinear): the GI
// buffer (denoised output OR the raw gather, both written YCoCg by rtgi_ray.frag) is YCoCg; return linear.
vec3 nrdYCoCgToLinear( vec3 c ) {
	float t = c.x - c.z;
	return max( vec3( t + c.y, c.x + c.z, t - c.y ), vec3( 0.0 ) );
}

// the GI at uv, decoded, plus the weapon lights' bounce when r_rtFlashBounce made one this view
vec3 giAt( vec2 uv ) {
	vec3 g = nrdYCoCgToLinear( texture( u_gi, uv ).rgb );
	if ( u_color.x > 0.5 ) { g += max( texture( u_flash, uv ).rgb, vec3( 0.0 ) ); }
	return g;
}

float linDepth( float raw ) { return -1.0 / ( min( raw, 0.9994 ) * depth_consts.x + depth_consts.y ); }	// positive linear view depth

void main() {
	vec2  frag = gl_FragCoord.xy;
	float raw  = texture( u_currentDepth, frag * u_depthTexRecip.xy ).x;
	if ( raw >= 0.9994 ) { fragColor = vec4( 0.0 ); return; }	// sky / no geometry: no receiver, no indirect

	vec2 uv     = frag * u_screenCorrection.xy;
	// View weapon (normal-buffer alpha = the weapon/AO mask, 0 on the depth-hacked weapon): the gather
	// already zeroed it (rtgi_ray.frag), but the GI buffer is reduced-res, so the bilinear/bilateral
	// upscale here would pull neighbouring WORLD texels' bounce onto the weapon — RTGI "through" it.
	// Skip, exactly as the gather and the SSAO/SSR passes skip the weapon. Full-res normal, sampled 1:1.
	if ( texture( u_normalBuffer, uv ).a < 0.5 ) { fragColor = vec4( 0.0 ); return; }
	vec3 gi;
	if ( u_localParam0.y > 0.5 ) {
		// Joint-bilateral upscale: the GI is low-res, so a plain bilinear stretch bleeds it across silhouettes
		// and creases. Reweight the 2x2 low-res footprint by how well each texel's surface (full-res depth +
		// normal sampled at the texel centre) matches THIS pixel's, so the bounce stays on the right surface.
		vec2  depthScale = u_depthTexRecip.xy / u_screenCorrection.xy;	// normalized uv -> POT depth tc
		float d0 = linDepth( raw );
		vec3  n0 = texture( u_normalBuffer, uv ).xyz * 2.0 - 1.0;
		vec2  giTexel = u_localParam0.zw;								// 1 / GI size
		vec2  f  = uv / giTexel - 0.5;
		vec2  b  = floor( f );
		vec2  fr = f - b;
		vec4  bw = vec4( ( 1.0 - fr.x ) * ( 1.0 - fr.y ), fr.x * ( 1.0 - fr.y ), ( 1.0 - fr.x ) * fr.y, fr.x * fr.y );
		vec2  offs[4] = vec2[4]( vec2( 0.5, 0.5 ), vec2( 1.5, 0.5 ), vec2( 0.5, 1.5 ), vec2( 1.5, 1.5 ) );
		vec3  sum = vec3( 0.0 );
		float wsum = 0.0;
		for ( int k = 0; k < 4; k++ ) {
			vec2  gUV = ( b + offs[k] ) * giTexel;
			float dk  = linDepth( texture( u_currentDepth, gUV * depthScale ).x );
			vec3  nk  = texture( u_normalBuffer, gUV ).xyz * 2.0 - 1.0;
			float dw  = exp( -abs( d0 - dk ) / max( d0, 1.0 ) * u_localParam1.x );		// relative depth (scale-invariant)
			float nw  = pow( max( dot( n0, nk ), 0.0 ), u_localParam1.y );
			float w   = bw[k] * dw * nw;
			sum  += giAt( gUV ) * w;
			wsum += w;
		}
		gi = ( wsum > 1.0e-4 ) ? sum / wsum : giAt( uv );	// degenerate: fall back to bilinear
	} else {
		gi = giAt( uv );			// plain bilinear (baseline)
	}
	// Fog-aware GI (r_rtgiFogAttenuate): this additive apply runs BEFORE the fog blend, so without this a
	// far surface keeps its full bounce and the distance fog reads washed out. Fade GI by the same ramp the
	// fog image uses (transmittance = 0.982^(255 * 0.5*dist/fogDist) = exp(dist*coef)). u_localParam1.z =
	// strength, u_localParam1.w = coef (both 0 when off or the view has no fog, leaving GI untouched). The
	// strength is a POWER on the transmittance: 1 = physical (one transmittance), >1 overdrives it (GI dies
	// sooner than the fog thickens, for a stronger foggy look), staying smooth and bounded in [0,1].
	if ( u_localParam1.z > 0.0 ) {
		float fogT = exp( linDepth( raw ) * u_localParam1.w );	// 1 near the eye -> ~0.1 at the fog distance
		gi *= pow( fogT, u_localParam1.z );
	}

	vec3 albedo = texture( u_albedo, uv ).rgb;

	// indirect diffuse = receiver albedo * incoming irradiance, scaled by r_rtgiIntensity. Additive.
	fragColor = vec4( albedo * gi * u_localParam0.x, 1.0 );
}
