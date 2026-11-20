# Known bugs (GL3 & Vulkan backends)

Deferred until the rendering pipeline is complete — tracked here for later triage.
Hub: [vulkan-port.md](vulkan-port.md). Deliberate deviations (not bugs) are in
[readme-changes.md](readme-changes.md).

- **[FIXED, PENDING IN-GAME CHECK 2026-10-27] Monsters jittered above 60 fps, worst on stairs; a weapon twitched entering its reload (com_interpolate).**
  Reported on moddb: with `com_interpolate 1` at high fps, the Imp and the Fat Zombie jittered,
  especially walking stairs, and a modded shotgun twitched for one frame going into its reload.
  **Root causes:** (1) `com_interpolateAnim` sampled the *anims* at the sub-tic instant, but the
  joints game code overrides once per tic stayed at the tic value while the root transform was
  interpolated: walk IK (`idIK_Walk::Evaluate` sets the pelvis position/axis and the hip, knee and
  ankle axes as `JOINTMOD_WORLD_OVERRIDE` against the tic's physics origin, smoothing the pelvis
  down after each stair step), AI look joints, head joints copied from the body, AF ragdoll poses.
  Planted feet slid by a tic of travel and snapped back each tic; on stairs the pelvis dipped by
  ~0.75 of the step right after it. (2) The Catmull-Rom tangents of `com_interpolateCubic`
  overshot step-shaped motion by ~7% of the step (1.3 units on an 18-unit stair) on the tic after
  it. (3) `GetTicInterpolation` read the clock when the game drew, after the frame's tics ran, so
  frames that ran a tic got an alpha late by the tic's CPU time. (4) A cycle restarted with no
  blend time and sampled even a msec before its start wraps to the end of the cycle (the anim it
  replaced is already cleared): the reload twitch. **Fix:** the render callback now interpolates
  final *poses*: `idAnimator::CreateInterpolatedFrame` snapshots each tic's final pose (anims + AF
  + every joint modifier, in joint-local quaternions) once per tic and blends the previous and
  current tic's poses (`BlendJoints`) into a render-only joint buffer the render entity is pointed
  at - the authoritative `joints[]` game code reads stay the exact tic pose. Only without a pose
  from the previous tic (just spawned / teleported / new model / was off screen / rendering below
  60 fps) does it fall back to sampling the anims at the sub-tic instant, never before the newest
  anim started. The view weapon goes through the same path (its own sub-tic anim offset is gone,
  so it now follows `com_interpolateAnim`). The cubic tangents are limited per axis to stay
  monotone (Fritsch-Carlson); the alpha is measured at the timestamp `Com_UpdateFrameTime` latched
  the frame's tic schedule at. Applied to `neo/game/`, `neo/d3xp/` and `neo/d3le/` alike. See
  [[render-interpolation-feature]].

- **[RESOLVED 2026-08-04] Crash (SIGABRT) after killing the Mars City Underground scientist — vertex-block double-free.**
  Reported 2026-08-04 on Vulkan: the game aborted shortly after the demonic-invasion
  scene, with `Heap.h:839 Assertion 'block->node == NULL' failed` in
  `idDynamicBlockAlloc<idDrawVert>::FreeInternal`. Backtrace:
  `EndFrame → R_ToggleSmpFrame → R_FreeDeferredTriSurfs → R_ReallyFreeStaticTriSurf →
  triVertexAllocator.Free(tri->verts)` — a `tri->verts` block freed while already in
  the allocator free-tree (a double-free of a *sub-block* inside the custom pool, so
  invisible to ASan). **Not the Vulkan port:** reproduces *identically* on
  `r_graphicsAPI opengl3` (same binary offsets); the renderer frontend and the game
  DLL are byte-for-byte identical to `master`, so the crashing code is backend-agnostic.
  **Root cause (confirmed via an added double-free fingerprint + the reporter):** the
  double-freed surface is an **`idRenderModelOverlay` merged surface** — blood/bullet
  decal geometry baked onto the animated (MD5) scientist (fingerprint: numVerts=468
  numIndexes=702 deformed=0 ambientSurf=no silIdx=no — a runtime-merged, self-owned
  surface that never ran `R_CleanupTriangles`, i.e. the overlay path at
  `ModelOverlay.cpp AddOverlaySurfacesToModel`, negative surface id `-1-k`). The
  reporter killed the scientist *before* his scripted zombification, so the base model
  was gone/changed when the decals were applied; `RenderWorld.cpp:261` keeps decals +
  the cached dynamic model on a same-`hModel` update, and the overlay merged geometry
  (owned only by `cachedDynamicModel->surfaces`) gets freed twice across the
  `InstantiateDynamicModel` / `AddOverlaySurfacesToModel` / `DeleteSurfacesWithNegativeId`
  churn. **This is a latent stock-Doom3 bug — still present in dhewm3 1.5.5** (our
  `ModelOverlay.cpp`, `tr_lightrun.cpp`, `Model_md5.cpp`, `Model.cpp` are identical to
  upstream and upstream has no fix), just rarely hit because it needs that specific
  kill-before-swap timing. **Fix:** `R_ReallyFreeStaticTriSurf` now calls
  `triVertexAllocator.CheckMemory( tri->verts )` before the verts free; if the block is
  already back in the free-tree it skips the redundant free (never valid to do) instead
  of aborting, and prints a one-shot notice. The double-free is one-shot at the actor's
  death, so the skipped block is a single ~28 KB leak — negligible; the guard is inert
  in normal play. See [[vertex-doublefree-crash]] memory.

