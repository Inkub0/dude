// DUDE ReSTIR DI apply (docs/rtx-restir-di.md Stage D, r_rtReStirDIApply): add the denoised direct lighting into
// the lit HDR scene, scene-wide, as the direct-lighting term of every opaque world surface - the forward per-light
// interaction draws are skipped for the lights DI covers (RB_RHI_DrawWorld), so this is what lights them.
//
// The DI buffer holds the gather's DEMODULATED shade: rad(y)·W·vis / B, where B = diDemodFactor( albedo, metal,
// specMask ) (restir_di_common.glsl) - or, with r_rtReStirDISpecReshade (default), the albedo-free diffuse
// IRRADIANCE (B = 1), remultiplied by the exact diffuse share D. Remultiply by the SAME factor from the full-res
// G-buffer, then by the forward
// path's light scale (backEnd.lightScale = r_lightScale: the gather's light colours are the raw stage colours)
// and the AO-on-direct-light term interaction.frag applies (mix( floor, 1, ao ) blended by r_ssaoDirectLight).
// Upscale as restir_di_debug.frag does (bilinear, or joint-bilateral when reduced-res). Additive ONE|ONE into
// the live rhiHdrRT at the opaque/translucent split, inside FSR2's opaque snapshot (like rtgi_apply). Sky and
// the view weapon (normal-buffer alpha = 0) get nothing: the weapon keeps its forward draws.
//
//   u_src (unit 0)        = DI (NRD-YCoCg, demodulated), denoised when it ran else raw; reduced res allowed
//   u_currentDepth (1)    = sealed scene depth (POT)
//   u_normalBuffer (2)    = full-res view-space normal (xyz, a = weapon/AO mask)
//   u_albedoBuffer (3)    = G-buffer att3 receiver albedo (full res)
//   u_materialBuffer (4)  = G-buffer att1 ( roughness, metalness, spec-map luminance ) (full res)
//   u_ssao (5)            = AO buffer (r = ambient visibility), sampled only when u_localParam1.x > 0.5
//   u_localParam0         = ( bilateral on/off, depth sensitivity, normal power, light scale )
//   u_localParam1         = ( AO enable, AO floor, AO direct-light strength, 0 )
//   u_aoParms.x           = light-aware AO (r_aoLightAware): fade the AO share where the SH light direction runs down
//                           GTAO's open cone (SH mode only; 0 = the fixed share)
//   u_aoParms.y           = 1: the baked occlusion map as micro-shadows against the SH direction (r_aoMicroShadows)
//   u_occlusionParms.z    = baked occlusion-map strength on direct light (r_occlusionMapScale * r_occlusionMapDirect); 0 = off
//   u_occlusionParms.w    = R2: the source is LINEAR (ReLAX output / raw ReLAX-mode gather) instead of NRD-YCoCg
//   u_localParam1.w       = SH MODE: u_sh1 (unit 6) holds the denoised SH1 (direction * luminance); the gather carried no
//                           cosine, so the cosine of the FULL-res bump normal is re-applied here per pixel
//   u_modelViewMatrix     = inverse view (view -> world) - the SH direction is world space, the normal buffer view space
//   u_diffuseModifier.xy  = ( kd = 1 - r_pbrMetalDiffuse, r_pbrSpecScale )   [diDemodFactor inputs]
//   u_screenCorrection.xy = 1 / (rw, rh)  - the reduced-res DI texel in view uv (the 2x2 footprint)
//   u_depthTexRecip.xy    = (w/uploadW, h/uploadH)  - view uv -> depth tc (the POT depth image)
//   u_aoParms.z           = r_rtReStirDIGiSeparate: the GI bounce was denoised APART (units 9 / 10, same res as u_src) and is added
//                           back here, before the SH resolve and the spec re-shade - the sum the combined buffer carried.
//                           0 = none (combined / no GI), 1 = its ReLAX SH output (SH0 YCoCg), 2 = the raw copy (linear)
//   u_aoParms.w           = r_rtFlashBounce: the weapon lights' bounce (restir_di_flashbounce.frag, unit 13, same res as u_src,
//                           linear SH0, never denoised) is added as DIFFUSE only, AFTER the SH resolve and the spec re-shade:
//                           1 = on, 0 = none. Fed into di / sh1 (as it first was), the spec re-shade built a full-res GGX
//                           highlight from the bounce's direction (the lit spot) on the 8-bit bump normals, which flickered on
//                           shiny metal as the beam swayed (2026-12-14) - and the RT reflections already show the lit spot on
//                           shiny surfaces. The RT tier adds it diffuse-only too (rtgi_apply.frag: albedo * gi).

