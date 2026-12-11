// DUDE VHS tape post (r_postVhs). Fullscreen draw over the finished frame: a swap-time pass on
// GL, the pass after the HDR resolve on Vulkan. Plain passthrough of the fullscreen quad,
// matching crt.vert / gammabrightness.vert.

#include "renderparms.glsl"

layout(location = 0) in vec4 attr_Position;
layout(location = 1) in vec2 attr_TexCoord;

VARY(0) out vec2 var_TexCoord;

void main() {
	var_TexCoord = attr_TexCoord;
	gl_Position = u_mvpMatrix * attr_Position;
}
