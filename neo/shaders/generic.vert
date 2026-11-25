// New shader (was fixed function): GUI/2D drawing and plain old-style material
// stages. Texture matrix via the diffuse matrix slots; vertex color modes via
// modulate/add (1.0 / color / 1-color), then scaled by the stage color.

#include "renderparms.glsl"

layout(location = 0) in vec4 attr_Position;
layout(location = 1) in vec2 attr_TexCoord;
layout(location = 2) in vec3 attr_Normal;
// DUDE tessellation (docs/tessellation.md): the alpha channel carries the per-vertex
// UV-seam displacement mask idMD5Mesh stamps in (see tess.glsl). Also the ordinary
// vertex colour for 2D / vertex-lit stages — the two never collide because a stage
// that reads vertex colour isn't a tessellated body surface and vice-versa.
layout(location = 5) in vec4 attr_Color;
#ifdef DUDE_GENERIC_PARALLAX
layout(location = 3) in vec3 attr_Tangent;
layout(location = 4) in vec3 attr_Bitangent;
#endif

VARY(0) out vec2 var_TexCoord;
VARY(1) out vec4 var_Color;
// model-space position + normal for the tessellation stages (DUDE tessellation,
// docs/tessellation.md); consumed only when this draw is tessellated. var_ModelNormal.w
// = the UV-seam mask and var_TexBump feeds Phase-2 displacement, so an on-body blend
// stage (e.g. the imp burning-corpse ember) displaces bit-identically to zfill.tese and
// survives depth-EQUAL. Unused by generic.frag / 2D draws.
VARY(2) out vec3 var_ModelPos;
VARY(3) out vec4 var_ModelNormal;	// .w = UV-seam displacement mask
VARY(4) out vec2 var_TexBump;
#ifdef DUDE_GENERIC_PARALLAX
// generic_parallax.vert: var_TexBump is the parallax height's UV (u_bumpMatrix = that texture's stage matrix,
// RB_RHI_StageParallax) and this the view vector in tangent space, built as interaction.vert builds it
VARY(5) out vec3 var_TexViewVec;
#endif
#ifdef DUDE_GENERIC_SCREEN
// generic_screen.vert: a "texgen screen" stage drawing its own image (Prey: the spirit glow on the liquid Jen and
// grandfather, the shuttle cockpit's growth, the bow vision). Doom 3's fixed-function texgen (draw_common.cpp
// RB_PrepareStageTexturing, TG_SCREEN) takes s, t, q from the clip-space position and runs them through the stage
// texture matrix; the divide by q happens per fragment (generic.frag), as the projective lookup did.
VARY(6) out vec3 var_ScreenCoord;	// s, t, q
#endif

void main() {
	var_ModelPos = attr_Position.xyz;
	var_ModelNormal = vec4( attr_Normal, attr_Color.a );

	vec4 st = vec4( attr_TexCoord, 0.0, 1.0 );
	var_TexCoord = vec2( dot( st, u_diffuseMatrixS ), dot( st, u_diffuseMatrixT ) );
	var_TexBump = vec2( dot( st, u_bumpMatrixS ), dot( st, u_bumpMatrixT ) );

	var_Color = ( attr_Color * u_vertexColorModulate + u_vertexColorAdd ) * u_color;

#ifdef DUDE_GENERIC_PARALLAX
	vec3 nLit = dudeUnweldedLightNormal( attr_Normal, attr_Tangent, attr_Bitangent );
	vec3 toView = normalize( u_localViewOrigin.xyz - attr_Position.xyz );
	var_TexViewVec = vec3( dot( attr_Tangent, toView ), dot( attr_Bitangent, toView ), dot( nLit, toView ) );
#endif

	gl_Position = u_mvpMatrix * attr_Position;
#ifdef DUDE_GENERIC_SCREEN
	vec4 stq = vec4( gl_Position.x, gl_Position.y, 0.0, gl_Position.w );
	var_ScreenCoord = vec3( dot( stq, u_diffuseMatrixS ), dot( stq, u_diffuseMatrixT ), gl_Position.w );
#endif
}
