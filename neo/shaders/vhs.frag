// DUDE VHS tape post (r_postVhs, docs/vhs-post.md): the finished frame (scene + HUD) as a worn
// VHS recording. The model is in vhs.glsl.
//
// GL: a swap-time pass over the snapshotted backbuffer (the oversized POT _currentRender), run
// BEFORE the CRT pass (RB_RHI_CrtPass), which then shows the tape. u_crtParms stay 0 here.
// Vulkan: the HDR resolve wrote the display-referred frame into its own target instead of the
// backbuffer; this pass reads it and writes the backbuffer, and applies the CRT monitor on top
// itself (u_crtParms filled), so the order is the same: tape first, then the tube.
//
//   unit 0 (u_currentRender) = the finished frame
//   u_screenCorrection.xy    = screen uv -> source uv (POT copy on GL, 1 on Vulkan)
//   u_localParam0 = ( on, vertical lines, snow, tracking )
//   u_localParam1 = ( dropouts, colour bleed, edge sharpening, saturation )
//   u_windowCoord = ( time in seconds, 1 = uv.y 0 is the screen's top (Vulkan), -, - )
//   u_crtParms / u_crtParms2 = the CRT monitor (Vulkan only; 0 = off)

#include "renderparms.glsl"
#include "vhs.glsl"
#include "crt.glsl"

SAMPLER_BINDING(0) uniform sampler2D u_currentRender;

VARY(0) in vec2 var_TexCoord;

layout(location = 0) out vec4 fragColor;

void main() {
	vec2 uv = var_TexCoord;

	// Vulkan + CRT: the tube's barrel warp decides which part of the tape picture lands here;
	// outside the tube is the black bezel. (The CRT's beam bleed is left out over a tape: the
	// tape's own horizontal smear is several times wider.)
	bool crtOn = u_crtParms.x > 0.5;
	if ( crtOn && u_crtParms2.x > 0.0 ) {
		uv = DudeCrtWarp( uv, u_crtParms2.x );
		if ( any( lessThan( uv, vec2( 0.0 ) ) ) || any( greaterThan( uv, vec2( 1.0 ) ) ) ) {
			fragColor = vec4( 0.0, 0.0, 0.0, 1.0 );
			return;
		}
	}

	vec3 color = DudeVhs( u_currentRender, uv, u_screenCorrection.xy, u_localParam0, u_localParam1, u_windowCoord );

	if ( crtOn ) {
		color = DudeCrtShade( color, uv, gl_FragCoord.xy, u_crtParms, u_crtParms2 );
	}
	fragColor = vec4( color, 1.0 );
}