#include "renderparms.glsl"
#include "restir_di_common.glsl"

SAMPLER_BINDING(0) uniform sampler2D u_src;
SAMPLER_BINDING(1) uniform sampler2D u_currentDepth;
SAMPLER_BINDING(2) uniform sampler2D u_normalBuffer;
SAMPLER_BINDING(3) uniform sampler2D u_albedoBuffer;
SAMPLER_BINDING(4) uniform sampler2D u_materialBuffer;
SAMPLER_BINDING(5) uniform sampler2D u_ssao;
SAMPLER_BINDING(6) uniform sampler2D u_sh1;			// SH mode: direction * luminance (denoised OUT_DIFF_SH1, else the raw gather's)
SAMPLER_BINDING(9) uniform sampler2D u_giSrc;		// the separate bounce's SH0 (u_aoParms.z), black when combined
SAMPLER_BINDING(10) uniform sampler2D u_giSh1;		// its SH1
SAMPLER_BINDING(13) uniform sampler2D u_flashSrc;	// r_rtFlashBounce: the weapon lights' bounce SH0 (linear), u_aoParms.w
SAMPLER_BINDING(14) uniform sampler2D u_flashSh1;	// its SH1

VARY(0) in vec2 var_TexCoord;

layout(location = 0) out vec4 fragColor;

#define depth_consts DUDE_DEPTH_CONSTS()

// NRD REBLUR radiance decode (_NRD_YCoCgToLinear), the exact inverse of restir_di.frag's nrdLinearToYCoCg.
vec3 nrdYCoCgToLinear( vec3 c ) {
	if ( u_occlusionParms.w > 0.5 ) { return max( c, vec3( 0.0 ) ); }	// R2: already linear
	float t = c.x - c.z;
	return max( vec3( t + c.y, c.x + c.z, t - c.y ), vec3( 0.0 ) );
}

// the DI buffer's radiance / SH1 at t, plus the separately denoised bounce when there is one (u_aoParms.z). The weapon lights'
// bounce (u_aoParms.w) is NOT here: flashAt, added diffuse-only after the resolve (header)
vec3 diSrcAt( vec2 t ) {
	vec3 v = nrdYCoCgToLinear( texture( u_src, t ).rgb );
	if ( u_aoParms.z > 0.5 ) {
		vec3 g = texture( u_giSrc, t ).rgb;
		if ( u_aoParms.z < 1.5 ) { float q = g.x - g.z; g = vec3( q + g.y, g.x + g.z, q - g.y ); }	// ReLAX SH0: YCoCg
		v += max( g, vec3( 0.0 ) );
	}
	return v;
}
vec3 diSh1At( vec2 t ) {
	vec3 v = texture( u_sh1, t ).xyz;
	if ( u_aoParms.z > 0.5 ) { v += texture( u_giSh1, t ).xyz; }
	return v;
}

vec3 flashAt( vec2 t ) { return max( texture( u_flashSrc, t ).rgb, vec3( 0.0 ) ); }

float linDepth( float raw ) { return -1.0 / ( min( raw, 0.9994 ) * depth_consts.x + depth_consts.y ); }	// positive linear view depth

