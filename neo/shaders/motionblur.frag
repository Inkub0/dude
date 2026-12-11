// DUDE motion blur (r_motionBlur, docs/motion-blur.md), pass 5 of 5: the gather.
//
// A reconstruction filter after McGuire, Hennessy, Bukowski and Osman, "A Reconstruction Filter
// for Plausible Motion Blur" (I3D 2012), written from the paper. Each pixel takes taps along the
// dominant motion of its tile neighbourhood and weighs every tap by depth and by whose streak
// covers whom:
//   - a tap IN FRONT of the pixel counts if its own streak reaches this far (a moving object
//     smears over the background behind it, past its own silhouette);
//   - a tap BEHIND counts if the pixel's own streak reaches it (the pixel blurs over what is
//     behind it, never pulling a static background forward over a sharp foreground);
//   - two taps moving together blend as one (the cylinder term).
// Odd taps follow the pixel's own motion instead of the neighbourhood's (a pixel next to a fast
// object still streaks along its own direction), and the taps are jittered per pixel so long
// streaks show no stepping. Runs in linear HDR before eye adaptation and bloom, on the display
// image after FSR2's upscale.
//
//   unit 0 (u_currentRender) = scene colour capture
//   unit 1 (u_prep)          = prep buffer (.xy half-streak, .z linear depth, .w weapon flag)
//   unit 2 (u_neighbourMax)  = neighbour-max tiles (.xy dominant half-streak)
//   u_screenCorrection.xy = colour capture NPOT adjust (viewport uv -> _currentRender)
//   u_localParam0 = ( tile width in uv, tile height in uv, aspect w/h, target height in pixels )
//   u_localParam1 = ( tap count, 1 / target width, 1 / target height, 0 )

#include "renderparms.glsl"

SAMPLER_BINDING(0) uniform sampler2D u_currentRender;
SAMPLER_BINDING(1) uniform sampler2D u_prep;
SAMPLER_BINDING(2) uniform sampler2D u_neighbourMax;

VARY(0) in vec2 var_TexCoord;

layout(location = 0) out vec4 fragColor;

const int MB_MAX_TAPS = 32;

vec4 prepAt( vec2 uv ) {
	ivec2 sz = textureSize( u_prep, 0 );
	return texelFetch( u_prep, clamp( ivec2( uv * vec2( sz ) ), ivec2( 0 ), sz - 1 ), 0 );
}

// 1 when depth a is in front of depth b, falling to 0 once a is a little behind it. The
// tolerance grows with distance so a wall's own depth slope never splits it into layers.
float softDepthCompare( float za, float zb ) {
	float extent = 1.0 + 0.02 * min( za, zb );
	return clamp( 1.0 - ( za - zb ) / extent, 0.0, 1.0 );
}

// a streak of half-length len (pixels) covers a point d pixels from its centre: linearly fading
float coneWeight( float d, float len ) {
	return clamp( 1.0 - d / max( len, 1e-4 ), 0.0, 1.0 );
}

// ... or, for two pixels moving together, a flat profile with a soft end
float cylinderWeight( float d, float len ) {
	float x = clamp( ( d - 0.95 * len ) / max( 0.1 * len, 1e-4 ), 0.0, 1.0 );
	return 1.0 - x * x * ( 3.0 - 2.0 * x );
}

// per-pixel jitter in [0,1): interleaved gradient noise (Jimenez 2014). Static per pixel, so a
// still frame stays still.
float tapJitter( vec2 p ) {
	return fract( 52.9829189 * fract( dot( p, vec2( 0.06711056, 0.00583715 ) ) ) );
}

void main() {
	vec2 uv     = var_TexCoord;
	vec2 colAdj = u_screenCorrection.xy;
	vec3 centre = texture( u_currentRender, uv * colAdj ).rgb;

	vec2  tileUv    = u_localParam0.xy;
	float aspect    = u_localParam0.z;
	float pxPerUnit = u_localParam0.w;		// target pixels per view-height unit
	vec2  texel     = u_localParam1.yz;

	ivec2 nSize = textureSize( u_neighbourMax, 0 );
	ivec2 tile  = clamp( ivec2( uv / tileUv ), ivec2( 0 ), nSize - 1 );
	vec2  vN    = texelFetch( u_neighbourMax, tile, 0 ).xy;
	float lenN  = length( vN ) * pxPerUnit;
	if ( lenN < 0.5 ) {
		fragColor = vec4( centre, 1.0 );		// nothing within reach moves: exact passthrough
		return;
	}

	vec4 pX = prepAt( uv );
	if ( pX.w > 0.5 ) {
		fragColor = vec4( centre, 1.0 );		// the view weapon: never blurred
		return;
	}
	float lenX = length( pX.xy ) * pxPerUnit;
	float zX   = pX.z;

	// tap directions (view-height units, both lenN long): the neighbourhood's dominant motion, and
	// this pixel's own motion where it has one
	vec2 dirN = vN;
	vec2 dirX = ( lenX >= 0.5 ) ? pX.xy * ( length( vN ) / length( pX.xy ) ) : vN;
	vec2 toUv = vec2( 1.0 / aspect, 1.0 );

	int   taps   = clamp( int( u_localParam1.x + 0.5 ), 1, MB_MAX_TAPS );
	float jitter = tapJitter( gl_FragCoord.xy ) - 0.5;

	// the pixel itself, weighted by how little it moves (paper: 1 / |V(X)|)
	float wSum = 1.0 / max( lenX, 0.5 );
	vec3  cSum = centre * wSum;

	for ( int i = 0; i < MB_MAX_TAPS; i++ ) {
		if ( i >= taps ) {
			break;
		}
		float t   = mix( -1.0, 1.0, ( float( i ) + jitter + 1.0 ) / float( taps + 1 ) );
		vec2  dir = ( ( i & 1 ) == 0 ) ? dirN : dirX;
		// half a texel in from the view's edge: the capture can be bigger than the view (GitHub #40)
		vec2  suv = clamp( uv + dir * t * toUv, 0.5 * texel, 1.0 - 0.5 * texel );

		vec4 pY = prepAt( suv );
		if ( pY.w > 0.5 ) {
			continue;							// a weapon tap never bleeds into the world
		}
		float lenY = length( pY.xy ) * pxPerUnit;
		float dist = abs( t ) * lenN;

		float front = softDepthCompare( pY.z, zX );		// the tap is in front of this pixel
		float back  = softDepthCompare( zX, pY.z );		// the tap is behind it
		float w = front * coneWeight( dist, lenY )
		        + back  * coneWeight( dist, lenX )
		        + cylinderWeight( dist, lenY ) * cylinderWeight( dist, lenX ) * 2.0;

		cSum += texture( u_currentRender, suv * colAdj ).rgb * w;
		wSum += w;
	}

	fragColor = vec4( cSum / wSum, 1.0 );
}
