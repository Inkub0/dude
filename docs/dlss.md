# DLSS Super Resolution through the driver's NGX runtime

Status: **D0 (b8c2c403) and D1 built + user-verified** (branch `feat/dlss-sr`, 2026-12-13: `r_dlssTest 1` PASS on the RTX 3080 Ti at
2560x1440, K / M / L features created and released). Vulkan only, Linux
first. Opt-in like everything else: with DLSS off the frame is unchanged.

## The rule: no NVIDIA code in DUDE

- DUDE links no NVIDIA library and contains no NVIDIA header or source.
- At run time it opens the NGX core that the NVIDIA driver installs (`libnvidia-ngx.so.1`) and resolves its entry
  points by name ([NgxRuntime.h](../neo/renderer/rhi/vk/NgxRuntime.h)).
- The declarations there are DUDE's own: the argument order, structure layouts, enum values and parameter-key
  strings of the driver interface, limited to what DUDE calls.
- **The Super Resolution model library is not shipped.** Players put `libnvidia-ngx-dlss.so.<version>` (from
  NVIDIA's DLSS SDK, `lib/Linux_x86_64/rel/`) next to the `dude` executable. The NGX core looks for feature
  libraries in the calling executable's folder.
- The driver itself only ships Ray Reconstruction (`libnvidia-ngx-builtin-dlssd.so`, driver 620), not Super
  Resolution. Its over-the-air update (`NVSDK_NGX_UpdateFeature`) refuses an unregistered project.

Developer setup: the library lives in `~/dude-ngx/` (outside the repo) and is symlinked into `build/`. Re-create
the link after `./build.sh -c`, which wipes `build/`:

```bash
ln -sf ~/dude-ngx/libnvidia-ngx-dlss.so.310.9.16 build/
```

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
- **Exit crash:** the probe segfaults at process exit after NGX shutdown and device destroy (not under gdb), an
  exit-time race with NGX's worker threads. DUDE never unloads the core; watch the quit path.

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
- **D2 - DLAA dispatch:**
  - Evaluate next to `RunFsr2`, at native render size.
  - Re-derive the jitter and motion-vector signs for NGX (static-scene boil + pan-smear tests).
  - Mark the backend's cached pipeline / descriptor state dirty after the evaluate (NGX binds its own).
- **D3 - sub-native + presets:**
  - The render size comes from the recommended-size query.
  - `r_dlssPreset` auto: K on Turing/Ampere, M / L on Ada and newer.
  - Size-keyed feature (re)creation follows the `isWindowView` rule and joins `ComputeGfxCfgSignature`.
  - `dlss` GPU scope.
- **D4 - menus + presets:**
  - Settings and System menu AA rows (greyed out when unavailable).
  - Particle ghosting check (DLSS has no reactive mask like FSR2's).
- **Windows:** later. The same loader against the driver's `nvngx.dll`, the player's `nvngx_dlss.dll` next to
  `dude.exe`.
