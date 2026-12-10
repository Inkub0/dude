// DUDE CRT monitor post-process (r_postCrt). A clean-room simulation of a 1990s
// colour CRT: aperture-grille / shadow-mask / slot-mask phosphor layout plus a
// scanline beam, written from first principles. The phosphor masks and the beam
// profile are generated procedurally here — nothing in this file is copied from
// any third-party CRT shader; only the physics (RGB stripe/triad layout, a
// raised-cosine beam, barrel geometry) is shared, and physics is not copyrightable.
//
// Applied as the OUTERMOST display transform, over the finished, tonemapped LDR
// frame (scene + HUD): on Vulkan it is folded into the HDR-resolve tail (the VK
// scene image is not sampleable in place for a standalone pass); on GL it runs as
// a standalone swap-time pass (RB_RHI_CrtPass). mode 0 is never dispatched, so the
// effect off is bit-identical.

#ifndef DUDE_CRT_GLSL
#define DUDE_CRT_GLSL

// Barrel-distort a 0..1 screen uv around its centre to fake the bulge of a tube.
// curv 0 is the identity — callers skip the warp entirely then, so sampling stays
// bit-identical with curvature off.
vec2 DudeCrtWarp( vec2 uv, float curv ) {
	vec2 c = uv * 2.0 - 1.0;              // -1..1, centre origin
	float r2 = dot( c, c );
	c *= 1.0 + curv * r2;                // push the edges outward
	return c * 0.5 + 0.5;
}

// RGB phosphor-mask weight for one OUTPUT pixel.
//   mode 1 = aperture grille  : continuous vertical RGB stripes (Trinitron / PVM)
//   mode 2 = shadow mask      : RGB columns, alternate rows shifted half a triad
//   mode 3 = slot mask        : aperture stripes broken into staggered slots
// strength blends the mask toward flat white (0 = mask off, 1 = full mask);
// sharp biases the aperture stripe from soft to crisp.
vec3 DudeCrtMask( vec2 outPixel, int mode, float strength, float sharp ) {
	vec3 m;
	if ( mode == 2 ) {
		float row = floor( outPixel.y );
		float shift = mod( row, 2.0 ) * 1.5;
		int col = int( mod( floor( outPixel.x + shift ), 3.0 ) );
		m = ( col == 0 ) ? vec3( 1.0, 0.0, 0.0 )
		  : ( col == 1 ) ? vec3( 0.0, 1.0, 0.0 )
		                 : vec3( 0.0, 0.0, 1.0 );
	} else if ( mode == 3 ) {
		float seg = mod( floor( outPixel.y / 3.0 ), 2.0 ) * 1.5;
		int col = int( mod( floor( outPixel.x + seg ), 3.0 ) );
		m = ( col == 0 ) ? vec3( 1.0, 0.0, 0.0 )
		  : ( col == 1 ) ? vec3( 0.0, 1.0, 0.0 )
		                 : vec3( 0.0, 0.0, 1.0 );
	} else {
		// aperture grille: a soft triangular sub-pixel profile across a 3-wide
		// cell so it does not alias straight back to grey at 1:1
		float phase = mod( outPixel.x, 3.0 );
		vec3 tri = vec3( 1.0 - abs( phase - 0.5 ),
		                 1.0 - abs( phase - 1.5 ),
		                 1.0 - abs( phase - 2.5 ) );
		m = clamp( tri, 0.0, 1.0 );
		m = pow( m, vec3( mix( 0.3, 2.5, clamp( sharp, 0.0, 1.0 ) ) ) );
	}
	// re-normalise so flat white keeps roughly full brightness, then fade the mask
	// toward 1 by (1 - strength)
	m *= 3.0 / max( m.r + m.g + m.b, 0.001 );
	return mix( vec3( 1.0 ), m, clamp( strength, 0.0, 1.0 ) );
}

// Scanline beam weight for one output row. The beam period is a WHOLE number of
// physical display pixels (periodPx, which the backend derives from
// r_postCrtScanlinePixels), so every scanline lands exactly on the pixel grid — no
// beating / bleeding against the panel, at any resolution. A raised cosine centred on
// each line darkens the gaps. strength 0, or a ~1px period, = off.
float DudeCrtScanline( float fragY, float periodPx, float strength ) {
	if ( periodPx < 1.5 || strength <= 0.0 ) {
		return 1.0;
	}
	float f = fract( fragY / periodPx );                       // 0..1 within a scanline
	float beam = 0.5 + 0.5 * cos( ( f - 0.5 ) * 6.2831853 );   // 1 at centre, 0 at edge
	return mix( 1.0, beam, clamp( strength, 0.0, 1.0 ) );
}

// Horizontal beam bleed. A real CRT's electron beam has finite bandwidth, so bright
// content smears sideways along the scan line. This is a 7-tap gaussian blur along X
// only; widthPx is the tap spacing in display pixels, texelX one display pixel in the
// sampler's coordinate space. The caller samples its own source texture (HDR scene on
// VK, the finished frame on GL) so the smear happens in that space.
vec3 DudeCrtHorizBlur( sampler2D src, vec2 coord, float texelX, float widthPx ) {
	vec3 acc = vec3( 0.0 );
	float wsum = 0.0;
	for ( int k = -3; k <= 3; k++ ) {
		float fk = float( k );
		float w = exp( -0.5 * fk * fk / 2.25 );        // gaussian over 7 taps, sigma = 1.5
		acc += texture( src, coord + vec2( fk * widthPx * texelX, 0.0 ) ).rgb * w;
		wsum += w;
	}
	return acc / wsum;
}

// Combine a pixel with its horizontal blur so only the part BRIGHTER than the pixel
// bleeds in: bright colours smear across their darker neighbours, while flat/dark areas
// stay sharp (blur ~= centre -> ~0 added). strength scales the smear.
vec3 DudeCrtBleed( vec3 center, vec3 horizBlur, float strength ) {
	return center + max( horizBlur - center, vec3( 0.0 ) ) * strength;
}

// Full CRT shade of one finished-frame pixel.
//   color    : final display-range RGB at this pixel
//   uv       : 0..1 screen uv (scanline phase + vignette)
//   outPixel : output pixel coordinate, i.e. gl_FragCoord.xy (phosphor mask)
//   p  = u_crtParms  : x mode, y scanline strength, z mask strength,
//                      w scanline period in physical display pixels (whole number)
//   p2 = u_crtParms2 : x curvature (handled by the caller's warp), y vignette,
//                      z brightness boost, w mask sharpness
vec3 DudeCrtShade( vec3 color, vec2 uv, vec2 outPixel, vec4 p, vec4 p2 ) {
	color *= DudeCrtMask( outPixel, int( p.x + 0.5 ), p.z, p2.w );
	color *= DudeCrtScanline( outPixel.y, p.w, p.y );   // p.w = scanline period in physical pixels
	if ( p2.y > 0.0 ) {                            // corner vignette
		vec2 d = uv - 0.5;
		color *= clamp( 1.0 - p2.y * dot( d, d ) * 2.0, 0.0, 1.0 );
	}
	color *= max( p2.z, 0.0 );                     // recover mask/scanline light loss
	return color;
}

#endif // DUDE_CRT_GLSL
