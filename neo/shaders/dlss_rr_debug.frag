// DUDE DLSS Ray Reconstruction guide debug overlay (docs/dlss-ray-reconstruction.md RR1, r_dlssRRDebug).
//
// Blits one of RR's guide images (dlss_rr_guides.frag) over the finished view, opaque, into the pre-tonemap HDR
// scene (so the values pass through the usual tonemap: an albedo of 1 reads as bright, not clipped white).
//
//   u_src (unit 0)    = the guide attachment chosen by the mode
//   u_localParam0.x   = 1 diffuse albedo, 2 specular albedo, 3 world normal, 4 roughness, 5 linear depth

#include "renderparms.glsl"

SAMPLER_BINDING(0) uniform sampler2D u_src;

VARY(0) in vec2 var_TexCoord;

layout(location = 0) out vec4 fragColor;

void main() {
	vec4  s    = texture( u_src, var_TexCoord );
	int   mode = int( u_localParam0.x + 0.5 );
	vec3  c;
	if ( mode == 3 ) {
		c = ( dot( s.xyz, s.xyz ) > 0.0 ) ? s.xyz * 0.5 + 0.5 : vec3( 0.0 );	// world normal; sky black
	} else if ( mode == 4 ) {
		c = vec3( s.w );														// roughness (normal.w)
	} else if ( mode == 5 ) {
		c = vec3( 1.0 - s.x / ( s.x + 256.0 ) );								// near bright, far dark
	} else {
		c = s.rgb;																// diffuse / specular albedo
	}
	fragColor = vec4( c, 1.0 );
}
