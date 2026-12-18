# DLSS Ray Reconstruction: an opt-in denoiser + upscaler for the Path Tracing tier

Status: **RR0 user-verified PASS** (branch `feat/dlss-rr`, 2026-12-16, RTX 3080 Ti, driver 620, 2560x1440):
`r_dlssRRTest 1` created Ray Reconstruction from the driver's built-in library inside the engine (presets D, E, F and
default) and its validator brought the noise variance from 0.25 to 0.00002 with the mean at 0.491. It ran alongside a
live DLSS SR feature. RR1 (the guide images, `r_dlssRRDebug`) user-checked and committed. **RR2 (`r_dlssRR`) user-checked
2026-12-16 ("it ran great") and committed.** RR3-RR4 are planned. Vulkan only,
Linux first, NVIDIA RTX only. Default off; with it off the frame is unchanged.

## Why

Ray Reconstruction (RR) is NVIDIA's denoiser and upscaler in one network. It takes the **noisy, un-denoised** frame
and a few guide images, and replaces the denoisers and the temporal upscaler together.

- **No player-supplied library.** The NVIDIA driver ships RR built in (`libnvidia-ngx-builtin-dlssd.so`, driver 620
  and newer). The 2026-12-13 probe found it available on the RTX 3080 Ti. DLSS Super Resolution, by contrast, needs
  the player's `libnvidia-ngx-dlss.so` ([dlss.md](dlss.md)).
- **Same route as DLSS SR:** no NVIDIA code in DUDE; the NGX core is opened at run time
  ([NgxRuntime.h](../neo/renderer/rhi/vk/NgxRuntime.h)). RR needs the same four legacy device extensions, already
  enabled since D0.
- **The sampling already suits it.** The Path Tracing tier's direct light and GI are fresh one-sample gathers every
  frame with no ReSTIR reuse across frames ([rtx-restir-di.md](rtx-restir-di.md)): noisy, uncorrelated samples,
  which is what RR wants.

## What it replaces (PT tier A, 2026-12-12 profile, 1440p)

| Today | With RR | Cost today |
|---|---|---|
| NRD ReLAX denoise of direct light (`restir.di.denoise`) | skipped | 0.87 ms |
| NRD denoise of the separate GI bounce (`restir.di.denoise.gi`) | skipped | 0.94 ms |
| History confidence (`restir.di.grad`, `gradconf`, `gradfilter`) | skipped | 0.26 ms |
| Reflections temporal pass (`rtrefl.temporal`) | skipped | part of 0.24 ms |
| FSR2 / DLSS SR at the resolve | RR evaluate | 0.78 ms |

