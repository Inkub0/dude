// DUDE volumetric lighting, Route A (docs/volumetric-lighting.md): low-res ray march of the view ray from
// the eye to the opaque depth, accumulating the light the air scatters toward the camera. The per-sample
// shading lives in vol_scatter.glsl (shared with the future froxel route); this file is only the march.
// Output rgb = in-scattered radiance (HDR), a = transmittance of the scene behind (1 unless r_volExtinction).
//
// VK + ray-query only (RhiWorld.cpp RB_RHI_VolumetricLighting). Uniform packing:
//   u_rtParms.xy       = scene TLAS device address, bit-cast (0 -> shadows forced off by the backend)
//   u_rtParms.zw       = emissive mode: emitter rows the haze considers (after the fog rows), their haze scale
//   u_color            = (scene-light buffer address lo/hi bit-cast, light count, fog-volume row count)
//   u_modelViewMatrix  = inverse view (view -> world)
//   u_localParam0      = (1/proj00, 1/proj11, scattering coefficient per world unit, intensity)
//   u_localParam1      = (steps, max march distance, HG anisotropy g, shadows enable)
//   u_windowCoord      = (frame index for the jitter hash, light mode, view-Y sign, extinction scale)
//   u_diffuseModifier   = (point-light scale, first-person weapon light scale, point-light shadows enable,
//                          point-light scale inside stock fog volumes)
//   u_screenCorrection = 1 / target size; u_depthTexRecip = target px -> depth-texture tc
//   u_specularModifier.x = emissive mode: equi-angular samples per emitter row (r_volEmitterSamples; 0 = the emitters
//                          ride the march steps like every other light)
#extension GL_EXT_ray_query : require
#extension GL_EXT_buffer_reference_uvec2 : require

#include "renderparms.glsl"
#include "rt_light_eval.glsl"
#include "vol_scatter.glsl"

SAMPLER_BINDING(0) uniform sampler2D u_currentDepth;

VARY(0) in vec2 var_TexCoord;
layout(location = 0) out vec4 fragColor;

#define depth_consts DUDE_DEPTH_CONSTS()