- **[CLOSED 2026-11-20, not reproducible] Main-menu DOOM3 logo draws faded on Vulkan (declared GUI material `gui/mainmenu/doom3`).**
  Closed by the user: they play on Vulkan daily and see no faded logo in either the Doom 3 or the RoE menu, and nobody has
  reported it (an obvious fault on the first screen). The Doom 3 repro path is gone anyway: `zWideGuis_D3.pk4` is disabled and
  the tracked `base/guis/mainmenu.gui` uses the implicit `dude_logo` image; `d3xp/guis/mainmenu.gui` still uses
  `gui/mainmenu/doom3` and draws correctly. Root cause never identified; the 2026-08-03 notes below are kept for reference.
  With the original pak assets, the menu logo (windowDef `DoomLogo` in `mainmenu.gui`, declared
  material `gui/mainmenu/doom3` in pak000/pak005 `materials/*.mtr`: `blend blend` +
  `map guis/assets/mainmenu/doom3.tga` + `rgb pdLogoTable[time*0.25]` + `alpha parm3` + `clamp`)
  renders as a barely-visible ghost over the planet, as if its alpha channel were broken. Seen on
  the **Vulkan** backend (GL3 not re-checked during this pass). **Workaround that renders
  correctly:** a loose `base/guis/mainmenu.gui` (currently parked as `mainmenu.gui.bak`) pointing
  the logo windowDefs at `guis/assets/mainmenu/dude_logo` plus the loose 2048×1024 32-bit
  `base/guis/assets/mainmenu/dude_logo.tga` — an *implicit* material (bare image, no register
  expressions). Repro: disable the loose gui so `zWideGuis_D3.pk4`'s `mainmenu.gui` (which
  references `gui/mainmenu/doom3`) is active. **Ruled out 2026-08-03:**
  (a) *the precompressed-DDS path* — pak001 ships `dds/guis/assets/mainmenu/doom3.dds` (DXT3,
  256×128, 9 mips), but the Vulkan init hard-sets `glConfig.textureCompressionAvailable = false`
  (RenderSystem_init.cpp), so `CheckPrecompressedImage` rejects immediately and both configs load
  the TGA through the same `R_LoadTGA` → `GenerateImage` → RHI RGBA8 path;
  (b) *front-end register evaluation* — an instrumented `RB_RHI_RenderShaderPasses` (debug hunk
  reverted after the capture) showed the backend receives a fully correct draw: blend bits `0x65`
  = `GLS_SRCBLEND_SRC_ALPHA | GLS_DSTBLEND_ONE_MINUS_SRC_ALPHA` (textbook `blend blend`), stage
  rgb 0.931–0.947 animating exactly per `pdLogoTable`, stage alpha = `parm3` = **1.000**.
  So the fade happens *inside the Vulkan draw* of a register-coloured stage, downstream of the
  material system. Next leads: how the VK generic path applies stage colour × texture alpha for
  `SVC_IGNORE` stages vs the working vertex-colour implicit path; dump/sample the RHI-uploaded
  `doom3.tga` (256×128) alpha as the shader sees it (swizzle/premultiply/mip suspects); compare
  the VK pipeline's blend-factor translation of `0x65` against GL3 `ApplyState`. (The faint
  `gui/menu/blackbars` overlay `DoomLogo2` at matcolor alpha 0.05 shares the same rect —
  cosmetic, not the cause.)

