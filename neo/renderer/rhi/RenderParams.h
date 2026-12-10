/*
===========================================================================
Doom 3 GPL Source Code (see ArbProgram.h for license header)
===========================================================================
*/

#ifndef __RENDERPARAMS_H__
#define __RENDERPARAMS_H__

// C++ mirror of the shared per-draw uniform block in shaders/renderparms.glsl.
// The block is all mat4/vec4 members, so the std140 layout is trivially packed
// (no padding anywhere) and this plain struct matches it byte for byte on
// every backend — asserted below. Keep member order in lockstep with the GLSL.
//
// Member comments documenting which ARB program.env[N]/local[N] slot each
// value replaces live in renderparms.glsl.

namespace rhi {

struct RenderParams {
	float	mvpMatrix[16];
	float	modelViewMatrix[16];
	float	projectionMatrix[16];

	float	localLightOrigin[4];
	float	localViewOrigin[4];
	float	lightProjectionS[4];
	float	lightProjectionT[4];
	float	lightProjectionQ[4];
	float	lightFalloffS[4];
	float	bumpMatrixS[4];
	float	bumpMatrixT[4];
	float	diffuseMatrixS[4];
	float	diffuseMatrixT[4];
	float	specularMatrixS[4];
	float	specularMatrixT[4];
	float	vertexColorModulate[4];
	float	vertexColorAdd[4];
	float	modelMatrixRow0[4];
	float	modelMatrixRow1[4];
	float	modelMatrixRow2[4];

	float	diffuseModifier[4];
	float	specularModifier[4];
	float	screenCorrection[4];
	float	windowCoord[4];

	float	localParam0[4];
	float	localParam1[4];

	float	depthTexRecip[4];
	float	particleRadius[4];
	float	channelMask[4];

	float	color[4];
	float	alphaTest[4];
	float	texGen0S[4];
	float	texGen0T[4];
	float	texGen0Q[4];
	float	texGen1S[4];
	float	texGen1T[4];

	float	clipPlane[4];	// subview near-clip plane in model-local space
							// (zfill gl_ClipDistance; 0 when no clip plane)

	float	specularParms[4];	// interaction specular tuning: x = scale, y = exponent,
								// z = shading model (0 LUT / 1 Blinn-Phong / 2 Phong), w unused

	float	shadowParms[4];		// x = shadow technique (0 none / 1 projected-2D /
								// 2 point-cube), y = texel size (1/res), z = depth-
								// compare bias, w = light range (point-cube radial
								// normalizer; unused for the 2D path). The 2D lookup
								// reuses the light-projection texgen (S/T/Q + falloff);
								// the cube lookup uses the world-space light->frag dir.

	float	occlusionParms[4];	// DUDE material AO map (docs/occlusion-maps.md): x = enable
								// (this surface has an occlusion stage and r_occlusionMaps is
								// on), y = ambient-term strength, z = direct-diffuse strength,
								// w = r_pbrEnvScale (PBR Phase C.1 metal environment floor,
								// riding the spare slot). Map sampled on unit 10, diffuse UV.

	float	pbrParms[4];		// DUDE PBR interaction path (docs/pbr-materials.md): x =
								// metalness (sanity-clamped to [0,1]), y = roughness,
								// z = enable (r_pbr, non-ambient interactions only), w =
								// specular energy scale (r_pbrSpecScale). Phase A fills global
								// fallbacks; Phase B swaps in per-material values.
	float	pbrParms2[4];		// DUDE PBR extras: x = metal diffuse-kill strength kd
								// (= 1 - r_pbrMetalDiffuse); diffuse *= 1 - metal*kd, so
								// kd < 1 retains the asset albedo colour on metals.
								// Shadow riders: y = slope-scaled bias strength
								// (r_shadowMapSlopeBias), z = static/dynamic split
								// hasDynamicLayer flag, w = normal-offset bias in texels
								// (r_shadowMapNormalOffset; cube + sun lookups).

	float	tessParms[4];		// DUDE tessellation (docs/tessellation.md): x = tess level
								// (subdivision cap; 1 = flat), y = max view distance for the
								// LOD falloff (beyond it factor rolls to 1), z = displacement
								// strength (0 = pure PN smoothing), w = min model-space edge
								// length to subdivide. Read by the .tesc/.tese stages only;
								// 0 on every non-tessellated draw. (The UV-seam displacement
								// mask is per-VERTEX, not a uniform -- see tess.glsl.)

	float	parallaxParms[4];	// DUDE parallax occlusion mapping (docs/parallax.md):
								// x = enable, y = height depth in UV units, z = min march
								// steps (head-on), w = max march steps (grazing). Height map
								// on unit 11; 0 on every non-parallax draw.
	float	parallaxParms2[4];	// DUDE parallax extras: x = self-shadow strength (0 = off,
								// r_parallaxShadow), y = height source (0 runtime R, 1 sidecar
								// alpha), z = the height level kept on the polygon, w = sin of
								// the grazing limit (r_parallaxMinAngle). See renderparms.glsl.