void main() {
	vec2  frag = gl_FragCoord.xy;
	float raw  = texture( u_currentDepth, frag * u_depthTexRecip.xy ).x;
	float maxDist = u_localParam1.y;
	// view depth to march to: the opaque surface, or the distance cap over sky / far geometry
	float zEnd = ( raw >= 0.9994 ) ? maxDist : min( -1.0 / ( raw * depth_consts.x + depth_consts.y ), maxDist );

	// world-space view ray. dirV is the view-space ray per unit of view depth (z = -1), so its world
	// length converts view depth to distance along the ray (same reconstruction as ssr_rt / rtao_ray).
	vec2  ndc  = frag * u_screenCorrection.xy * 2.0 - 1.0;
	vec3  dirV = vec3( ndc.x * u_localParam0.x, ndc.y * u_windowCoord.z * u_localParam0.y, -1.0 );
	vec3  eyeW = ( u_modelViewMatrix * vec4( 0.0, 0.0, 0.0, 1.0 ) ).xyz;
	vec3  dW   = mat3( u_modelViewMatrix ) * dirV;
	float perZ = length( dW );
	vec3  viewDir = dW / perZ;
	float dist = zEnd * perZ;

	RtLights lights  = RtLights( uvec2( floatBitsToUint( u_color.x ), floatBitsToUint( u_color.y ) ) );
	uint  nLights    = uint( u_color.z );
	uvec2 tlasAddr   = uvec2( floatBitsToUint( u_rtParms.x ), floatBitsToUint( u_rtParms.y ) );
	bool  shadows    = u_localParam1.w > 0.5;
	uint  lightMode  = uint( u_windowCoord.y );
	float sigmaS     = u_localParam0.z;
	float sigmaT     = sigmaS * u_windowCoord.w;
	float g          = u_localParam1.z;
	int   steps      = int( u_localParam1.x );

	// the lights that can touch THIS view ray, culled once - the march below never loops the full buffer
	uint  cand[ DUDE_VOL_MAX_LIGHTS ];
	vec4  candSph[ DUDE_VOL_MAX_LIGHTS ];
	vec2  lit;																// [near, far] of the ray the candidate lights cover
	uint  nCand = dudeVolCullRay( lights, nLights, lightMode, eyeW, viewDir, dist, cand, candSph, lit );
	uint  nLightCand = nCand;												// candidates [0, nLightCand) are lights, the rest emitter rows
	vec2  litLights  = lit;
	// emissive mode: the strongest emitter rows join the free slots (they replace point lights: only with r_volLights 2)
	uint  nEmHaze = uint( u_rtParms.z );
	if ( nEmHaze > 0u && lightMode >= 2u ) {
		nCand = dudeVolCullEmitters( lights, nLights + uint( u_color.w ), nEmHaze, eyeW, viewDir, dist, cand, candSph, nCand, lit );
	}
	if ( nCand == 0u || lit.y <= lit.x ) { fragColor = vec4( 0.0, 0.0, 0.0, exp( -sigmaT * dist ) ); return; }	// unlit ray: extinction only
	// stock fog volumes on this ray (rows behind the lights): inside one, the point-light haze thickens
	uint  fogIdx[ DUDE_VOL_MAX_FOGS ];
	vec4  fogSph[ DUDE_VOL_MAX_FOGS ];
	uint  nFogCand = ( lightMode >= 2u )
		? dudeVolCullFogRay( lights, nLights, uint( u_color.w ), eyeW, viewDir, dist, fogIdx, fogSph ) : 0u;

	// Per-pixel, per-FRAME offset of the sample positions inside each step's own slice. Three lessons:
	//  - SPATIALLY it should be interleaved gradient noise: any 3x3 window of IGN holds well-spread values,
	//    so the low-res blur resolves one frame almost completely. White noise does not - at quarter res
	//    its low-frequency energy survives even a 7x7 blur as huge blotchy pixels.
	//  - ACROSS FRAMES it must not be the same pattern shifted (adding a phase to IGN's value = sliding the
	//    pattern): a constant shift made the residue drift up the screen, a jumping one left it striped.
	//  - so each frame uses IGN in a different ORIENTATION (axes swapped / mirrored: 4 distinct stripe
	//    directions) at a hashed offset. Every frame still blurs cleanly; the per-frame residues point in
	//    different directions and average out in the accumulation instead of reinforcing one another.
	uint  fh = uint( u_windowCoord.x ) * 747796405u + 2891336453u;
	fh = ( ( fh >> ( ( fh >> 28u ) + 4u ) ) ^ fh ) * 277803737u;
	fh = ( fh >> 22u ) ^ fh;
	vec2  jc = frag + vec2( float( ( fh >> 3u ) & 1023u ), float( ( fh >> 13u ) & 1023u ) );
	if ( ( fh & 1u ) != 0u ) { jc = jc.yx; }
	if ( ( fh & 2u ) != 0u ) { jc.x = -jc.x; }
	if ( ( fh & 4u ) != 0u ) { jc.y = -jc.y; }
	float jitter = fract( 52.9829189 * fract( dot( jc, vec2( 0.06711056, 0.00583715 ) ) ) );

	// Emissive mode, r_volEmitterSamples > 0: the emitter rows leave the march and get their own samples below, so the
	// march covers only the lights' stretch (with no light candidate it does not run). 0 = one march for everything.
	int   emSamples = ( nCand > nLightCand ) ? int( u_specularModifier.x + 0.5 ) : 0;
	uint  nMarch    = ( emSamples > 0 ) ? nLightCand : nCand;
	vec2  litM      = ( emSamples > 0 ) ? litLights : lit;
	int   mSteps    = ( nMarch > 0u && litM.y > litM.x ) ? steps : 0;

	// quadratic step distribution over the LIT stretch: denser toward the eye, where a shaft's edge subtends more pixels
	vec3  rgb = vec3( 0.0 );
	float T   = 1.0;
	float inv = 1.0 / float( steps );
	for ( int i = 0; i < mSteps; i++ ) {
		float b0 = float( i ) * inv;
		float b1 = b0 + inv;
		float a  = b0 + jitter * inv;
		float span = litM.y - litM.x;
		float dt = span * ( b1 * b1 - b0 * b0 );
		vec3  p  = eyeW + viewDir * ( litM.x + span * a * a );
		float pointScale = u_diffuseModifier.x;
		if ( nFogCand > 0u ) {
			pointScale = mix( pointScale, max( pointScale, u_diffuseModifier.w ), dudeVolFogFactor( lights, fogIdx, fogSph, nFogCand, p ) );
		}
		rgb += dudeVolInScatter( lights, cand, candSph, nMarch, tlasAddr, shadows, u_diffuseModifier.z > 0.5, p, viewDir, g, pointScale, u_diffuseModifier.y, u_rtParms.w ) * ( T * sigmaS * dt );
		T   *= exp( -sigmaT * dt );
	}
	T *= exp( -sigmaT * ( dist - max( litM.y - litM.x, 0.0 ) * float( mSteps > 0 ) ) );	// extinction over the unlit remainder of the ray

	// EQUI-ANGULAR emitter sampling (Kulla & Fajardo 2012, "Importance Sampling Techniques for Path Tracing in
	// Participating Media"). An emitter row's haze falls off as 1/d^2 from its centroid, floored only at its small bound
	// radius: along a ray passing close to a strong lamp the integrand is a narrow, tall spike. The march's few steps
	// (bunched toward the eye, jittered per pixel and per frame) land on that spike in some pixels and frames and miss it
	// in others - the boiling / frying halo around strong emitters. Sampling the ANGLE subtended at the centroid
	// uniformly instead puts the samples where the spike is, and its pdf ~ 1 / (D^2 + x^2) cancels the 1/d^2 exactly,
	// leaving only the slow terms to vary: same expected value, a fraction of the variance. The Cauchy width D is floored
	// at the bound radius, as the shading floors d^2. Each row is sampled over its own chord of the ray (its cull sphere),
	// stratified by the same per-pixel jitter as the march.
	// The PHASE is folded in too: at angle th the point->centroid direction has cos = -sin( th ) to the view ray, so the
	// HG lobe is a known function of th - ~12x brighter before the closest approach than after it at g 0.4, a step the
	// few strata straddle. An 8-bin piecewise-constant table of it over [thA, thB] (ALU only, no rays) shapes the angle
	// pdf. Offline (numpy, 3x3-blurred IGN): raw per-pixel noise next to a strong emitter 1.75 -> 0.10 of the mean.
	if ( emSamples > 0 ) {
		bool  pointShadows = u_diffuseModifier.z > 0.5;
		float invN = 1.0 / float( emSamples );
		for ( uint k = nLightCand; k < nCand; k++ ) {
			uint  li = cand[ k ];
			vec4  cs = candSph[ k ];
			vec3  oc = cs.xyz - eyeW;
			float tc = dot( oc, viewDir );									// closest approach to the centroid along the ray
			float D2 = max( dot( oc, oc ) - tc * tc, 0.0 );
			float hc2 = cs.w * cs.w - D2;
			if ( hc2 <= 0.0 ) { continue; }
			float hc = sqrt( hc2 );
			float ta = clamp( tc - hc, 0.0, dist );
			float tb = clamp( tc + hc, 0.0, dist );
			if ( tb - ta < 1e-3 ) { continue; }
			float br = max( cs.w - lights.l[ li ].radius, 0.0 );
			float D  = max( sqrt( D2 ), max( br, 1.0 ) );
			float thA = atan( ta - tc, D );
			float thB = atan( tb - tc, D );
			float dTh = thB - thA;
			if ( !( dTh > 1e-6 ) ) { continue; }
			uint  fl = lights.l[ li ].flags;
			const int EQ_BINS = 8;
			float binW = dTh * ( 1.0 / float( EQ_BINS ) );
			float cdf[ EQ_BINS + 1 ];
			cdf[ 0 ] = 0.0;
			for ( int b = 0; b < EQ_BINS; b++ ) {
				cdf[ b + 1 ] = cdf[ b ] + dudeVolPhase( -sin( thA + ( float( b ) + 0.5 ) * binW ), g );
			}
			float total = cdf[ EQ_BINS ];
			for ( int i = 0; i < emSamples; i++ ) {
				float u  = ( float( i ) + jitter ) * invN * total;
				int   b  = 0;
				while ( b < EQ_BINS - 1 && cdf[ b + 1 ] <= u ) { b++; }
				float wb = cdf[ b + 1 ] - cdf[ b ];
				float x  = D * tan( thA + ( float( b ) + clamp( ( u - cdf[ b ] ) / wb, 0.0, 1.0 ) ) * binW );
				float t  = clamp( tc + x, ta, tb );
				vec3  p  = eyeW + viewDir * t;
				float pointScale = u_diffuseModifier.x;
				if ( nFogCand > 0u ) {
					pointScale = mix( pointScale, max( pointScale, u_diffuseModifier.w ), dudeVolFogFactor( lights, fogIdx, fogSph, nFogCand, p ) );
				}
				// weight = 1 / ( pdf( t ) * N ): pdf( t ) = pdf( th ) * D / ( D^2 + x^2 ), pdf( th ) = ( wb / total ) / binW
				float w = ( D * D + x * x ) / D * ( binW * total / wb ) * invN;
				rgb += dudeVolEmitterScatter( lights, li, fl, tlasAddr, shadows, pointShadows, p, viewDir, g, pointScale, u_rtParms.w )
				       * ( exp( -sigmaT * t ) * sigmaS * w );
			}
		}
	}
	fragColor = vec4( rgb * u_localParam0.w, T );
}
