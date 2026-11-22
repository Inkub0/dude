# RT shadow blur — a screen-space blur on top of the hard ray-traced shadows

`r_rtShadowBlur` (Vulkan + RT hardware, default 0, Shadows → Ray Tracing → "Soften RT Shadows").

## Where this came from

The H3 attempt ([rtx-hybrid-roadmap.md](rtx-hybrid-roadmap.md)) gave lights a physical size:
random rays over an emitter, denoised by NRD SIGMA, for a budget of lights. It never got rid of a
shadow "stagger" while strafing (six diagnoses, none confirmed), cost ~0.5 ms and ~25 MB per
light, and its deterministic successor - every light traced + blurred per frame - cost 11.4 ms in a
light-dense room, because it replaced CACHED cube shadow maps (free at rest) with per-frame rays.
The user called it (2026-09-18): *revert all of it, keep the old ray-traced "stencil style"
shadows, and just put a blur on top.* Both soft-shadow branches (`feat/rtx-soft-shadows`,
`feat/rtx-soft-shadows-spatial-blur`) are abandoned, unmerged; this feature starts from master.

## What it does

Nothing about light routing changes. The engine already serves two kinds of light with one hard
ray per lit fragment, inline in the interaction shader (mode 4): suns (`r_rtSunShadows`) and
moving point lights (`r_rtMovingLights`). Every other light keeps its cached shadow map. With
`r_rtShadowBlur 1`, those ray-served lights - and only those - get their shadow blurred.

A forward per-light renderer multiplies the shadow into the light inside the interaction shader, so
the shadow has to exist as an image before it can be blurred. Per blurred light, inside the light
loop right before its interactions draw (`RB_RHI_RtShadowBlurLight`, RhiWorld.cpp; the scene pass is
suspended exactly as for a shadow-map render):

1. **`rtshadow_ray`** - the mode-4 ray for every screen pixel in the light's scissor rect, toward
   the light's centre (deterministic), closest hit so the occluder distance is known. RGBA16F:
   visibility, penumbra half-width in pixels per screen axis, view distance. The interactions then
   look the mask up (mode 5, unit 13) instead of tracing, so the ray count is unchanged - it moved.
   Half-width = `blurScale * dOcc / (dLight - dOcc)`: zero at contact, growing with the gap;
   projected to pixels at the pixel's depth and foreshortened per axis by the geometric normal.
   The origin is rebuilt from the depth buffer, so the unprojection includes the FSR2 jitter
   (projection shear terms) and a distance-growing bias - without them far terrain flickers.
2. **`rtshadow_tiles`** - 8x8 tiles: "holds a lit pixel" / "holds a shadowed pixel that can
   spread", then the reach search (the kernel reaches up to 24 px = 3 tiles). A penumbra only exists near a
   shadow edge; this is what lets the blur skip everything else on ONE fetch.
3. **`rtshadow_blur`** - horizontal then vertical, 33 taps, only in flagged tiles: which shadowed
   neighbours *reach* this pixel (neighbour at x px counts if its half-width >= x), their mean
   half-width, then a Gaussian (sigma = half-width / 2) over visibility. Depth-aware in 1/d, which
   is linear in screen space on a plane, extrapolated with the local slope (grazing floors keep
   their kernel; silhouettes drop out). Screen-space PCSS (MohammadBagher et al. 2010) with an
   exact blocker distance.

Deterministic, stateless: no noise, no history, no motion vectors, no NRD. View-sized targets
shared by all lights (2x RGBA16F + R16F mask + two tile maps: ~66 MB at 1440p), freed of any per-light
state. Translucent interactions and depth-hacked view weapons keep the inline mode-4 ray (the
mask describes the opaque depth buffer only). Needs the normal G-buffer prepass (SSAO / RTAO /
motion vectors); without it, or on any failure, lights keep their hard ray.

## Perf pass 1 (2026-09-18: user measured 8.6 -> 16.4 ms GPU with the blur on)

