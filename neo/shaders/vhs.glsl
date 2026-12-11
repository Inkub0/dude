// DUDE VHS tape post-process (r_postVhs, docs/vhs-post.md). A clean-room model of a worn
// VHS recording played back on a consumer deck, written from first principles: the NTSC YIQ
// split (the standard's public matrices), the format's luma / colour-under bandwidths, the
// deck's detail enhancement, timebase errors (line jitter, skew, head switching, mistracking)
// and tape wear (snow, dropouts). No third-party VHS shader code was used.
//
// Applied over the finished, tonemapped frame (scene + HUD), BEFORE the CRT monitor: the tape
// is the signal, the CRT displays it. Opt-in; r_postVhs 0 never dispatches it.
//
// All horizontal distances are fractions of the picture width, so the look is the same at any
// display resolution (a tape's bandwidth is a share of the line, not a pixel count). Noise
// changes once per video field (59.94 Hz), whatever the game's frame rate.

#ifndef DUDE_VHS_GLSL
#define DUDE_VHS_GLSL

// integer hash (the "lowbias32" mixer): uniform, no sin() precision trouble at large inputs
uint DudeVhsHashU( uint x ) {
	x ^= x >> 16u;
	x *= 0x7feb352du;
	x ^= x >> 15u;
	x *= 0x846ca68bu;
	x ^= x >> 16u;
	return x;
}

float DudeVhsHash( uint a, uint b, uint c ) {
	return float( DudeVhsHashU( a ^ DudeVhsHashU( b ^ DudeVhsHashU( c ) ) ) ) * ( 1.0 / 4294967296.0 );
}

// smooth 1D value noise in 0..1 (x >= 0)
float DudeVhsNoise1( float x, uint seed ) {
	float i = floor( x );
	float f = x - i;
	f = f * f * ( 3.0 - 2.0 * f );
	uint ii = uint( max( i, 0.0 ) );
	return mix( DudeVhsHash( ii, seed, 7u ), DudeVhsHash( ii + 1u, seed, 7u ), f );
}

// NTSC YIQ (FCC 1953 coefficients)
vec3 DudeVhsToYiq( vec3 c ) {
	return vec3( dot( c, vec3( 0.299, 0.587, 0.114 ) ),
	             dot( c, vec3( 0.596, -0.274, -0.322 ) ),
	             dot( c, vec3( 0.211, -0.523, 0.312 ) ) );
}

vec3 DudeVhsToRgb( vec3 yiq ) {
	return vec3( yiq.x + 0.956 * yiq.y + 0.621 * yiq.z,
	             yiq.x - 0.272 * yiq.y - 0.647 * yiq.z,
	             yiq.x - 1.106 * yiq.y + 1.703 * yiq.z );
}

// one sample of the playback signal: outside the active line the deck outputs black
vec3 DudeVhsFetch( sampler2D src, float x, float y, vec2 corr ) {
	if ( x < 0.0 || x > 1.0 ) {
		return vec3( 0.0 );
	}
	return clamp( texture( src, vec2( x, y ) * corr ).rgb, 0.0, 1.0 );
}

