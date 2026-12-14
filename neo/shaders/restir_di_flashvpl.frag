// DUDE weapon-light bounce, step 1 of 2: the VIRTUAL POINT LIGHTS (r_rtFlashBounce, docs/rtx-restir-di.md "Weapon-light bounce").
//
// The first-person weapon lights (the flashlight, a muzzle flash) stay on the forward path under ReSTIR DI because they change
// every frame, and their GI bounce is skipped (rtgi_bounce.glsl skipForwardLights): a bounce that went through the denoiser
// history would trail behind the beam. This pass and restir_di_flashbounce.frag rebuild that bounce EVERY FRAME with no random
// sampling at all (instant radiosity): a FIXED grid of rays from each weapon light finds the spots it lights - one virtual
// point light (VPL) per ray - and the second pass sums every VPL's light at every pixel analytically. Deterministic, so there is
// no noise to denoise and no history to lag: the bounce follows the beam the frame it moves.
//
// One fragment per VPL slot. Target = a fixed 32 x 64 dummy (nothing is written to it): x = grid column i, y = slot * 32 + grid
// row j, so the target never changes size with r_rtFlashBounceGrid (no buffer or target re-creation mid-frame). Slots outside
// the N x N grid or past the light count early-out.
//
// The ray grid lives in the LIGHT's own space, so it moves rigidly with the light: as the beam sweeps, every VPL slides over the
// geometry instead of flickering between random spots.
//   - a PROJECTED light (the flashlight): the grid is the light's (s, t) texture square. The direction through (s, t) is the
//     line where its two projection planes S - s Q and T - t Q meet (both contain the apex), and the solid angle of the cell is
//     |du/ds x du/dt| / N^2 (central differences of the unit direction).
//   - a POINT light (a muzzle flash): a Fibonacci sphere of N x N directions, 4 pi / N^2 each. Its light box clips them (atten).
//
// Each VPL record (12 floats, the bounce pass reads the same layout):
//   [0..2] hit position (world)   [3] its patch area A = solid angle * r^2 / cos(angle at the hit) - the surface the ray stands for
//   [4..6] hit normal, facing the light   [7] 1 = valid, 0 = none (miss / unlit / unshadeable)
//   [8..10] Li = the light the hit sends on, in the GI bounce's units: albedo(H) * colour * atten * cos * r_rtgiLightScale -
//           rtgi_bounce.glsl's Li exactly (Doom's convention, no 1/pi). Li * A = albedo * colour * atten * solid angle * r^2,
//           finite at any angle (the same floored cosine scales both)   [11] unused
// The receiver side (cosines, distance, the bounce's fog / intensity / demodulation) is restir_di_flashbounce.frag's.
//
// HAZE VPLs (r_rtFlashBounceHaze): the beam seen in the volumetric haze also scatters light onto the surfaces round
// it. Every 2 x 2 block of the grid (its even (i, j) cell's ray) drops FLASH_HAZE_K point lights along the ray, inside the haze,
// up to the hit (or the light's reach) and r_volMaxDist. A segment of length dt at distance t scatters the flux it carries,
// E * omega_block * t^2 * sigma_s * dt (E = colour * atten, the irradiance across the beam in Doom's units), with the haze's own
// Henyey-Greenstein phase: at a receiver, E_P = flux * phase / (4 pi) * cos / d^2. Records live in their own region (after the
// surface VPLs, FLASH_HAZE_BASE): [0..2] position, [3] softening radius^2 (the segment's own size), [4..6] the beam direction,
// [7] 2 = valid haze VPL, [8..10] W = flux / 4 (the gathers' 1/pi makes it flux / (4 pi)), [11] the anisotropy g.
// The sample points sit on the ray before its hit, so the light sees them (no shadow ray). Off (u_parallaxParms2.w = 0): the
// gathers never read the region.
//
// Inputs: the ReSTIR DI gather's uniform packing (RB_RHI_ReStirDIGatherParms, restir_di.frag header) - u_color.xy the light
// buffer, u_rtParms.xy the TLAS, u_particleRadius.xy the geometry table, u_windowCoord.w the light textures, u_pbrParms.w the
// bounce light scale - plus
//   u_clipPlane     = ( VPL buffer address lo, hi (bit-cast), grid side N, light count 0..2 )
//   u_parallaxParms2 = ( row of light 0, row of light 1 (bit-cast uints), -, haze coefficient: sigma_s * the haze strengths, 0 = off )
//   u_pbrParms.xy    = ( r_volMaxDist, r_volAnisotropy ) - this pass's own copy of the uniforms (the gathers never see them)

