// Translated from the soft-particle ARB fragment shader embedded in
// draw_arb2.cpp (from The Dark Mod 2.04, (C) Broken Glass Studios).
// Fades particles where they approach scene geometry, using _currentDepth.
//
// CAUTION: depth_consts is derived from Doom 3's hard-coded near-infinite-zFar
// projection matrix in GL clip conventions. The Vulkan backend's 0..1 depth
// projection changes these constants — recompute them there (see README).

#include "renderparms.glsl"

SAMPLER_BINDING(0) uniform sampler2D u_diffuseMap;   // particle diffuse
SAMPLER_BINDING(1) uniform sampler2D u_currentDepth; // _currentDepth copy
SAMPLER_BINDING(2) uniform sampler2D u_sceneColor;   // _currentRender copy (smoke-darkness blend, lit smoke)
SAMPLER_BINDING(3) uniform sampler2D u_smokeLight;   // lit smoke: Path Tracing's albedo-free DI buffer (read when localParam1.z > 0)
SAMPLER_BINDING(4) uniform sampler2D u_sceneBlur;    // the pre-smoke capture's mip pyramid, level 0 = half size (u_windowCoord.w > 0, .z = last level)

// the pre-smoke capture's texcoord for a fragment position (u_localParam1.w flips the row on Vulkan, 0 on GL),
// clamped to the view's own rectangle of the capture (u_diffuseModifier: .zw first, .xy last valid texcoord). The
// capture can be bigger than the view, and taps spread past the screen edge would read stale texels of older
// frames there (GitHub #40: colour blow-ups at the right / top edges where smoke crosses them).
vec2 sceneUV( vec2 frag ) {
	return clamp( frag * u_localParam1.xy + vec2( 0.0, u_localParam1.w ), u_diffuseModifier.zw, u_diffuseModifier.xy );
}

// DUDE: the scene behind the smoke averaged over about `width` pixels around frag - a level of the capture's pyramid
// (RB_RHI_SmokeScenePyramid) whose texels are at least that wide, so taps spaced `width` apart overlap into one smooth
// blur. Read from the full-size capture, each tap was one sharp texel and a small bright thing behind the smoke came back
// as one copy per tap. The sampler snaps to the nearest level, hence the half-level bias: never finer than `width`.
// Without a pyramid (no mipped targets): the capture, as before.
vec3 sceneAt( vec2 frag, float width ) {
	if ( u_windowCoord.w > 0.5 ) {
		float lod = clamp( log2( max( width, 1.0 ) ) - 0.5, 0.0, u_windowCoord.z );	// level 0 texels are 2 px
		return textureLod( u_sceneBlur, sceneUV( frag ), lod ).rgb;
	}
	return texture( u_sceneColor, sceneUV( frag ) ).rgb;
}

// DUDE lit smoke (r_smokeLit): the light around a puff, averaged over five taps spread across its size on screen, so
// the smoke takes the room's light rather than stencilling the detail of the wall behind it. Path Tracing
// (u_localParam1.z > 0): the DI buffer - direct + one bounce, no surface colour (1 = NRD YCoCg, 2 = linear), times its
// scale and a mid-grey 0.5 so its level compares with a lit background. Otherwise the background capture, half
// desaturated: it carries the wall's own colour, which should not paint the smoke.
vec3 smokeLightTap( vec2 frag, float r ) {
	if ( u_localParam1.z > 0.5 ) {
		vec3 c = texture( u_smokeLight, frag * u_screenCorrection.xy ).rgb;
		if ( u_localParam1.z < 1.5 ) {
			float t = c.x - c.z;
			c = vec3( t + c.y, c.x + c.z, t - c.y );		// NRD YCoCg -> linear (as ambientlight.frag's floor)
		}
		return max( c, vec3( 0.0 ) ) * ( u_screenCorrection.z * 0.5 );
	}
	return sceneAt( frag, r );		// the room's light, not the detail of the wall behind
}

