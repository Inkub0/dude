// DUDE motion blur (r_motionBlur, docs/motion-blur.md), pass 1 of 5: the per-pixel blur vector.
//
// Splits each pixel's screen motion into the part the CAMERA causes and the part the OBJECT itself
// adds, and exposes each for its own shutter: the camera share for a 180-degree shutter at
// r_motionBlurCameraFps, the object share at r_motionBlurObjectFps. Each exposure is fixed in
// time, so a streak keeps its length on screen at any game frame rate. Writes one RGBA16F texel
// per view pixel:
//   .xy = the HALF-streak vector in VIEW-HEIGHT units (x multiplied by the aspect, so a length
//         means the same on both axes), clamped to r_motionBlurMaxRadius
//   .z  = linear view depth in world units (sky = MB_SKY_DEPTH)
//   .w  = 1 where the pixel is left out of the blur (the view weapon), else 0
//
// The camera share is this pixel's depth reprojected by camera motion alone (the shared
// current-view -> previous-clip matrix); the object share is the velocity buffer minus it. Both
// are measured from the pixel's UN-jittered position, the convention the velocity write uses
// (gbuffer.frag cancels the jitter), so a static wall carries no jitter-sized "object motion".
//
// Target pass at the view's size. The render-target images (velocity, normal) are read at
// var_TexCoord and the depth capture at gl_FragCoord - the same mix ssao_temporal.frag uses.
//
//   unit 0 (u_velocity)     = velocity MRT (currUV - prevUV, GL +Y-up UV, jitter-free)
//   unit 1 (u_normalBuffer) = normal G-buffer; alpha = the AO / weapon mask (0 = view weapon)
//   unit 2 (u_currentDepth) = scene depth capture
//   u_depthTexRecip.xy = gl_FragCoord -> _currentDepth tc
//   u_depthParms       = this view's depth linearisation (DUDE_DEPTH_CONSTS)
//   u_localParam0 = ( camera exposure / frame time * 0.5, object exposure / frame time * 0.5,
//                     max half-streak in view-height units, aspect w/h )
//   u_localParam1 = ( 1/P00, 1/P11 of the un-jittered projection,
//                     this frame's projection jitter in GL +Y-up uv: jitter px / view size )
//   u_windowCoord = ( quad-uv Y sign: +1 GL, -1 Vulkan (the quad's v runs down the screen there),
//                     view height in pixels, 0, 0 )
//   u_prevMvpMatrix = current view space -> previous frame's clip (the shared camera reprojection)

#include "renderparms.glsl"

SAMPLER_BINDING(0) uniform sampler2D u_velocity;
SAMPLER_BINDING(1) uniform sampler2D u_normalBuffer;
SAMPLER_BINDING(2) uniform sampler2D u_currentDepth;

VARY(0) in vec2 var_TexCoord;

layout(location = 0) out vec4 fragColor;

#define depth_consts DUDE_DEPTH_CONSTS()

const float MB_SKY_DEPTH = 30000.0;		// behind everything; fits RGBA16F
const float MB_MAX_DEPTH = 29000.0;

// screen motion (GL +Y-up UV, currUV - prevUV) of a view-space point that only the camera moved.
// w = 0 is a direction (the sky at infinity: rotation only); false when the point was behind the
// previous camera.
bool cameraMotion( vec2 ndcUnjit, vec4 viewPos, out vec2 vel ) {
	vec4 prevClip = u_prevMvpMatrix * viewPos;
	if ( prevClip.w <= 1e-6 ) {
		vel = vec2( 0.0 );
		return false;
	}
	vel = ( ndcUnjit - prevClip.xy / prevClip.w ) * 0.5;
	return true;
}

void main() {
	float halfCam   = u_localParam0.x;
	float halfObj   = u_localParam0.y;
	float maxRadius = u_localParam0.z;
	float aspect    = u_localParam0.w;
	float ySign     = u_windowCoord.x;
	float viewH     = u_windowCoord.y;

	// this pixel's un-jittered GL NDC: the quad's uv flipped to +Y-up, plus the jitter the
	// projection shifted the image by this frame (as gbuffer.frag's cancellation defines it)
	vec2 ndc = var_TexCoord * 2.0 - 1.0;
	ndc.y *= ySign;
	ndc += 2.0 * u_localParam1.zw;

	float raw = texture( u_currentDepth, gl_FragCoord.xy * u_depthTexRecip.xy ).x;
	vec2  vel = texture( u_velocity, var_TexCoord ).rg;	// this frame's total screen motion
	if ( any( isnan( vel ) ) || any( isinf( vel ) ) ) {
		vel = vec2( 0.0 );
	}

	vec2  camVel;
	vec2  objVel = vec2( 0.0 );
	float depth;
	// Sky: drawn at the far plane and left out of the depth / velocity prepass, so its velocity texel
	// is the cleared EXACT zero. The depth test alone is not enough: with the infinite far plane,
	// 0.9994 is anything past ~5000 units (r_znear 3), and far geometry carries a real velocity.
	if ( raw >= 0.9994 && vel == vec2( 0.0 ) ) {
		// a turning camera still sweeps the sky across the screen: camera motion only, the sky at
		// infinity (w = 0 drops both frames' translation). Off-centre terms are 0 un-jittered.
		cameraMotion( ndc, vec4( ndc.x * u_localParam1.x, ndc.y * u_localParam1.y, -1.0, 0.0 ), camVel );
		depth = MB_SKY_DEPTH;
	} else {
		float vz = 1.0 / ( raw * depth_consts.x + depth_consts.y );		// negative view z
		float d  = -vz;
		depth = clamp( d, 0.0, MB_MAX_DEPTH );
		vec4 viewPos = vec4( ndc.x * d * u_localParam1.x, ndc.y * d * u_localParam1.y, vz, 1.0 );
		if ( cameraMotion( ndc, viewPos, camVel ) ) {
			objVel = vel - camVel;
			// the two halves are measured two ways (the surface's own matrices vs this pixel's depth),
			// so a static surface keeps a sliver of disagreement: ignore object motion under ~1 px a frame
			float objPx = length( objVel * vec2( viewH * aspect, viewH ) );
			objVel *= smoothstep( 0.5, 1.5, objPx );
		} else {
			camVel = vel;		// no previous position to split against: all of it is the camera's
		}
	}
	if ( any( isnan( camVel ) ) || any( isinf( camVel ) ) ) {
		camVel = vec2( 0.0 );
	}

	// the view weapon stays sharp and never streaks into the world (the mask is 0 on it; Prey's
	// portal windows share the mask and are left sharp too)
	bool excluded = texture( u_normalBuffer, var_TexCoord ).a < 0.5;

	// each share through its own shutter, GL +Y-up UV -> the quad's uv direction, view-height units
	vec2 v = camVel * halfCam + objVel * halfObj;
	v.y *= ySign;
	v.x *= aspect;
	float len = length( v );
	if ( len > maxRadius ) {
		v *= maxRadius / len;
	}
	if ( excluded ) {
		v = vec2( 0.0 );
	}

	fragColor = vec4( v, depth, excluded ? 1.0 : 0.0 );
}
