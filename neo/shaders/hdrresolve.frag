// DUDE HDR resolve (r_hdr). The single float->8-bit step for the whole scene: samples
// the RGBA16F scene buffer and writes it to the 8-bit backbuffer. The HDR target is
// exactly screen-sized, so st 0..1 maps 1:1 and no NPOT correction is needed.
//
// In HDR mode film grain is folded in HERE (not the separate postprocess pass) so it samples
// the smooth float buffer instead of round-tripping through the 8-bit _currentRender image.
// Chromatic aberration is NOT folded here anymore — it runs as a scene-only pass before the HUD
// (RB_RHI_ChromaticAberration) so it doesn't fringe the HUD/FPS, and the backend passes
// u_localParam0.w = 0 here. The radial-split branch below is kept only as a guarded no-op.
//
// u_localParam0.x = HDR exposure multiplier (r_hdrExposure, applied before the tonemap)
// u_localParam0.y = film grain intensity; 0 = off
// u_localParam0.z = grain time/seed (seconds)
// u_localParam0.w = DUDE tonemap white-hot tint (r_hdrDudeTint); was chroma (now a pre-HUD pass)
// u_localParam1.x = grain cell size in pixels (1 = per-pixel, ~1.5-2 = filmic clumps)
// u_localParam1.y = r_brightness (1 = identity)
// u_localParam1.z = 1.0 / r_gamma (1 = identity)
// u_localParam1.w = tonemap curve (r_hdrTonemap): 0 off, 1 Reinhard, 2 ACES, 3 AgX, 4 PBR Neutral, 5 DUDE
// u_windowCoord.x  = eye-adaptation flag: >0.5 = use the 1x1 adapted exposure below instead of localParam0.x
// u_windowCoord.z  = DUDE tonemap knee  (r_hdrDudeKnee)   [chroma center is gone, this slot is free]
// u_windowCoord.w  = DUDE tonemap desat (r_hdrDudeDesat)

#include "renderparms.glsl"
#include "tonemap.glsl"
#include "crt.glsl"

SAMPLER_BINDING(0) uniform sampler2D u_hdrScene;
SAMPLER_BINDING(1) uniform sampler2D u_adaptedExposure;   // 1x1 eye-adaptation exposure (Phase B1)
SAMPLER_BINDING(2) uniform sampler2D u_bloom;             // half-res bloom glow (Phase C); u_color.w = strength

VARY(0) in vec2 var_TexCoord;

layout(location = 0) out vec4 fragColor;

// small hash noise, stable per pixel per frame (matches postprocess.frag grain)
float hash12( vec2 p ) {
	vec3 p3 = fract( vec3( p.xyx ) * 0.1031 );
	p3 += dot( p3, p3.yzx + 33.33 );
	return fract( ( p3.x + p3.y ) * p3.z );
}