vec3 smokeLight( float particleDist ) {
	// the puff's radius on screen, 4..64 px (windowCoord.x = focal length in pixels)
	float r = clamp( u_particleRadius.x * u_windowCoord.x / max( particleDist, 1.0 ), 4.0, 64.0 );
	vec2 f = gl_FragCoord.xy;
	vec3 c = smokeLightTap( f, r ) + smokeLightTap( f + vec2( r, 0.0 ), r ) + smokeLightTap( f - vec2( r, 0.0 ), r )
	       + smokeLightTap( f + vec2( 0.0, r ), r ) + smokeLightTap( f - vec2( 0.0, r ), r );
	c *= 0.2;
	if ( u_localParam1.z < 0.5 ) {
		float l = dot( c, vec3( 0.2126, 0.7152, 0.0722 ) );
		c = mix( vec3( l ), c, 0.5 );
	}
	return c;
}

// smoke density: the scene behind the puff (the pre-smoke capture), blurred over half the puff's radius on screen -
// what scattering through the smoke leaves of its detail. Centre + an 8-tap ring at about a third of that, each tap a
// pyramid level as wide as the ring (sceneAt), so the whole kernel spans about the radius with no tap showing.
vec3 sceneBlur( float particleDist ) {
	float r = 0.5 * clamp( u_particleRadius.x * u_windowCoord.x / max( particleDist, 1.0 ), 4.0, 64.0 );
	float ring = u_windowCoord.w > 0.5 ? 0.35 * r : r;		// no pyramid: the old full-size ring
	vec2 f = gl_FragCoord.xy;
	vec3 c = sceneAt( f, ring );
	for ( int i = 0; i < 8; i++ ) {
		float a = float( i ) * 0.785398;	// 45 degrees
		vec2 o = vec2( cos( a ), sin( a ) ) * ring;
		c += sceneAt( f + o, ring );
	}
	return c / 9.0;
}

VARY(0) in vec2 var_TexCoord;
VARY(1) in vec4 var_Color;

layout(location = 0) out vec4 fragColor;

