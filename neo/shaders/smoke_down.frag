// DUDE smoke blur pyramid (r_smokeDensity / r_smokeLit; RB_RHI_SmokeScenePyramid, softparticle.frag).
// A small mip pyramid of the pre-smoke scene capture (_currentRender), built once per view where smoke
// draws, so the soft-particle shader can read the scene behind a puff at a level as coarse as the gaps
// between its taps: the taps then overlap into one smooth blur. Read at full resolution, nine taps spread
// over up to 32 px came back as nine sharp copies of anything small and bright behind the smoke.
//
// Every level keeps the capture's own texel layout (gl_FragCoord addresses the target's storage rows on
// GL and Vulkan alike), so the particle shader samples it with the very texcoord it uses for the capture.
//
// u_localParam0.x = the source mip level (Vulkan binds a single-level view -> 0; GL3 the whole texture)
// u_localParam0.y = mode: 0 = level 0 from the capture (2x2 box), 1 = 2x2 box of the previous level
// u_localParam0.zw = 1 / the capture's size (mode 0)
// u_localParam1.xy = the capture's last valid texcoord (the view fills only its corner when the capture is
//                    oversized): beyond it level 0 repeats the edge, so no stale texel bleeds into the
//                    coarse levels

#include "renderparms.glsl"

SAMPLER_BINDING(0) uniform sampler2D u_srcColor;

VARY(0) in vec2 var_TexCoord;

layout(location = 0) out vec4 fragColor;

void main() {
	if ( u_localParam0.y < 0.5 ) {
		// one bilinear tap on the corner the four source texels share = their average
		vec2 tc = min( gl_FragCoord.xy * 2.0 * u_localParam0.zw, u_localParam1.xy );
		fragColor = vec4( texture( u_srcColor, tc ).rgb, 1.0 );
		return;
	}

	int srcLod = int( u_localParam0.x + 0.5 );
	ivec2 mx = textureSize( u_srcColor, srcLod ) - 1;
	ivec2 s  = ivec2( gl_FragCoord.xy ) * 2;
	vec4  c0 = texelFetch( u_srcColor, min( s,                 mx ), srcLod );
	vec4  c1 = texelFetch( u_srcColor, min( s + ivec2( 1, 0 ), mx ), srcLod );
	vec4  c2 = texelFetch( u_srcColor, min( s + ivec2( 0, 1 ), mx ), srcLod );
	vec4  c3 = texelFetch( u_srcColor, min( s + ivec2( 1, 1 ), mx ), srcLod );
	fragColor = ( c0 + c1 + c2 + c3 ) * 0.25;
}