// The VHS picture at one screen position.
//   src  : the finished display-referred frame; sampled at (screen uv * corr)
//   uv   : 0..1 screen uv of the fullscreen quad
//   corr : screen uv -> src uv (the oversized POT copy on GL, 1 on Vulkan)
//   p  = ( on, vertical lines (0 = full resolution), snow noise, tracking errors )
//   p2 = ( dropouts, colour bleed, edge sharpening, saturation )
//   p3 = ( time in seconds, 1 if uv.y = 0 is the TOP of the screen (Vulkan) else 0 (GL), -, - )
vec3 DudeVhs( sampler2D src, vec2 uv, vec2 corr, vec4 p, vec4 p2, vec4 p3 ) {
	float lines      = p.y;
	float noise      = p.z;
	float tracking   = p.w;
	float dropouts   = p2.x;
	float bleed      = p2.y;
	float sharpen    = p2.z;
	float saturation = p2.w;
	float t          = p3.x;
	bool  topDown    = p3.y > 0.5;

	vec2  screenPx = max( vec2( textureSize( src, 0 ) ) * corr, vec2( 1.0 ) );
	float px = 1.0 / screenPx.x;

	uint field = uint( t * 59.94 );		// the tape's noise moves once per video field

	// ---- the signal line this pixel shows (0 = top of the picture)
	float s  = topDown ? uv.y : 1.0 - uv.y;
	float L  = ( lines > 0.0 ) ? lines : screenPx.y;
	float n  = floor( clamp( s, 0.0, 0.99999 ) * L );
	float sc = ( n + 0.5 ) / L;
	uint  ln = uint( n );
	float y  = topDown ? sc : 1.0 - sc;	// the line's centre, back in uv

	// ---- timebase errors: where along the screen this line is drawn
	float dx = 0.0;
	// line-to-line jitter: the deck's timebase never locks exactly
	dx += ( DudeVhsHash( ln, field, 1u ) - 0.5 ) * tracking * 3.0 * px;
	// slow skew: the picture bends a little, drifting over time (tape stretch, tension)
	dx += ( DudeVhsNoise1( sc * 6.0 + t * 0.7, 2u ) - 0.5 ) * tracking * 0.004;
	// head switching: the last lines of every field, where the drum swaps heads, tear sideways
	float hsH = 0.012 + 0.012 * tracking;
	float hs  = clamp( ( sc - ( 1.0 - hsH ) ) / hsH, 0.0, 1.0 );
	dx += hs * hs * ( 0.015 + 0.03 * tracking ) * ( 0.6 + 0.4 * DudeVhsHash( field, 3u, 3u ) );
	// mistracking: a noisy band that rolls slowly down the picture, coming and going
	float bandOn = tracking * smoothstep( 0.35, 0.75, DudeVhsNoise1( t * 0.15, 4u ) );
	float bd = sc - fract( t * 0.06 );
	bd -= floor( bd + 0.5 );			// wrapped distance: the band leaves the bottom, enters the top
	float band = bandOn * exp( -bd * bd / ( 0.0012 + 0.003 * tracking ) );
	dx += band * ( DudeVhsHash( ln, field, 5u ) - 0.3 ) * 0.03;

	float x = uv.x + dx;

	// ---- luma: VHS resolves ~240 TV lines; the deck's detail enhancer then rings on edges
	// (the narrow average minus a wider one, added back: a bright halo beside dark edges and v.v.)
	const float LUMA_STEP = 0.001;
	float yNarrow = 0.0;
	float yWide = 0.0;
	float wN = 0.0;
	for ( int k = -3; k <= 3; k++ ) {
		float fk = float( k );
		float yk = dot( DudeVhsFetch( src, x + fk * LUMA_STEP, y, corr ), vec3( 0.299, 0.587, 0.114 ) );
		float w = exp( -0.5 * fk * fk );
		yNarrow += yk * w;
		wN += w;
		yWide += yk;
	}
	yNarrow /= wN;
	yWide *= 1.0 / 7.0;
	float Y = yNarrow + sharpen * 1.5 * ( yNarrow - yWide );

	// ---- colour: the colour-under carrier keeps ~30 TV lines, smeared wide and lagging the luma
	// (sampled to the LEFT of the pixel, so colour spills to the right of its object)
	float cw    = 0.0025 + 0.0125 * bleed;
	float delay = 0.004 * bleed;
	vec2  iq = vec2( 0.0 );
	float wC = 0.0;
	for ( int k = -4; k <= 4; k++ ) {
		float fk = float( k ) * 0.25;
		float w = 1.0 - 0.75 * abs( fk );
		iq += DudeVhsToYiq( DudeVhsFetch( src, x - delay + fk * cw, y, corr ) ).yz * w;
		wC += w;
	}
	iq /= wC;

	// colour noise: a per-line hue wobble (chroma phase error) and soft blotches along the line
	float ang = ( DudeVhsHash( ln, field, 6u ) - 0.5 ) * 0.35 * noise;
	float ca = cos( ang );
	float sa = sin( ang );
	iq = vec2( iq.x * ca - iq.y * sa, iq.x * sa + iq.y * ca );
	uint lineSeed = DudeVhsHashU( ln * 747796405u + field );
	vec2 blot = vec2( DudeVhsNoise1( max( x, 0.0 ) * 40.0, lineSeed ),
	                  DudeVhsNoise1( max( x, 0.0 ) * 40.0, lineSeed ^ 0x9e3779b9u ) );
	iq += ( blot - 0.5 ) * 0.1 * noise;
	iq *= saturation;

	// ---- snow: fine noise stretched along the line (the head reads ~2 px "grains")
	float g = DudeVhsHash( uint( max( x * screenPx.x * 0.5, 0.0 ) ), ln, field );
	Y += ( g - 0.5 ) * 0.14 * noise;

	// the mistracking band and the head-switch tear are mostly noise, and lose their colour
	float bs = DudeVhsHash( uint( max( x * screenPx.x * 0.25, 0.0 ) ), ln, field ^ 0x5bd1e995u );
	Y += band * ( bs - 0.45 ) * 0.8;
	Y += hs * ( bs - 0.5 ) * 0.5 * ( 0.5 + tracking );
	iq *= 1.0 - 0.7 * max( band, hs );

	// ---- dropouts: shed oxide; the head reads nothing and a short white streak flashes across
	if ( DudeVhsHash( ln, field, 8u ) < dropouts * 0.006 ) {
		float x0  = DudeVhsHash( ln, field, 9u );
		float len = 0.02 + 0.12 * DudeVhsHash( ln, field, 10u );
		float d   = ( uv.x - x0 ) / len;
		float m   = smoothstep( 0.0, 0.08, d ) * ( 1.0 - smoothstep( 0.6, 1.0, d ) );
		Y  = mix( Y, 0.85 + 0.15 * g, m );
		iq *= 1.0 - m;
	}

	// a tape never reaches true black or full white
	Y = Y * 0.93 + 0.035;

	return clamp( DudeVhsToRgb( vec3( Y, iq ) ), 0.0, 1.0 );
}

#endif // DUDE_VHS_GLSL