void main() {
	vec2 depth_consts = DUDE_DEPTH_CONSTS();	// this view's pair (u_depthParms); falls back to the play-time constants
	 // .zw: the view's first pixel in the target (a cropped view on Vulkan; else 0)
	 vec2 depthTc = ( gl_FragCoord.xy - u_depthTexRecip.zw ) * u_depthTexRecip.xy;
	 float rawSceneRaw = texture(u_currentDepth, depthTc).x;	// unclamped: 1.0 over sky, < 0.9994 on geometry
	 float rawSceneDepth = min(rawSceneRaw, 0.9994);

	 // recover linear eye depth (Doom units) for both the occluding scene and
	 // this fragment. Negative and growing into the screen; the RCP is why the
	 // ARB overwrote scene_depth in place — the fade below must use the *linear*
	 // scene depth, not the raw depth-buffer value.
	 float sceneDepth = 1.0 / (rawSceneDepth * depth_consts.x + depth_consts.y);
	 float particleDepth = 1.0 / (gl_FragCoord.z * depth_consts.x + depth_consts.y);

	 // DUDE: the particle is drawn depth-tested, as without softening, and fades out only over the last
	 // few units in front of what it cuts into (1/u_particleRadius.y; 0 where it meets it), so only the
	 // hard intersection line goes. The Dark Mod's drew with no depth test and faded a sphere of the
	 // particle's radius about the sprite (plus a fade near the viewer), which let it show through
	 // anything nearer than that radius.
	 float fade = clamp((particleDepth - sceneDepth) * u_particleRadius.y, 0.0, 1.0);

	 vec4 fadeCol = clamp(vec4(fade) + u_channelMask, 0.0, 1.0);
	 vec4 diffuseTex = texture(u_diffuseMap, var_TexCoord);
	 fragColor = diffuseTex * fadeCol * var_Color;
	 // DUDE smoke density (below): how thick the puff is, from the puff itself before any light scales its colour
	 float density = clamp( max( fragColor.r, max( fragColor.g, fragColor.b ) ) * u_windowCoord.y, 0.0, 0.95 );

	 // Over a SKY opening (rawSceneRaw ~1.0, the engine's sky sentinel) the lit-smoke light taps and the density
	 // blur read a wide neighbourhood that reaches across the ridge silhouette and smears the lit / blurred
	 // mountain into the open sky - the ghost the player sees when looking up. Fade those neighbourhood effects
	 // out there: the open sky carries no scene light to tint the dust and no detail to scatter, so lit smoke
	 // falls back to the puff's authored colour and the density blur to the sharp local sample. Any real surface
	 // (rawSceneRaw < 0.9994) keeps both in full. sceneSky: 0 on geometry -> 1 over sky.
	 float sceneSky = smoothstep( 0.9980, 0.9994, rawSceneRaw );

	 // DUDE lit smoke (r_smokeLit = u_localParam0.w): the smoke takes the HUE of the light around it and its LEVEL
	 // relative to the reference (u_screenCorrection.w: authored brightness there, up to 2x in brighter light, dimmer
	 // in darker), blended in by the strength. Same particles as the darkness blend (the backend decides both). Hue and
	 // level by the brightest channel, not luminance: a saturated light (pure blue) then gives hue (0,0,1) at its own
	 // level instead of blowing the blue channel up 14x. Faded out over the open sky (sceneSky), where the light
	 // taps have no scene light of their own and would otherwise drag in the lit mountain behind the ridge.
	 float litStr = u_localParam0.w * ( 1.0 - sceneSky );
	 if (litStr > 0.0) {
		 vec3 light = smokeLight( -particleDepth );
		 float level = max( light.r, max( light.g, light.b ) );
		 vec3 hue = level > 1e-4 ? light / level : vec3( 1.0 );
		 vec3 lit = hue * clamp( level / u_screenCorrection.w, 0.0, 2.0 );
		 fragColor.rgb *= mix( vec3( 1.0 ), lit, litStr );
	 }

	 // DUDE smoke-darkness blend: dim smoke/steam/dust where the scene behind it is
	 // dark, so puffs fade into shadow instead of reading as grey blobs. Enabled by
	 // the backend (u_localParam0.x) for alpha-blended smoke and for additive
	 // particles whose material reads as smoke; additive fire/sparks/glares keep it
	 // at 0 and are left bright. Params: localParam0 (x = enable, y = floor opacity
	 // on black, z = knee luminance -> full), localParam1.xy (1/_currentRender size).
	 // See RB_RHI_RenderSoftParticleStage.
	 if (u_localParam0.x > 0.5) {
		 // u_localParam1.w flips the row on Vulkan (top-down gl_FragCoord vs the
		 // GL-layout _currentRender capture); 0 on GL, so the term is inert there
		 vec3 bg = texture(u_sceneColor, sceneUV(gl_FragCoord.xy)).rgb;
		 float bgLum = dot(bg, vec3(0.299, 0.587, 0.114));
		 float lit = clamp(bgLum / u_localParam0.z, 0.0, 1.0);   // 0 on black -> 1 at knee
		 float opacity = mix(u_localParam0.y, 1.0, lit);          // floor..1
		 // additive smoke ('blend add') carries its visibility in RGB; alpha-blended
		 // smoke carries it in alpha. channelMask.a marks additive (backend sets
		 // additive -> (0,0,0,1), alpha -> (1,1,1,0)).
		 if (u_channelMask.a > 0.5) {
			 fragColor.rgb *= opacity;
		 } else {
			 fragColor.a *= opacity;
		 }
		 density *= opacity;
	 }

	 // DUDE smoke density (r_smokeDensity; u_windowCoord.y = gain, 0 = off): ADDITIVE smoke only ever adds light, so
	 // what is behind a puff stays sharp and just gets brighter. With a gain the backend draws the puff premultiplied
	 // (ONE, ONE_MINUS_SRC_ALPHA): alpha = its density hides that share of the scene behind it, and most of that share
	 // comes back as the scene behind BLURRED over part of the puff's size - the light scattered forward through the
	 // smoke - so detail behind a thick puff softens and dims while its own glow (the RGB above) stays. The rest is
	 // absorbed (SMOKE_SCATTER). The blur reads the pre-smoke capture, so stacked puffs each blur the unsmoked scene.
	 // DUDE r_smokeScatter: DARK, absorbing smoke (soot) vs bright, scattering vapour (steam/fog/dust).
	 // The density blur above models forward scattering - the medium passing a blurred copy of the scene
	 // behind it - which is right for high-albedo vapour but wrong for soot, which ABSORBS that light
	 // instead of scattering it, so it should obscure and darken the background rather than act like
	 // frosted glass (single-scattering albedo; Hillaire/Frostbite, Wronski). u_particleRadius.z marks a
	 // soot-named material; the puff's own albedo (its diffuse * vertex colour) modulates it, so a dark
	 // core absorbs most and a bright sunlit edge still scatters like vapour. scatterFrac is the fraction
	 // of the vapour forward-scatter the soot keeps (u_particleRadius.w = r_smokeScatter); the rest is
	 // absorbed - turned into extra coverage so the smoke obscures what was behind it.
	 float soot = 0.0;
	 if ( u_particleRadius.z > 0.5 ) {
		 float albedoLum = dot( diffuseTex.rgb * var_Color.rgb, vec3( 0.299, 0.587, 0.114 ) );
		 soot = 1.0 - smoothstep( 0.15, 0.6, albedoLum );	// dark puff -> absorbing, bright -> scattering
	 }
	 float scatterFrac = mix( 1.0, u_particleRadius.w, soot );	// 1 = vapour, -> r_smokeScatter for soot

	 if ( u_windowCoord.y > 0.0 ) {
		 // The density blur reads a WIDE kernel (ring + pyramid) of the scene behind the puff. Over a SKY
		 // opening that kernel reaches across the silhouette and drags the geometry behind the ridge up into
		 // the open sky - a smeared ghost of the mountains that follows the view as you look up. The sky has
		 // no detail to scatter forward anyway, so where the scene behind this fragment is sky, collapse the
		 // kernel to the sharp LOCAL sample (the sky itself); real geometry keeps the full blur. rawSceneRaw
		 // (unclamped) is 1.0 over sky and < 0.9994 on any surface, the engine's sky sentinel.
		 float bgBlurGate = 1.0 - sceneSky;
		 vec3  localScene = texture( u_sceneColor, sceneUV( gl_FragCoord.xy ) ).rgb;	// sharp, local (= sky over sky)
		 vec3  scatterScene = ( bgBlurGate > 0.0 )
		     ? mix( localScene, sceneBlur( -particleDepth ), bgBlurGate )	// geometry: softened; sky edge: toward local
		     : localScene;													// pure sky: skip the wide kernel entirely

		 if ( u_channelMask.a > 0.5 ) {
			 // ADDITIVE smoke is premultiplied (ONE / ONE_MINUS_SRC_ALPHA): alpha = density already hides that
			 // share of the background, and the forward scatter adds a blurred copy back. Soot keeps less of
			 // that scattered copy, so the hidden share stays dark - it obscures instead of glowing through.
			 const float SMOKE_SCATTER = 0.7;
			 fragColor.rgb += density * SMOKE_SCATTER * scatterFrac * scatterScene;
			 fragColor.a = density;
		 } else {
			 // ALPHA smoke (barrelpoof - the dark smoke over fires and burning monsters) already hides what is behind it by
			 // its alpha, but what shows through stays sharp. Replace a share b of that see-through part with the scene
			 // behind BLURRED - none at the thin edges, most of it in the dense core: b = (1 - a) * saturate( a * gain ).
			 // Drawn with its own SRC_ALPHA blend: out = a * rgb + b * blur + (1 - a - b) * dst, energy-preserving (detail
			 // softens, the brightness stays). For soot, the share that vapour would forward-scatter is instead ABSORBED:
			 // it becomes coverage (aEff), so the smoke hides and darkens that part rather than passing a sharp or blurred
			 // image of it through. scatterFrac 1 (vapour) leaves this identical to before.
			 float a = fragColor.a;
			 float bVapour = ( 1.0 - a ) * clamp( a * u_windowCoord.y, 0.0, 1.0 );
			 float b = bVapour * scatterFrac;		// forward-scattered share that survives the medium
			 float aEff = a + ( bVapour - b );		// the absorbed remainder becomes smoke coverage (soot obscures)
			 float a2 = aEff + b;
			 if ( a2 > 1e-4 ) {
				 fragColor.rgb = ( aEff * fragColor.rgb + b * scatterScene ) / a2;
				 fragColor.a = a2;
			 }
		 }
	 }
}