#extension GL_EXT_ray_query : require
#extension GL_EXT_buffer_reference_uvec2 : require
#extension GL_EXT_nonuniform_qualifier : require

#include "renderparms.glsl"
#include "rt_light_eval.glsl"

SAMPLER_BINDING(0) uniform sampler2D u_currentDepth;	// bound so the set is complete (rtgi_bounce.glsl's neighbours expect it); unused

VARY(0) in vec2 var_TexCoord;

layout(location = 0) out vec4 fragColor;				// the dummy target

#include "rt_light_tex.glsl"
#include "rt_hash_grid.glsl"
#include "rtgi_cache.glsl"
#include "rtgi_light_grid.glsl"
// GeoTable / GeoDesc / VertRef / IdxRef: the hit fetch below is the bounce's
#include "rtgi_bounce.glsl"

layout(buffer_reference, std430, buffer_reference_align = 4) buffer FlashVplBuf { float v[]; };
const uint FLASH_VPL_FLOATS = 12u;						// MUST match restir_di_flashbounce.frag
const uint FLASH_VPL_SLOT   = 1024u;					// VPLs per light slot (32 x 32, the largest grid)
const uint FLASH_HAZE_BASE  = 2048u;					// haze records follow the surface ones: slot * 1024 + ( bj * 16 + bi ) * K + k
const uint FLASH_HAZE_K     = 4u;						// haze VPLs per block ray (MUST match both gathers)

// the unit direction through (s, t) of a projected light (see the header); 0 = degenerate
vec3 flashProjDir( RtLights lights, uint li, vec2 st ) {
	const vec3 S = lights.l[ li ].projS.xyz;
	const vec3 T = lights.l[ li ].projT.xyz;
	const vec3 Q = lights.l[ li ].projQ.xyz;
	vec3 d = cross( S - st.x * Q, T - st.y * Q );
	const float l2 = dot( d, d );
	if ( !( l2 > 1e-20 ) ) { return vec3( 0.0 ); }
	d *= inversesqrt( l2 );
	return ( dot( d, Q ) < 0.0 ) ? -d : d;				// in front of the apex: q grows along the ray
}

void storeVpl( FlashVplBuf b, uint o, vec3 p, float A, vec3 n, float valid, vec3 Li ) {
	b.v[ o + 0u ] = p.x;	b.v[ o + 1u ] = p.y;	b.v[ o + 2u ] = p.z;	b.v[ o + 3u ] = A;
	b.v[ o + 4u ] = n.x;	b.v[ o + 5u ] = n.y;	b.v[ o + 6u ] = n.z;	b.v[ o + 7u ] = valid;
	b.v[ o + 8u ] = Li.x;	b.v[ o + 9u ] = Li.y;	b.v[ o + 10u ] = Li.z;	b.v[ o + 11u ] = 0.0;
}

