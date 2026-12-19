// DUDE weapon-light bounce: the GATHER both tiers share (r_rtFlashBounce, docs/rtx-restir-di.md "Weapon-light bounce").
// restir_di_flashbounce.frag (Path Tracing) and rtgi_flashbounce.frag (RT tier) rebuild their pixel, then call flashGather here.
//
// The VPL buffer (restir_di_flashvpl.frag writes it), 12 floats per record:
//   [0, 2048)     surface VPLs: slot * 1024 + j * 32 + i   - pos, A, normal, valid (1), Li, -
//   [2048, 4096)  haze VPLs:    2048 + slot * 1024 + ( bj * 16 + bi ) * K + k   - pos, s^2, beam dir, valid (2), W, g
//
// Every VPL is summed at every gather pixel (the same records for every pixel: uniform, broadcast buffer reads). The cost is
// held down by the gather's resolution instead (r_rtFlashBounceRes + flash_upsample.frag). A cluster tree (lightcuts-style)
// was tried and dropped 12-14: the receivers that matter sit inside the lit spot, next to the VPLs, so few nodes merged, a haze
// node spans its rays' whole length and never merged, and the per-pixel walks lost the uniform reads (13.2 ms vs ~12 ms for
// this plain sum at full res, plus 0.6 ms to build the tree).
//
// Callers: N = grid side, nSlot = lights (<= 2), haze = the haze region is live, P / Nw = the receiver (world), Ng = its
// GEOMETRIC normal (flashGeomNormal; vec3( 0 ) = none), lumW = the per-pixel weights its SH1 luminance uses (vec3( 0 ) when the
// caller keeps none). Returns the UNSCALED sum: the callers apply 1 / pi and their own scales. sh += L * dot( contribution, lumW ).
//
// GEOMETRIC FACING (2026-12-14): Nw is the G-buffer's BUMPED normal and the gather has no VPL-to-receiver visibility, so a face
// turned edge-on or away from the lit spot still caught the bounce wherever its bumps tilted toward it - cloudy blotches shaped
// like the normal map, switching on and off as a sway moved the spot across the face's plane (the door frames in alphalabs,
// both tiers). The direct light never shows it: its shadow ray hits the face it starts on. Each VPL is now faded by the
// receiver's geometric facing, saturate( 4 * Ng.L ): zero from behind the plane, full from ~15 degrees in front, so the
// cut-off is a ramp rather than a switch. The bump normal still shades within that.

layout(buffer_reference, std430, buffer_reference_align = 4) readonly buffer FlashVplIn { float v[]; };
const uint FLASH_VPL_FLOATS = 12u;						// MUST match restir_di_flashvpl.frag
const uint FLASH_VPL_SLOT   = 1024u;
const uint FLASH_HAZE_BASE  = 2048u;
const uint FLASH_HAZE_K     = 4u;


// the receiver's geometric normal from its own world point P and its four screen neighbours (left / right / down / up): per
// axis the neighbour nearer P (a silhouette's far side is ignored), facing the eye. vec3( 0 ) when degenerate.
vec3 flashGeomNormal( vec3 P, vec3 Pl, vec3 Pr, vec3 Pd, vec3 Pu, vec3 eye ) {
	const vec3 a = P - Pl, b = Pr - P, c = P - Pd, e = Pu - P;
	const vec3 dx = ( dot( a, a ) < dot( b, b ) ) ? a : b;
	const vec3 dy = ( dot( c, c ) < dot( e, e ) ) ? c : e;
	vec3 n = cross( dx, dy );
	const float l2 = dot( n, n );
	if ( !( l2 > 1e-12 ) ) { return vec3( 0.0 ); }
	n *= inversesqrt( l2 );
	return ( dot( n, eye - P ) < 0.0 ) ? -n : n;
}

// the geometric-facing fade (header): 1 when the caller has no Ng
float flashFacing( vec3 Ng, vec3 L ) {
	return ( dot( Ng, Ng ) > 0.5 ) ? clamp( 4.0 * dot( Ng, L ), 0.0, 1.0 ) : 1.0;
}

