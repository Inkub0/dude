// DUDE RT GI one-bounce gather, shared (docs/rtx-rtgi.md H6a-H6d): ONE cosine-weighted hemisphere ray from a world
// point against the scene TLAS, the hit shaded cheaply (geo-table fetch -> bindless albedo -> scene lights with
// their real cookie/falloff textures -> per-pixel emissive -> one dominant-light shadow ray) and the incoming
// radiance returned. Lifted VERBATIM from rtgi_ray.frag so RB_RHI_RtgiPass (its own pass) and the ReSTIR DI
// gather (restir_di.frag, with r_rtgi on: direct + indirect in ONE buffer, ONE NRD denoise) share one
// implementation that cannot drift. The caller owns the uniform packing and fills RtgiBounceParms.
//
// Needs: renderparms.glsl, rt_light_eval.glsl, rt_light_tex.glsl, rt_hash_grid.glsl + rtgi_cache.glsl (the irradiance
// cache the hit reads, docs/rtx-irradiance-cache.md), GL_EXT_ray_query, GL_EXT_buffer_reference_uvec2,
// GL_EXT_nonuniform_qualifier.
// idDrawVert as raw uints (stride 60 B = 15 uints): xyz @0, st @3, normal @5. Same view as ssr_rt.frag.
layout(buffer_reference, std430, buffer_reference_align = 4) readonly buffer VertRef { uint w[]; };
layout(buffer_reference, std430, buffer_reference_align = 4) readonly buffer IdxRef  { uint i[]; };
struct GeoDesc { VertRef vb; IdxRef ib; uint stride; uint flags; uint baseColor; uint texIndex; };	// RR0/RR3/RR4 geometry table row
layout(buffer_reference, std430, buffer_reference_align = 8) readonly buffer GeoTable { GeoDesc d[]; };

// E2 v3: the emitter ROWS of the light buffer (rtEmissiveShadeRow; guarded include: the DI gather includes it first)
#include "rt_emissive.glsl"

struct RtgiBounceParms {
	uvec2 tlas;				// scene TLAS device address (bit-cast)
	uvec2 geoTable;			// RR0 geometry table device address
	uvec2 lightAddr;		// scene-light buffer device address
	uint  nLights;
	bool  realLights;		// shade the hit with the scene lights (else ambient floor + emissive only)
	bool  gate;				// confine each light to its projection volume
	bool  texturedLights;	// r_rtLightTextures: cookie * falloff attenuation
	bool  shadowRay;		// H6d: one shadow ray toward the dominant light at the hit
	bool  skipForwardLights;	// skip DUDE_LIGHT_DIFORWARD lights (fast-changing: flashlight, flashes, projectiles) - their bounce would trail in the history
	float radius;			// gather ray length
	float emissiveScale;	// r_rtgiEmissive
	float emissiveClamp;	// r_rtgiEmissiveClamp (peak channel)
	float lightScale;		// r_rtgiLightScale
	uint  ambientRows;		// r_rtgiAmbient fold: the AMBIENT rows of the light buffer, ( first row << 8 ) | count; 0 = none
	float eyePullback;		// ray origin pulled toward the eye per unit depth (crease-leak fix)
	float sampleFrame;		// frame index (tr.frameCount & 0xFFFF) advancing the R2 bounce-direction sequence
	// RT irradiance cache (docs/rtx-irradiance-cache.md C2): when cacheLookup, the hit also receives the INDIRECT light
	// its cell has learned (albedo(H) * E_cache(H) * scale) - the recursion that makes the one bounce multi-bounce. The
	// caller fills `cache` from the shared uniform packing (rtgi_cache.glsl) and does the UPDATE at its primary point.
	bool  cacheLookup;
	// C6 TAIL mode: when cacheTail, the cell stores the surface's OUTGOING radiance and a converged + fresh cell IS the
	// bounce's path tail - the hit reads L_out * scale + emissive(H) and skips the albedo sample, the light loop and the
	// dominant shadow ray (cheaper gather, and the bounce the denoiser sees is cell + frame averaged, not 1-spp direct).
	// cacheTail and cacheLookup are mutually exclusive in effect: tail mode has no separate indirect add (the C2 block below
	// stands down). Only ever set by the DI gather (diApply && r_rtgiCacheTail); the standalone RTGI pass keeps cacheLookup.
	bool  cacheTail;
	RtgiCacheParms cache;
	// RT light grid (docs/rtx-light-grid.md L3): when present, the hit's light loop enumerates the HIT cell's candidates
	// (its top-N lights by importance) instead of every scene light. The grid excludes DIFORWARD lights, matching the
	// bounce's skipForwardLights set. gridAddr 0 (the standalone RTGI pass, or the grid off) = the full light loop.
	LgParms grid;
#if defined( DI_PROFILE ) && DI_PROFILE
	uint  profile;			// DIAG r_rtDiGatherProfile (restir_di_prof only): 2 skip emitter rows, 4 never serve the tail, 64 skip placed lights
#endif
};

