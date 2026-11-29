// DUDE: Prey's glow overlay (RB_RHI_PreyGlowOverlay, RhiWorld.cpp). Retail draws the view's
// glowStage stages alone over black, shrinks that picture to 256x256, blurs it once per axis and
// adds it to the scene at r_glowStrength. One program, five steps (u_localParam0.x):
//
//   0 fill    black, over the view, before the glow stages draw
//   1 copy    the captured scene back (u_screenCorrection: viewport uv -> the POT capture)
//   2 reduce  the captured glow view, box-filtered to the 256x256 target; each texel clamped to 1,
//             as retail's 8-bit back buffer held it
//   3 blur    retail's stack of offset quads along one axis: the source at full weight, then each
//             tap pair at +-step texels. Retail draws a tap with glColor4f( a, a, a, a ) under a
//             SRC_ALPHA, ONE blend over a texture whose alpha is 1, so a tap adds a * a of the
//             source; a starts at r_glowAlpha and is multiplied by r_glowAlphaChange per step.
//             A quad shifted off the view adds nothing (taps outside are black); the sum is
//             clamped as the 8-bit target clamped it.
//   4 add     the blurred glow at r_glowStrength (the backend blends it ONE, ONE onto the scene)
//
//   u_localParam0 = ( step, steps, start alpha, alpha change )
//   u_localParam1 = ( blur step in uv x, y | reduce: source texels per target texel x, y,
//                     strength (add), - )
//   u_screenCorrection.xy = viewport uv -> the capture (copy, reduce)
//   u_windowCoord.xy = one source texel in uv (reduce)

#include "renderparms.glsl"

SAMPLER_BINDING(0) uniform sampler2D u_source;

VARY(0) in vec2 var_TexCoord;

layout(location = 0) out vec4 fragColor;

vec3 Tap( vec2 uv ) {
	if ( uv.x < 0.0 || uv.x > 1.0 || uv.y < 0.0 || uv.y > 1.0 ) {
		return vec3( 0.0 );
	}
	return texture( u_source, uv ).rgb;
}

void main() {
	int mode = int( u_localParam0.x + 0.5 );
	if ( mode == 0 ) {
		fragColor = vec4( 0.0, 0.0, 0.0, 1.0 );
		return;
	}
	if ( mode == 1 ) {
		fragColor = texture( u_source, var_TexCoord * u_screenCorrection.xy );
		return;
	}
	if ( mode == 2 ) {
		// the source texels this target texel covers, each sampled at its centre
		vec2 span = max( u_localParam1.xy, vec2( 1.0 ) );
		int nx = min( int( ceil( span.x ) ), 32 );
		int ny = min( int( ceil( span.y ) ), 32 );
		vec2 srcSize = 1.0 / u_windowCoord.xy;					// view size in texels
		vec2 origin = var_TexCoord * srcSize - 0.5 * span;		// the footprint's corner
		vec3 sum = vec3( 0.0 );
		for ( int y = 0; y < ny; y++ ) {
			for ( int x = 0; x < nx; x++ ) {
				vec2 texel = origin + ( vec2( x, y ) + 0.5 ) * ( span / vec2( nx, ny ) );
				vec2 uv = clamp( texel * u_windowCoord.xy, vec2( 0.0 ), vec2( 1.0 ) );
				sum += clamp( dudeFiniteColor( texture( u_source, uv * u_screenCorrection.xy ).rgb ), vec3( 0.0 ), vec3( 1.0 ) );
			}
		}
		fragColor = vec4( sum / float( nx * ny ), 1.0 );
		return;
	}
	if ( mode == 3 ) {
		vec3 sum = texture( u_source, var_TexCoord ).rgb;
		int steps = int( u_localParam0.y + 0.5 );
		float alpha = u_localParam0.z;
		for ( int step = 1; step < steps && alpha > 0.001; step++ ) {
			vec2 offset = u_localParam1.xy * float( step );
			sum += ( alpha * alpha ) * ( Tap( var_TexCoord + offset ) + Tap( var_TexCoord - offset ) );
			alpha *= u_localParam0.w;
		}
		fragColor = vec4( clamp( sum, vec3( 0.0 ), vec3( 1.0 ) ), 1.0 );
		return;
	}
	// mode 4: added ONE, ONE; alpha 0 leaves the scene's alpha alone
	fragColor = vec4( texture( u_source, var_TexCoord ).rgb * u_localParam1.z, 0.0 );
}
