// DUDE ReSTIR DI: the first-person weapon lights' DIRECT light (the flashlight, a muzzle flash), shaded per pixel on Path
// Tracing (r_rtReStirDIFlashDirect, docs/rtx-restir-di.md "Weapon-light direct term").
//
// Why a pass of its own: DI keeps these lights out of its reservoirs (DUDE_LIGHT_DIFORWARD, r_rtReStirDIDynamicForward) because
// a light that sweeps with the camera trails through the denoiser's history. So they used to be the one light family still drawn
// by the forward interaction path. This pass gives them the DI's own shading instead - the same surface (diSurfaceAt), the same
// light evaluation (diShadePlaced: the cookie + falloff textures, colour, N.L), the same material response (diMaterialResponse:
// GGX + Fresnel + the metal floor + the diffuse share) and the same visibility ray (traceVisibility: grates included) - but
// DETERMINISTICALLY: every pixel shades every weapon light with one shadow ray. No random light pick, so no noise, so no
// denoiser and no lag; the light moves in the same frame as the camera.
//
// Runs at FULL resolution (one fragment = one view pixel), additive ONE|ONE into the HDR scene right after the DI apply
// (RB_RHI_ReStirDIApply), with the apply's AO-on-direct-light terms. The forward loop skips these lights' opaque world draws
// (RB_RHI_LightDeferred), exactly as for every DI-covered light; the view weapon and translucents keep their forward draws.
//
// Uniforms: the gather's packing (restir_di.frag header: lights, TLAS, cookies, grates, material inputs) re-targeted to the full
// view (u_screenCorrection = 1 / view size, u_depthTexRecip = view size / upload size, u_shadowFalloffS.z = 0: shade the full
// material, not the spec re-shade's albedo-free irradiance), plus
//   u_clipPlane      = ( light-buffer row of weapon light 0, row of light 1 (bit-cast uints), light count 0..2, - )
//   u_parallaxParms2 = ( mode: 0 = lit (material + AO), 1 = IRRADIANCE only (the DI debug view's units), -, -, - )
//   u_aoParms        = ( r_aoLightAware, r_aoMicroShadows on, r_ssaoDirectLight, r_ssaoFloor )
//   u_occlusionParms = ( AO on (the AO buffer on unit 5 is live), -, occlusion-map strength on direct light, - )
//
// Specular AA (lit mode): the G-buffer normal is the bump normal NORMALIZED, so the forward draw's Toksvig widening (the
// mip-shortened normal's length) is gone, and a tight GGX lobe sparkles in a pattern that repeats with the normal map's
// tiling. The lobe is widened instead by the normal's variance across the pixel footprint, read from the neighbouring
// normal-buffer texels (Tokuyoshi & Kaplanyan 2019, "Improved geometric specular antialiasing": alpha^2 += min( 2 sigma^2,
// 0.18 ), sigma^2 = 0.25 ( |dN/dx|^2 + |dN/dy|^2 )).

#extension GL_EXT_ray_query : require
#extension GL_EXT_buffer_reference_uvec2 : require
#extension GL_EXT_nonuniform_qualifier : require

#include "renderparms.glsl"
#include "rt_light_eval.glsl"
#include "rt_light_tex.glsl"
#include "rt_perforated.glsl"
#include "restir_di_common.glsl"
// units 0-3 (depth, normal, albedo, material) + diSurfaceAt / diShadePlaced / traceVisibility
#include "restir_di_shade.glsl"

SAMPLER_BINDING(5) uniform sampler2D u_ssao;			// AO (r = visibility, gba = bent normal), lit mode only

VARY(0) in vec2 var_TexCoord;

layout(location = 0) out vec4 fragColor;