// r_rtgiAmbient fold: what Doom 3's AMBIENT lights (rows [first, first + count) of the buffer, dudeLightIsAmbientRow) give
// the bounce hit H - vanilla's ambient shading: the light's colour * falloff * projection * the flat-surface value of its
// constant-direction "normal" term (tr.ambientLightVector against an unbumped normal: 0.78; the hit has no bump), no
// cosine to a position, no shadows (an ambient light never cast any). Returns albedo(H) * that * the bounce light scale.
vec3 rtgiAmbientAt( RtgiBounceParms bp, vec3 hitWorld, vec3 albedo ) {
	vec3 sum = vec3( 0.0 );
	if ( bp.ambientRows == 0u ) { return sum; }
	RtLights lights = RtLights( bp.lightAddr );
	uint first = bp.ambientRows >> 8;
	uint count = bp.ambientRows & 0xFFu;
	for ( uint k = 0u; k < count; k++ ) {
		uint li = first + k;
		if ( !dudeLightInRange( lights, li, hitWorld ) ) { continue; }
		const uint lflags = lights.l[ li ].flags;
		vec3 ldir; float dl;
		dudeLightDir( lights, li, hitWorld, ldir, dl );
		vec3 atten = bp.texturedLights
			? dudeLightAttenTex( lights, li, hitWorld, dl, lflags, bp.gate, false, 0.0 )
			: vec3( dudeLightAtten( lights, li, hitWorld, dl, lflags, bp.gate, false ) );
		sum += lights.l[ li ].color * atten;
	}
	return albedo * sum * ( 0.78 * bp.lightScale );
}

// branchless orthonormal basis around n (Duff et al. / Frisvad)
void onb( vec3 n, out vec3 t, out vec3 b ) {
	float s = n.z >= 0.0 ? 1.0 : -1.0;
	float a = -1.0 / ( s + n.z );
	float c = n.x * n.y * a;
	t = vec3( 1.0 + s * n.x * n.x * a, s * c, -s * n.x );
	b = vec3( c, s + n.y * n.y * a, -n.y );
}

// The bounce's cosine-weighted direction for surface normal Nw at SCREEN pixel sfrag (rtgiTraceBounce's own; 0 = degenerate).
// A caller that only needs it after the bounce recomputes it (the same numbers) instead of holding it through the hit shading.
vec3 rtgiBounceDir( RtgiBounceParms bp, vec3 Nw, vec2 sfrag ) {
	// one cosine-weighted hemisphere direction. r1/r2 = a Cranley-Patterson-rotated plastic-constant (Roberts) R2
	// low-discrepancy sequence: each pixel gets its OWN R2 pair advanced by the frame index (low-discrepancy -> fast
	// temporal convergence under NRD) phase-shifted by a per-pixel white-noise offset, so neighbouring pixels are
	// DECORRELATED - no coherent structure for the denoiser's spatial filter to preserve.
	// This replaced interleaved gradient noise (IGN), whose intrinsic 45-degree diagonal survived NRD and whose
	// per-frame golden-angle rotation had Fibonacci near-recurrences that periodically re-aligned it into oblique
	// streaks (worst at full gather resolution, where the lattice sat at pixel frequency). Diagnosed by elimination:
	// only r_rtgi removed the streaks, every other subsystem (checkerboard / FSR / res-scale upscale / DI direct) ruled out.
	uvec2 ip = uvec2( sfrag );
	uint  h  = hgPcg( ip.x + hgPcg( ip.y + 0x9E3779B9u ) );			// per-pixel white-noise phase (Cranley-Patterson rotation)
	vec2  cp = vec2( float( h & 0xFFFFu ), float( ( h >> 16 ) & 0xFFFFu ) ) * ( 1.0 / 65536.0 );
	float r1 = fract( cp.x + bp.sampleFrame * 0.7548776662466927 );	// + n / plastic
	float r2 = fract( cp.y + bp.sampleFrame * 0.5698402909980532 );	// + n / plastic^2
	float phi  = 6.28318530718 * r1;
	float sinT = sqrt( r2 );
	float cosT = sqrt( 1.0 - r2 );
	vec3 T, B;
	onb( Nw, T, B );
	vec3 dir = T * ( cos( phi ) * sinT ) + B * ( sin( phi ) * sinT ) + Nw * cosT;
	// unit by construction (an orthonormal basis, sin^2 + cos^2 = 1): the length test only catches a degenerate normal
	if ( !( dot( dir, dir ) > 1e-6 ) ) { return vec3( 0.0 ); }
	return dir;
}

