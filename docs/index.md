# docs/ index

77 markdown docs, grouped by area. Read the area doc you are on. `docs/rtx-lighting-project.md` is the **START HERE** file for the RT project; `docs/todo.md` is the roadmap.

## Ray-tracing tier (RT)

- `rtx-lighting-project.md` — START HERE (the C→G→E umbrella, working rules)
- `rtx-irradiance-cache.md` — C: multi-bounce GI irradiance cache
- `rtx-mcpg-guiding.md` — G: MCPG path guiding (Alber 2025)
- `rtx-experimental-lighting.md` — E: emissive mode (emissive surfaces, no placed lights)
- `rtx-hybrid-roadmap.md` — hybrid-lighting decisions
- `rtx-nrd.md` — NRD denoiser
- `rtx-reflections.md` — RT reflections
- `rtx-restir-di.md` — ReSTIR DI
- `rtx-rtao.md` — RT ambient occlusion
- `rtx-rtgi.md` — RT GI
- `rtx-animated-blas.md` — animated BLAS
- `rtx-light-grid.md` — light grid
- `rtx-light-editor.md` — in-game Light Editor
- `rtx-emissive-triangles.md` — emissive triangle table
- `rtx-shadow-blur.md` / `rtx-shadow-roadmap.md` / `rtx-shadows-review.md` / `rtx-sigma-shadows.md` — RT shadows

## Renderer / RHI / Vulkan

- `vulkan-backend.md` / `vulkan-port.md` — the Vulkan port (`vulkan-port.md` is the hub)
- `port-architecture.md` — renderer survey, Vulkan 1.1 core target
- `codebase-independence.md` — codebase independence
- `arb-parity-checklist.md` — ARB→GLSL parity
- `scissor-idtech4.md` / `mirror-seam-findings.md` — GL3 quirks
- `vk-audit-action-plan.md` — Vulkan audit
- `rhi-code-quality-review.md` / `code-quality-review-3.md` — code-quality reviews

## Renderer features (GL3 / Vulkan)

- `pbr-materials.md` / `pbr-texture-maps.md` — PBR
- `gpu-ao-baker.md` / `gpu-offload-plan.md` — GPU AO / offload
- `occlusion-maps.md` — occlusion maps
- `parallax.md` / `parallax-mapping-plan.md` — parallax mapping
- `antialiasing.md` / `ssao-gtao.md` / `ssao-normal-merge.md` / `ssao-perf-optimization.md` — AA / SSAO
- `ssr.md` / `contact-shadows.md` / `shadow-system.md` / `shadow-research.md` — SSR / shadows
- `lit-smoke.md` / `burn-away-ember.md` / `cinematic-depth.md` — smoke / ember / cinematic
- `binary-model-cache.md` — binary model cache
- `volumetric-lighting.md` / `volumetric-raster-plan.md` — volumetrics
- `fsr-temporal-pipeline.md` — FSR2
- `dlss.md` — DLSS Super Resolution through the driver's NGX runtime (no NVIDIA code; player-supplied library)
- `dlss-ray-reconstruction.md` — DLSS Ray Reconstruction for the Path Tracing tier (opt-in; the driver's built-in library), RR0-RR4
- `upscale-mip-bias.md` — r_upscaleMipBias: world texture mip bias under FSR2 / DLSS (opt-in)
- `low-latency.md` — r_lowLatency: NVIDIA Reflex (VK_NV_low_latency2) low-latency frame pacing; AMD Anti-Lag planned (opt-in)
- `motion-blur.md` — velocity-buffer motion blur (r_motionBlur)
- `vhs-post.md` / `crt-post.md` — worn VHS tape (r_postVhs), then the CRT monitor (r_postCrt)
- `hdr-pipeline.md` — HDR
- `skin-shading.md` — skin shading
- `tessellation.md` — tessellation
- `ultra-nightmare.md` — Ultra Nightmare preset

## GUI / UI / mods

- `GUIs.md` / `savegames.md` / `gamepad.md` — GUI / savegames / gamepad
- `main-menu-dude-button.md` / `load-time-decl-parse.md` / `ipn-intro-flash-handoff.md` — main menu / IPN
- `mod-auto-download.md` / `mod-dll-compatibility.md` / `moc-assessment.md` / `readme-changes.md` — mods

## Ports

- `quake4-port.md` / `quake4-bse.md` / `quake4-dhewm3-audit.md` / `quake4-gpl-section7-permission.md` / `quake4-release-licensing.md` — Quake 4 port
- `prey-port.md` / `prey-release-licensing.md` — Prey port

## Releasing / publishing

- `releasing.md` / `publishing.md` — release checklist + publishing status

## Roadmap / status

- `todo.md` — roadmap, preset lever table, "Not to re-propose" list
- `port-improvements.md` / `port-phases.md` — port phases
- `known-bugs.md` — deferred bug ledger
- `benchmark.md` — benchmark workflow