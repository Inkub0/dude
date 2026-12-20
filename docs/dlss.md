# DLSS Super Resolution through the driver's NGX runtime

Status: **D0 (b8c2c403) and D1 (571ef915) built + user-verified; D2 (2f370847) user-verified (DLAA, 1.29 ms at 2560x1440); D3 (a3e2fd68) user-verified; D4 (menu + the r_renderScale rename) user-verified**
(branch `feat/dlss-sr`,
2026-12-13: `r_dlssTest 1` PASS on the RTX 3080 Ti at 2560x1440, K / M / L features created and released). Vulkan only, Linux
first; Windows since 0.9.12 ("Windows" below). Opt-in like everything else: with DLSS off the frame is unchanged.

## The rule: no NVIDIA code in DUDE

- DUDE links no NVIDIA library and contains no NVIDIA header or source.
- At run time it opens the NGX core that the NVIDIA driver installs (`libnvidia-ngx.so.1`) and resolves its entry
  points by name ([NgxRuntime.h](../neo/renderer/rhi/vk/NgxRuntime.h)).
- The declarations there are DUDE's own: the argument order, structure layouts, enum values and parameter-key
  strings of the driver interface, limited to what DUDE calls.
- **The Super Resolution model library is not shipped.** It has to be `libnvidia-ngx-dlss.so.<version>` (from
  NVIDIA's DLSS SDK, `lib/Linux_x86_64/rel/`) next to the `dude` executable. The NGX core looks for feature
  libraries in the calling executable's folder. DUDE can fetch it on the player's consent ("Downloading the library"
  below).
- The driver itself only ships Ray Reconstruction (`libnvidia-ngx-builtin-dlssd.so`, driver 620), not Super
  Resolution. Its over-the-air update (`NVSDK_NGX_UpdateFeature`) refuses an unregistered project.
- Ray Reconstruction therefore needs no player file: it is its own switch (Path Tracing tier), independent of the
  DLSS entry in the antialiasing list, which needs the SR library (docs/dlss-ray-reconstruction.md, "RR without the
  SR library").

Developer setup: the library lives in `~/dude-ngx/` (outside the repo) and is symlinked into `build/`. Re-create
the link after `./build.sh -c`, which wipes `build/`:

```bash
ln -sf ~/dude-ngx/libnvidia-ngx-dlss.so.310.9.16 build/
```

## Downloading the library (2026-12-18, `feat/dlss-download`, user-tested: download, checksum and the live NGX restart)

DUDE cannot ship NVIDIA's model library (the NVIDIA RTX SDKs licence forbids it in open source software), so it
offers to fetch it, the way it fetches Doom 3 mod libraries ([mod-auto-download.md](mod-auto-download.md)):

- **Source:** NVIDIA's own repository, pinned to one release: `github.com/NVIDIA/DLSS`, tag `v310.9.16` (DLSS 4.5),
  `lib/Linux_x86_64/rel/libnvidia-ngx-dlss.so.310.9.16`, 59 MB, and on Windows `lib/Windows_x86_64/rel/nvngx_dlss.dll`,
  59 MB (SHA-256 from the file at that tag, 2026-12-20). The URL names the tag, never `main`.
- **Integrity:** the file must match a pinned SHA-256 (`neo/framework/DlssDownload.cpp`) or it is discarded. The pin
  was checked against the tag's git blob (identical to the developer copy in `~/dude-ngx/`).
- **Target:** next to the executable (where NGX looks), as `<name>.part` first, renamed once verified. A folder that
  is not writable gets the manual instruction instead (file, source, exact folder).
- **Licence:** the file stays NVIDIA's, under NVIDIA's licence; the prompt says so and names the repository.
  DUDE distributes nothing. Choosing this over "open NVIDIA's page" was the user's decision (2026-12-18).
- **Consent, three ways:** the classic System menu asks with a dialog when the Antialiasing row passes DLSS without
  the library (once per session; the row still skips DLSS that time); the settings menu (F10) has a "Download
  NVIDIA's DLSS library" button in its DLSS section (the click is the consent); the `dlssDownload` command.
  `com_allowModDownload 0` (shared with the mod downloads) turns all of it off.
- **When it is offered:** only when the renderer reports the library as the only gap (`DlssLibraryMissing`: Vulkan,
  NVIDIA's NGX runtime up on a device DLSS can run on, Super Resolution not available), and only on a platform with
  a pin (Linux x86_64 and Windows x64). The F10 menu offers it once the AA list was opened (or DLSS
  chosen), so opening the menu alone never starts NVIDIA's runtime.
- **No relaunch:** the transfer (`Sys_DownloadURL`, curl / wget, up to 900 s) and the checksum run on a worker thread.
  Once installed, `DlssDownload_Frame` (the top of each frame) restarts NGX between frames (`DlssRescan`: release
  the feature, NGX shutdown, availability asked again), and DLSS becomes selectable. If NGX still does not see it,
  the status says to restart DUDE.
- **Why not an NGX search path:** the SDK's `FeatureCommonInfo` path list is handed to the driver through an
  undocumented export / parameter key; DUDE does not guess driver layouts it has not probed (see `Shutdown1`).

Testing: remove the library (or its developer symlink) from `build/` first.

## What the probe established (2026-12-13, RTX 3080 Ti, driver 620.85.02)

A standalone probe (never the game; `~/dude-ngx/probe/`) gave:

- **Driver entry points:** `NVSDK_NGX_VULKAN_Init_ProjectID` takes (project id, engine type, engine version, data
  path, instance, physical device, device, interface version, parameter map). There is no `vkGet*ProcAddr` pair.
  It accepts a made-up GUID with engine type "custom".
- **Device extensions:** the newer extension-requirement queries answer "not implemented". Super Resolution only
  reports available on a device created with the older fixed list:
  - instance: `VK_KHR_get_physical_device_properties2`
  - device: `VK_NVX_binary_import`, `VK_NVX_image_view_handle`, `VK_KHR_buffer_device_address`,
    `VK_KHR_push_descriptor`
- **Recommended render sizes at 2560x1440:**

  | Mode | Render size |
  |---|---|
  | DLAA | native |
  | Quality | 1707x960 |
  | Balanced | 1485x835 |
  | Performance | 1280x720 |
  | Ultra Performance | 853x480 |

- **Presets:** features were created for K (DLAA, Performance), M (Performance), L (Ultra Performance) and the
  library default (Quality). M and L are the "DLSS 4.5" models. NVIDIA advises RTX 20/30 to stay on K for cost
  (M 2.04 ms vs K 1.02 ms at 1440p on a 3080 Ti, SDK table).
- **Shutdown takes an out-pointer:** the driver's `NVSDK_NGX_VULKAN_Shutdown1` is `(VkDevice, int *out)`. The SDK's
  public wrapper takes only the device. The core stores an int through the second argument (0 after a clean
  shutdown).
  - Called with the device alone, it wrote through whatever the register held. The probe segfaulted inside the
    shutdown, and DUDE corrupted VMA's heap, so `vmaDestroyAllocator` crashed in `vkFreeMemory` at quit (D2 test,
    2026-12-13).
  - With a real `int *` both exit cleanly. DUDE quit cleanly in game too (2026-12-14, after a session of mode switching).
  - Every other entry point DUDE calls reads only the arguments it is given (checked in the disassembly).

## Increments

- **D0 - runtime + self-test (built, user-verified):**
  - `NgxRuntime` loads the core when the driver has one.
  - The backend enables the NGX instance/device extensions only on an NVIDIA GPU that offers all of them. None of
    them changes a draw.
  - NGX starts on first use.
  - `r_dlssTest 1` prints availability, the recommended render sizes for the window, and creates + releases a K,
    an M and an L feature.
- **D1 - shared upscaler interface (built, user-verified: FSR2 looks and times the same):** a bit-identical refactor.
  - `R_TemporalUpscaler()` (tr_main.cpp) names the upscaler that resolves the primary view: `TU_FSR2` when `r_fsr`
    is on, else `TU_NONE`. D2 adds `TU_DLSS`.
  - The shared infrastructure asks `!= TU_NONE` instead of reading `r_fsr`: temporal jitter, motion vectors
    (+ the `r_mvDebug` gate), the HDR scene buffer, the display-size composite, the sub-native render scale, and
    the per-frame quad-turn phase.
  - FSR2-only parts ask `== TU_FSR2`: the opaque snapshot for the auto-reactive mask.
  - `Fsr2DispatchArgs` is now `TemporalUpscaleArgs` with an `upscaler` field. The RHI entry point is
    `RunTemporalUpscale`; the Vulkan backend routes `TU_FSR2` to `RunFsr2`. The GPU scope keeps the name `fsr2`
    for FSR2 (`dlss` for DLSS).
  - Not yet touched: the settings / System menu AA rows, the presets, and `ComputeGfxCfgSignature` (still mixes
    `r_fsr`); those join in D2 / D4.
- **D2 - DLAA dispatch (built, user-verified 2026-12-13):**
  - `r_dlss` (archived, default 0). `R_TemporalUpscaler()` returns `TU_DLSS` when it is on and the Vulkan backend
    answers `DlssAvailable()`; otherwise `r_fsr` decides as before. The answer is cached per device: the first ask
    starts NGX and checks for the player's library, printing one line either way. A failed feature creation or
    evaluate sets it to "no", so the next frame falls back to FSR2 (or no temporal AA).
  - DLSS renders at native size (DLAA, the library's default preset): `R_FsrRenderScale` only scales for FSR2.
  - `RunDlss` (VulkanBackend.cpp) takes the same inputs as `RunFsr2`. The shared parts are now helpers both use:
    - `UpscaleResolveInputs`: the scene, velocity and output targets.
    - `UpscalePreBarriers` and `UpscaleCopyOut`: the output image is a parameter.
    - `UpscaleDepthBack`: the depth restore on failure.
    - The depth-only view is FSR2's.
  - The feature is created with HDR input, render-size motion vectors and auto-exposure; depth is not inverted. It
    is recreated on a size change (with a device wait before the release), freed at the frame-boundary idle point
    when the FSR size changes or `r_dlss` turns off, and released at shutdown before NGX.
  - The driver writes a display-size RGBA16F storage image, copied out exactly like FSR2's output.
  - After the evaluate, the backend forgets its cached graphics bindings (pipeline, texture set, bindless set,
    index buffer, viewport / scissor), because NGX recorded its own work into the frame's command buffer.
  - Signs are FSR2's: motion-vector scale {-renderW, +renderH}, jitter {-jx, +jy}. The user saw no boiling on a
    static scene and no smearing on a fast pan. The bring-up flip cvar is removed.
  - Cost: `dlss` 1.29 ms at 2560x1440 DLAA, RTX 3080 Ti (`r_vkGpuTime 2`, the library's default preset).
  - The first in-game test exposed the quit crash described under "What the probe established" (`Shutdown1`
    takes an out-pointer); fixed in this increment.
  - `r_dlss` joins `ComputeGfxCfgSignature` and the benchmark report's feature list.
  - Off = unchanged: with `r_dlss 0` the selector never calls the backend. The FSR2 path records the same commands
    through the shared helpers.
- **D3 - quality modes + models (built, awaiting the in-game test):**
  - `r_dlssMode` (archived, 0-5): 0 DLAA, 1 Quality, 2 Balanced, 3 Performance, 4 Ultra Performance, 5 Custom.
    - Custom renders at `r_renderScale` (0.5-1.0, rounded as FSR2 rounds it). It is a Quality feature: the driver
      takes any render size in Quality's range. It is clamped to the smallest size the driver reports for Quality.
    - There is no fixed mode between DLAA and Quality. The API's "Ultra Quality" value (about 77%) is unsupported:
      no recommended size, and creation fails with 0xbad00010.
    - The probe (2026-12-14, 2560x1440 output) measured each mode's accepted render sizes:
      - Quality, Balanced and Performance: 1280x720 up to 2560x1440. A 1920x1080 Quality feature created fine.
      - DLAA: 2534x1426 up to native.
      - Ultra Performance: 853x480 only.
    - The render size is the one the library recommends for the mode at the window size (`DlssRenderSize`, cached
      per window size + mode). For 2560x1440 that is 1707x960, 1485x835, 1280x720 and 853x480.
    - `R_FsrWorldSize` returns it (`R_DlssWorldSize`, latched per frame like the FSR2 scale), so everything that
      already follows the FSR2 render size follows it too:
      - the scene, velocity and RT targets;
      - the display-size composite;
      - the `isWindowView` primary-view rule;
      - the crop limit;
      - the jitter phase count (8 x (display / render)^2, which is also NVIDIA's recommendation).
    - `r_renderScale` applies to DLSS only in Custom mode; it already joins `ComputeGfxCfgSignature`.
  - User-tested 2026-12-14: modes 1-4 created at 1707x960 / 1485x835 / 1280x720 / 853x480, model K; switching
    modes and `r_dlss` off / on is clean.
  - `r_dlssPreset` (archived, 0-3): 0 auto, 1 K, 2 L, 3 M.
    - Auto is K for every mode on RTX 20/30: NVIDIA's guide says L and M run best on RTX 40 and newer, and its
      table has M at about twice K's cost on a 3080 Ti.
    - On RTX 40 and newer, auto passes no preset hint, so the library uses its own default per mode: K for
      DLAA / Quality / Balanced, M for Performance, L for Ultra Performance.
    - "RTX 40 and newer" is an NVIDIA PCI device id of 0x2600 or higher (Ada AD10x onward). Turing and Ampere
      sit below it.
  - The feature is keyed on render size, display size, quality value and model.
    - A size change is picked up by the frame-boundary idle rebuild (the FSR size check).
    - A mode or model change with the same size is caught there too: both cvars join `ComputeGfxCfgSignature`,
      and `DlssFeatureStale()` compares the live feature with the cvars.
  - Each (re)creation prints the mode, the sizes and the model to the console.
  - The benchmark report lists `r_dlssMode`; the device-loss crash log records all three DLSS cvars.
  - The `dlss` GPU scope has existed since D1.
  - Not done: a negative texture mip bias at sub-native sizes (NVIDIA recommends `log2(render / display) - 1`).
    The Vulkan samplers set none today, for FSR2 either. It is a separate change because it alters FSR2's look
    too.
- **D4 - menu, presets, the shared render scale (user-verified 2026-12-14):**
  - **Render scale renamed: `r_fsrScale` is now `r_renderScale`.** It is the one render scale for FSR2 and for
    DLSS Custom.
    - The old name stays as a non-archived cvar, and `R_ForwardLegacyRenderScale` (RenderSystem.cpp,
      BeginFrame) forwards a value set through it. That covers an older config's `seta`, `+set` and scripts.
      The next config write saves only the new name.
    - The forward compares against the last value seen, not the modified flag (a freshly registered cvar starts
      modified), so the old name's default never overrides a saved `r_renderScale`.
    - Renamed in the code, presets, tools scripts, README and docs. Old benchmark reports and release notes
      keep the old name.
  - **ImGui "Post Antialiasing" list:** Off / FXAA / SMAA / FSR2 / DLSS, one effective choice
    (`Com_ApplyDudeAA` 4 = DLSS).
    - FSR2 and DLSS exclude each other: picking one turns the other off. Off / FXAA / SMAA turn both off.
    - The DLSS entry is greyed out ("not available on this system", with a tooltip naming what is needed) when
      `DlssAvailable()` says no. It is asked only while the list is open or DLSS is chosen, so NGX never starts
      just because the menu opened.
    - `dude_aa` / `dudeAA` accept 4.
  - **DLSS section under FSR2's:**
    - Mode (`r_dlssMode`) and Model (`r_dlssPreset`).
    - A Render Scale slider, live for Custom only and shared with FSR2's.
    - The live "Renders at W x H" line.
    - A warning when DLSS is chosen but unavailable.
  - **Presets:** a tier's temporal AA is the player's upscaler.
    - With DLSS chosen, a tier that turns FSR2 on keeps DLSS (FSR2 stays off). A tier without temporal AA turns
      both off.
    - Preset detection counts either upscaler.
  - The RT AO/GI "needs motion vectors" hint asks `R_TemporalUpscaler()`.
  - **The classic System menu's AA row** (`base/guis/mainmenu.gui`, `d3xp/guis/mainmenu.gui`, tracked here; user-checked
    2026-12-18): None / FXAA / SMAA / FSR2 / DLSS on Vulkan (`dude_aa` 4). A choiceDef cannot grey one entry, so
    `dudeAA` skips DLSS without its library in the direction the row cycles (from FSR2 to None, from None back to
    FSR2) and prints why. A first build snapped it to FSR2 every time, which trapped the row on FSR2. `Com_DetectDudeAA`
    shows DLSS while DLSS Super Resolution is on and available.
  - Still open: a particle ghosting check (DLSS has no reactive mask like FSR2's), and the negative mip bias (now `r_upscaleMipBias`, docs/upscale-mip-bias.md, on `feat/upscale-mip-bias`).
    at sub-native sizes.
- **Windows (2026-12-20, `feat/windows-dlss`):** the same loader against the driver's `nvngx.dll`. Found like NVIDIA's
  own loader does: the folder in `HKLM\SOFTWARE\NVIDIA Corporation\Global\NGXCore` (`FullPath`, the driver store),
  else System32 (where Proton/Wine put it), never the executable's folder. The model library is `nvngx_dlss.dll` next
  to `dude.exe` (the download pins it too); Ray Reconstruction uses the driver's own `nvngx_dlssd.dll`.
  - **GOTCHA, the parameter map's vtable:** the driver DLL is built with MSVC, which puts a group of overloaded
    virtual methods in REVERSE declaration order; mingw (GCC) keeps declaration order. `NgxRuntime.h` therefore
    declares `ParameterMap` with each overload group reversed under `_WIN32`. Checked with
    `clang++ -Xclang -fdump-vtable-layouts` for both ABIs (`x86_64-pc-windows-msvc` on the driver's declaration order,
    `x86_64-w64-windows-gnu` on DUDE's Windows one): all 17 slots match.
  - The NGX data folder is `<fs_savepath>/ngx`, passed as UTF-16.