	float	shadowProjectionS[4];	// UNBAKED light-projection texgen for the 2D shadow-map
	float	shadowProjectionT[4];	// lookup. The cookie texgen (lightProjectionS/T/Q) carries
	float	shadowProjectionQ[4];	// the light stage's texture matrix (rotating fan gobos etc.);
								// the shadow depth map is rendered with the RAW projection, so
								// the shadow must be sampled raw too or it swims with the
								// animation. Filled only on the projected-2D shadow path.
	float	shadowFalloffS[4];	// DUDE sun shadow maps (docs/shadow-research.md item 1): the
								// virtual projection's DEPTH plane. Oversize-omni/parallel "sun"
								// lights render their map through a per-view fitted virtual
								// frustum whose linear depth is this plane — the light's own
								// falloff texgen (a point light's falloff) can't serve as the
								// compare reference there. Filled only on the sun path (mode 3).

	float	prevMvpMatrix[16];	// DUDE motion vectors (docs/fsr-temporal-pipeline.md R1/A2): the
								// PREVIOUS rendered frame's model->clip for this surface's space
								// (un-jittered; same VK z-remap convention as mvpMatrix). gbuffer.
								// {vert,tese} project the vertex through both this and mvpMatrix and
								// write the per-object screen velocity (currUV - prevUV) into the
								// 3rd MRT. Filled ONLY by the VK normal prepass when r_motionVectors
								// is on; 0 (unused) on every other draw. Appended LAST so no existing
								// member's std140 offset shifts.

	float	rtParms[4];			// DUDE RT sun shadows (docs/rtx-shadow-roadmap.md R3): x/y = the
								// scene TLAS device address, low/high 32-bit halves BIT-CAST into
								// the floats (memcpy here, floatBitsToUint in the shader - a value
								// cast would mangle them through the 24-bit mantissa), z = ray-origin
								// offset along the surface normal in world units (self-intersection
								// guard - the receiving triangle is in the BLAS), w = max ray length.
								// Filled only when shadowParms.x == 4 (VK + RT hardware); 0 elsewhere.

	float	depthParms[4];		// window depth -> view z for this view: 1/vz = raw * x + y, from the
								// view's projection (RB_RHI_FillDepthParms). Every depth-reading pass
								// fills it; the shaders fall back to the play-time constants when
								// x == 0. The game sets r_znear to 1 for cinematic cameras
								// (idGameLocal::SetCamera), which the old hard-coded pair - valid for
								// r_znear 3 only - ignored. Appended LAST.

	float	skinParms[4];		// DUDE skin / flesh subsurface scattering (docs/skin-shading.md):
								// x = blend strength (0 = off; only skin/flesh-classified materials,
								// direct light, non-film draws carry a non-zero value), yzw = the
								// per-channel diffuse wrap widths (red widest -> warm terminator).
								// interaction.frag adds the wrapped-diffuse EXCESS over Lambert as
								// extra diffuse light; 0 on every other draw. Appended LAST.

	float	contactParms[4];	// DUDE screen-space contact shadows (docs/contact-shadows.md): a short
								// view-space march from the fragment toward the light samples _currentDepth
								// (unit 16) for a nearer occluder, grounding small geometry shadow maps
								// miss. x = step count (0 = off - the shader early-outs), y = march length
								// (world units), z = depth-compare thickness (world units), w = darkening
								// strength (0..1). Filled only on non-ambient interaction draws when
								// r_contactShadows is on and the depth capture is ready; needs modelView/
								// projection/depthParms/depthTexRecip/windowCoord.z, filled alongside.
								// Raster tiers only (UN uses r_rtAllLights). 0 = off.
	float	tessParms2[4];		// DUDE GPU-skin weld decoupling (docs/gpu-offload-plan.md): x = 1 when THIS
								// draw is a GPU-derived skin whose gpuSkinVB normal was seam-WELDED (so PN
								// tessellation stays crack-free). The lit vertex shaders then rebuild the
								// UN-welded per-vertex normal from the (un-welded) tangents for LIGHTING only
								// -- cross(T,B) oriented to the welded normal, exact for the orthonormal derive
								// frame -- so the welded geometry gets no seam tear and the shading gets no
								// hard-edge "cut". 0 = use attr_Normal as-is (static / option-B / non-welded).
								// yzw spare.

	float	vertexColorModulate2[4];	// ReSTIR DI/RTGI albedo capture, SECOND diffuse stage's vertex-colour mode
	float	vertexColorAdd2[4];			// (vertexColorModulate/Add is the FIRST stage's). A vertex-COLOUR BLEND
								// material (textures/rock/sandblend2: sand*vertexColor + rock*inverseVertexColor)
								// has two diffuse stages with OPPOSITE modes; gbuffer.frag weights each stage by
								// its OWN term (vcA on stage A, vcB on stage B) so the deferred albedo matches the
								// forward blend instead of one weight on the sum (which collapsed the rock layer to
								// black on sand-blended ground -> DI too dark). Default IGNORE (add2 = 1): a
								// crossfade (same mode on both) stays byte-identical. Appended LAST.