void main() {
	vec2 uv = var_TexCoord;

	// DUDE CRT monitor post (r_postCrt), Vulkan: folded into the resolve because the
	// VK scene image is not sampleable in place for a standalone pass. Barrel curvature
	// warps the scene sample position (outside the tube is black bezel); curvature 0
	// skips the warp so the fetch stays exact. The mask/scanline shade is the very last
	// step below. The backend only fills u_crtParms on Vulkan, so this whole block is a
	// no-op on GL (GL runs RB_RHI_CrtPass at swap instead) and when r_postCrt is 0.
	bool crtOn = u_crtParms.x > 0.5;
	if ( crtOn && u_crtParms2.x > 0.0 ) {
		uv = DudeCrtWarp( uv, u_crtParms2.x );
		if ( any( lessThan( uv, vec2( 0.0 ) ) ) || any( greaterThan( uv, vec2( 1.0 ) ) ) ) {
			fragColor = vec4( 0.0, 0.0, 0.0, 1.0 );
			return;
		}
	}

	// Chromatic aberration used to be folded in here; it now runs as a scene-only pass before the
	// HUD (RB_RHI_ChromaticAberration), so the resolve is a straight fetch and localParam0.w is free
	// for the DUDE white-hot tint.
	vec3 color = dudeFiniteColor( texture( u_hdrScene, uv ).rgb );	// an overflowed pixel stays white

	// DUDE CRT horizontal beam bleed, done HERE in HDR (before exposure/tonemap) so bright
	// highlights smear sideways and then roll off like real phosphor bloom. No-op off VK / off.
	if ( crtOn && u_crtParms3.x > 0.0 ) {
		float texW = float( textureSize( u_hdrScene, 0 ).x );
		vec3 hblur = DudeCrtHorizBlur( u_hdrScene, uv, ( texW > 0.0 ) ? 1.0 / texW : 0.0, u_crtParms3.y );
		color = DudeCrtBleed( color, hblur, u_crtParms3.x );
	}

	// HDR bloom (Phase C): add the half-res glow into the linear scene BEFORE exposure/tonemap, so
	// it's exposed and rolled off by the curve like real light. u_color.w = strength; 0 = off. The
	// bloom target is half-res, so this bilinear-samples it up to full res.
	if ( u_color.w > 0.0 ) {
		color += texture( u_bloom, uv ).rgb * u_color.w;
	}

	// exposure + tonemap: map the linear HDR scene into display [0,1] before grain/gamma.
	// Mode 0 with exposure 1.0 is a passthrough, so the default (r_hdrTonemap 0) is
	// bit-identical to the pre-tonemap resolve. Grain then runs on the display-range image.
	// Eye adaptation (Phase B1): when its flag is set, the exposure comes from the 1x1
	// adapted-exposure texture instead of the static r_hdrExposure.
	float exposure = ( u_windowCoord.x > 0.5 ) ? texelFetch( u_adaptedExposure, ivec2( 0 ), 0 ).r
	                                            : u_localParam0.x;
	// DUDE adaptive white point (r_hdrAdaptWhitePoint) rides the eye-adapt 1x1 .a; 0 when eye-adapt
	// off or the feature is disabled, so the DUDE shoulder stays static.
	float dudeWhitePoint = ( u_windowCoord.x > 0.5 ) ? texelFetch( u_adaptedExposure, ivec2( 0 ), 0 ).a : 0.0;
	color = DudeTonemap( color, exposure, int( u_localParam1.w + 0.5 ), u_windowCoord.z, u_windowCoord.w, u_localParam0.w, dudeWhitePoint );

	// eye-adapt low-light response: brightenFrac (0 neutral .. ~1 at full dark boost) from the 1x1
	// exposure's .b. Desaturate toward gray as it ramps (scotopic vision — colours wash out in the
	// dark); u_color.z is the amount at full brighten (0.25 = colours drop to ~75%). Then the grain
	// block below boosts noise by (1 + brightenFrac * u_color.y) — high-gain sensor/eye noise.
	float brightenFrac = ( u_windowCoord.x > 0.5 ) ? texelFetch( u_adaptedExposure, ivec2( 0 ), 0 ).b : 0.0;
	if ( brightenFrac > 0.0 && u_color.z > 0.0 ) {
		float gray = dot( color, vec3( 0.2126, 0.7152, 0.0722 ) );
		color = mix( color, vec3( gray ), brightenFrac * u_color.z );
	}

	// film grain: triangular monochrome noise through a filmic beta-curve response —
	// zero at pure black (no clip-lift greying of the void), peaking around 25%
	// luminance, tapering off in highlights. Same curve as postprocess.frag; the HDR
	// luma is clamped so >1 highlights sit at the (near-zero) white end of the curve.
	if ( u_localParam0.y > 0.0 ) {
		vec2 cell = floor( gl_FragCoord.xy / max( u_localParam1.x, 1.0 ) );
		vec2 seed = vec2( u_localParam0.z * 311.7, u_localParam0.z * 173.3 );
		float noise = 0.5 * ( hash12( cell + seed ) + hash12( cell + seed + vec2( 42.13, 59.71 ) ) ) - 0.5;
		float l = clamp( dot( color, vec3( 0.299, 0.587, 0.114 ) ), 0.0, 1.0 );
		float response = 2.18 * sqrt( l ) * pow( 1.0 - l, 1.5 );
		// eye-adapt low-light grain: boost noise with the brighten fraction (hoisted above).
		float grainAmt = u_localParam0.y * ( 1.0 + brightenFrac * u_color.y );
		color += noise * grainAmt * response;
	}

	// gamma / brightness. On Vulkan the r_gammaInShader correction is folded in here
	// (the backend has no separate LDR gamma tail); GL passes identity and keeps its
	// standalone gammabrightness pass, so this is an exact passthrough there. Matches
	// R_SetColorMappings: out = pow( clamp( color * brightness, 0, 1 ), 1/gamma ).
	if ( u_localParam1.y != 1.0 || u_localParam1.z != 1.0 ) {
		color = clamp( color * u_localParam1.y, 0.0, 1.0 );
		color = pow( color, vec3( u_localParam1.z ) );
	}

	// eye-adapt debug: overlay two small squares on the live scene (so you keep a view of the
	// world). LEFT box = adapted exposure (*0.2, ~2.5 = mid-gray); RIGHT box = measured scene
	// luminance. The RIGHT box is the diagnostic — if it does not track the scene as you look at
	// dark vs bright, the luminance measurement (not the formula) is the problem. u_color.x =
	// aspect (w/h) keeps the boxes square; they sit low to stay clear of the console.
	if ( u_windowCoord.y > 0.5 ) {
		vec2  e = texelFetch( u_adaptedExposure, ivec2( 0 ), 0 ).rg;   // r = exposure, g = log-luma
		float halfH = 0.18;
		float halfW = halfH / max( u_color.x, 0.01 );
		vec2  dL = abs( var_TexCoord - vec2( 0.30, 0.76 ) );
		vec2  dR = abs( var_TexCoord - vec2( 0.70, 0.76 ) );
		if ( dL.x < halfW && dL.y < halfH ) {
			color = vec3( e.r * 0.2 );
		} else if ( dR.x < halfW && dR.y < halfH ) {
			color = vec3( ( e.g + 9.0 ) / 12.0 );
		}
	}

	// DUDE CRT: the outermost "display" transform — phosphor mask + scanline beam over
	// the finished, tonemapped frame (scene + HUD). No-op unless the backend filled it.
	if ( crtOn ) {
		color = DudeCrtShade( color, uv, gl_FragCoord.xy, u_crtParms, u_crtParms2 );
	}

	fragColor = vec4( color, 1.0 );
}
