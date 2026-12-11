// DUDE motion blur (r_motionBlur, docs/motion-blur.md), passes 2-4 of 5: the dominant motion per
// tile and per tile neighbourhood. A pixel's blur can reach as far as the longest half-streak
// (r_motionBlurMaxRadius), and the tile edge is that ceiling, so the 3x3 tiles around a pixel
// hold every streak that can cross it - including a moving object's streak spilling out over
// the static background next to it, which a per-pixel blur could never produce.
//
//   mode 0: the longest vector along one tile's span of a ROW (prep buffer -> tilesX x viewH)
//   mode 1: the longest vector along one tile's span of a COLUMN (row result -> tilesX x tilesY)
//   mode 2: the longest vector of the 3x3 tiles around each tile (tile max -> neighbour max)
//
//   unit 0 (u_input) = the previous stage (RGBA16F; .xy = half-streak vector, view-height units)
//   u_localParam0 = ( mode, tile span in input texels along the reduced axis, 0, 0 )
//   u_localParam1 = ( output width, output height, 0, 0 )
//
// Every image is read with texelFetch at the texel its var_TexCoord addresses, the convention the
// pass wrote it with, so no filtering ever blends two vectors.

#include "renderparms.glsl"

SAMPLER_BINDING(0) uniform sampler2D u_input;

VARY(0) in vec2 var_TexCoord;

layout(location = 0) out vec4 fragColor;

const int MB_MAX_SPAN = 512;		// loop guard: a tile is 5% of the view height (<= 108 texels at 4K)

void main() {
	int   mode    = int( u_localParam0.x + 0.5 );
	float span    = u_localParam0.y;
	ivec2 outSize = ivec2( u_localParam1.xy + 0.5 );
	ivec2 inSize  = textureSize( u_input, 0 );
	ivec2 o       = clamp( ivec2( var_TexCoord * vec2( outSize ) ), ivec2( 0 ), outSize - 1 );

	vec2  best    = vec2( 0.0 );
	float bestLen = 0.0;

	if ( mode == 2 ) {
		for ( int dy = -1; dy <= 1; dy++ ) {
			for ( int dx = -1; dx <= 1; dx++ ) {
				ivec2 p = o + ivec2( dx, dy );
				if ( any( lessThan( p, ivec2( 0 ) ) ) || any( greaterThanEqual( p, inSize ) ) ) {
					continue;
				}
				vec2  v = texelFetch( u_input, p, 0 ).xy;
				float l = dot( v, v );
				if ( l > bestLen ) { bestLen = l; best = v; }
			}
		}
	} else {
		int axisSize = ( mode == 0 ) ? inSize.x : inSize.y;
		int i0 = int( floor( float( mode == 0 ? o.x : o.y ) * span ) );
		int i1 = int( floor( float( ( mode == 0 ? o.x : o.y ) + 1 ) * span ) );
		i1 = min( max( i1, i0 + 1 ), axisSize );
		i0 = min( i0, axisSize - 1 );
		for ( int k = 0; k < MB_MAX_SPAN; k++ ) {
			int i = i0 + k;
			if ( i >= i1 ) {
				break;
			}
			ivec2 p = ( mode == 0 ) ? ivec2( i, min( o.y, inSize.y - 1 ) ) : ivec2( min( o.x, inSize.x - 1 ), i );
			vec2  v = texelFetch( u_input, p, 0 ).xy;
			float l = dot( v, v );
			if ( l > bestLen ) { bestLen = l; best = v; }
		}
	}

	fragColor = vec4( best, 0.0, 0.0 );
}