	float	ormParms[4];		// DUDE Phase D PBR sidecar (docs/pbr-materials.md sec. 7): unit 10 carries a packed
								// <diffuse>_orm / _rmao texture instead of a plain AO map. x = channel layout (0 = plain
								// AO map in R, 1 = ORM: R AO / G rough / B metal, 2 = RMAO: R rough / G metal / B AO),
								// y = 1: the texture's roughness/metalness replace u_pbrParms.yx (interaction.frag's
								// r_pbr branch, gbuffer.frag's material attachment). w = 1: gbuffer.frag writes the
								// surface AO to the material attachment's .a for r_pbrDebugView. z = 1: the in-game PBR
								// editor's live channel edit applies (ormAdjust below).
								// The AO channel still obeys u_occlusionParms.x. 0 on every draw without a sidecar.

	float	ormAdjust[3][4];	// DUDE in-game PBR editor: live edit of the sidecar being edited, applied when ormParms.z
								// is set. [0] = brightness, [1] = contrast, [2] = gamma; xyz = AO, roughness, metalness.
								// v' = pow( clamp( ( v - 0.5 ) * contrast + 0.5 + brightness, 0, 1 ), 1 / gamma ),
								// the same formula "Save to texture" writes (R_PbrSidecarAdjustValue).

	float	ormGlobal[3][4];	// DUDE: the global sidecar adjust (r_pbrSidecarAO / Rough / Metal), the same three steps as
								// ormAdjust, applied to EVERY sidecar draw (ormParms.x >= 1) before ormAdjust: a live preview
								// of the extractor's --ao-adjust / --rough-adjust / --metal-adjust. Filled identity when off.
	float	ormBaked[3][4];		// DUDE: what the sidecars were baked with (pbr/pbr_sidecar_baked.cfg, same layout as
								// ormGlobal): undone before ormGlobal applies, so sliders equal to the bake = the textures
								// as baked. Identity (0, 1, 1) when none recorded.
	float	contactParms2[4];	// DUDE screen-space contact shadows, second vec4 (docs/contact-shadows.md):
								// x = tan of the penumbra cone half-angle (r_contactShadowSoftness): each pixel of a
								// 2x2 quad marches one of four directions spread over that cone toward the light and
								// the quad averages them, so the shadow edge widens with distance from the occluder.
								// yzw spare. Filled with contactParms. Appended LAST.
	float	aoParms[4];			// DUDE light-aware AO (r_aoLightAware, docs/ssao-gtao.md "Light-aware AO"): x = strength 0..1.
								// 0 (every other draw) = AO darkens direct light by the fixed r_ssaoDirectLight /
								// r_occlusionMapDirect share; above 0 that share fades where this light reaches the occluded
								// spot (GTAO bent cone, parallax self-shadow). y = 1: baked / sidecar AO on direct light as
								// micro-shadows (r_aoMicroShadows). Interaction draws + restir_di_apply. zw spare.

	float	crtParms[4];		// DUDE CRT monitor post (r_postCrt, docs/crt-post.md): x = mode (0 off, 1 aperture
								// grille, 2 shadow mask, 3 slot mask), y = scanline strength (0..1), z = phosphor-mask
								// strength (0..1), w = scanline period in PHYSICAL display pixels (whole number, so the
								// beam lands on the pixel grid — no beating/bleeding; r_postCrtScanlinePixels). Outermost
								// display transform over the finished frame (scene + HUD): folded into the HDR resolve
								// on Vulkan, a standalone swap-time pass on GL. 0 = off. Appended LAST.
	float	crtParms2[4];		// DUDE CRT extras: x = barrel curvature (0 = flat glass), y = corner vignette (0..1),
								// z = brightness boost countering mask/scanline darkening (1 = none), w = aperture
								// stripe sharpness (0 soft .. 1 crisp). Appended LAST.
	float	crtParms3[4];		// DUDE CRT horizontal beam bleed: x = glow strength (0 = off; bright colours smear
								// sideways into neighbours, the brighter the more), y = glow width in display pixels
								// (tap spacing). On VK the bleed is done in HDR before the tonemap (highlights bloom
								// then roll off); on GL in display space. zw spare. Appended LAST.
};

// window depth -> view z for a view, from its projection matrix (column-major GL layout):
//   z_ndc = -P10 - P14 / vz,  raw = ( z_ndc + 1 ) / 2   =>   1/vz = raw * ( -2 / P14 ) + ( 1 - P10 ) / P14
// In play (r_znear 3) that is ( 0.33333333, -0.33316667 ); the game lowers r_znear to 1 for cinematic
// cameras, and renderView.cramZNear would quarter it again. Leaves x == 0 (= shader falls back to the play pair) on a degenerate matrix.
inline void FillDepthParms( RenderParams &p, const float *proj ) {
	if ( proj != 0 && proj[14] != 0.0f ) {
		p.depthParms[0] = -2.0f / proj[14];
		p.depthParms[1] = ( 1.0f - proj[10] ) / proj[14];
	}
}

// 4 mat4 (256) + 68 vec4 (1088) = 1344 bytes, zero padding
static_assert( sizeof( RenderParams ) == 1344, "RenderParams must match the std140 layout of renderparms.glsl" );

} // namespace rhi

#endif /* !__RENDERPARAMS_H__ */
