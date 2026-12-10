// DUDE CRT monitor post (r_postCrt) — GL standalone swap-time pass over the
// finished frame (3D + HUD), snapshotted into the oversized POT _currentRender.
// On Vulkan the same effect is folded into the HDR resolve tail (hdrresolve.frag)
// because the VK scene image is not sampleable in place. mode 0 is never
// dispatched by the backend, so the effect off is bit-identical.
//
// u_crtParms / u_crtParms2 carry the look (see crt.glsl / renderparms.glsl).
// u_screenCorrection.xy = NPOT adjust into the oversized _currentRender copy.

#include "renderparms.glsl"
#include "crt.glsl"

SAMPLER_BINDING(0) uniform sampler2D u_currentRender;

VARY(0) in vec2 var_TexCoord;

layout(location = 0) out vec4 fragColor;

void main() {
	vec2 uv = var_TexCoord;

	// barrel curvature warps the sample position; outside the tube is black bezel.
	// Curvature 0 skips the warp so the fetch stays exact.
	if ( u_crtParms2.x > 0.0 ) {
		uv = DudeCrtWarp( uv, u_crtParms2.x );
		if ( any( lessThan( uv, vec2( 0.0 ) ) ) || any( greaterThan( uv, vec2( 1.0 ) ) ) ) {
			fragColor = vec4( 0.0, 0.0, 0.0, 1.0 );
			return;
		}
	}

	vec2 coord = uv * u_screenCorrection.xy;
	vec3 color = texture( u_currentRender, coord ).rgb;

	// horizontal beam bleed (display space on GL): bright colours smear sideways into
	// their neighbours. u_crtParms3.x = strength, .y = tap spacing in display pixels.
	if ( u_crtParms3.x > 0.0 ) {
		float texW = float( textureSize( u_currentRender, 0 ).x );
		vec3 hblur = DudeCrtHorizBlur( u_currentRender, coord, ( texW > 0.0 ) ? 1.0 / texW : 0.0, u_crtParms3.y );
		color = DudeCrtBleed( color, hblur, u_crtParms3.x );
	}

	color = DudeCrtShade( color, uv, gl_FragCoord.xy, u_crtParms, u_crtParms2 );
	fragColor = vec4( color, 1.0 );
}
