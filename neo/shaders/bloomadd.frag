// HDR bloom (docs/hdr-pipeline.md Phase C): composite. Adds the half-res glow (bilinear-upsampled)
// into the linear scene buffer at the end of the primary 3D view, drawn with ONE/ONE blending,
// BEFORE the HUD, screen fades, letterbox bars and menus are drawn over the scene. The resolve used
// to add it at swap, on top of those 2D draws, so a black fade still showed every light's glow.
// Alpha 0: the scene's alpha is left as it was.
//
//   u_localParam0.x = bloom strength (r_hdrBloom)

#include "renderparms.glsl"

SAMPLER_BINDING(0) uniform sampler2D u_bloom;

VARY(0) in vec2 var_TexCoord;

layout(location = 0) out vec4 fragColor;

void main() {
	fragColor = vec4( texture( u_bloom, var_TexCoord ).rgb * u_localParam0.x, 0.0 );
}
