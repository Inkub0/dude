// DUDE DLSS Ray Reconstruction guide pass (docs/dlss-ray-reconstruction.md RR1).
//
// Ray Reconstruction denoises the noisy lit frame with the help of guide images at render resolution. This
// ray-free fullscreen pass builds them from the Path Tracing tier's G-buffer, interpreting the material exactly
// as the DI gather / apply do (restir_di_common.glsl diDemodFactor, restir_di_apply.frag), so RR's idea of each
// surface's reflectance matches how the noisy colour was lit:
//
//   diffuse albedo  = albedo * ( 1 - metal * kd )                        (the diffuse share)
//   specular albedo = EnvBRDF( F0eff, roughness, N.V ), F0eff = mix( 0.04, albedo, metal ) * the PT tier's
//                     specular gain ( spec map * mix( r_pbrSpecScale, 1, metal ) * 2 ), clamped to 1. EnvBRDF is
//                     the analytic pre-integrated split-sum fit for GGX (Lazarov 2013 / Karis 2014)
//   normal          = world space, roughness in .w (RR's "packed" roughness mode)
//   roughness       = the material's perceptual roughness (alpha = r * r), what NVIDIA calls linear roughness
//
//   u_currentDepth (0)   = sealed scene depth (POT; the world-only depth when the weapon was deferred)
//   u_normalBuffer (1)   = full-res view-space normal (xyz, a = weapon/AO mask)
//   u_albedoBuffer (2)   = G-buffer att3 receiver albedo (full res)
//   u_materialBuffer (3) = G-buffer att1 ( roughness, metalness, spec-map luminance ), decal-resolved
//   u_modelViewMatrix    = inverse view (view -> world)
//   u_screenCorrection.xy = 1 / ( w, h ): gl_FragCoord -> G-buffer uv
//   u_depthTexRecip.xy   = G-buffer uv -> depth tc ( w / uploadW, h / uploadH ), as restir_di_apply.frag
// The target is the view's size (the render resolution), so each guide texel is its G-buffer / scene-colour texel.
// Offscreen, the G-buffer row is the gl_FragCoord row (decalmat.frag, rtgi_guides.frag): var_TexCoord runs the
// other way in y here, and using it stored every guide upside down (RR1 first build).
//   u_occlusionParms.xy  = ( 1 / P00, -1 / P11 ) view-ray reconstruction, as restir_di_apply.frag
//   u_diffuseModifier.xy = ( kd = 1 - r_pbrMetalDiffuse, r_pbrSpecScale ), the gather's diDemodFactor inputs
//
// Sky (no geometry) writes zero guides. The view weapon is not in this G-buffer (the DI chain is world-only);
// RR3 decides what RR sees there.

#include "renderparms.glsl"

SAMPLER_BINDING(0) uniform sampler2D u_currentDepth;
SAMPLER_BINDING(1) uniform sampler2D u_normalBuffer;
SAMPLER_BINDING(2) uniform sampler2D u_albedoBuffer;
SAMPLER_BINDING(3) uniform sampler2D u_materialBuffer;

VARY(0) in vec2 var_TexCoord;

// CreateRenderTargetRtgiShMrt's layout
layout(location = 0) out vec4 outDiffuse;		// RGBA16F diffuse albedo
layout(location = 1) out vec4 outViewZ;			// R16F positive linear view depth (debug; RR reads the depth buffer)
layout(location = 2) out vec4 outNormal;		// RGBA16F world normal + roughness
layout(location = 3) out vec4 outSpecular;		// RGBA16F specular albedo

#define depth_consts DUDE_DEPTH_CONSTS()

float linDepth( float raw ) { return -1.0 / ( min( raw, 0.9994 ) * depth_consts.x + depth_consts.y ); }	// positive linear view depth

// pre-integrated GGX specular reflectance for F0 (the split-sum's scale + bias, analytic fit)
vec3 envBrdfApprox( vec3 F0, float roughness, float NdotV ) {
	const vec4 c0 = vec4( -1.0, -0.0275, -0.572, 0.022 );
	const vec4 c1 = vec4( 1.0, 0.0425, 1.04, -0.04 );
	vec4  r    = roughness * c0 + c1;
	float a004 = min( r.x * r.x, exp2( -9.28 * NdotV ) ) * r.x + r.y;
	vec2  ab   = vec2( -1.04, 1.04 ) * a004 + r.zw;
	return F0 * ab.x + ab.y;
}

void main() {
	vec2  uv  = gl_FragCoord.xy * u_screenCorrection.xy;		// the G-buffer uv (not var_TexCoord: see above)
	float raw = texture( u_currentDepth, uv * u_depthTexRecip.xy ).x;
	if ( raw >= 0.9994 ) {												// sky / no geometry
		outDiffuse  = vec4( 0.0 );
		outViewZ    = vec4( 65000.0, 0.0, 0.0, 0.0 );
		outNormal   = vec4( 0.0 );
		outSpecular = vec4( 0.0 );
		return;
	}
	vec4  nt     = texture( u_normalBuffer, uv );
	vec3  albedo = texture( u_albedoBuffer, uv ).rgb;
	vec4  mt     = texture( u_materialBuffer, uv );
	float rough  = clamp( mt.r, 0.03, 1.0 );
	float metal  = mt.g;

	vec3  Nw = normalize( mat3( u_modelViewMatrix ) * ( nt.xyz * 2.0 - 1.0 ) );
	float dpos = linDepth( raw );
	vec2  ndcp = uv * 2.0 - 1.0;
	vec3  viewPos  = vec3( ndcp.x * dpos * u_occlusionParms.x, ndcp.y * dpos * u_occlusionParms.y, -dpos );
	vec3  worldPos = ( u_modelViewMatrix * vec4( viewPos, 1.0 ) ).xyz;
	vec3  Vw    = normalize( u_modelViewMatrix[3].xyz - worldPos );
	float NdotV = clamp( dot( Nw, Vw ), 1.0e-4, 1.0 );

	vec3  diffuse  = albedo * ( 1.0 - metal * u_diffuseModifier.x );
	float specGain = mt.b * mix( u_diffuseModifier.y, 1.0, metal ) * 2.0;	// 0 where the material has no specular stage
	vec3  F0eff    = min( mix( vec3( 0.04 ), albedo, metal ) * specGain, vec3( 1.0 ) );
	vec3  specular = envBrdfApprox( F0eff, rough, NdotV ) * step( 1.0e-4, specGain );

	outDiffuse  = vec4( diffuse, 1.0 );
	outViewZ    = vec4( dpos, 0.0, 0.0, 0.0 );
	outNormal   = vec4( Nw, rough );
	outSpecular = vec4( specular, 1.0 );
}