Not profiled by me (the game is the user's to run); fixed by reading the first cut for work that
could not affect the image:

- **The sweep was always 33 taps**, in every flagged tile, although a tap further away than the
  shadow's own half-width has zero weight - and typical half-widths are a few pixels. Tiles now
  carry the widest half-width that can REACH them (`rtshadow_tiles` pass 2, G channel) and the blur
  sweeps only that far (+1). Same output, usually 7-13 taps instead of 33.
- **Tiles were flagged in a blanket 5x5 (40 px) around any shadow**, so in a room full of shadow
  edges most of the screen ran the sweep. A neighbour n tiles away now only counts if its
  half-width spans the (n-1)*8 px gap, and a tile is flagged only if a lit pixel lies within that
  reach (a fully shadowed neighbourhood cannot change).
- **`vec4 tap[33]`** (528 bytes per invocation) spilled to slow local memory. Removed: each loop
  fetches its own taps (the second fetch is a texture-cache hit).
- **Tile pass 1 read the whole screen per light** (64 texels x every tile): a fixed cost that made
  a small moving light as expensive as a full-screen one. Scissored to the light's rect.

Still per light and unavoidable in this design: the ray pass is closest-hit (mode 4 stops at the
first hit), three view-sized target clears, and five render-pass switches.

`r_rtShadowBlurDebug` (since removed) split what was left: **1** = rays only (tiles + blur skipped, hard mask) -
`r_vkGpuTime` vs. 0 is the blur's cost, vs. `r_rtShadowBlur 0` the ray pass's; **2** = per-second
readout of lights blurred per view and the screen area their rects add up to.

**Measured by the user after perf pass 1 (same scene, 3080 Ti):** blur off 8.60 ms; rays only
(`Debug 1`) 9.85 ms; full blur 11.0 ms. So the toll fell from +7.8 to **+2.4 ms**, split about
evenly: **+1.25 ms the ray pass** (over the inline mode-4 rays it replaces) and **+1.15 ms tiles +
blur**.

Perf pass 2: the finished mask is now its own single-channel R16F target (the vertical pass used
to write back into the RGBA16F ray target) - every lit fragment of the light samples it, at a
quarter of the bytes, and the vertical pass writes a quarter of the bytes. `Debug 3` (first-hit rays) was added here to price closest-hit; see below.

**Sgt Kelly's window (user, `Debug 2`):** 2 lights blurred per view, their scissors covering 2.00
screens - two full-screen lights, ~1.2 ms each. `Debug 3` (first-hit rays, since removed) ran at
the same frame rate as closest-hit (88-89 vs 91 views/s): **closest-hit costs nothing measurable**,
so the ray premium is not traversal - it is a screen pass doing work the inline ray never did.

Perf pass 3: `vLight->scissorRect` is the union of the light's surface SCISSORS, and a surface's
scissor is its whole area's portal rect - one lit wall of the viewer's room makes the light "full
screen". The inline ray only ever ran on the fragments of lit surfaces; every screen pass here paid
for the full rect. `RB_RHI_RtShadowBlurRect` now uses the union of the PROJECTED BOUNDS of the
light's opaque interaction surfaces (each clipped to its scissor; near-plane crossers keep their
scissor; padded for jitter + 4 world units of tessellation displacement). `Debug 2` prints both
numbers, so the gain is visible as "blurred rects cover X screens (light scissors: Y)". If X stays
near Y in a scene, that light really does shade the whole screen and ~1.2 ms per full-screen light
at 1440p is this design's floor (one ray pass, tile pass, two blur passes, three target clears).

**Final numbers, Kelly's window (user, `r_vkGpuTime`, 1440p, 3080 Ti):** blur off ~8.88 ms, on
~10.62 ms = **+1.74 ms for two full-screen ray-served lights (~0.9 ms each)**. Both lights
genuinely shade the whole view ("blurred rects cover 2.00 screens (light scissors: 2.00)" - the
viewer's own room crosses the near plane, so projected bounds cannot tighten it). The user's
budget for this scene: *"less than 2 ms is ok to sacrifice for blurred shadows"* - accepted, so
no half-res / fidelity trade was built.

A fourth pass (horizontal pass discarding in unflagged tiles + raw fallback) measured no gain
(10.6 ms before and after) and was reverted; the `r_rtShadowBlurDebug` cost-split cvar is removed.
What remains per full-screen light is fixed: one ray pass, the tile passes, two blur passes, three
target clears. Lights with small lit areas pay proportionally less.

## The "shadows cut along a horizontal line" bug (2026-09-18) - a backend scissor bug, fixed

User, Site 2 Transfer Area, blur on: the top half of the far columns' shadows missing, split along
a screen-horizontal line. The same signature had appeared with the abandoned soft shadows.

Root cause, `VulkanBackend::ApplyDynState`: the GL bottom-up -> Vulkan top-down conversion of the
SCISSOR was keyed on `effFlipY`, the per-draw flag that cancels the viewport's negative-height
mirror when a fullscreen pass samples a color target on unit 0. So any such pass got its scissor
rect taken as top-down: vertically mirrored. With a full-target rect nobody could tell (every
post pass until now); with a light's partial rect, the tile + blur passes (unit 0 = the ray / ping
target) wrote a mirrored band, and the part of the light's real rect outside it kept the clear
value - "lit" - so shadows vanished above/below a horizontal line. (The ray pass itself has
`_currentDepth` on unit 0 and converted correctly, which is why `Debug 1` never showed it.) The
soft-shadow upsample pass had the identical setup.

Fix: where a rect lands follows the TARGET's convention (`curFlipY`); only the mirror follows the
draw (`effFlipY`). Scissor converts on `curFlipY`; the un-mirrored viewport keeps its region
(`y = H - (y + h)`, positive height). Bit-identical for full-target rects, i.e. for every
pre-existing caller. Kelly's window never showed it because both lights' rects were full screen.

## RT shadows for ALL lights - `r_rtAllLights` (2026-09-18; on in the Ultra Nightmare preset)

User request: every remaining shadow-casting light ray-traced like the sun / moving lights, behind
its own toggle (Graphics -> Shadows -> Ray Tracing -> "RT Shadows for All Lights"), in two phases.

**Phase 1 - hard RT shadows.** In the light loop, ahead of every map route and independent of
`r_shadowMapping`: a light that may cast shadows and has interactions sets `ictx.lightRtPoint` -
the moving-light route, which is species-agnostic (mode 4 traces from the lit fragment toward
`u_localLightOrigin`: a point light's position, a projected light's apex, a parallel light's
far-away parallel point). No shadow map of any kind is rendered and no stencil volumes are drawn.
The cvar joins the RT-scene implication gates in tr_main.cpp (auto-builds the TLAS, gathers
monster casters). `r_shadowMapDebug 2` prints `map=rtAll`.
Known differences from the map path: perforated grates/fences stop casting (they are `noShadows`
surfaces the shadow-map path special-cases; they are not in the TLAS), and the cost model
inverts - a still light's cached cube map is ~free, a ray is paid per lit pixel per light per frame.