About 2.9 ms removed. RR costs about 4 ms at 1440p output on a 3080 Ti (NVIDIA's table).

- **Native (DLAA):** clearly slower, roughly +4 ms. The DI gather at full render resolution alone grows from 3.2 ms
  (today's `r_rtReStirDIResScale 0.75`) to about 5.7 ms.
- **RR Quality (0.67 render scale):** about break-even. The gather then covers fewer pixels than today's 0.75 setting
  (about 2.5 ms) and the raster passes shrink too.
- So RR is a **fidelity bet**, not a performance one: less flashlight trailing, less 1-spp noise on grates and moving
  limbs (the open problems in [rtx-restir-di.md](rtx-restir-di.md)).

## Inputs

| RR input | DUDE source |
|---|---|
| Color (noisy HDR, render size) | the scene colour with the raw gathers applied (RR2) |
| Diffuse albedo | G-buffer att3 (`u_albedoBuffer` in `restir_di_apply.frag`) |
| Specular albedo | **new** (RR1): pre-integrated reflectance from roughness / metalness / the spec map |
| Normals, roughness | the bump-normal G-buffer + G-buffer att1 |
| Depth | the scene depth (depth-buffer view, as DLSS SR) |
| Motion vectors | the velocity MRT, DLSS SR's scale and sign |
| Specular hit distance (optional) | deferred to RR2: `rtrefl.trace` stores none today (its alpha is a hit mask) |
| World-to-view, view-to-clip | `viewDef->worldSpace.modelViewMatrix` / `projectionMatrix` (see the convention under RR1) |

## Phases

- **RR0 (user-verified PASS, 2026-12-16):** `r_dlssRRTest 1`.
  - Measured: recommended sizes at 2560x1440 = DLAA native, Quality 1707x960, Balanced 1485x835, Performance
    1280x720, Ultra Performance 853x480 (the same table as DLSS SR). All four presets created. Validator: mean 0.491,
    variance 0.00002 (input 0.25), no NaN/Inf.
  - NGX init, RR availability (`SuperSamplingDenoising.Available`), RR's own recommended render sizes
    (`DLSSDOptimalSettingsCallback`).
  - One feature created and released per model preset: D, E (transformer), F (RR 2, the library default), default.
    Quality size, depth-buffer depth, flags HDR + low-res MVs + auto-exposure.
  - Validator, in the spirit of `r_nrdTest`: a flat camera-facing plane (white diffuse albedo, 0.04 specular albedo,
    normal +Z, roughness 0.5, constant depth, no motion) lit by per-pixel grey Bernoulli 0/1 noise re-rolled every
    frame (mean 0.5, variance 0.25). 32 frames through a 256x256 DLAA feature, output read back. PASS = no NaN/Inf,
    variance under 0.05, mean 0.3-0.7, and all four presets created.
  - Code: `NgxRuntime::RayReconstructionAvailable / RayReconstructionRenderSize / CreateRayReconstruction /
    EvaluateRayReconstruction`, `VulkanBackend::DlssRRSelfTest`.
- **RR1 (built 2026-12-16, awaiting the in-game check):** the guide images, each with a debug view.
  - One ray-free fullscreen pass, `dlss_rr_guides.frag` (`RB_RHI_DlssRRGuides`, GPU scope `dlss.rr.guides`), after the
    decal mask in `RB_RHI_PrepareViewLighting`. It writes a 4-attachment MRT (`CreateRenderTargetRtgiShMrt`) at the
    view's render size, from the G-buffer depth, normal, albedo (att3) and decal-resolved material (att1):
    - att0 **diffuse albedo** = `albedo * (1 - metal * kd)`, the diffuse share of the DI gather's `diDemodFactor`.
    - att2 **world normal** xyz + **roughness** w (RR's packed roughness mode, `DLSS.Roughness.Mode` 1). Roughness is
      the material's perceptual roughness (GGX alpha = r squared).
    - att3 **specular albedo** = the analytic pre-integrated GGX reflectance (Lazarov / Karis split-sum fit) of
      `F0 = mix(0.04, albedo, metal)` times the PT tier's specular gain (spec map * `mix(r_pbrSpecScale, 1, metal)` * 2),
      clamped to 1. Zero where the material has no specular stage. This matches how the PT tier lights specular.
    - att1 positive linear view depth, for the debug view only (RR reads the depth buffer).
    - Sky writes zeros. The view weapon is not in the DI chain's G-buffer; RR3 decides what RR sees there.
    - User check 2026-12-16, first build: all five views right but upside down. The pass indexed the G-buffer by
      `var_TexCoord`, which runs the other way in y in an offscreen pass; it now uses `gl_FragCoord` like
      `decalmat.frag` and `rtgi_guides.frag`. This also matters for RR2: RR must get the guides in the colour's
      orientation.
  - `r_dlssRRDebug` (not archived): 1 diffuse albedo, 2 specular albedo, 3 world normal, 4 roughness, 5 linear depth,
    blitted over the finished view (`dlss_rr_debug.frag`). The pass runs only while this is on (RR1 has no other
    consumer), so with it at 0 nothing is created or drawn and the frame is unchanged. The overlay writes the
    pre-tonemap scene, so exposure still applies: compare surfaces against each other.
  - **Hit distance: deferred to RR2.** The reflection trace (`ssr_rt.frag`) writes one RGBA16F with a hit mask in
    alpha and no distance; `r_rtReflections` is off by default. RR2 decides whether to add a hit-distance output there
    (the input is optional).
  - **Matrix convention (to confirm in RR2):** DUDE's matrices are float[16] in OpenGL column-major order (translation
    in elements 12-14). Read row by row, that is the row-major, row-vector layout NVIDIA's open samples hand to RR, so
    `modelViewMatrix` (world to view) and `projectionMatrix` (view to clip) should pass unchanged. View space is
    OpenGL style (x right, y up, looking down -z). If RR wants it otherwise, the symptom is a smeared history on pure
    camera rotation; RR2 checks that first.
  - Snapshot (outside `build/`, which `./build.sh -c` deletes): `~/dude-snapshots/feat-dlss-rr/rr1/`.
- **RR2 (user-checked 2026-12-16, committed):** `r_dlssRR 1` (not archived) + `r_dlssRRPreset` (0 the
  library's default, 1 D, 2 E, 3 F). The first build where RR denoises a frame.
  - **When it runs** (`RB_RHI_DlssRRWanted`): the primary view, Vulkan, `r_dlss` selected and working, RR available,
    and the PT tier's DI lighting the scene (`r_rtReStirDI` + `r_rtReStirDIApply`, `r_rtReStirDIDebug` off).
    Otherwise everything runs exactly as before (Super Resolution, NRD).
  - **The noisy path** (`RB_RHI_ReStirDIPass`, flag `rhiDlssRRNoisyThisView`): the gather at the full render
    resolution (`r_rtReStirDIResScale` ignored), no checkerboard, no NRD for direct light or the separate GI
    bounce, no history gradient, no disocclusion boost. The apply already falls back to the raw gathers when NRD did
    not run, so it lights the scene with them.
  - **Sampling:** the gather's frame-index uniform becomes a hashed per-frame seed (murmur3 finalizer, 16 bits). The
    bounce's per-pixel R2 sequence and the light-pick RNG become independent from frame to frame instead of
    low-discrepancy in time. The gradient pass was its only other reader, and it is skipped.
  - **The resolve** (`RunDlss`): with this view's guides (`RB_RHI_DlssRRGuidesFor`, built this frame for this view
    and the DI pass went noisy) it creates / evaluates Ray Reconstruction in the DLSS feature slot instead of Super
    Resolution: same render size (the SR table, which RR0 measured as identical), jitter, motion vectors, depth and
    output copy. Guides: att0 diffuse, att3 specular, att2 normals with roughness packed in w (created with
    `DLSS.Roughness.Mode` 1). Matrices: `worldSpace.modelViewMatrix` and `unjitteredProjectionMatrix`, passed as is.
    GPU scope `dlss.rr` (instead of `dlss`).
  - **Fallbacks:** a failed RR create or evaluate warns once and drops to Super Resolution for the session
    (`rrAvail = 0`). `r_dlssRR`, `r_dlssRRPreset` and the debug view join `ComputeGfxCfgSignature`, so a toggle drains
    the GPU at the frame boundary and swaps the feature there.
  - **Not in RR2:** the reflection temporal pass (`rtrefl.temporal`) still runs when `r_rtReflections` is on (off by
    default; it is also the reflections' upscale, so skipping it needs a full-res reflection path). Particles, fog and
    the view weapon are RR3. RR needed the DLSS SR library until "RR without the SR library" below.
  - **Status line:** while `r_dlssRR` is on, the console prints `r_dlssRR: active` or what it waits for (Vulkan, the
    PT tier's DI, the DLSS path, RR availability), once per change. The first in-game try (2026-12-16) silently ran
    FSR2: `./build.sh -c` had deleted the `build/` symlink to the DLSS SR library, so `r_dlss` fell back.
  - **What to check first:** (1) the console line `DLSS Ray Reconstruction: <mode> WxH -> WxH`; (2) a static view
    resolves to a clean image; (3) **pure camera rotation does not smear** (the matrix convention); (4) moving lights /
    the flashlight lag; (5) `r_vkGpuTime 2` with `dlss.rr` against the NRD + `dlss` scopes it replaces.
  - **Measured 2026-12-16** (alphalabs3, 2560x1440, DLSS Quality 1707x960, library-default model, `r_vkGpuTime 3`,
    348 samples): GPU 14.38 ms. `dlss.rr` 6.13 ms, `restir.di.gather` 4.16 ms (full render res),
    `dlss.rr.guides` 0.08 ms; the NRD denoises, the boost and the gradient are gone. Against the 12-12 tier A profile
    (a different scene, demo1): about 3.3 ms removed (NRD 0.87 + 0.94, boost 0.45, gradient 0.26, FSR2 0.78), RR adds
    6.1 ms, well above the ~4 ms estimate. The default model on Ampere is probably the transformer; the models were
    switched in game but only the default was timed. Open: time `r_dlssRRPreset 1` (D), and a same-spot
    `r_dlssRR 0` readout for a true A/B.
  - Snapshot: `~/dude-snapshots/feat-dlss-rr/rr2.patch` (against `base-rr2/`).
- **RR3 (user-checked 2026-12-16, committed):** particles, fog and volumetrics, the view weapon, the reflections' own history.
  - **What RR accepts** (from NVIDIA's DLSSD headers; there is no RR programming guide locally, the PDF covers Super
    Resolution): the colour before / after particles, transparency and fog are marked *research only*. The production
    options are `IsParticleMask`, `DLSSD.ResponsivityMask` (one channel, R16F or R8 SNORM: RR's counterpart to FSR2's
    reactive mask), a transparency layer (+ opacity, motion), a disocclusion mask and an animated-texture mask. The
    SR guide says not to use "bias current color" any more.
  - **Built and committed 2026-12-16:**
    - **Weapon guides fixed.** The guide pass read the DI chain's world-only depth, but by then the deferred weapon is
      in the normal / albedo / material buffers: weapon pixels got the depth behind the weapon (wrong specular
      albedo; zero guides where the sky is behind it). It now reads `_currentDepth`, the complete depth RR also gets.
    - **Reflections keep no history under RR.** `rtrefl.temporal` still upscales the reflection trace, with its
      feedback at 0 while RR runs (two histories only add lag).
  - **In-game check (user, 2026-12-16):** particles, volumetric beams, fog and the weapon all look good with RR on,
    so no mask was added. If ghosting turns up later, the lever is a particle / responsivity mask from the opaque-vs-final
    difference (needs the opaque snapshot under DLSS, today taken only for FSR2, plus a small mask pass), and for the
    beams the volumetrics' own temporal (`vol.temporal`).
- **RR4:** the menu entry, the model preset, docs, and a bench A/B against tier A.
  - **Menu entry (user-checked 2026-12-16, committed):** Settings > Antialiasing & Upscaling > DLSS, under
    DLSS Model: a "Ray Reconstruction" checkbox (`r_dlssRR`) and, while ticked, a "Ray Reconstruction Model" combo
    (`r_dlssRRPreset`: Default, D, E, F). Both cvars are now archived. The quality presets never set them. The box
    greys out while it is off and cannot run, with the reason underneath (not the Path Tracing tier / DLSS not selected
    or unavailable / RR unavailable); a ticked box stays clickable so it can always be turned off, and says "on but
    inactive" with the reason. The frame falls back to NRD + Super Resolution by itself in those cases.
  - Open: time the models (the default costs 6.1 ms at 1440p Quality) to decide whether RTX 20/30 should get a
    recommended model, as DLSS Model's Auto picks K there; the bench A/B against tier A.
- **RR without the SR library (user-checked 2026-12-18, committed):** RR is the driver's built-in library, so a
  player with driver 620+ and no `libnvidia-ngx-dlss.so` can use it. RR is now **its own switch**, independent of the
  antialiasing selection.
  - **Selector:** `R_DlssRRFrame()` (tr_main.cpp) is true when `r_dlssRR 1`, the Path Tracing tier's DI lights the
    scene (`r_rtReStirDI`, `r_rtReStirDIApply`, no `r_rtReStirDIDebug`), ray query, and RR is available.
    `R_TemporalUpscaler` then returns DLSS whatever `r_dlss` / `r_fsr` say and whether or not the SR library is
    present. Every other frame uses the selection as before. `r_dlssRR 0` = the old selection exactly.
  - **Render size:** `r_dlssMode` as before. Without the SR library, `DlssRenderSize` uses RR's own size table
    (`DLSSDOptimalSettingsCallback`, now also returning the mode's minimum for Custom); the size cache keys on which
    table answered.
  - **`RayReconstructionAvailable`** no longer requires Super Resolution: it starts NGX through `DlssAvailable` (which
    still reports SR's state) and asks for RR directly.
  - **`RunDlss`** runs with either library; a frame that built no guides while only RR exists is left un-upscaled
    (a transient: the selector only picks DLSS there on RR frames). The DLSS feature is freed on a settings change
    only when both `r_dlss` and `r_dlssRR` are off.
  - **Menu (Antialiasing & Upscaling):**
    - The Post Antialiasing list's DLSS entry is DLSS Super Resolution: greyed without NVIDIA's library (the tooltip
      points to Ray Reconstruction's own switch). The whole DLSS block (Mode, Render Scale, Model) greys out too.
    - A "Now running" line under the list says what resolves the 3D view this frame (DLSS Ray Reconstruction, DLSS
      Super Resolution, FSR2, or the post AA) and at what size, so a fallback is never hidden behind the selection.
    - **Ray Reconstruction (Path Tracing)** is its own section: the checkbox (needs only the Path Tracing tier and RR;
      greyed with its mode and model, even when ticked, outside the Path Tracing tier or without RR, where it is inert),
      and while ticked its render size (`r_dlssMode`, shown as "Ray Reconstruction Mode" + Render Scale for Custom,
      unless DLSS Super Resolution is the selection, whose DLSS Mode it then uses) and its model.
  - **Behaviour change for existing configs:** a config with `r_dlssRR 1` and FSR2 selected now gets RR on the Path
    Tracing tier (before, RR needed DLSS selected). `r_dlssRR` defaults to 0 and the presets never set it.
  - **Test:** remove the `build/` symlink to the SR library; DLSS is greyed in the list; tick Ray Reconstruction on the
    Path Tracing tier: "Now running: DLSS Ray Reconstruction"; switch tier: the selection takes over.
- **Classic System menu (user-checked 2026-12-18, committed):** the Ray Tracing row (`dude_rtx`) gains a
  4th entry, **"PT + Ray Reconstruction"** (`dude_rtx 3`). `dudePreset` applies it as Path Tracing plus `r_dlssRR 1`;
  the row owns `r_dlssRR`, so Off / On / Path Tracing turn it off. Without RR on this device it applies plain Path
  Tracing, sets `dude_rtx 2` and prints why. `Com_DetectDudeRtx` returns 3 while `R_DlssRRFrame()` is true. The
  device-loss step-down (`dudeRtStepDown`) goes 3 -> 2 first. The ImGui menu is unchanged: there RR stays the
  checkbox, and its preset combo shows Path Tracing for `dude_rtx 3`. The AA row's DLSS entry is in docs/dlss.md.

## Limits

- NVIDIA RTX only; greyed out on AMD and Intel.
- The Path Tracing tier first. The hybrid tier could later feed RR its raw RT shadows and GI.
- Linux first; Windows has the same blocker as DLSS SR.
