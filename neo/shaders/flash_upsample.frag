// DUDE weapon-light bounce, step 3 (r_rtFlashBounceRes > 1): JOINT-BILATERAL UPSAMPLE of the low-res gather to the gather grid
// (docs/rtx-restir-di.md "Weapon-light bounce"). Both tiers: the gathers (restir_di_flashbounce.frag, rtgi_flashbounce.frag) ran
// at 1/F per axis, each low pixel k shading the full-grid pixel c_k = k F + floor( F / 2 ) (its centre); this pass rebuilds every
// full-grid pixel from the 2 x 2 low pixels round it, each weighted by bilinear distance x depth likeness x normal likeness at
// c_k vs here (rtgi_apply.frag's bilateral weights), so the bounce never crosses a silhouette or a crease. The bounce is very
// low-frequency, so 1/16 of the pixels lose next to nothing; the gather cost falls by the same 1/16.
//
// Units: 0 = the gather's depth, 1 = the normal buffer (both full res, read NEAREST as diSurfaceAt), 2 / 3 = the low-res
// gather's att0 / att2 (SH0 / SH1; the RT tier leaves att2 0). Target = the RTGI MRT at the gather grid (att0, -, att2).
// Uniforms: the gather's own mapping (u_screenCorrection = 1 / grid, u_depthTexRecip, the depth consts) plus
//   u_clipPlane = ( F, low width, low height, - )

#include "renderparms.glsl"

SAMPLER_BINDING(0) uniform sampler2D u_currentDepth;
SAMPLER_BINDING(1) uniform sampler2D u_normalBuffer;
SAMPLER_BINDING(2) uniform sampler2D u_lowSh0;
SAMPLER_BINDING(3) uniform sampler2D u_lowSh1;

VARY(0) in vec2 var_TexCoord;

layout(location = 0) out vec4 outSh0;
layout(location = 1) out vec4 outUnused;
layout(location = 2) out vec4 outSh1;

#define depth_consts DUDE_DEPTH_CONSTS()

float rawAt( vec2 sfrag ) {
	const ivec2 dsz = textureSize( u_currentDepth, 0 );
	return texelFetch( u_currentDepth, clamp( ivec2( floor( sfrag * u_depthTexRecip.xy * vec2( dsz ) ) ), ivec2( 0 ), dsz - 1 ), 0 ).x;
}
vec4 normalAt( vec2 sfrag ) {
	const ivec2 nsz = textureSize( u_normalBuffer, 0 );
	return texelFetch( u_normalBuffer, clamp( ivec2( floor( sfrag * u_screenCorrection.xy * vec2( nsz ) ) ), ivec2( 0 ), nsz - 1 ), 0 );
}
float linDepth( float raw ) { return -1.0 / ( min( raw, 0.9994 ) * depth_consts.x + depth_consts.y ); }

void main() {
	outSh0 = vec4( 0.0 );	outUnused = vec4( 0.0 );	outSh1 = vec4( 0.0 );
	const float F    = max( floor( u_clipPlane.x + 0.5 ), 1.0 );
	const ivec2 lowN = ivec2( max( u_clipPlane.yz, vec2( 1.0 ) ) );
	const vec2  grid = 1.0 / u_screenCorrection.xy;
	const vec2  p    = gl_FragCoord.xy;
	const float raw  = rawAt( p );
	if ( raw >= 0.9994 ) { return; }					// sky
	const vec4  nt0  = normalAt( p );
	if ( nt0.a < 0.5 ) { return; }						// the view weapon (the gathers skip it)
	const float d0   = linDepth( raw );
	const vec3  n0   = nt0.xyz * 2.0 - 1.0;
	const float half_ = floor( F * 0.5 );

	// the low pixel whose sample sits at or before p, and the bilinear position between it and the next
	const vec2  f  = ( p - ( half_ + 0.5 ) ) / F;
	const vec2  kb = floor( f );
	const vec2  fr = f - kb;
	vec3  s0 = vec3( 0.0 ), s1 = vec3( 0.0 );
	float ws = 0.0;
	vec3  b0 = vec3( 0.0 ), b1 = vec3( 0.0 );			// the best-matching tap, for a pixel no tap resembles
	float bw = -1.0;
	for ( int q = 0; q < 4; q++ ) {
		const ivec2 o  = ivec2( q & 1, q >> 1 );
		const ivec2 k  = clamp( ivec2( kb ) + o, ivec2( 0 ), lowN - 1 );
		const vec2  ck = min( vec2( k ) * F + half_ + 0.5, grid - 0.5 );	// the full-grid pixel that low pixel shaded
		const float rk = rawAt( ck );
		const vec4  nk = normalAt( ck );
		if ( rk >= 0.9994 || nk.a < 0.5 ) { continue; }	// that tap shaded sky / the weapon: nothing of this surface
		const float dw = exp( -abs( d0 - linDepth( rk ) ) / max( d0, 1.0 ) * 24.0 );
		const float nw = pow( max( dot( n0, nk.xyz * 2.0 - 1.0 ), 0.0 ), 8.0 );
		const float bl = ( ( o.x == 1 ) ? fr.x : 1.0 - fr.x ) * ( ( o.y == 1 ) ? fr.y : 1.0 - fr.y );
		const vec3  t0 = texelFetch( u_lowSh0, k, 0 ).rgb;
		const vec3  t1 = texelFetch( u_lowSh1, k, 0 ).xyz;
		const float w  = bl * dw * nw;
		s0 += t0 * w;	s1 += t1 * w;	ws += w;
		if ( dw * nw > bw ) { bw = dw * nw;	b0 = t0;	b1 = t1; }
	}
	if ( ws > 1e-4 ) {
		outSh0 = vec4( s0 / ws, 0.0 );
		outSh1 = vec4( s1 / ws, 0.0 );
	} else if ( bw > 0.0 ) {
		outSh0 = vec4( b0, 0.0 );
		outSh1 = vec4( b1, 0.0 );
	}
}
