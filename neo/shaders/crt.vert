// DUDE CRT monitor post (r_postCrt), GL standalone pass. Fullscreen draw over the
// finished framebuffer at swap time (the Vulkan path folds CRT into the HDR resolve
// instead, which has its own vertex stage). Plain passthrough of the fullscreen quad,
// matching gammabrightness.vert / postprocess.vert.

#include "renderparms.glsl"

layout(location = 0) in vec4 attr_Position;
layout(location = 1) in vec2 attr_TexCoord;

VARY(0) out vec2 var_TexCoord;

void main() {
	var_TexCoord = attr_TexCoord;
	gl_Position = u_mvpMatrix * attr_Position;
}