void main() {
	fragColor = vec4( 0.0 );
	const uint nSlot = min( uint( u_clipPlane.z + 0.5 ), 2u );
	if ( nSlot == 0u ) { return; }
	const bool irrMode = u_parallaxParms2.x > 0.5;

	// the view pixel centre in FRAMEBUFFER pixels, exactly as the gather addresses its surface (gl_FragCoord): diSurfaceAt's
	// texel fetches and its unprojection's view-Y sign (u_windowCoord.z) are built for that. var_TexCoord runs bottom-up in this
	// pass, and with it every pixel shaded the vertically MIRRORED pixel's surface - an upside-down copy of the scene in the beam
	// (2026-12-14). uv = the same point in 0..1 for the filtered reads (AO, material .a).
	const vec2 sfrag = gl_FragCoord.xy;
	const vec2 uv    = sfrag * u_screenCorrection.xy;
	DiSurface S;
	float raw;
	vec4  nt;
	// the surface WITHOUT the material first: most pixels are outside every weapon light's cookie, and skip the material reads
	if ( !diSurfaceAt( sfrag, false, u_localParam1.y > 0.5, S, raw, nt ) ) { return; }	// sky / degenerate normal
	if ( nt.a < 0.5 ) { return; }						// the view weapon: lit by its forward draws

	RtLights lights = RtLights( uvec2( floatBitsToUint( u_color.x ), floatBitsToUint( u_color.y ) ) );
	const uint nLights = uint( u_color.z + 0.5 );

	// pass 1: each light's unshadowed irradiance (colour * cookie/falloff * N.L) - the cheap test
	vec3  irr[2];
	vec3  ldirs[2];
	float dls[2], ndls[2];
	bool  any0 = false;
	for ( uint k = 0u; k < 2u; k++ ) {
		irr[k] = vec3( 0.0 );	ldirs[k] = vec3( 0.0, 0.0, 1.0 );	dls[k] = 0.0;	ndls[k] = 0.0;
		if ( k >= nSlot ) { continue; }
		const uint li = floatBitsToUint( u_clipPlane[ k ] );
		if ( li >= nLights || !dudeLightInRange( lights, li, S.Pw ) ) { continue; }
		vec3  c;
		if ( !diShadePlaced( lights, li, S, c, ldirs[k], dls[k], ndls[k], true ) ) { continue; }
		if ( !( max( c.r, max( c.g, c.b ) ) > 0.0 ) ) { continue; }		// outside the cookie: no ray, no material
		irr[k] = c;
		any0 = true;
	}
	if ( !any0 ) { return; }
	if ( !irrMode ) {
		diSurfaceMaterial( sfrag, S );
		// specular AA: the normal's variance over the pixel footprint, from the neighbouring texels (header)
		const vec3 nx = diSurfaceNw( diNormalTexel( sfrag + vec2( 1.0, 0.0 ) ) ) - S.Nw;
		const vec3 ny = diSurfaceNw( diNormalTexel( sfrag + vec2( 0.0, 1.0 ) ) ) - S.Nw;
		const float sigma2 = 0.25 * ( dot( nx, nx ) + dot( ny, ny ) );
		// a silhouette's neighbour is another surface, not normal variance: only a modest difference counts
		if ( sigma2 < 0.5 ) { S.alpha2 = min( S.alpha2 + min( 2.0 * sigma2, 0.18 ), 1.0 ); }
	}

	// lit mode: the apply's AO on direct light (restir_di_apply.frag), per light here - the exact light direction, so the
	// light-aware share and the micro-shadows need no SH concentration (k = 1)
	float ao = 1.0;
	vec3  bentW = vec3( 0.0, 0.0, 1.0 );
	const bool aoOn = !irrMode && u_occlusionParms.x > 0.5;
	if ( aoOn ) {
		const vec4 aoT = texture( u_ssao, uv );
		ao    = aoT.r;
		bentW = normalize( mat3( u_modelViewMatrix ) * ( aoT.gba * 2.0 - 1.0 ) );
	}
	bool  microOk = false;
	float aoMat   = 1.0;
	const bool occlOn = !irrMode && u_occlusionParms.z > 0.0;
	if ( occlOn ) { aoMat = dudeDecodeMatAo( texture( u_materialBuffer, uv ).a, microOk ); }

	vec3 sum = vec3( 0.0 );
	// pass 2: the lit lights - visibility, then (lit mode) the material response and the AO terms. irrMode keeps the
	// irradiance: the DI debug view's units
	for ( uint k = 0u; k < 2u; k++ ) {
		if ( !( max( irr[k].r, max( irr[k].g, irr[k].b ) ) > 0.0 ) ) { continue; }
		const uint  li   = floatBitsToUint( u_clipPlane[ k ] );
		const vec3  ldir = ldirs[k];
		float occ;
		const float vis = traceVisibility( S.Pw, S.Nw, ldir, dls[k], diLightBlurScale( lights.l[ li ].flags ), occ );
		if ( !( vis > 0.0 ) ) { continue; }
		vec3 c = irr[k] * vis;
		if ( !irrMode ) { c *= diMaterialResponse( S, ldir, ndls[k] ); }
		if ( aoOn ) {
			const float aoF = mix( u_aoParms.w, 1.0, ao );
			c *= mix( 1.0, aoF, u_aoParms.z * ( 1.0 - u_aoParms.x * dudeAoLightInCone( ao, bentW, ldir ) ) );
		}
		if ( occlOn ) {
			const float occl = ( u_aoParms.y > 0.5 && microOk ) ? dudeMicroShadow( aoMat, dot( S.Nw, ldir ) ) : aoMat;
			c *= mix( 1.0, occl, u_occlusionParms.z );
		}
		sum += c;
	}
	sum *= u_shadowFalloffS.x;							// the forward light scale (backEnd.lightScale), as the gather
	if ( any( isnan( sum ) ) ) { return; }
	fragColor = vec4( clamp( sum, vec3( 0.0 ), vec3( 65000.0 ) ), 0.0 );
}
