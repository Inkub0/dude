// Phase 3.2b BDA consume: fragment stage for the manual-vertex-fetch depth fill.
// Identical to zfill.frag — the BDA variant only changes how the vertex is fetched,
// not the fragment behaviour (optional alpha test + color output).

#include "renderparms.glsl"

SAMPLER_BINDING(0) uniform sampler2D u_map;

VARY(0) in vec2 var_TexCoord;
VARY(4) in float var_ClipDist;		// subview clip plane distance (zfill.vert): behind the plane is cut here

layout(location = 0) out vec4 fragColor;

void main() {
	if ( var_ClipDist < 0.0 ) {
		discard;
	}
	// the fetch only feeds the alpha test; && short-circuits on the uniform
	// enable, so plain opaque fills (the common case) skip the texture read
	if ( u_alphaTest.y != 0.0 && texture( u_map, var_TexCoord ).a < u_alphaTest.x ) {
		discard;
	}
	fragColor = u_color;
}