- **[MITIGATED 2026-08-01] Intermittent crash on repeated `vid_restart` (SDL3/X11 window teardown).**
  Independent of the backend-switch fix below — reproduced 2026-07-31 on the **legacy** backend
  (where `RB_RHI_Shutdown` is a hard no-op), on the 2nd–3rd `vid_restart` with a world loaded.
  `GLimp_Shutdown` → `SDL_DestroyWindow` intermittently threw `X Error BadWindow (X_TranslateCoords)`
  — SDL's X11 backend restoring the cursor against a window that is mid-teardown — which cascaded
  into the game DLL's cleanup (`idClipModel::FreeTraceModel: tried to free uncached trace model`,
  then an `idStrPool::FreeString` assert → SIGABRT). The intermittency is the signature of an async
  X11 teardown race. Pre-existing, in the windowing / game-teardown layer, **not** the renderer GPU
  teardown. Note this fork runs SDL through `sdl2-compat` → SDL3 on modern distros, so the teardown
  path is SDL3's. **Mitigation (applied):** `GLimp_Shutdown` now drops relative-mouse mode + mouse
  and keyboard grab and pumps events *before* `SDL_DestroyWindow`, so the cursor restore lands on a
  still-valid window. After this the reporter could no longer reproduce the crash across repeated
  `vid_restart`s. Kept tracked (not "resolved") because it is an intermittent async race — re-verify
  on a native-SDL3 build and under the Vulkan backend's heavier re-init.
  **2026-08-05 recurrence + second mitigation:** reproduced once by the reporter switching
  Vulkan → legacy from the new in-menu Renderer selector (fullscreen, direct-apply
  `video restart`): `BadWindow (X_TranslateCoords)` right after "Shutting down OpenGL
  subsystem", before the new window init printed. Remaining suspect: `SDL_DestroyWindow`'s
  *implicit* leave-fullscreen/mode-restore repositioning against a mid-teardown window.
  Mitigation applied in the same spirit as the first: `GLimp_Shutdown` now leaves fullscreen
  explicitly (`SDL_SetWindowFullscreen` + pump) while the window is fully alive, and pumps
  once more after `SDL_DestroyWindow` so the destroy's event fallout is drained (and dropped)
  before the next window comes up. Headless fullscreen restart + backend-switch stress passes;
  awaiting reporter re-test on the real X/NVIDIA setup.

- **[RESOLVED 2026-07-31] Garbled image / white screen when switching renderer backend (legacy ↔ opengl3).**
  Switching backends in Video Options — or any `vid_restart` while on the GL3 core backend —
  sometimes came up white or garbled. Root cause: `GL3Backend::Shutdown()` existed but was **never
  called**. On a `vid_restart` the GL context is destroyed and recreated, but the backend's
  render-target table kept dead FBO/texture names from the old context while the cached client
  handles (HDR scene buffer, SSAO, SSR, shadow maps) still pointed at them. The HDR guard detects a
  lost context via `GetRenderTargetImage(handle) == 0`, but the never-wiped table returned the
  stale *non-zero* name, so it reused a dead framebuffer and the whole scene rendered into it.
  Intermittent because a *differing* resolution across the restart tripped the `w/h` check and
  forced recreation, hiding it. **Fix:** a strong teardown `RB_RHI_Shutdown()` (RhiBackend.cpp),
  called from `R_VidRestart_f` and `ShutdownOpenGL` while the context is still current — frees the
  shadow caches, forgets every cached render-target handle (`RB_RHI_ResetWorldTargets`, RhiWorld.cpp),
  resets the HDR statics, then calls `GL3Backend::Shutdown()` to delete all GPU objects and wipe the
  table (making the existing `GetRenderTargetImage == 0` lost-context checks work as designed).
  Self-guards to a no-op on the legacy backend. Verified: the toggle no longer garbles.