void main() {
	fragColor = vec4( 0.0 );
	const uvec2 ba = floatBitsToUint( u_clipPlane.xy );
	if ( ( ba.x | ba.y ) == 0u ) { return; }
	const uint N     = uint( u_clipPlane.z + 0.5 );
	const uint nSlot = uint( u_clipPlane.w + 0.5 );
	const uvec2 f    = uvec2( gl_FragCoord.xy );
	const uint i     = f.x;
	const uint slot  = f.y >> 5u;
	const uint j     = f.y & 31u;
	if ( i >= N || j >= N || slot >= 2u ) { return; }
	FlashVplBuf b = FlashVplBuf( ba );
	const uint o = ( slot * FLASH_VPL_SLOT + j * 32u + i ) * FLASH_VPL_FLOATS;
	storeVpl( b, o, vec3( 0.0 ), 0.0, vec3( 0.0, 0.0, 1.0 ), 0.0, vec3( 0.0 ) );		// none, unless the ray below lands
	// this cell's haze records, when it leads a 2 x 2 block
	const bool hazeLead = u_parallaxParms2.w > 0.0 && ( i & 1u ) == 0u && ( j & 1u ) == 0u;
	const uint oh = ( FLASH_HAZE_BASE + slot * FLASH_VPL_SLOT + ( ( j >> 1u ) * 16u + ( i >> 1u ) ) * FLASH_HAZE_K ) * FLASH_VPL_FLOATS;
	if ( hazeLead ) {
		for ( uint k = 0u; k < FLASH_HAZE_K; k++ ) {
			storeVpl( b, oh + k * FLASH_VPL_FLOATS, vec3( 0.0 ), 0.0, vec3( 0.0, 0.0, 1.0 ), 0.0, vec3( 0.0 ) );
		}
	}
	if ( slot >= nSlot ) { return; }

	const uvec2 tlas = uvec2( floatBitsToUint( u_rtParms.x ), floatBitsToUint( u_rtParms.y ) );
	if ( ( tlas.x | tlas.y ) == 0u ) { return; }
	RtLights lights = RtLights( uvec2( floatBitsToUint( u_color.x ), floatBitsToUint( u_color.y ) ) );
	const uint li     = floatBitsToUint( ( slot == 0u ) ? u_parallaxParms2.x : u_parallaxParms2.y );
	const uint lflags = lights.l[ li ].flags;
	const vec3 lpos   = lights.l[ li ].pos;

	// this slot's direction + the solid angle it stands for
	vec3  dir;
	float omega;
	const float invN = 1.0 / float( N );
	if ( ( lflags & DUDE_LIGHT_PROJECTED ) != 0u ) {
		const vec2  st = ( vec2( float( i ), float( j ) ) + 0.5 ) * invN;
		const float h  = 0.25 * invN;					// central differences inside the cell
		dir = flashProjDir( lights, li, st );
		const vec3 ds = flashProjDir( lights, li, st + vec2( h, 0.0 ) ) - flashProjDir( lights, li, st - vec2( h, 0.0 ) );
		const vec3 dt = flashProjDir( lights, li, st + vec2( 0.0, h ) ) - flashProjDir( lights, li, st - vec2( 0.0, h ) );
		omega = length( cross( ds, dt ) ) / ( 4.0 * h * h ) * invN * invN;	// |du/ds x du/dt| * cell area
	} else {
		// Fibonacci sphere: k-th of M points, z uniform in (-1, 1), golden-angle longitude
		const float M = float( N * N );
		const float k = float( j * N + i ) + 0.5;
		const float z = 1.0 - 2.0 * k / M;
		const float r = sqrt( max( 1.0 - z * z, 0.0 ) );
		const float phi = 2.39996322973 * k;
		dir   = vec3( r * cos( phi ), r * sin( phi ), z );
		omega = 12.5663706144 / M;
	}
	if ( !( dot( dir, dir ) > 0.5 ) || !( omega > 0.0 ) ) { return; }

	// the ray, from the light (the bounce's solid mask: skip perforated-caster 0x02 and view-hidden 0x04 instances - the
	// player's own body and weapon never catch their own light)
	const float reach = max( lights.l[ li ].cull.w * 2.0, 64.0 );
	rayQueryEXT rq;
	dudeRayQueryInit( rq, accelerationStructureEXT( tlas ), gl_RayFlagsOpaqueEXT, 0xF9u, lpos, 1.0, dir, reach );
	while ( rayQueryProceedEXT( rq ) ) { }
	const bool rayHit = rayQueryGetIntersectionTypeEXT( rq, true ) == gl_RayQueryCommittedIntersectionTriangleEXT;

	// the haze along the ray (a miss still crosses haze, up to the light's reach)
	if ( hazeLead ) {
		const float tEnd = min( rayHit ? rayQueryGetIntersectionTEXT( rq, true ) : reach, u_pbrParms.x );
		const float t0   = 1.0;
		if ( tEnd > t0 ) {
			const float cells  = float( ( min( i + 2u, N ) - i ) * ( min( j + 2u, N ) - j ) );
			const float omegaB = omega * cells;				// the block's solid angle
			const float dt     = ( tEnd - t0 ) / float( FLASH_HAZE_K );
			const vec3  lcol   = lights.l[ li ].color * ( u_pbrParms.w * u_parallaxParms2.w );
			for ( uint k = 0u; k < FLASH_HAZE_K; k++ ) {
				const float t = t0 + ( float( k ) + 0.5 ) * dt;
				const vec3  x = lpos + dir * t;
				const vec3  atten = ( u_windowCoord.w > 0.5 )
					? dudeLightAttenTex( lights, li, x, t, lflags, true, false, 0.0 )
					: vec3( dudeLightAtten( lights, li, x, t, lflags, true, false ) );
				const vec3  W = lcol * atten * ( omegaB * t * t * dt * 0.25 );
				if ( !( W.r + W.g + W.b > 0.0 ) ) { continue; }
				storeVpl( b, oh + k * FLASH_VPL_FLOATS, x, 0.25 * dt * dt + omegaB * t * t, dir, 2.0, W );
				b.v[ oh + k * FLASH_VPL_FLOATS + 11u ] = u_pbrParms.y;
			}
		}
	}

	if ( !rayHit ) { return; }
	const float thit = rayQueryGetIntersectionTEXT( rq, true );

	// the hit surface: the bounce's own fetch (rtgi_bounce.glsl rtgiTraceBounce) - geometry-table row, interpolated normal + st,
	// the bindless diffuse (else the material's average colour)
	const uint ci = uint( rayQueryGetIntersectionInstanceCustomIndexEXT( rq, true ) );
	const uint gi = uint( rayQueryGetIntersectionGeometryIndexEXT( rq, true ) );
	GeoTable table = GeoTable( uvec2( floatBitsToUint( u_particleRadius.x ), floatBitsToUint( u_particleRadius.y ) ) );
	GeoDesc g = table.d[ ci + gi ];
	if ( ( g.flags & 1u ) == 0u ) { return; }			// no-attribute row (a mover / prop not yet shadeable)
	const uint  prim = uint( rayQueryGetIntersectionPrimitiveIndexEXT( rq, true ) );
	const vec2  bc   = rayQueryGetIntersectionBarycentricsEXT( rq, true );
	const mat4x3 o2w = rayQueryGetIntersectionObjectToWorldEXT( rq, true );
	const uint s  = g.stride >> 2u;
	const uint p3 = 3u * prim;
	const uint b0 = g.ib.i[ p3 + 0u ] * s;
	const uint b1 = g.ib.i[ p3 + 1u ] * s;
	const uint b2 = g.ib.i[ p3 + 2u ] * s;
	const float w0 = 1.0 - bc.x - bc.y;
	const vec3 n0 = vec3( uintBitsToFloat( g.vb.w[ b0 + 5u ] ), uintBitsToFloat( g.vb.w[ b0 + 6u ] ), uintBitsToFloat( g.vb.w[ b0 + 7u ] ) );
	const vec3 n1 = vec3( uintBitsToFloat( g.vb.w[ b1 + 5u ] ), uintBitsToFloat( g.vb.w[ b1 + 6u ] ), uintBitsToFloat( g.vb.w[ b1 + 7u ] ) );
	const vec3 n2 = vec3( uintBitsToFloat( g.vb.w[ b2 + 5u ] ), uintBitsToFloat( g.vb.w[ b2 + 6u ] ), uintBitsToFloat( g.vb.w[ b2 + 7u ] ) );
	vec3 hitN = normalize( mat3( o2w ) * ( w0 * n0 + bc.x * n1 + bc.y * n2 ) );
	const vec2 st0 = vec2( uintBitsToFloat( g.vb.w[ b0 + 3u ] ), uintBitsToFloat( g.vb.w[ b0 + 4u ] ) );
	const vec2 st1 = vec2( uintBitsToFloat( g.vb.w[ b1 + 3u ] ), uintBitsToFloat( g.vb.w[ b1 + 4u ] ) );
	const vec2 st2 = vec2( uintBitsToFloat( g.vb.w[ b2 + 3u ] ), uintBitsToFloat( g.vb.w[ b2 + 4u ] ) );
	const vec2 hitST = w0 * st0 + bc.x * st1 + bc.y * st2;
	if ( dot( hitN, dir ) > 0.0 ) { hitN = -hitN; }		// face the light (a single-sided wall seen from behind)
	const vec3 hitW = lpos + dir * thit;
	const vec4 bcol = unpackUnorm4x8( g.baseColor );
	const vec3 albedo = ( g.texIndex != 0u ) ? textureLod( u_rtTextures[ nonuniformEXT( g.texIndex - 1u ) ], hitST, 0.0 ).rgb : bcol.rgb;

	// the light at the hit, exactly as the bounce lights a hit (rtgi_bounce.glsl): colour * cookie * falloff, the projection
	// volume gating it. No shadow ray: the hit IS the first surface the light meets.
	const float cosL = -dot( hitN, dir );				// the cosine at the hit
	if ( !( cosL > 0.0 ) ) { return; }
	const vec3 atten = ( u_windowCoord.w > 0.5 )
		? dudeLightAttenTex( lights, li, hitW, thit, lflags, true, false, 0.0 )
		: vec3( dudeLightAtten( lights, li, hitW, thit, lflags, true, false ) );
	const vec3 Lnc = albedo * lights.l[ li ].color * atten * u_pbrParms.w;		// the bounce's Li before the hit's cosine
	if ( !( Lnc.r + Lnc.g + Lnc.b > 0.0 ) ) { return; }
	// the patch the ray stands for: omega * r^2 / cos. The cosine is floored for BOTH factors: at grazing the patch stretches
	// without bound but the light it sends does not, so Li * A stays Lnc * omega * r^2 exactly and the area stays finite for
	// the receiver's distance clamp.
	const float cosF = max( cosL, 0.1 );
	storeVpl( b, o, hitW + hitN * 0.5, omega * thit * thit / cosF, hitN, 1.0, Lnc * cosF );
}