// Trace + shade the bounce for the surface point Pw / normal Nw (world), seen from eyeW at view depth d, dithered
// by the SCREEN pixel sfrag. Returns 0 = no bounce (miss / degenerate; Li = 0), 1 = shaded hit (Li = incoming
// radiance, thit = hit distance), 2 = hit on an unshadeable row (Li = 0; rtgi_ray.frag keeps its alpha-1 output).
// LiCache = the part of Li the irradiance cache may LEARN at the caller's primary point: everything but the direct
// contribution of DUDE_LIGHT_DIFORWARD lights (flashlight, muzzle flashes, projectiles - fast lights whose bounce
// would otherwise lag in the cache for Nmax frames). Equals Li when bp.skipForwardLights (the DI gather).
int rtgiTraceBounce( RtgiBounceParms bp, vec3 Pw, vec3 Nw, vec3 eyeW, float d, vec2 sfrag, out vec3 Li, out float thit, out vec3 outDir, out vec3 LiCache ) {
	Li = vec3( 0.0 );
	LiCache = vec3( 0.0 );
	thit = 0.0;
	outDir = Nw;
	const vec3 dir = rtgiBounceDir( bp, Nw, sfrag );
	if ( !( dot( dir, dir ) > 0.0 ) ) { return 0; }
	outDir = dir;

	// ray origin pulled toward the eye (rtao_ray.frag crease-leak fix) + a tiny normal lift
		vec3  rayOrg = Pw + normalize( eyeW - Pw ) * ( 0.25 + d * bp.eyePullback ) + Nw * 0.05;
	float radius = bp.radius;
	rayQueryEXT rq;
	dudeRayQueryInit( rq,
		accelerationStructureEXT( bp.tlas ),
		gl_RayFlagsOpaqueEXT, 0xF9u /* solid rays: skip perforated-caster (0x02) and view-hidden (0x04, issue #27) instances */, rayOrg, 0.0, dir, radius );
	while ( rayQueryProceedEXT( rq ) ) { }
	if ( rayQueryGetIntersectionTypeEXT( rq, true ) != gl_RayQueryCommittedIntersectionTriangleEXT ) {
		return 0;						// miss inside the gather radius: open space contributes no bounce here
	}
	thit = rayQueryGetIntersectionTEXT( rq, true );

	// ---- shade the hit (lifted from ssr_rt.frag): geo-table row -> interpolate -> bindless albedo -> scene lights -> emissive
	uint ci = uint( rayQueryGetIntersectionInstanceCustomIndexEXT( rq, true ) );
	uint gi = uint( rayQueryGetIntersectionGeometryIndexEXT( rq, true ) );
	GeoTable table = GeoTable( bp.geoTable );
	GeoDesc g = table.d[ ci + gi ];
	if ( ( g.flags & 1u ) == 0u ) { return 2; }	// no-attr defer row (mover/prop): not shadeable yet

	uint prim = uint( rayQueryGetIntersectionPrimitiveIndexEXT( rq, true ) );
	vec2 bc   = rayQueryGetIntersectionBarycentricsEXT( rq, true );
	mat4x3 o2w = rayQueryGetIntersectionObjectToWorldEXT( rq, true );
	uint s  = g.stride >> 2u;
	uint p3 = 3u * prim;
	uint b0 = g.ib.i[ p3 + 0u ] * s;
	uint b1 = g.ib.i[ p3 + 1u ] * s;
	uint b2 = g.ib.i[ p3 + 2u ] * s;
	float w0 = 1.0 - bc.x - bc.y;
	vec3 n0 = vec3( uintBitsToFloat( g.vb.w[ b0 + 5u ] ), uintBitsToFloat( g.vb.w[ b0 + 6u ] ), uintBitsToFloat( g.vb.w[ b0 + 7u ] ) );
	vec3 n1 = vec3( uintBitsToFloat( g.vb.w[ b1 + 5u ] ), uintBitsToFloat( g.vb.w[ b1 + 6u ] ), uintBitsToFloat( g.vb.w[ b1 + 7u ] ) );
	vec3 n2 = vec3( uintBitsToFloat( g.vb.w[ b2 + 5u ] ), uintBitsToFloat( g.vb.w[ b2 + 6u ] ), uintBitsToFloat( g.vb.w[ b2 + 7u ] ) );
	vec3 hitN = normalize( mat3( o2w ) * ( w0 * n0 + bc.x * n1 + bc.y * n2 ) );
	vec2 st0 = vec2( uintBitsToFloat( g.vb.w[ b0 + 3u ] ), uintBitsToFloat( g.vb.w[ b0 + 4u ] ) );
	vec2 st1 = vec2( uintBitsToFloat( g.vb.w[ b1 + 3u ] ), uintBitsToFloat( g.vb.w[ b1 + 4u ] ) );
	vec2 st2 = vec2( uintBitsToFloat( g.vb.w[ b2 + 3u ] ), uintBitsToFloat( g.vb.w[ b2 + 4u ] ) );
	vec2 hitST = w0 * st0 + bc.x * st1 + bc.y * st2;

	// world hit (rigid ray: hitWorld = rayOrg + dir*thit). Face the hit normal back toward the ray so a
	// bounce off the inside of a single-sided wall still lights from the correct side. Hoisted above the albedo
	// sample so the C6 tail serve can read the cache and, on a served hit, skip that sample entirely.
	vec3  hitWorld = rayOrg + dir * thit;
	if ( dot( hitN, dir ) > 0.0 ) { hitN = -hitN; }

	// C6 TAIL mode (docs/rtx-irradiance-cache.md C6): if H's cell is SERVABLE (converged + fresh) its stored outgoing
	// radiance L_out IS the bounce - Li = L_out * scale + emissive(H) sampled live - and the albedo fetch, the whole
	// light loop and the dominant shadow ray are all skipped (the cheaper gather, and a cell + frame averaged bounce for
	// NRD instead of a 1-spp direct shade). emissive stays live: the cell excludes the surface's own self-illum (the hit
	// adds it here) so a converged cell of a flickering LED does not freeze its glow. A miss / unresolved cell falls
	// through to the live shade below (today's one bounce), with no cached addition - tail mode has no separate indirect.
#if defined( DI_PROFILE ) && DI_PROFILE
	if ( bp.cacheTail && ( bp.profile & 4u ) == 0u ) {
#else
	if ( bp.cacheTail ) {
#endif
		vec3 Lout;
		if ( rtgiCacheLookupTail( bp.cache, hitWorld, hitN, eyeW, Lout ) ) {
			Li = Lout * bp.cache.scale;
			// the fold's ambient light at H is H's own direct term, which the stored L_out never holds (the tail update learns
			// the DI-chosen light + the indirect): added live, as the emissive below, at the cost of the albedo sample
			if ( bp.ambientRows != 0u ) {
				vec4 bcolT = unpackUnorm4x8( g.baseColor );
				vec3 albT  = ( g.texIndex != 0u ) ? textureLod( u_rtTextures[ nonuniformEXT( g.texIndex - 1u ) ], hitST, 0.0 ).rgb : bcolT.rgb;
				Li += rtgiAmbientAt( bp, hitWorld, albT );
			}
			uint emitT = ( g.flags >> 16 ) & 0xFFFFu;
			if ( emitT != 0u ) {
				vec3  e  = textureLod( u_rtTextures[ nonuniformEXT( emitT - 1u ) ], hitST, 0.0 ).rgb * bp.emissiveScale;
				float ep = max( max( e.r, e.g ), e.b );
				if ( ep > bp.emissiveClamp ) { e *= bp.emissiveClamp / ep; }
				Li += e;
			}
			LiCache = Li;
			return 1;
		}
	}

	// RR4: albedo from the hit's real diffuse (bindless slot texIndex-1), else the RR3 material average.
	// RR16g: baseColor.rgb is the diffuse average (fallback albedo only); self-illum is sampled per-pixel below.
	vec4  bcol = unpackUnorm4x8( g.baseColor );
	vec3  albedo = ( g.texIndex != 0u )
		? texture( u_rtTextures[ nonuniformEXT( g.texIndex - 1u ) ], hitST ).rgb
		: bcol.rgb;

	// Li = outgoing radiance at the hit toward the shading pixel. Diffuse only; the receiver's own albedo
	// and the 1/pi * pi (cosine-sampling) factors are applied at the H6c consume site, so here we return
	// the hit's lit colour. It starts from the r_rtgiAmbient fold's ambient lights (none: 0, a pure bounce) - slow
	// fill, so the cache learns it; never the dominant light (nothing to shadow-test).
	Li = rtgiAmbientAt( bp, hitWorld, albedo );
	LiCache = Li;
	vec3  domContrib = vec3( 0.0 );			// H6d: the brightest reaching light's contribution, for one shadow ray
	vec3  domDir = vec3( 0.0 );
	float domDist = 0.0;
	float domLum = -1.0;
	bool  domFast = false;					// the dominant light is a DIFORWARD (fast) light: not part of LiCache
	if ( bp.realLights ) {												// r_rtgi real scene lights
		RtLights lights = RtLights( bp.lightAddr );
		bool gate = bp.gate;
		// RT light grid (docs/rtx-light-grid.md L3): enumerate the HIT cell's candidates (top-N lights by importance)
		// instead of every scene light. The grid already excludes DIFORWARD lights, matching the bounce's
		// skipForwardLights set (the DI gather). An empty / out-of-grid cell falls back to the full light loop below.
		bool   lgUse  = lgPresent( bp.grid );
		LgGrid lgG    = LgGrid( bp.grid.gridAddr );
		int    lgBase = -1;
		uint   lgN    = 0u;
		if ( lgUse ) {
			uint rj = lgPcg( uint( sfrag.x ) * 7919u + uint( sfrag.y ) * 104729u + uint( bp.sampleFrame ) * 15485863u ) | 1u;
			lgBase = lgCellBaseJittered( bp.grid, hitWorld, rj );		// r_rtLightGridJitter (as the DI gather)
			if ( lgBase >= 0 ) { lgN = lgCount( lgG, lgBase ); }
		}
		lgUse = lgUse && lgBase >= 0 && lgN > 0u;
		uint nIter = lgUse ? lgN : bp.nLights;
		// EMITTER rows (2026-11-02): an area sample for EVERY emitter of the hit's cell was ~2 ms of the gather in the demo1
		// timedemo (emissive mode, Path Tracing Nightmare). Instead one weighted reservoir over them picks ONE, area-sampled after
		// the loop and weighted by total / its weight - unbiased, as the weight (the oriented analytic target at H,
		// rtEmissiveTargetRow, the DI's) is > 0 wherever that emitter can light H. The picked emitter then competes for the
		// dominant shadow ray as the estimate of ALL of them, so emitter bounce light is shadowed where the old sum shadowed
		// only the brightest emitter and leaked the rest (GI near emitters behind walls reads darker: correct). Weighing by the
		// cell's stored importance instead (no per-emitter work, 1 ms cheaper) was 17-25 % noisier in the raw gather, in blobs.
		// The placed lights keep their exact sum.
		uint  emRng     = lgPcg( uint( sfrag.x ) * 7919u + uint( sfrag.y ) * 104729u + uint( bp.sampleFrame ) * 15485863u + 0x632BE5ABu ) | 1u;
		float emWSum    = 0.0, emWChosen = 0.0;
		uint  emChosen  = 0xFFFFFFFFu;
		uint liNext = lgUse ? lgSlotLight( lgG, lgBase, 0u ) : 0u;		// the next stored candidate, read ahead (as the DI gather)
		for ( uint ii = 0u; ii < nIter; ii++ ) {
			uint li = lgUse ? liNext : ii;
			if ( lgUse && ii + 1u < nIter ) { liNext = lgSlotLight( lgG, lgBase, ii + 1u ); }
			if ( li >= bp.nLights ) { continue; }										// a stale grid slot: never past the buffer
			if ( gate && !dudeLightInRange( lights, li, hitWorld ) ) { continue; }
			const uint lflags = lights.l[ li ].flags;
			if ( ( lflags & DUDE_LIGHT_FOGVOLUME ) != 0u ) { continue; }				// a fog row is not a light
			if ( dudeLightIsAmbientRow( lflags ) ) { continue; }						// an ambient row: rtgiAmbientAt above
			const bool fast = ( lflags & DUDE_LIGHT_DIFORWARD ) != 0u;
			if ( bp.skipForwardLights && fast ) { continue; }
			vec3  ldir; float dl;
			float ndl;
			vec3  contrib;
			vec3  visDir;  float visDist;										// the shadow ray's target if this light turns out dominant
#if defined( DI_PROFILE ) && DI_PROFILE
			if ( ( bp.profile & ( ( ( lflags & DUDE_LIGHT_EMISSIVE ) != 0u ) ? 2u : 64u ) ) != 0u ) { continue; }	// DIAG
#endif
			if ( ( lflags & DUDE_LIGHT_EMISSIVE ) != 0u ) {
				// an EMITTER row (also the BOUNCEONLY rows of normal mode): a reservoir candidate (above), shaded after the loop
				vec3 tc, tld; float tdl, tndl;
				if ( !rtEmissiveTargetRow( lights, li, hitWorld, hitN, tc, tld, tdl, tndl ) ) { continue; }
				const float w = dot( tc, vec3( 0.2126, 0.7152, 0.0722 ) );
				if ( !( w > 0.0 ) ) { continue; }
				emWSum += w;
				if ( lgRand( emRng ) * emWSum < w ) { emChosen = li; emWChosen = w; }
				continue;
			}
			// the horizon on the raw vector first (as diShadeLight): a light behind H costs no square root and no division
			const vec3 lv = lights.l[ li ].pos - hitWorld;
			if ( dot( lv, lv ) > 1e-6 && !( dot( hitN, lv ) > 0.0 ) ) { continue; }
			dudeLightDir( lights, li, hitWorld, ldir, dl );
			ndl = max( dot( hitN, ldir ), 0.0 );
			if ( ndl <= 0.0 ) { continue; }
			// the light's shape + colour at the hit: its real cookie * falloff textures (Stage G, u_windowCoord.w),
			// else the analytic frustum attenuation
			vec3 atten = bp.texturedLights
				? dudeLightAttenTex( lights, li, hitWorld, dl, lflags, gate, false, 0.0 )	// a ray hit has no screen footprint: mip 0 (as before)
				: vec3( dudeLightAtten( lights, li, hitWorld, dl, lflags, gate, false ) );
			if ( atten.r + atten.g + atten.b <= 0.0 ) { continue; }
			contrib = albedo * lights.l[ li ].color * ( atten * ndl * bp.lightScale );
			visDir = ldir;	visDist = dl;
			Li += contrib;
			if ( !fast ) { LiCache += contrib; }								// a fast light's bounce is never learned
			// track the DOMINANT (brightest) reaching light at this hit for the H6d shadow ray
			float lum = dot( contrib, vec3( 0.299, 0.587, 0.114 ) );
			if ( lum > domLum ) { domLum = lum; domContrib = contrib; domDir = visDir; domDist = visDist; domFast = fast; }
		}
		// the picked emitter: one area sample (the receiver-aware triangle pick: one emitter per hit can afford it), weighted by
		// the reservoir; it competes for the dominant shadow ray like any light, aimed at its SAMPLED point (a tube's or a bulb's
		// centroid lies inside its own surface: aimed there it always read occluded and its bounce was dropped)
		if ( emChosen != 0xFFFFFFFFu && emWChosen > 0.0 ) {
			vec3 c, ldir; float dl, ndl;
			uint seed = rtEmissiveSeed( emChosen, hitWorld, bp.sampleFrame ) ^ ( uint( sfrag.x ) * 7919u + uint( sfrag.y ) * 104729u );
			if ( rtEmissiveShadeRow( lights, emChosen, hitWorld, hitN, seed | 1u, 1u, true, c, ldir, dl, ndl ) && g_rtEmVisDist > 0.0 ) {
				vec3 contrib = albedo * c * ( bp.lightScale * emWSum / emWChosen );
				Li += contrib;
				LiCache += contrib;
				float lum = dot( contrib, vec3( 0.299, 0.587, 0.114 ) );
				if ( lum > domLum ) { domLum = lum; domContrib = contrib; domDir = g_rtEmVisDir; domDist = g_rtEmVisDist; domFast = false; }
			}
		}
	}
	// RR16g: self-illumination sampled PER-PIXEL from the additive glow stage (bindless slot in flags bits
	// 16-31) at the hit st - only the lit texels emit (a panel's LEDs, not the dark metal), so a bounce off a
	// partly-emissive surface carries its real glow pattern instead of a flat per-surface average.
	uint emit = ( g.flags >> 16 ) & 0xFFFFu;
	if ( emit != 0u ) {											// self-illuminated source (neon, light tile, LED readout); not shadowed
		// Small bright emitters are the worst input for a 1-spp gather: a ray either hits one (spike) or
		// misses (zero), and that variance denoises into grain/colour blotches. Clamp the PEAK channel
		// (bp.emissiveClamp = r_rtgiEmissiveClamp), scaling the whole colour so the hue is preserved, so NRD
		// sees a bounded signal it can resolve cleanly. High clamp = effectively off. textureLod 0: a ray hit
		// has no screen-space st derivatives for auto-mip selection.
		vec3  e  = textureLod( u_rtTextures[ nonuniformEXT( emit - 1u ) ], hitST, 0.0 ).rgb * bp.emissiveScale;
		float ep = max( max( e.r, e.g ), e.b );
		if ( ep > bp.emissiveClamp ) { e *= bp.emissiveClamp / ep; }
		Li += e;
		LiCache += e;
	}

	// H6d (docs/rtx-rtgi.md): one shadow ray at the bounce hit toward the DOMINANT reaching light, so a light
	// behind a thin wall stops leaking indirect light through it. Only the brightest light is tested (cheap:
	// one extra ray regardless of light count) and, if occluded, its contribution is removed. u_localParam1.y gates it.
	if ( bp.shadowRay && domLum > 0.0 ) {
		vec3 sOrg = hitWorld + hitN * 0.2 + domDir * 0.05;			// bias off the surface + a touch toward the light
		rayQueryEXT srq;
		dudeRayQueryInit( srq,
			accelerationStructureEXT( bp.tlas ),
			gl_RayFlagsOpaqueEXT | gl_RayFlagsTerminateOnFirstHitEXT, 0xF9u, sOrg, 0.0, domDir, max( domDist - 1.0, 0.1 ) );
		while ( rayQueryProceedEXT( srq ) ) { }
		if ( rayQueryGetIntersectionTypeEXT( srq, true ) == gl_RayQueryCommittedIntersectionTriangleEXT ) {
			Li = max( Li - domContrib, vec3( 0.0 ) );				// dominant light occluded: drop its leaked contribution
			if ( !domFast ) { LiCache = max( LiCache - domContrib, vec3( 0.0 ) ); }
		}
	}

	// RT irradiance cache (docs/rtx-irradiance-cache.md C2, indirect-only mode): the INDIRECT light the hit's own cell has
	// learned - what bounced onto H from everywhere else - lights H exactly as its direct term does (albedo * irradiance-like
	// term, Doom's convention: no 1/pi). A miss / unresolved cell adds 0, so a cold cache is the plain one bounce. The albedo
	// is clamped so the recursion E(P) = L(H) + albedo(H) E(H) stays strictly convergent on white materials. SKIPPED in C6
	// tail mode: a servable hit already returned above with the full L_out, and an unservable one must stay the plain one
	// bounce (adding the indirect term on top of a tail-mode cell, whose value is L_out not E_ind, would double-count).
	if ( bp.cacheLookup && !bp.cacheTail ) {
		vec3 cached = min( albedo, vec3( bp.cache.albedoClamp ) ) * rtgiCacheLookup( bp.cache, hitWorld, hitN, eyeW ) * bp.cache.scale;
		Li += cached;
		LiCache += cached;
	}

	return 1;
}
