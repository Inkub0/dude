// DUDE DLSS Ray Reconstruction guide debug overlay (docs/dlss-ray-reconstruction.md RR1, r_dlssRRDebug).
// Fullscreen NDC quad; identity mvp, st 0..1 (rtgi_ray.vert pattern).

#include "renderparms.glsl"

layout(location = 0) in vec4 attr_Position;
layout(location = 1) in vec2 attr_TexCoord;

VARY(0) out vec2 var_TexCoord;

void main() {
	var_TexCoord = attr_TexCoord;
	gl_Position = u_mvpMatrix * attr_Position;
}