- **[RESOLVED 2026-07-26] Transparent surfaces (glass) rendered with wrong/iridescent tints.**
  Root cause: `environment.vert` multiplied the cube reflection by the raw geometry
  vertex colour instead of the stage colour (`u_color` + SVC mode), so glass reflections
  ran un-dimmed and washed the pane with a colour cast — the colour matched each
  material's `red/green/blue ParmN` stage colour. Fixed by mirroring `generic.vert`
  (`environment.vert` + the SVC switch in `RB_RHI_RenderTexgenStage`). Along the way two
  other real bugs were fixed: `ArbToGlsl` never initialised `fragColor` (heatHaze left the
  glass alpha undefined), and the `ArbParams` UBO put heatHaze's `u_fenv`/`u_vlocal` in the
  NVIDIA tail-read dead zone (reordered them low). A residual "glass slightly too shiny vs
  legacy" remains because the enhancement backend lights the *refracted scene* brighter than
  the original renderer; compensated with `r_gl3ReflectionScale` (default 0.7), see
  docs/readme-changes.md §1.4. Full investigation in the [[glass-tint-alpha-fix]] memory.
  Original report kept below for history:
- ~~Sometimes transparent surfaces such as windows render with an iridescent fade;
  random, relaunch usually fixes it.~~
- **Investigation 2026-07-26 (mechanism, not yet root-caused):** Doom 3 glass
  (e.g. `textures/glass/outdoor_glass1`, `breakyglass*`) draws its environment
  reflection with `blend gl_dst_alpha, gl_one` — an *additive* `env/genN` cube
  reflection, tinted by the entity colour (`red/green/blue Parm0/1/2`), **masked
  by the framebuffer's destination alpha**. A prior `maskcolor` +
  `map makealpha(...)` stage is supposed to write that per-pixel alpha mask so the
  reflection only shows in the glass pattern. When the destination alpha ends up
  `1.0` everywhere, the whole pane is washed with the (coloured) env-cube
  reflection — exactly the "various-colour iridescent tint" symptom. The GL3
  backend renders the 3D view straight to the backbuffer (framebuffer 0); the
  frame clear sets `rgba[3] = 1.0` and per-view clears leave colour/alpha alone,
  so if the mask-writing stage doesn't land its alpha on core the reflection reads
  `dst_alpha == 1.0`. Candidates for the GL3-specific / intermittent failure, not
  yet confirmed: (a) the chosen GL visual reporting 0 usable alpha bits on some
  launches (`glConfig.alphabits`; the startup log prints the actual `a%d`), (b)
  the `maskcolor` opaque alpha-write stage being skipped/mis-masked in
  `RB_RHI_RenderShaderPasses`, (c) the `makealpha()` image feeding a wrong alpha.
  Decisive next step needs the running game: read back the backbuffer alpha, or a
  RenderDoc capture of one glass surface. Reflection path is
  `environment`/`bumpyenvironment` via `RB_RHI_RenderTexgenStage`; blend factor
  `GL_DST_ALPHA` is set by `ApplyState` from the stage's `GLS_SRCBLEND_DST_ALPHA`.
- **Mitigation shipped 2026-07-26 (`r_gl3GlassAlphaFix`, default on, pending
  validation):** the `maskcolor` alpha-write path reads as code-correct and
  deterministic (both stages draw; `GLS_COLORMASK` parsed right; `generic.frag`
  outputs alpha; `qglColorMask` managed only via `ApplyState`/`DoClear` — no
  desync found), so rather than a no-op "force the mask" change, `RB_RHI_DrawView`
  now resets the view's backbuffer alpha to 0 (`RHI::ClearViewAlpha`) before both
  the translucent and post-process shader-pass loops. Every base-game `gl_dst_alpha`
  user (glass, weapon-powerup fx, sfx) writes its own `maskcolor` mask in-surface,
  so a landing mask overwrites the reset (no change); only a *missing* mask is
  affected, and then the reflection reads `dst_alpha == 0` and simply doesn't show
  instead of washing. This neutralises the symptom regardless of the still-unknown
  intermittent trigger, and doubles as a test: **if a pane still washes with
  `r_gl3GlassAlphaFix 1`, candidate #1 is wrong** and the cause is elsewhere (the
  env cube itself, or the dst-alpha read). Validation: user is loading the game
  many times to see if the tint recurs.
