# DLSS Ray Reconstruction: an opt-in denoiser + upscaler for the Path Tracing tier

Status: **RR0 user-verified PASS** (branch `feat/dlss-rr`, 2026-12-16, RTX 3080 Ti, driver 620, 2560x1440):
`r_dlssRRTest 1` created Ray Reconstruction from the driver's built-in library inside the engine (presets D, E, F and
default) and its validator brought the noise variance from 0.25 to 0.00002 with the mean at 0.491. It ran alongside a
live DLSS SR feature. **RR1 built, awaiting the in-game check** (`r_dlssRRDebug 1-5`). RR2-RR4 are planned. Vulkan only,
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
- **RR2:** the noisy path. With RR on: skip the NRD passes, the gradient and the reflection temporal pass; apply the
  raw gathers at full render resolution; GI checkerboard off; the low-discrepancy bounce sampling re-randomized every
  frame (correlated samples make patterns in RR's output); RR at the resolve instead of FSR2 / DLSS SR. First build to
  look at in game.
- **RR3:** particles, fog and volumetrics (the DLSS SR ghosting question; RR has optional particle-mask and
  before/after-fog inputs) and the view weapon (the gathers skip it, so it stays raster-lit).
- **RR4:** the menu entry (greyed out without the PT tier on an NVIDIA RTX card), the model preset, docs, and a bench
  A/B against tier A.

## Limits

- NVIDIA RTX only; greyed out on AMD and Intel.
- The Path Tracing tier first. The hybrid tier could later feed RR its raw RT shadows and GI.
- Linux first; Windows has the same blocker as DLSS SR.