// one surface VPL: (Li A) * cos_receiver * cos_vpl / ( d^2 + soft ), faded by the geometric facing
void flashEvalSurf( vec3 x, vec3 n, float soft, vec3 F, vec3 P, vec3 Nw, vec3 Ng, float w, vec3 lumW, inout vec3 rad, inout vec3 sh ) {
	const vec3  v  = x - P;
	const float d2 = dot( v, v );
	if ( !( d2 > 1e-4 ) ) { return; }
	const vec3  L  = v * inversesqrt( d2 );
	const float cp = dot( Nw, L ) * flashFacing( Ng, L );
	if ( !( cp > 0.0 ) ) { return; }					// behind the receiver
	const float cv = -dot( n, L );
	if ( !( cv > 0.0 ) ) { return; }					// the VPL faces away
	const vec3  c  = F * ( w * cp * cv / ( d2 + soft ) );
	rad += c;
	sh  += L * dot( c, lumW );
}

// one haze VPL: W * cos_receiver * phase / ( d^2 + s^2 ) - the haze's Henyey-Greenstein phase toward the receiver,
// normalized so isotropic = 1 (vol_scatter.glsl)
void flashEvalHaze( vec3 x, vec3 bd, float soft, vec3 W, float g, vec3 P, vec3 Nw, vec3 Ng, float w, vec3 lumW, inout vec3 rad, inout vec3 sh ) {
	const vec3  v  = x - P;
	const float d2 = dot( v, v );
	if ( !( d2 > 1e-4 ) ) { return; }
	const vec3  L  = v * inversesqrt( d2 );
	const float cp = dot( Nw, L ) * flashFacing( Ng, L );
	if ( !( cp > 0.0 ) ) { return; }
	const float g2 = g * g;
	const float hd = max( 1.0 + g2 + 2.0 * g * dot( bd, L ), 1e-4 );	// cos theta = dot( beam, x -> P ) = -dot( bd, L )
	const float ph = ( 1.0 - g2 ) / ( hd * sqrt( hd ) );
	const vec3  c  = W * ( w * cp * ph / ( d2 + soft ) );
	rad += c;
	sh  += L * dot( c, lumW );
}

vec3 flashRec3( FlashVplIn b, uint o ) { return vec3( b.v[ o ], b.v[ o + 1u ], b.v[ o + 2u ] ); }

void flashLeafSurf( FlashVplIn b, uint o, vec3 P, vec3 Nw, vec3 Ng, float w, vec3 lumW, inout vec3 rad, inout vec3 sh ) {
	if ( b.v[ o + 7u ] < 0.5 ) { return; }
	const float A = b.v[ o + 3u ];
	flashEvalSurf( flashRec3( b, o ), flashRec3( b, o + 4u ), A * 0.31830988618, flashRec3( b, o + 8u ) * A, P, Nw, Ng, w, lumW, rad, sh );
}

void flashLeafHaze( FlashVplIn b, uint o, vec3 P, vec3 Nw, vec3 Ng, float w, vec3 lumW, inout vec3 rad, inout vec3 sh ) {
	if ( b.v[ o + 7u ] < 1.5 ) { return; }
	flashEvalHaze( flashRec3( b, o ), flashRec3( b, o + 4u ), b.v[ o + 3u ], flashRec3( b, o + 8u ), b.v[ o + 11u ], P, Nw, Ng, w, lumW, rad, sh );
}

// the sum over every VPL
void flashGather( FlashVplIn b, uint N, uint nSlot, bool haze, vec3 P, vec3 Nw, vec3 Ng, vec3 lumW, inout vec3 rad, inout vec3 sh ) {
	for ( uint slot = 0u; slot < nSlot; slot++ ) {
		for ( uint j = 0u; j < N; j++ ) {
			for ( uint i = 0u; i < N; i++ ) {
				flashLeafSurf( b, ( slot * FLASH_VPL_SLOT + j * 32u + i ) * FLASH_VPL_FLOATS, P, Nw, Ng, 1.0, lumW, rad, sh );
			}
		}
		if ( haze ) {
			const uint M = ( N + 1u ) >> 1u;
			for ( uint q = 0u; q < M * M; q++ ) {
				const uint bo = ( FLASH_HAZE_BASE + slot * FLASH_VPL_SLOT + ( ( q / M ) * 16u + ( q % M ) ) * FLASH_HAZE_K ) * FLASH_VPL_FLOATS;
				for ( uint k = 0u; k < FLASH_HAZE_K; k++ ) {
					flashLeafHaze( b, bo + k * FLASH_VPL_FLOATS, P, Nw, Ng, 1.0, lumW, rad, sh );
				}
			}
		}
	}
}