- **Root cause found + fix 2026-07-26 (transpiler `fragColor` init):** live testing
  narrowed it decisively — `r_gl3GlassAlphaFix` had *no* effect, `r_skipPostProcess`
  removed both the tint and the warped-glass effect, and no enhancement toggle
  mattered. So the tint rides on the **post-process `heatHaze` glass** (the
  `_currentRender` refraction), and the user's tell was "just the *alpha* of the
  glass is getting that tint." Cause: `ArbToGlsl` declared `layout(location=0) out
  vec4 fragColor` but never initialised it, and the stock `heatHaze*` /
  `colorProcess` programs write only `result.color.xyz`, leaving `fragColor.w`
  **undefined**. heatHaze's replace blend then writes that garbage alpha into the
  framebuffer, which the later `blend gl_dst_alpha, gl_one` env-cube reflection
  reads as its mask → coloured wash. This also explains why the earlier
  view-alpha reset did nothing: heatHaze clobbered it a stage later. Fix:
  initialise `fragColor = vec4(0.0)` at the top of every transpiled fragment
  `main()` (`neo/renderer/ArbToGlsl.cpp`) — RGB is still fully written by the
  program; an unwritten alpha now reads a defined 0 (reflection contributes
  nothing) instead of garbage. Hand-written GLSL (interaction/ambient/environment)
  already write full RGBA, unaffected. Builds clean.
- **ROOT CAUSE + FIX 2026-07-26 (cube reflection ignored the stage colour):** the
  visible tint is the glass's cube-reflection stage, GL3-only, and the tint colour
  matches each material's stage colour parm (`glass1` = `0.13,0.20,0.21`,
  `outdoor_glass1` = `0.28,0.31,0.28`). Cause: `environment.vert` did
  `var_Color = attr_Color` — it multiplied the cube by the raw **geometry vertex
  colour** and dropped the **stage colour**. The ARB/fixed-function path modulates
  the reflection by the stage colour (`SVC_IGNORE` → `glColor`), which for glass is
  a dim `~0.15` factor; without it the reflection ran at full brightness and washed
  the pane with a colour tint. Fix: `environment.vert` now mirrors `generic.vert` —
  `var_Color = (attr_Color * u_vertexColorModulate + u_vertexColorAdd) * u_color` —
  and `RB_RHI_RenderTexgenStage` sets the vertex-colour mode uniforms per
  `pStage->vertexColor`. `bumpyenvironment` already matches vanilla (raw cube, no
  colour). This is the actual fix; the earlier ArbParams/fragColor changes were real
  but separate bugs. Debug scaffolding removed. **Awaiting user validation.**
- **ACTUAL root cause + fix 2026-07-26 (UBO tail-read on `ArbParams`):** the
  `fragColor` fix didn't help, and a runtime probe showed `_currentRender` IS
  copied correctly (4096×2048 = POT of the 2560×1440 view). The `arbtool`
  standalone transpiler proved the generated heatHaze GLSL is correct. That left
  the *uniforms*: heatHaze builds its `_currentRender` sample uv from
  `u_fenv[0]/[1]` (screen scale) and `u_vlocal[0]/[1]` (deform), and in the
  1536-byte `ArbParams` block those sat at byte offset **768+** — inside the
  NVIDIA "UBO tail-read" dead zone ([gl3-ubo-tail-read-bug]; RenderParams @736
  escapes it, this block didn't). Read as 0, the uv collapses to a fixed corner
  texel of `_currentRender` → a flat, camera-static, per-scene-coloured tint
  (blue-ish because the untouched default corner is RGB 16/32/48). Every stock
  transpiled program (heatHaze×3, colorProcess) uses only `env[0..1]`/`local[0..1]`,
  so the fix **reorders the `ArbParams` block** (`ArbParamsBlock.h` +
  `shaders/arbparams.glsl`) to put `u_vlocal` (@256) and `u_fenv` (@384) first —
  all heatHaze params now < 416, well inside the reliable window — and pushes the
  large unused `venv`/`flocal` arrays to the tail. Same layout, same names, no
  transpiler/fill changes. Keep the `fragColor` init too (real bug). Debug probes
  removed. **Awaiting user validation.**

- **[RESOLVED 2026-07-31] Shadow bias needs to be different for flashlight.**
  Reported: the world/model shadow bias (tuned for general casters like the
  shadow-casting fans) is far too large for the player flashlight, whose narrow
  cone grazes surfaces nearly edge-on and sweeps every frame — it peter-panned the
  shadow off casters and made edges swim; the flashlight wanted a bias in the
  0.0001–0.005 range instead. **Fix:** the shadow-map interaction path
  (`neo/renderer/rhi/RhiWorld.cpp`) now detects the flashlight per-light by its
  light shader name (base Doom 3 `lights/flashlight5`; a case-insensitive substring
  match on `"flashlight"` also covers D3XP/mod variants) and, for its interactions,
  substitutes a dedicated bias `r_shadowMapFlashlightBias` (new archived cvar,
  default **0.001**, range 0–0.5) in place of the receiver-based
  `r_shadowMapBias`/`r_shadowMapModelBias`. Non-flashlight lights are unchanged.
  Tunable in-game since the good value is scene-dependent within the reported
  window. See [[shadow-cache-hysteresis-stagger]], docs/shadow-system.md.

- **[RESOLVED 2026-07-31] Elevator (and any ridden mover) jittered above 60 fps (com_interpolate).**
  Reported 2026-07-31: riding an elevator, the elevator geometry visibly jittered while
  everything else stayed smooth. **Root cause:** stage 3 of the render interpolation feature
  (world entities) had never been built. With `com_interpolate` on, the first-person view is
  blended between the previous and current 60 Hz tic (`idPlayer::InterpolateRenderView`,
  gliding up to one tic in the past), but world entities still rendered at the *current* tic's
  snapshot. Riding a mover, the eye glides while the platform steps once per tic, so the
  eye↔platform offset sawtooths by one tic-step every 16.7 ms — the platform appears to
  vibrate. Only visible on entities you move *with*; static world vs an interpolated camera is
  smooth, hence "only the elevator jitters". **Fix (stage 3, world-entity interpolation):**
  `idEntity::SnapshotRenderTransform` records the render transform committed at the
  previous/current tic (rotated once per tic inside `Present`, 64-unit discontinuity snap for
  teleports) and registers the entity with `idGameLocal::RegisterRenderInterpolation`; once per
  rendered frame `idGameLocal::Draw` calls `InterpolateRenderEntities(frac)`, which re-presents
  each listed entity at a lerp/slerp of the two tic transforms (same never-extrapolate `frac`
  as the view, via a temp copy so the authoritative `renderEntity` keeps exact tic state);
  at the start of the next tic `RunFrame` re-commits the authoritative transforms so entities
  that stop moving don't rest mid-blend. `idLight` also blends its `renderLight` def (lights
  bound to movers would otherwise cast stepping light on gliding geometry); `idWeapon`
  overrides the hook to a no-op (stage 2 owns the view model in eye-relative space);
  `idSecurityCamera`'s standalone `Present` got the same snapshot hook. Excluded (own render
  defs, not worth it): `idBrittleFracture`, `idMultiModelAF`, FX/beam/shell auxiliary defs.
  Applied to both `neo/game/` and `neo/d3xp/`. See [[render-interpolation-feature]].

- **[RESOLVED 2026-07-29] Weapon-display glow flickered while moving (com_interpolate).**
  Reported 2026-07-29. Holding a weapon with a lit display panel (machinegun ammo screen —
  any weapon with a display), the display's glow flickered while moving, worst while
  sidestepping. Reproduced even at Potato settings, so not an enhancement regression.
  **Root cause (confirmed by bisection with the user):** the "glow" is a real dynamic
  light — `lights/viewWeaponGuiLight`, a tiny **radius-3** point light on the gun's
  `guilight` joint, updated only *once per tic* in `idWeapon::PresentWeapon`. The render
  interpolation feature (`com_interpolate`) moves the *display* every rendered frame but
  left this light at its tic position, so during motion the light lagged the display by up
  to a full tic; because the light is so small, the display slipped in and out of it and
  the glow flickered. Sidestepping was worst (max lag). The interp commit only ever touched
  game-side code and this fork otherwise caps rendering to 60 fps, so `com_interpolate 0`
  hid it (the display and its light are both at the same tic pose). Diagnosis path (kept as
  a warning against theory-first fixes): first-blamed the weapon-transform-vs-eye angle
  tripping `R_PreciseCullSurface`'s back-face test — wrong (an eye-relative transform fix
  changed nothing); then a GUI-cull bypass (`r_skipGuiCull`) — no effect (content was
  redrawn but still blinked); then a coplanar z-fight vs the backing surface
  (`r_guiDepthBias` polygon offset, ±16) — no effect. The confirming test was
  `g_weaponGuiLight 0` (disable just the light): the flicker vanished.
  **Fix:** `idWeapon::PresentWeapon` now records the gui light's previous-tic origin/axis
  (with a 64-unit discontinuity snap), and `idWeapon::InterpolateViewWeapon` lerps/slerps
  the light to the same sub-tic `frac` as the weapon and re-submits it via `UpdateLightDef`
  — so the glow tracks the interpolated display. Also kept a secondary correctness
  improvement made along the way: the view weapon now interpolates in *eye-relative* space
  (interpolate the eye→weapon offset, recompose onto the interpolated eye) so it stays
  locked to the rendered view. The diagnosis-only cvars (`g_weaponGuiLight`,
  `com_interpolateApply`/`View`/`Weapon`) were removed once the fix was confirmed. Applied
  to both `neo/game/` and `neo/d3xp/`. See [[render-interpolation-feature]].

## Resolved
- **World goes black around a mirror; main-menu planet disappears on approach**
  — both were the same defect: `GL3Backend::BeginPass` forced the stencil
  write-mask on before clearing stencil but never forced `depthMask`/`colorMask`
  on before the depth/color clear. `glClear(GL_DEPTH_BUFFER_BIT)` is a silent
  no-op while `glDepthMask(GL_FALSE)` is active, and a preceding subview
  (mirror reflection, the GUI-model planet view) leaves `depthMask` FALSE
  because its last draws use `GLS_DEPTHMASK` (interactions, stencil shadows,
  fog). So the following view's depth clear did nothing, its geometry failed
  the depth test, and it rendered black / dropped out — but only when a subview
  ran first (matching "only with a mirror in view"). Fixed by forcing the write
  masks on for whatever `BeginPass` clears (as legacy's `GL_State(GLS_DEFAULT)`
  does) and re-syncing pipeline state afterward. Hardens all multi-view frames
  (mirrors, portal sky, security-camera monitors, xray). Verified in base Doom 3.
- **Portal sky "culls" geometry** — non-`TG_EXPLICIT` texgen stages were all
  skipped by the Material IR, so `textures/smf/portal_sky` (`forceOpaque` +
  `sort portalSky`, a single `map _currentRender` + `screen` = `TG_SCREEN`
  stage) sealed the depth buffer but never blitted the sky, and its seal
  occluded geometry in front of it (RoE phobos1 "Phobos Labs Exterior"). Fixed
  by wiring the texgen modes through the IR (`SK_TEXGEN`): `TG_SCREEN`/`SCREEN2`
  → `portalsky`, `TG_REFLECT_CUBE` → `environment`/`bumpyenvironment`,
  `TG_SKYBOX_CUBE`/`WOBBLESKY` → `skybox`, `TG_DIFFUSE_CUBE` → `diffusecube`
  (`TG_GLASSWARP` still degrades — needs scratch-image plumbing). Because the
  original's depth-exact portal-sky sealing can't be reproduced faithfully
  without culling, the sky is drawn **at the far plane** (`z = w`), skipped in
  the depth prepass, and drawn depth-LEQUAL + no depth write — classic skybox
  behavior, a deliberate visual-fidelity-over-exactness choice (see
  [readme-changes.md](readme-changes.md)). Verified in RoE.
- **RoE grabber gun black disc** — the grabber's `_currentRender` warp rendered
  as a black circle because `RC_COPY_RENDER` was stubbed and `_currentRender`
  custom stages were skipped. Fixed in Chunk F (verified in RoE).
