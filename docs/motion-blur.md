# Motion blur (`r_motionBlur`)

Film-style motion blur built on DUDE's per-object velocity buffer ([fsr-temporal-pipeline.md](fsr-temporal-pipeline.md) R1/A2). Every pixel streaks along its own screen motion: camera turns and strafes, moving monsters and props, GPU-skinned limbs (per-bone velocity), and the sky, which follows the camera. The view weapon stays sharp.

**Fidelity note:** a look change, opt-in, default off. Off = no pass runs and the velocity prepass is wanted exactly as before (bit-identical). Vulkan only, like the velocity buffer.

## Settings

| cvar | default | meaning |
|---|---|---|
| `r_motionBlur` | 0 | master switch. Turns the velocity prepass on (as `r_motionVectors` does). Joins `ComputeGfxCfgSignature`. |
| `r_motionBlurCameraFps` | 90 | blur from **camera** motion (turning, strafing, the sky) = a 180° shutter at this frame rate: an exposure of 1 / (2 × this) s. 0 = no camera blur. |
| `r_motionBlurObjectFps` | 48 | blur from **objects'** own motion (monsters, debris, animated limbs), on top of the camera's, at this 180° shutter frame rate. 0 = no object blur. |
| `r_motionBlurMaxRadius` | 0.03 | the longest half-streak, as a share of the view height (0.03 = 32 px at 1080p each way). Range 0.005..0.05. |
| `r_motionBlurSamples` | 16 | colour taps per blurred pixel (4..32). |

UI: Graphics → Post-Processing → Motion Blur (the on/off checkbox only); Debugging → Post & Temporal → Motion Blur (the switch + all four sliders).

**Two shutters, fixed in time (user decision 2026-12-11).** Camera blur is kept light (a 90 fps camera) because mouse flicks smear the whole screen and the eye tracks targets; object blur gets the high-frame-rate film look (48 fps). Each is an exposure TIME, so a streak keeps its length on screen whatever frame rate the game actually runs at. This replaced a first version where one multiplier scaled each frame's motion (`r_motionBlurShutter`, tied to the frame rate); the user found the multiplier confusing.