**Phase 2 - blur.** Nothing to route: `r_rtShadowBlur` keys on "ray-served light", so these lights
are softened by the same passes. What changes is the COUNT - a view can now hold a dozen blurred
lights instead of one or two - so the per-light fixed cost matters. Each light's passes on the
view-sized targets used to begin with a full-target clear (2x RGBA16F + R16F = ~66 MB of writes
per light at 1440p, whatever the light's size). New RHI call `SetNextTargetPassArea` (one-shot;
Vulkan: the render pass's `renderArea`, GL3: ignored) restricts the clear + the pass to the
light's rect; outside it the target is undefined, so the rects are nested so that no stage reads
beyond the previous one's area, and the ray rect is grown to whole 8x8 tiles (top-down aligned)
so the tile classification reads exactly what the rays wrote.

Status: builds. **NOT runtime-tested**; cost unmeasured - needs the user's `r_vkGpuTime` with
All Lights on, blur off vs on, in a light-dense room.

**Measured by the user (Mars City, busy scene, 1440p, 3080 Ti):** baseline 10.05 ms; All Lights
hard **10.30 ms (+0.25)** - the rays themselves are nearly free once no shadow map renders; All
Lights + blur **15.50 ms (+5.2)** - the blur's per-light screen passes are the whole cost.

## Staggered refresh - `r_rtShadowBlurStagger` (2026-09-18; on in the Ultra Nightmare preset)

The user ruled out capping the number of blurred lights (a light flipping between blurred and
hard would show) and asked instead for distance tiers: **closest shadows every frame, distant ones
every 2nd, very far ones every 3rd.**

- **Tier** = distance from the viewer to the light's ORIGIN (parallel suns: always every frame):
  `< r_rtShadowBlurStaggerNear` (192) every frame, `< r_rtShadowBlurStaggerFar` (380) every 2nd,
  beyond every 3rd. *The first cut measured to the light's VOLUME - 0 for every light the viewer
  stands inside, which indoors is nearly all of them: the user measured no saving at all (10.10 ->
  15.7 ms), because nothing was ever staggered.* (A temporary per-second readout of lights per
  tier / masks rendered vs reused confirmed the fix; removed once the cost was settled.) The refresh frame is offset by the light's index so refreshes spread out
  instead of spiking one frame in two.
- **State.** The shared targets can't outlive a frame, so a staggered light owns a slot: a
  view-sized **RGBA8 mask** (R = visibility, GB = log2 of the view distance it was traced for, 16
  bits), the world-to-clip matrix (jitter included) of the frame that made it, and a pose hash.
  ~15 MB per staggered light at 1440p; up to 64 slots, freed after 300 idle frames, on resize, or
  when the option goes off. A light that moved or changed size never reuses its mask.
- **Reuse is reprojected, not screen-locked** (the abandoned branch's staggering reused the mask
  at the same screen position and visibly lagged under camera motion - the user rejected it within
  the hour). Interaction **mode 6** (`interaction_rt` variant): world position -> the mask frame's
  clip space -> its texel; if the stored view distance doesn't match this point's distance in that
  frame (hidden then, off screen then, outside the light's rect then, or a receiver that moved),
  the fragment **traces the inline hard ray** for that frame. A staggered mask is cleared whole on
  refresh so unwritten texels read "distance 1" = never valid.
- **What it cannot fix:** shadows of MOVING casters under a staggered light update at the light's
  reduced rate (one or two frames late, alternating with exact frames); fallback pixels are
  hard-edged for a frame. Both are confined to lights beyond `StaggerNear`.
- **Saving** scales with how much of the blurred screen area sits beyond `StaggerNear`: a light
  rendered every 2nd frame costs half, every 3rd a third. Both distances at 0 = everything at a
  third of the rate (the floor: ~1/3 of the blur's cost).
- Menu: Graphics -> Shadows -> Ray Tracing -> "Refresh Distant Soft Shadows Less Often"; the two
  distance sliders ("Half Rate Beyond", "Third Rate Beyond") live in Debugging -> RT Shadows.
- **Measured by the user (same busy Mars City scene):** blur without staggering 15.60 ms, with it
  **12.80 ms (-2.8 ms, about half the blur's cost)**, *"I don't see evident change in perceived
  shadows"*. Their tuned distances, 192 / 380, are the defaults. **User-tested 2026-09-18.**

## Cinematics: shadows vanish / stray soft patches (2026-09-18) - hard-coded depth constants

User, intro CINEMATIC: with the blur on, characters lose real shadows (the marine's chin shadow)
and gain soft patches that don't belong; paused on another frame the blur removed the shadows
outright, and the staggered refresh made them FLICKER. The inline hard ray was right throughout.

The flicker was the clue: a staggered light alternates between its mask and - where the mask's
stored view distance doesn't validate - the inline fallback ray. Shadows appearing every other
frame meant the fallback was firing, i.e. the mask's view distance was wrong for those pixels.
It was wrong for ALL pixels: `rtshadow_ray` turned window depth into view distance with the
constants `(0.33333333, -0.33316667)`, which encode `r_znear = 3`. **The game sets `r_znear` to 1
while a cinematic camera is active** (`idGameLocal::SetCamera`), so every reconstructed
point landed 3x too far along its view ray - rays started somewhere behind the scene, most failed
the light-volume test ("lit" = shadows gone), the rest hit unrelated geometry (soft patches).
Fix: the pair now comes from the view's own projection, `1/vz = raw * (-2/P14) + (1 - P10)/P14`
(`u_depthTexRecip.zw`); the far-distance depth-quantization bias scales with it.
A first guess - the ray-origin offset following the G-buffer bump normal instead of a geometric
one - changed nothing and was reverted. **Fix USER-VERIFIED 2026-09-18 ("the cinematic looks right").**

The same hard-coded pair lives in every other depth-reading shader (SSAO, RTAO, SSR, soft
particles, ...): they were all off by 3x in cinematics too - fixed
separately, see [cinematic-depth.md](cinematic-depth.md). (This section first blamed
`renderView.cramZNear` and "4x": wrong mechanism, the game never sets it.)

## No ray where the light is black (2026-09-21, branch `perf/rt-shadow-ray-skip-unlit`, user-measured)

A Doom 3 light volume is a box; its projection x falloff is usually round. Pixels in the box's
corners get exactly zero from the light, shadowed or not - but both ray paths traced for them:

- **Inline ray (mode 4, and mode 6's fallback), `interaction.frag`:** the projection * falloff
  product is now fetched up front (it was fetched further down anyway) and the ray is skipped when
  it is black or N.L <= 0. The final colour is `light * ...` with `light` = that same product, so
  the output is bit-identical. Map / mask modes are untouched (cheap, and they stay in uniform
  control flow).
- **Blur ray pass, `rtshadow_ray.frag`:** same test, when the light has one active stage with a
  plain 2D projection image (no texture matrix, no cinematic) - `u_rtParms.w = 1`, images on units
  2/3, read with `textureLod(.., 2.0)` so the zero region is conservative. Skipped pixels are
  written "lit", exactly like pixels outside the volume already were; the only difference is the
  blur's neighbourhood at the rim where the light is ~0 anyway. Other lights trace the whole
  volume as before.

Expected gain: proportional to how much of each light's on-screen box is black (up to ~20-45% of
the rays for round lights); nothing for lights whose images fill the box.

**Measured by the user (`r_vkGpuTime`, 2026-09-21):** the RT-shadows-vs-shadow-maps gap fell from
**~0.9 ms to ~0.5-0.6 ms** (about a third of the toll), no visible change reported.

## Perforated casters - grates and fences under ray-traced lights (2026-09-21, `r_rtPerforatedShadows`)

Grates / fences are alpha-tested `noShadows` surfaces: stencil could never punch their holes, the
shadow-map path lets them cast through `r_shadowMapPerforated`, and the RT scene simply never held
them - so under `r_rtAllLights` (and the RT sun / moving-light routes) they stopped casting. The
acceleration-structure side is a port of the abandoned soft-shadow branch's work (83da373d); the
ray side is new.

- **Scene (`tr_main.cpp`, `R_RtBuildPerforatedBlas`):** perforated + noShadows surfaces of the world
  areas and of static entity models build into their OWN BLASes as **non-opaque** geometry
  (`BlasGeometry::alphaTest` = alpha ref * 255; geo-table row flags bit1 + ref in bits 8-15;
  `texIndex` = the COVERAGE image). Instanced on the per-frame TLAS with `RT_MASK_PERFORATED`
  (0x02) while `r_rtPerforatedShadows && r_shadowMapPerforated`.
- **Everyone else** (RTAO, RT reflections, env probes, volumetric shadows) traces with cull mask
  `0xFD`: grates stay invisible to them, exactly as before.
- **Shadow rays** (`rt_perforated.glsl`; the inline mode-4/6 ray in `interaction.frag` and
  `rtshadow_ray.frag`): drop `gl_RayFlagsOpaque`, mask 0xFF. Solid geometry is built opaque and is
  still committed by traversal; only grate triangles arrive as candidates. Each is resolved against
  the coverage texture (st from the geometry table, alpha from the bindless array, lod 0). A solid
  texel is **never confirmed**: it dims the light to `1 - r_shadowMapPerforatedStrength` and the
  ray carries on to find a real occluder - the deterministic counterpart of the shadow-map path's
  dithered caster, no noise. A grate within 8 units of the light is its own cage and is ignored.
  The geometry-table address + strength ride `u_shadowFalloffS` (read only by the shadow-MAP modes).
- **Blur:** a grate-only pixel writes visibility `1 - strength` and a penumbra width from the
  grate's distance; `rtshadow_tiles.frag` counts a partial pixel as both lit and shadowed.

Cost: nothing for rays that cross no grate (the opaque fast path is unchanged for solid geometry);
one table fetch + texture sample per grate triangle crossed. Known limits: coverage stages with a
scrolling texture matrix sample unscrolled; lod 0 means a fine mesh far away can alias in a hard
shadow (the blur hides most of it); animated (MD5) models' perforated surfaces are not included.
**Perf pass 1 (2026-09-21, user: "roughly 0.85 ms to look at a grate"):** (a) two-sided materials get
a reversed COPY of each surface appended by `FinishSurfaces` (`ShouldCreateBackSides`), and grates
are two-sided - every crossing ray alpha-tested each grate twice. Instances trace with facing-cull
disabled, so the twin (same material / counts / bounds) is now left out of the perforated BLASes.
(b) the inline ray stops alpha-testing once one solid texel was found (the result can't change).
Needs a scene rebuild (map load) to take effect. If a grate is still too dear after this, the
structural fix is `VK_EXT_opacity_micromap`: bake the coverage alpha into the BLAS so traversal
resolves holes in hardware and the shader never sees a candidate (each candidate today suspends
traversal, does ~10 buffer fetches and a texture sample).
**Perf pass 2 (2026-09-21): per-light gating + the fixed force-opaque ray restored.** Opacity
micromaps were built and measured first ([rtx-opacity-micromaps.md](rtx-opacity-micromaps.md)): no
gain on the user's 3080 Ti, and forcing 2-state - which removes every shader alpha test - changed
nothing. So the alpha tests were never the cost; the suspect is the ray itself: to see grates it
can't force everything opaque, and pass 1 picked flags + mask with a runtime ternary in EVERY light's
shader. Now (a) the pre-grate ray is back as its own code path with constant
`gl_RayFlagsOpaque[ | TerminateOnFirstHit ]` + mask 0xFD, in both `interaction.frag` and
`rtshadow_ray.frag`; (b) which path a light takes is decided on the CPU, once per light per frame:
`R_RtBoundsTouchPerforated( vLight->frustumTris->bounds )` against this frame's perforated-caster
bounds (world surfaces + transformed static-model bounds, refreshed with the TLAS instances). A
light with no grate in its volume traces exactly what it traced before grates existed.
**User numbers after pass 2:** near a grate 13.7 (off) vs 14.4 ms (on); NO grate in sight 12.75 vs
13.30 - the tax really is on every pixel, and the gating wasn't engaging. Pass 3 (per-TRIANGLE world
bounds - a world surface spans its whole map area - plus the `r_rtPerforatedDebug` readout) showed
why: "4 ray-traced lights, 1 on the grate path", tripped by `textures/decals/pipecap2a` - a 28-unit
see-through pipe cap 179 units from the light. One small object in a light's box taxed every pixel
the light shades.

**Perf pass 4: the decision moved to the PIXEL.** Per light the CPU gathers the boxes of the grates
inside its volume (`R_RtGatherPerforatedBoxes`, up to 16, the last swallowing any overflow, padded 2
units) into a per-frame storage buffer (4 frame slots x 256 lights); address in
`u_shadowProjectionQ.xy`, count in `u_shadowFalloffS.w`. Both shadow rays slab-test their segment
against those boxes (`dudeSegmentMeetsPerforated`): only a pixel whose segment to the light passes
through a grate's box traces the grate-aware ray, every other pixel the fixed force-opaque ray. No
caster is dropped, the image is unchanged.

**User-measured after pass 4 (2026-09-21): +0.24 ms looking at a grate, +0.1 ms not looking at one
(was +0.7 / +0.55) - accepted ("I would say it's fine").** `r_rtPerforatedDebug` and the per-light
touch helper are removed.

**Shape parity with the shadow-map caster (2026-10-19, branch `fix/rt-perforated-shadow-parity`).** User: grate
shadows under RT lights looked "cast off a spherical surface rather than a flat one" - the shadow-map path had
cured exactly that in its cube caster (25c1fd0b: a flat grate card next to its bulb behaved as a bulged surface,
a circular shadowless dead zone around the light). Three places where the ray path still diverged from what the
caster pass does:

- **The 8-unit "cage" sphere.** Every grate-aware ray ignored a grate hit closer than 8 units to the light
  (`t < dL - 8.0`, all three consumers). A flat grate near a bulb lost whatever part of it lay inside that
  SPHERE: the pattern had a round hole under the light and the caster read as a spherical shell. The shadow-map
  cube clips at a **1-unit near plane** (`RB_RHI_CubeFaceViewProj`), so a fixture's own grille casts there. Now
  `DUDE_RT_PERF_NEAR = 1.0` in `rt_perforated.glsl`, used by `interaction.frag`, `rtshadow_ray.frag` and
  `restir_di_shade.glsl` alike.
- **Perforated materials that CAST were solid slabs.** `R_RtBuildPerforatedBlas` only took `noShadows` grates;
  a perforated material without the flag (the see-through floors: `sflooralpha`, `grill_floor2`,
  `floorvent02trans`, `roundfloor1_trans`, `airlockfloorflat`, 12 stock) sat in the solid BLASes and blocked the
  ray outright, while `RB_RHI_SetupCasterCoverage` alpha-tests EVERY `MC_PERFORATED` caster. The world-area,
  entity-model and first-sight builders now mark such a surface non-opaque with its alpha reference
  (`R_RtCastingPerforatedRef`: coverage image == diffuse image, no texture matrix) inside its 0xFF instance - the
  opaque-forcing consumers (RTAO / reflections / GI / volumetrics) see it solid as before, a forced-opaque ray
  never gets candidates - and its triangles' boxes join the per-light grate list (`s_rtPerfWorldBounds`,
  `s_rtModelPerfBounds`) so the hybrid gate routes rays through them; DI's all-pixel walk needs no list.
  `wantPerf` in `R_RtRefreshInstances` is true for these alone too. Scene print: "+N casting perforated surfaces
  alpha-tested in place".
- **Coverage texture matrix.** The caster shader samples `( S . st, T . st )` with the stage's matrix; the ray
  sampled the raw vertex st. `R_RtBakeCoverageMatrix` bakes a CONSTANT matrix into the dedicated perforated VB's
  st at build (stock: `wire_fence2` "scale 2, 2" cast its mesh at half frequency). Animated matrices (fanspin)
  stay unbaked - no constant registers.

Also, for the path-tracing tier: a DI pixel dimmed by a grate now hands NRD the **grate's** hit distance
(`traceVisibility` `occDist`), not the light's, as `rtshadow_ray.frag` already sized its penumbra - the light
distance told ReBLUR the shadow came from a far source and smeared the pattern (inert under ReLAX). All of it
needs a scene rebuild (map load) to take effect; `r_rtPerforatedShadows 0` still forces every ray opaque.

**ReSTIR DI follows the blur (2026-10-19):** the Path Tracing tier's DI visibility ray now softens grate shadows with this
pass's own law - per-light blur scale (`RB_RHI_RtShadowBlurLightRadius`, shared) and `r_rtShadowBlurCurve` - by averaging
the grate's coverage over the penumbra disc projected onto the caster (`dudePerforatedCoverage`, mips), since DI has no
per-light mask to blur. Details in rtx-restir-di.md "Soft grate shadows". Gated on `r_rtShadowBlur` like this pass.

## Perf: cheaper tile classification (2026-09-21, option 2; always on since 2026-11-10)

The tile pass 0 reduced the full-res RGBA16F ray target (8 bytes/texel, 64 fetches/tile) into the
per-tile summary - reading every pixel of the ray rect. The ray pass now also writes a compact
**RG8 per-pixel summary** as a second attachment (`CreateRenderTargetBlurRay` = {RGBA16F, RG8};
`rtshadow_ray.frag` `out_summary` = R visibility, G half-width / HW_MAX, G = 1.0 the "never traced"
sentinel that replaces the old `B == 0` test). Tile pass 0 reads that (2 bytes/texel) instead, an
8 -> 2 byte cut on the pass's dominant read. Image-identical (the only rounding: a max-width tile's
stored reach caps at 254/255 of HW_MAX = 23.9 px vs 24). The A/B cvar
`r_rtShadowBlurFastTiles` was removed 2026-11-10 (user: identical look): the summary read is always used, and the old
RGBA16F read stays only as the fallback for a ray target without the summary attachment. The ray target is the MRT
either way (the summary write is ~2 bytes).
GPU scope `rtblur.tiles` under `r_vkGpuTime 2` shows the delta.

**Measured by the user (RTX 3080 Ti, 2026-09-21, 4 lights blurred/frame, look identical):**
`rtblur.tiles` **0.573 -> 0.274 ms (-0.30 ms)** - the read shrink helped more than the "half
overhead-bound" guess feared. Frame ~10.38 -> ~10.10. Kept on.

### Compact vertical pass-through (tried, reverted - no gain)
The same idea was applied to the vertical blur's pass-through pixels (read the 2-byte summary instead
of the 8-byte ping): `r_rtShadowBlurCompact`. Measured a WASH - `rtblur.blurV` 0.529 -> 0.513 ms
(noise), and `blurH` (untouched) sat at the same 0.53 ms, so the vertical pass is not bottlenecked on
the pass-through *read* - it is the mask write + the kernel on flagged pixels. Reverted (commit
12ca9fd9 + its revert). Do not re-try the read-shrink on the blur passes; the only lever left there
is skipping the pass-through pixels' *write* (the indirect flagged-tile + no-clear approach), a
larger backend build.

## Characters under ray-traced lights (2026-11-19)

Four separate defects showed up on faces (Betruger, Swann) once every light was ray-traced. In the
order they were found:

- **Black wedges in creases (eye corners, collar, lips), softened lights only.** The mask's ray starts
  from the depth buffer and is pushed along a slope normal. On a tessellated character that point can
  sit inside the coarse ray-traced copy of the mesh, and in a crease the push can cross into the
  opposite side: the first thing the ray met was the inside of a mesh. `r_rtShadowOutsideHits` (1):
  within `r_rtShadowInsideSkip` (3 units) of its start a shadow ray counts only hits on the OUTSIDE of
  a mesh (Doom 3's outward side is Vulkan's back face; the RT contact shadows use the same rule).
  Beyond that distance every hit counts, so a real occluder seen from inside the same mesh still
  casts. The mask's ray always; the per-draw hard ray on tessellated draws (`u_contactParms2.w`).
- **A hard dark patch with a hairy outline on the neck / jaw, any ray-traced light.** Skin and flesh
  are lit past the terminator by the scatter wrap (`skinScatterExcess`, positive down to
  `N.L = -wrap`), and that light is multiplied by the shadow term. The ray paths skipped the ray and
  returned "shadowed" where the bump-mapped `N.L <= 0`, cutting the wrap light along the bump map's
  `N.L = 0` contour (the sideburn relief in Swann's height map). A shadow map is looked up
  everywhere, so only ray-traced lights showed it. `interaction.frag` `lightTermReaches()` now gates
  the ray on `N.L > -wrap` for skin / flesh draws. The mask's ray pass had the mirror defect (faces
  away = no ray = lit, which dropped the jaw's shadow on a neck turned from the light):
  `rtshadow_ray.frag` traces that band too (`u_color.w` = the widest wrap) and, for those pixels,
  counts only a hit BEFORE the ray sinks back through the surface's own plane, so a surface's own
  back side stays lit exactly as before.
- **Lights without a mask.** With softening on, an RT light the blur pass made no mask for (penumbra
  under `r_rtShadowBlurMinPenumbra`) is a hard ray, on characters as on the world. Until the evening
  of 2026-11-19 a character traced a small cone there instead (`r_rtShadowCharRays`, shadow mode 7).
  Removed: the routing readout showed 0.0 such draws per frame over a whole demo, and the skip rule
  says why. A light loses its mask only when 2 x 3 units x pixels-per-unit / its distance is under
  the minimum, which at 1920x1080 and the 2 px default is a light more than about 2900 units away
  (1440 units at Ultra's 4 px). A character lit by it is a few pixels tall. It was also the one path
  with its own, physical, penumbra width, several times narrower near contact than the mask's blur.
  With it gone a softened light has one penumbra model: the mask.
- **Contact shadows "composed of defined lines".** Not this system: see docs/contact-shadows.md.

Tried and dropped: fading the ray's result near the smooth terminator (it erased the jaw's real
shadow), and building the animated BLAS from the deform-once tessellated buffer (no visible change
on these defects, 64x the triangles to refit at tessellation level 8).

## Near ray start - `r_rtShadowNearStart` (2026-11-19; default 1 since 2026-11-20)

Review item 3 (docs/rtx-shadows-review.md F1 and F3). The softening ray started `r_rtSunShadowOffset`
(1 unit) plus the distance term off the surface. The constant was a self-intersection guard from the
time every hit counted, and it lifts the start over any occluder closer than that: a nose over a
lip, a panel's edge on a wall. The RT contact shadows exist on ray-traced lights to put those back,
at 40% strength, for one more ray per pixel per light (measured: 0.65 ms, 4 to 5% of the frame in
demo1 at Nightmare).

With the outside-hits rule on, a start a hair off the surface is safe: the contact ray has always
started 0.05 units out under the same rule. So:

- **1**: where the surface's flat triangle faces the light, the softening ray starts 0.05 units out
  (plus the distance term), and finds the close occluders itself, at full strength and with the
  softening's own edge. As the triangle turns edge-on to the light (cosine 0.15 down to 0) the start
  fades back to `r_rtSunShadowOffset`, and past that nothing changes.
- **2**: that, and a draw that reads a mask made this frame (shadow mode 5) traces no RT contact
  ray. Lights that cast no shadow, the view weapon, translucent surfaces and a reused (stale) mask
  keep their contact ray: their rays still start a unit out, or do not exist.
- **0**: off. Also off whenever `r_rtShadowOutsideHits` is 0.

Why the fade: on the lit side of a low-poly round shape's terminator a triangle already faces away
from the light while its shading normal still takes light. A ray from 0.05 units lands on that same
triangle and whole facets go dark; from 1 unit it clears the triangle's edge. Ignoring hits past the
triangle's own plane (what the scatter band does) cures the facets but lets that band's light
through a real wall. `tools/tests/rt_shadow_terminator_sim.py` measures all four variants on
icospheres: the near start alone darkens 26 to 77% of the facing-away band, the own-plane rule leaks
7.5% of the lit points through a wall, the facing fade does neither.

Seen in game on 2026-11-19 with settings 1 and 2: judged to look right. Its saving is not measured: the
benchmark was left for later, and variants H and I of the `rtshadow` set are ready for it.

Default 1 since 2026-11-20 (the user's decision after seeing 1 and 2 in game; 2 also drops the contact ray and stays a choice). What changes in the picture, and what is still worth watching:

- Close contact shadows under softened lights are the light's real shadow now: full strength, the
  softening's edge, the light's own direction. The contact term drew them at 40% over a 12 degree
  cone and a 14 unit reach, and on top of the main shadow.
- Geometry under 1 unit high (trim, cables, panel edges) casts under softened lights. It did not.
- Not covered: pixels whose ray can meet a grate keep the old start (the perforated traversal has
  no outside-hits test), and with setting 2 they have no contact ray either. At grazing light
  (cosine under 0.15) occluders under 1 unit are found by neither ray with setting 2.
- Risks not ruled out offline: low-poly CONCAVE smooth-shaded surfaces (a neighbouring facet is a
  real occluder at the facet level, and a 1-unit start hid facet steps under 1 unit), and a start
  buried deeper in a tessellated character's coarse copy than before, which leans harder on
  `r_rtShadowInsideSkip`. Look with `r_rtShadowDebug 2`.
- The hard per-draw ray (mode 4) is untouched.

Measure with `VARIANTS="A G H I" tools/bench/timedemo-ab.sh rtshadow 3` (H = 1, I = 2 with the
routing readout; G is the A against A control).

## Cvars

- `r_rtShadowOutsideHits` (1) / `r_rtShadowInsideSkip` (3.0): see "Characters" above.
- `r_rtShadowNearStart` (1, 0..2): see "Near ray start" above. Default 1 since 2026-11-20 (user decision); it only acts on softened RT shadows.
- `r_rtShadowDebug` (0, not archived; Debug Views > "RT Shadow View"): 1 = a console readout once a second, per-frame averages: softened masks made / reused, masks not made (penumbra under the minimum, no opaque rect), the masks' screen rects summed and what they would sum to if four lights at a time shared their passes (sizing for a batched blur, review F6), and the lit draws per shadow mode (hard ray, mask, stale mask, shadow map, unshadowed) for world and for animated characters, plus how many trace the RT contact ray. 2 = the readout, and every light draws only its shadow term on a white surface (weighted by the light's projection and falloff; no albedo, no N.L, no specular, no contact term). 3 = only its contact shadow term. 4 = its shadow mode as a colour: red hard ray, green mask, yellow stale mask, white shadow map, grey unshadowed. Views 2 to 4 skip ambient lights. Where a ray mode does not trace (the surface faces away from the light) the shadow term reads black. Use it before guessing which term draws an artifact.

- `r_rtAllLights` (0; on in the Ultra Nightmare preset, with `r_rtShadowBlur`): ray-trace every
  shadow-casting light (see above). `r_rtShadowBlurStagger` is on there too (the preset owns the on/off, not the two distances).
- `r_rtShadowBlurStagger` (0) / `r_rtShadowBlurStaggerNear` (192) / `r_rtShadowBlurStaggerFar` (380): see above.
- `r_rtShadowBlur` (0): the toggle. Off = exactly the previous hard RT shadows.
- `r_rtShadowBlurIntensity` (0.33, 0..4; Debugging -> RT Shadows -> "Blur Intensity"): scales the blur width. Replaced
  the "Light Size" / sun-angle pair (user, 2026-09-18: with the emitter model gone a "light size"
  has no reason to exist - it is a blur amount). Internally the width is still
  `3 * intensity * dOcc / (dLight - dOcc)` world units (point lights x `max(1, largest radius axis
  / 256)`; parallel suns 1 degree x intensity), so contact hardening is unchanged.
- `r_rtShadowBlurCurve` (0.75, 0.25..4; Debugging -> RT Shadows -> "Blur Falloff Curve"): the exponent on the gap ratio -
  width = `blurScale * g^curve`, `g = dOcc / (dLight - dOcc)` (caster-to-surface over
  caster-to-light distance). 1 = geometric growth; < 1 softens sooner then levels off; > 1 stays
  crisp longer near the caster. Defaults 0.33 / 0.75 are the user's tuned look (retuned 2026-11-22 from 1.0 / 0.47,
  which were retuned 2026-11-10 from 0.13 / 0.5,
  which were retuned 2026-10-19 from
  0.65 / 0.9, themselves retuned 2026-10-02 from the original 1.5 / 1.45: tighter, softer-sooner penumbra;
  the ReSTIR DI soft grate coverage shares both numbers); the
  Graphics tab keeps only the on/off toggle. g is usually < 1 indoors (casters sit nearer the surface than the
  light), which is the range those descriptions assume; for g > 1 the effect inverts.

## Limits

- Half-width capped at 24 pixels (16 at first; 32 measured ~+2.2 ms GPU in the user's scene, so
  24 is being tried, 2026-09-18): the cap is the
  blur's tap count per side and the tile search radius. Because the sweep is bounded by the widest
  shadow that actually reaches a tile, the higher cap only costs where a penumbra really is that
  wide (up to 49 taps per pass there); narrow shadows cost what they did before.
- A blur of a centre-ray shadow cannot show an emitter partly visible around a thin occluder.
- Only ray-served lights soften; shadow-mapped lights keep their PCF edge.

## Checkerboard ray (r_rtShadowBlurCheckerboard, default on)

The ray pass is the dominant cost (it IS the shadow ray — the blur just moved it off the interaction
draws). `r_rtShadowBlurCheckerboard` traces it at a STATIC screen checkerboard — half the pixels,
`(x^y)&1==0` — and reconstructs the skipped pixels inside the HORIZONTAL blur pass: in a `(x^y)`
checkerboard every skipped pixel has both its horizontal neighbours traced, so the blur that already
runs averages them in, with no extra pass. The depth-slope guide steps from the `±1` hole to the
traced `±2` tap. The parity is fixed (never per-frame), so the "same camera -> same mask" determinism
holds — no shimmer on a still camera. The tile pass needs nothing: a hole reads as "never traced" and
its ~32 traced siblings in the 8x8 tile classify it. Cost scales with light count: measured
rtblur.ray ~4.0 -> ~2.5 ms (~1.3 ms off the whole rtblur stack) in a ~14-light scene, USER-VERIFIED
lossless ("looks fine"). The only theoretical cost is a ~1-pixel softening at the very hardest contact
edges. Off = one ray per pixel (the pre-checkerboard look). The non-checkerboard path is byte-identical
(every change is gated on the blur's `u_localParam0.w`).

## Status

**USER-VERIFIED 2026-09-18** ("the blurring seems great"); cost accepted at +1.74 ms worst case
measured. Fidelity: changes the look of shadows, so it is on only in the **Ultra Nightmare** preset
(with the RT shadow routes it builds on) and a menu toggle everywhere else; docs/todo.md row added.
Checkerboard ray added + verified 2026-10-02.