void main() {
	vec2  uv  = var_TexCoord;
	float raw = texture( u_currentDepth, uv * u_depthTexRecip.xy ).x;
	if ( raw >= 0.9994 ) { fragColor = vec4( 0.0 ); return; }		// sky / no geometry
	vec4 nt0 = texture( u_normalBuffer, uv );
	if ( nt0.a < 0.5 ) { fragColor = vec4( 0.0 ); return; }		// view weapon: lit by its forward draws
	vec4 alb = texture( u_albedoBuffer, uv );					// .rgb receiver albedo, .a = skin/flesh SSS flag (gbuffer.frag)

	bool shMode = u_localParam1.w > 0.5;
	const bool flashOn = u_aoParms.w > 0.5;
	vec3 flash = vec3( 0.0 );		// the weapon lights' bounce, upscaled like di (diffuse only, below)
	vec3 di;
	vec3 sh1 = vec3( 0.0 );
	float shCosGath = 1.0;	// the reduced-res cosine baked into di, upscaled with the SAME blend as di so it cancels at ANY scale
	if ( u_localParam0.x > 0.5 ) {
		// Joint-bilateral upscale (restir_di_debug.frag / rtgi_apply.frag): reweight the 2x2 reduced-res footprint by
		// how well each texel's surface matches this pixel's, so the DI stays on the right surface.
		float d0 = linDepth( raw );
		vec3  n0 = nt0.xyz * 2.0 - 1.0;
		vec2  texel = u_screenCorrection.xy;
		vec2  f  = uv / texel - 0.5;
		vec2  b  = floor( f );
		vec2  fr = f - b;
		vec4  bw = vec4( ( 1.0 - fr.x ) * ( 1.0 - fr.y ), fr.x * ( 1.0 - fr.y ), ( 1.0 - fr.x ) * fr.y, fr.x * fr.y );
		vec2  offs[4] = vec2[4]( vec2( 0.5, 0.5 ), vec2( 1.5, 0.5 ), vec2( 0.5, 1.5 ), vec2( 1.5, 1.5 ) );
		vec3  sum = vec3( 0.0 );
		float wsum = 0.0;
		float wkArr[4];
		for ( int k = 0; k < 4; k++ ) {
			vec2  gUV = ( b + offs[k] ) * texel;
			float dk  = linDepth( texture( u_currentDepth, gUV * u_depthTexRecip.xy ).x );
			vec3  nk  = texture( u_normalBuffer, gUV ).xyz * 2.0 - 1.0;
			float dw  = exp( -abs( d0 - dk ) / max( d0, 1.0 ) * u_localParam0.y );
			float nw  = pow( max( dot( n0, nk ), 0.0 ), u_localParam0.z );
			float wk  = bw[k] * dw * nw;
			wkArr[k]  = wk;
			sum  += diSrcAt( gUV ) * wk;
			if ( shMode ) { sh1 += diSh1At( gUV ) * wk; }
			if ( flashOn ) { flash += flashAt( gUV ) * wk; }
			wsum += wk;
		}
		di = ( wsum > 1.0e-4 ) ? sum / wsum : diSrcAt( uv );
		if ( flashOn ) { flash = ( wsum > 1.0e-4 ) ? flash / wsum : flashAt( uv ); }
		if ( shMode ) {
			sh1 = ( wsum > 1.0e-4 ) ? sh1 / wsum : diSh1At( uv );
			// cosGath = the reduced-res cosine baked into di, blended with the EXACT SAME 4-tap weights as di. The gather
			// bakes di's cosine from ONE nearest full-res normal at each reduced texel centre (restir_di_shade.glsl
			// diSurfaceAt); matching the blend here (not a single nearest block) makes di/cosGath cancel at ANY scale,
			// including non-power-of-2 where a single block's edges drift off di's bilinear footprint = square artifacts.
			float ll  = length( sh1 );
			vec3  Lw  = ( ll > 1.0e-6 ) ? sh1 / ll : vec3( 0.0, 0.0, 1.0 );
			const vec3 Lv = Lw * mat3( u_modelViewMatrix );		// the SH direction in VIEW space (the rotation's transpose): one transform, not four
			ivec2 nsz = textureSize( u_normalBuffer, 0 );
			float cg  = 0.0;
			for ( int k = 0; k < 4; k++ ) {
				vec2 gUV = ( b + offs[k] ) * texel;
				vec3  nk = texelFetch( u_normalBuffer, clamp( ivec2( floor( gUV * vec2( nsz ) ) ), ivec2( 0 ), nsz - 1 ), 0 ).xyz * 2.0 - 1.0;
				float l2 = dot( nk, nk );
				if ( l2 > 0.0 ) { cg += max( dot( nk, Lv ) * inversesqrt( l2 ), 0.0 ) * wkArr[k]; }	// per-texel UNIT cosine (as the gather baked), same weights as di
			}
			shCosGath = ( wsum > 1.0e-4 ) ? cg / wsum : 1.0;
		}
	} else {
		di = diSrcAt( uv );
		if ( flashOn ) { flash = flashAt( uv ); }
		if ( shMode ) {
			sh1 = diSh1At( uv );
			// non-bilateral: di is hardware-bilinear of the reduced buffer, so match it with a pure bilinear 4-tap cosine
			vec2  texel = u_screenCorrection.xy;
			vec2  f  = uv / texel - 0.5;
			vec2  b  = floor( f );
			vec2  fr = f - b;
			vec4  bw = vec4( ( 1.0 - fr.x ) * ( 1.0 - fr.y ), fr.x * ( 1.0 - fr.y ), ( 1.0 - fr.x ) * fr.y, fr.x * fr.y );
			vec2  offs[4] = vec2[4]( vec2( 0.5, 0.5 ), vec2( 1.5, 0.5 ), vec2( 0.5, 1.5 ), vec2( 1.5, 1.5 ) );
			float ll  = length( sh1 );
			vec3  Lw  = ( ll > 1.0e-6 ) ? sh1 / ll : vec3( 0.0, 0.0, 1.0 );
			const vec3 Lv = Lw * mat3( u_modelViewMatrix );		// the SH direction in VIEW space: one transform, not four
			ivec2 nsz = textureSize( u_normalBuffer, 0 );
			float cg  = 0.0;
			for ( int k = 0; k < 4; k++ ) {
				vec2 gUV = ( b + offs[k] ) * texel;
				vec3  nk = texelFetch( u_normalBuffer, clamp( ivec2( floor( gUV * vec2( nsz ) ) ), ivec2( 0 ), nsz - 1 ), 0 ).xyz * 2.0 - 1.0;
				float l2 = dot( nk, nk );
				if ( l2 > 0.0 ) { cg += max( dot( nk, Lv ) * inversesqrt( l2 ), 0.0 ) * bw[k]; }
			}
			shCosGath = cg;
		}
	}
	// remodulate by this pixel's material (the exact factor the gather divided by) and the forward light scale
	vec3 albedo = alb.rgb;
	vec4 mt     = texture( u_materialBuffer, uv );
	bool specReshade = u_localParam1.w > 1.5;		// SH + full-res specular re-shade (r_rtReStirDISpecReshade)
	vec3 lit;
	float aoLightInCone = 0.0;		// light-aware AO (u_aoParms.x): how far the SH light direction runs down GTAO's open cone
	float aoMicroCos = 1.0, aoMicroK = 0.0;	// AO micro-shadows (u_aoParms.y): the SH direction's cosine on the full-res normal, its concentration
	if ( shMode ) {
		// SH re-resolve as a BRIGHTNESS-NEUTRAL bump RATIO, not a cosine removal+reapply. The gather now stores di = the
		// FULL irradiance (cosine IN, bit-identical to the non-SH buffer) and sh1 = direction*luminance. The OLD scheme
		// removed the gather's cosine (di = radiance, which /N.L BLOWS UP and jumps as RIS repicks lights) then re-applied
		// an absolute cosine from the denoised aggregate direction - the per-pixel vs aggregate mismatch, denoised in
		// SEPARATE buffers, was the "watermelon". Instead modulate di by (N_full.L)/(N_gather.L): the gather's own cosine
		// (N_gather.L = shCosGath, the reduced-res cosine blended like di) divides out and the full-res bump normal's cosine
		// multiplies in. On a smooth/native surface N_full == N_gather so the ratio is EXACTLY 1 (= non-SH, cannot band);
		// detail appears only where the full-res normal diverges. A small floor eases the terminator (L1 DC-term spirit)
		// and conditions the ratio as N_gather.L -> 0 (where di -> 0 anyway, so di*detail stays bounded).
		float Y   = dot( di, vec3( 0.2126, 0.7152, 0.0722 ) );
		float len = length( sh1 );
		vec3  cosTermV = vec3( 1.0 );				// the per-channel bump ratio (+ SSS warmth) applied to the irradiance
		vec3  L = vec3( 0.0, 0.0, 1.0 ), Nw = vec3( 0.0, 0.0, 1.0 );
		float k = 0.0, ndl = 0.0, detail = 1.0;
		bool  haveDir = ( Y > 1.0e-5 && len > 1.0e-6 );
		const float amb = 0.12;
		if ( haveDir ) {
			Nw  = normalize( mat3( u_modelViewMatrix ) * ( nt0.xyz * 2.0 - 1.0 ) );
			L   = sh1 / len;
			k   = clamp( len / Y, 0.0, 1.0 );			// SH direction concentration, for the spec lobe
			// light-aware AO (r_aoLightAware, docs/ssao-gtao.md): the SH direction against GTAO's bent cone (view-space bent
			// normal -> world, the SH direction's space), weighted by k - light from many directions at once is ambient-
			// like, and AO is right to darken it
			if ( u_aoParms.x > 0.0 && u_localParam1.x > 0.5 ) {
				vec4 aoT = texture( u_ssao, uv );
				vec3 bentW = normalize( mat3( u_modelViewMatrix ) * ( aoT.gba * 2.0 - 1.0 ) );
				aoLightInCone = k * dudeAoLightInCone( aoT.r, bentW, L );
			}
			float cosFull = dot( Nw,  L );
			aoMicroCos = cosFull;
			aoMicroK   = k;
			float cosGath = shCosGath;					// di's reduced-res cosine, blended like di (scale-independent) - cancels di cleanly
			ndl = max( cosFull, 0.0 );
			detail   = clamp( ( max( cosFull, 0.0 ) + amb ) / ( max( cosGath, 0.0 ) + amb ), 0.0, 3.0 );
			cosTermV = vec3( detail );
			// DUDE skin/flesh SSS (docs/skin-shading.md): the red channel reaches further past the terminator (warm, soft
			// shadow edge). Warm the RATIO's numerator per channel (wrap the full-res cosine) so it rides the same re-resolve.
			if ( u_skinParms.x > 0.0 && alb.a > 0.25 ) {
				float rad = u_skinParms.y;
				vec3  w   = ( alb.a > 0.75 ) ? vec3( rad * 1.30, rad * 0.30, rad * 0.15 )	// Hell flesh: deeper, redder
				                             : vec3( rad * 1.00, rad * 0.35, rad * 0.20 );	// face skin
				vec3 cosFullC = ( vec3( cosFull ) + w ) / ( vec3( 1.0 ) + w );
				vec3 detailC  = clamp( ( max( cosFullC, vec3( 0.0 ) ) + amb ) / ( max( cosGath, 0.0 ) + amb ), vec3( 0.0 ), vec3( 3.0 ) );
				cosTermV = mix( vec3( detail ), detailC, u_skinParms.x );
			}
		}
		if ( specReshade ) {
			// The DI buffer is DIFFUSE-ONLY here (the gather shaded no albedo: B = 1, restir_di_shade.glsl), and now
			// di = the full IRRADIANCE at the reduced-res normal. di*cosTermV (the bump ratio) re-resolves it to the full-res
			// normal's irradiance. Rebuild the specular at FULL res from the SH direction + the full-res bump normal +
			// material - a GGX lobe exactly as interaction.frag's / the gather's - instead of the flat diffuse term the plain
			// SH path applies to a baked, reduced-res, denoised highlight. This is the sharp glint on pores / wet / metal.
			vec3 Bdiff   = albedo * ( 1.0 - mt.g * u_diffuseModifier.x );	// diffuse share D, exact: the gather stored albedo-free irradiance
			vec3 diffuse = di * Bdiff * cosTermV;
			vec3 spec    = vec3( 0.0 );
			if ( haveDir && mt.b > 0.0 ) {								// mt.b = spec-map luminance: no spec stage -> no highlight
				float dpos    = linDepth( raw );						// positive view depth
				vec2  ndcp    = uv * 2.0 - 1.0;
				vec3  viewPos = vec3( ndcp.x * dpos * u_occlusionParms.x, ndcp.y * dpos * u_occlusionParms.y, -dpos );
				vec3  worldPos = ( u_modelViewMatrix * vec4( viewPos, 1.0 ) ).xyz;
				vec3  Vv      = normalize( u_modelViewMatrix[3].xyz - worldPos );
				vec3  H       = normalize( L + Vv );
				float NdotH   = max( dot( Nw, H ), 0.0 );
				float NdotV   = max( dot( Nw, Vv ), 1.0e-4 );
				float NdotL   = max( ndl, 0.0 );
				float rough   = clamp( mt.r, 0.03, 1.0 );
				float a       = rough * rough;
				float alpha2  = a * a;
				vec3  F0      = mix( vec3( 0.04 ), albedo, mt.g );
				float VdotH   = max( dot( Vv, H ), 0.0 );
				vec3  F       = F0 + ( 1.0 - F0 ) * pow( 1.0 - VdotH, 5.0 );
				float dd      = NdotH * NdotH * ( alpha2 - 1.0 ) + 1.0;
				float D       = alpha2 / max( dd * dd, 1.0e-8 );
				float kg      = 0.5 * sqrt( alpha2 );
				float gvis    = 0.25 / ( ( NdotL * ( 1.0 - kg ) + kg ) * ( NdotV * ( 1.0 - kg ) + kg ) );
				float lobe    = min( D * gvis, u_diffuseModifier.z );	// firefly clamp (r_pbrFireflyClamp), as the gather
				float specGain = mt.b * mix( u_diffuseModifier.y, 1.0, mt.g ) * 2.0;	// spec map * dielectric-weighted scale * 2x
				// roughness-aware concentration: a SMOOTH lobe needs the exact light direction, so fall off with k (a
				// spread/aggregated direction would place a spurious glint); a ROUGH lobe (skin, cloth) integrates light
				// over a wide cone and tolerates the aggregate direction, so it keeps its broad sheen even when k is low -
				// otherwise a face lit by many fills (Betruger, 2026-10-14) loses the skin sheen the forward path sums.
				float concen  = mix( k, 1.0, rough );
				// di = irradiance (= radiance * N_gather.L); di*detail = radiance * N_full.L = the old radiance*NdotL factor,
				// so the cosine stays consistent with the diffuse re-resolve. NdotL remains in gvis (geometric shadowing).
				spec = ( di * detail ) * ( lobe * specGain * concen ) * F;
			}
			lit = ( diffuse + spec ) * u_localParam0.w;
		} else {
			di *= cosTermV;
			vec3 B = diDemodFactor( albedo, mt.g, mt.b, u_diffuseModifier.x, u_diffuseModifier.y );
			lit = di * B * u_localParam0.w;
		}
	} else {
		vec3 B = diDemodFactor( albedo, mt.g, mt.b, u_diffuseModifier.x, u_diffuseModifier.y );
		lit = di * B * u_localParam0.w;
	}

	// the weapon lights' bounce, DIFFUSE only (header): its demodulation (restir_di_flashbounce.frag) undone by the same factor -
	// the diffuse share D under the spec re-shade, else B - so it reads albedo * irradiance, as on the RT tier
	if ( flashOn ) {
		const vec3 Bf = ( u_localParam1.w > 1.5 )
			? albedo * ( 1.0 - mt.g * u_diffuseModifier.x )
			: diDemodFactor( albedo, mt.g, mt.b, u_diffuseModifier.x, u_diffuseModifier.y );
		lit += flash * Bf * u_localParam0.w;
	}

	// AO on direct light, as interaction.frag: ao floored, blended in by r_ssaoDirectLight (diffuse AND the
	// specular share here - the two are denoised together in v1)
	if ( u_localParam1.x > 0.5 ) {
		float ao = texture( u_ssao, uv ).r;
		ao = mix( u_localParam1.y, 1.0, ao );
		lit *= mix( 1.0, ao, u_localParam1.z * ( 1.0 - u_aoParms.x * aoLightInCone ) );
	}
	// baked occlusion map (material att1 .a, 1 = none): the forward path's direct-diffuse factor
	// mix( 1, map, scale*direct ) - applied to the combined term here (v1: diffuse + spec denoised together)
	if ( u_occlusionParms.z > 0.0 ) {
		bool microOk;	// the G-buffer flags a model's own baked map: plain share, never micro-shadows
		float aoMat = dudeDecodeMatAo( mt.a, microOk );
		float occl = aoMat;
		// AO micro-shadows (r_aoMicroShadows, as interaction.frag: dudeMicroShadow) with the SH light
		// direction, weighted by its concentration k - light arriving from many directions at once is ambient-like and
		// keeps the plain AO. SH mode only (the direction); otherwise the plain AO. Diffuse and specular arrive summed
		// here, so it shadows both, as in the forward pass.
		if ( u_aoParms.y > 0.5 && microOk && aoMicroK > 0.0 ) {
			float microShadow = dudeMicroShadow( aoMat, aoMicroCos );
			occl = mix( aoMat, microShadow, aoMicroK );
		}
		lit *= mix( 1.0, occl, u_occlusionParms.z );
	}
	fragColor = vec4( max( lit, vec3( 0.0 ) ), 0.0 );
}
