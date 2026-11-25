// New shader (was fixed function): depth prepass fill, with texcoords for
// the optional alpha-tested (perforated) surfaces.

#include "renderparms.glsl"

layout(location = 0) in vec4 attr_Position;
layout(location = 1) in vec2 attr_TexCoord;
layout(location = 2) in vec3 attr_Normal;
// DUDE tessellation (docs/tessellation.md): the alpha channel carries the
// per-vertex UV-seam displacement mask idMD5Mesh stamps in (see tess.glsl).
// Unused otherwise by this stage.
layout(location = 5) in vec4 attr_Color;

VARY(0) out vec2 var_TexCoord;
// model-space position + normal for the tessellation stages (DUDE tessellation,
// docs/tessellation.md); var_TexBump feeds Phase 2 displacement. All unconsumed by
// zfill.frag in the flat pipeline.
VARY(1) out vec3 var_ModelPos;
VARY(2) out vec4 var_ModelNormal;	// .w = UV-seam displacement mask
VARY(3) out vec2 var_TexBump;
VARY(4) out float var_ClipDist;		// subview clip plane distance (zfill.frag discards below 0)

void main() {
	var_ModelPos = attr_Position.xyz;
	var_ModelNormal = vec4( attr_Normal, attr_Color.a );

	vec4 st = vec4( attr_TexCoord, 0.0, 1.0 );
	var_TexCoord = vec2( dot( st, u_diffuseMatrixS ), dot( st, u_diffuseMatrixT ) );
	var_TexBump = vec2( dot( st, u_bumpMatrixS ), dot( st, u_bumpMatrixT ) );

	// subview clip plane (mirrors, camera views, game portals): the signed distance in model-local
	// space, tested per fragment in zfill.frag. DUDE (2026-11-25): this was gl_ClipDistance, which
	// re-slices every triangle crossing the plane; the lit passes draw the same triangles uncut and
	// keep only fragments of EQUAL depth, and a sliced triangle's interpolated depth differs from the
	// uncut one in its last bits - the walls running through a mirror's plane lost their light in a
	// dither of black dots (Prey's roadhouse restroom). Discarding behind the plane leaves the
	// triangles alone, as Doom 3's alpha-notch clip did. u_clipPlane is 0 when unused: nothing discards.
	var_ClipDist = dot( vec4( attr_Position.xyz, 1.0 ), u_clipPlane );

	gl_Position = u_mvpMatrix * attr_Position;
}