What a setting does at different game frame rates (share of one frame's motion the streak covers = exposure ÷ frame time):

| game fps | camera 90 (1/180 s) | objects 48 (1/96 s) | how it reads |
|---|---|---|---|
| 60 | 0.33 | 0.63 | streaks shorter than the frame-to-frame jump: fast turns show some stepping |
| 90 | 0.5 | 0.94 | objects' streaks nearly join frame to frame |
| 144 | 0.8 | 1.5 | camera close to continuous; objects' streaks overlap |
| 180 | 1.0 | 1.9 | camera streaks join exactly; each object streak spans ~2 frames |

The on-screen length is the same in every row; only how it relates to the frame step changes. At a high frame rate the overlap costs nothing visually (the streaks are the same length), and at a low frame rate the blur cannot fill the gap between frames, as with a fast film shutter.

None of the sliders reallocates anything: the tile grid is sized by the radius *ceiling* (5% of the view height), not the radius, so dragging never hitches and only `r_motionBlur` joins the signature.

## Algorithm

A reconstruction filter after McGuire, Hennessy, Bukowski and Osman, *A Reconstruction Filter for Plausible Motion Blur* (I3D 2012), written from the paper (no engine's shader code was used). Two halves around FSR2, five fullscreen passes:

**Prepare** (`RB_RHI_MotionBlurPrepare`, before FSR2, render size, GPU scope `mblur.tiles`):

1. `motionblur_prep` → RGBA16F per view pixel: `.xy` = half-streak vector in view-height units, `.z` = linear depth, `.w` = 1 on the view weapon. Reads the velocity MRT, the normal G-buffer's AO/weapon mask (alpha 0 = weapon) and the scene depth.
   - **Camera vs object split.** The camera share is the pixel's depth reprojected by camera motion alone (the shared `RB_RHI_TemporalReproj` matrix, current view space → previous clip); the object share is the velocity buffer minus it. Both are measured from the pixel's un-jittered position, the same convention the velocity write uses (`gbuffer.frag` cancels the FSR2 jitter), so a static wall gets no jitter-sized object motion. Object motion under ~1 px a frame is faded out, since the two halves are measured two ways and a static surface keeps a sliver of disagreement.
   - **Shutters.** Each share is scaled by `0.25 / (fps × frameTime)` (half of exposure ÷ frame time, as the streak is centred on the pixel). The frame time is a ~10-frame low-pass of the wall clock over consecutive frames only, so menu or loading gaps never read as one long frame.
2. `motionblur_tile` mode 0: longest vector along each tile's span of a row (prep → tilesX × viewH).
3. mode 1: longest along each tile's span of a column (→ tilesX × tilesY). Separable, so thousands of fragments share the reduction instead of a few hundred looping over a whole tile.
4. mode 2: longest of the 3×3 tiles around each tile (the neighbour max). Since a tile is as wide as the longest possible half-streak, the 3×3 tiles around a pixel hold every streak that can cross it.

**Gather** (`RB_RHI_MotionBlur`, after FSR2, display size, GPU scope `mblur`): `motionblur.frag` over a scene snapshot, drawn back into the live target. Taps along the neighbourhood's dominant motion; odd taps follow the pixel's own motion instead (so a pixel next to a fast object still streaks its own way). Per tap, the paper's three terms:

- a tap **in front** counts if its own streak reaches this pixel (a moving object smears over the background behind it, past its silhouette);
- a tap **behind** counts if this pixel's streak reaches it;
- two taps moving together blend as one (the cylinder term).

Depth comparison is soft, with a tolerance that grows with distance (1 + 2% of depth, world units). Tap positions are jittered per pixel with interleaved gradient noise (static, so a still frame stays still). Weapon taps get no weight, so the gun never bleeds into the world; weapon pixels are passed through.

## Placement in the frame

`RB_RHI_DrawViewPost` (RhiBackend.cpp): DoF → **prepare** → FSR2 → **gather** → eye adaptation + bloom measurement → chromatic aberration → (HUD) → resolve.

- After FSR2: AMD's guidance puts motion blur after the upscale (a clean temporal input, the blur at display resolution).
- Before bloom: the blur runs in linear HDR, so bloom sees the streaked highlights as a lens would.
- Before the HUD: scene-only, like chromatic aberration (see the `scene-only post vs resolve` rule).
- Primary view only (`tr.primaryView`). A portal-sky map's sky view is composited into the main view at the far plane and blurred there by the sky path below.

## Sky and other gaps

- **Sky.** Sky materials are left out of the depth/velocity prepass (they draw at the far plane), so their velocity texel is the cleared zero. The prep pass rebuilds their motion from the camera alone, with the sky at infinity: rotation only, through the shared reprojection with w = 0, through the camera shutter. Detected as depth ≥ 0.9994 (SSAO's sky test) AND an exactly-zero velocity texel: with the infinite far plane 0.9994 is anything past ~5000 units, and far geometry has a real velocity.
- **Translucent surfaces** (particles, smoke, glass) write no velocity; they streak with whatever opaque surface is behind them. Every velocity-buffer motion blur has this limit.
- **Prey portal windows** share the weapon's mask value (0) and stay sharp.
- **`r_hdr 0`**: the blur averages the display-referred RGBA8 post target, so highlights streak a little dimmer than under HDR.
- **GL3**: no velocity buffer, so no motion blur. A camera-only version from depth would be possible later.

## Discontinuities

The whole frame skips the blur when:

- the shared temporal state reports a teleport (origin jump > `r_temporalResetDist`) or has no previous frame;
- the camera turned so far that the screen centre left the previous view (`RB_RHI_MotionBlurCameraJumped`). A cinematic shot change keeps the origin, so the teleport test misses it; without this the new shot's first frame would smear along the "motion" between the two shots.

The prepare also stages the current camera (`RB_RHI_TemporalStageCur`), so the previous-frame matrix advances even with no other temporal consumer on.

## Conventions (Vulkan)

- Render-target images (velocity, normal, the blur's own targets) are read at the fullscreen quad's `var_TexCoord`; the depth capture at `gl_FragCoord` in target passes. This is the same mix `ssao_temporal.frag` uses.
- The velocity is `currUV − prevUV` in GL +Y-up UV; the quad's v runs down the screen on Vulkan, so y is negated into quad-uv space (`u_localParam0.w = -1`).
- The blur's own targets are written at the quad uv and read back with `texelFetch` at `uv × size`, so no filtering ever blends two vectors.

## Verification (user)

1. `r_motionBlur 0`: identical to before (no pass in `r_vkGpuTime 2`).
2. `r_motionBlur 1`, turn the camera: the world and the sky streak horizontally; the weapon stays sharp; the HUD stays sharp.
3. Strafe past a pillar: near geometry streaks more than far geometry.
4. A monster running across a still view: its streak spills over the static wall behind it, and the wall stays sharp.
4b. The split: `r_motionBlurCameraFps 0` — turning gives no blur at all, a running monster still streaks; `r_motionBlurObjectFps 0` — the reverse. With camera 0, a static wall must stay sharp while you turn (if it shimmers or smears, the camera/object split is off, likely the jitter sign: test with `r_fsr 0`).
4c. Frame-rate independence: compare a turn at `com_maxFPS 60` and uncapped; the streak length should match.
5. `r_fsr 1` with a sub-native `r_renderScale`: same, at display resolution.
6. Cutscene shot changes and teleporters: no one-frame smear.
7. `r_vkGpuTime 2/3`: the `mblur.tiles` and `mblur` scopes.
