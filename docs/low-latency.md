# Low-latency frame pacing (`r_lowLatency`): NVIDIA Reflex, AMD Anti-Lag

Status: L0 + L1 (NVIDIA Reflex) user-tested 2026-12-14 on `feat/low-latency`: on / off / boost toggled live, clean log and quit, FPS impact negligible. The ImGui row is user-tested too. L2 (AMD Anti-Lag) user-tested the same day on the Ryzen iGPU (RADV, Mesa 26.3): available, on and off live, clean quit. L3 (the submit tag + `r_lowLatencyStats`) user-tested the same day: Reflex on takes 36 -> 26 ms at the 141 fps VRR cap; a driver-side frame cap was tried and dropped (no change). Default off.

## Why

When the GPU is the bottleneck, which is DUDE's usual case on every quality tier, the engine reads input, runs the game tick and builds the frame, then waits inside the renderer (the slot fence, then acquire) for the GPU. The frame it built carries input that is one to two frames old by the time it is shown. Reflex moves the wait to the top of the frame, before input is read. The driver holds the CPU until it predicts the GPU is about to be free, so the frame reaches the GPU with fresh input. The latency cut is typically large when GPU-bound and uncapped, at a frame-rate cost of a percent or two. With a frame cap below what the GPU can do, the CPU already sleeps at the end of the frame (com_maxFPS), so the gain is smaller.

There is no NVIDIA SDK or code: it uses the Khronos-registered extension `VK_NV_low_latency2` (the one DXVK-NVAPI maps Reflex to). AMD's counterpart is `VK_AMD_anti_lag` (Windows driver; RADV since Mesa 26.3), planned for L2.

## Cvar

`r_lowLatency`: 0 = off (default), 1 = on, 2 = on + boost (asks the driver to keep the GPU clocks up; NVIDIA only, the same as 1 on AMD). Vulkan only. It uses whichever of the two extensions the GPU's driver has; startup prints `VK: NVIDIA Reflex (...) available` or `VK: AMD Anti-Lag (...) available`. It does nothing where the driver has neither.

- With 0, the swapchain is created exactly as before (no latency create info, no present ids, no markers), so the frame is unchanged.
- ImGui: Graphics, Display, "Low Latency (NVIDIA Reflex)" or "Low Latency (AMD Anti-Lag)" (the label names what the GPU has), right under Vertical Sync. Off / On / On + Boost on NVIDIA, Off / On on AMD. It is greyed out unless the Vulkan device has the extension (`RHI::LowLatencyAvailable`), and the tooltip says what is missing.
- 0 <-> on recreates the swapchain at the next frame (it must be created in low-latency mode). 1 <-> 2 only resets the sleep mode.

## How it works (L0 + L1)

- **Device** (`EnableDeviceFeatures`): `VK_NV_low_latency2` needs `VK_KHR_present_id` + its `presentId` feature and a timeline semaphore (core 1.2 feature).
  - All are enabled when the driver has them all (`haveReflex`). None changes a frame alone.
  - `ResolveDeviceEntryPoints` resolves `vkSetLatencySleepModeNV`, `vkLatencySleepNV`, `vkSetLatencyMarkerNV` and creates the timeline semaphore. Startup prints `VK: NVIDIA Reflex (VK_NV_low_latency2) available (r_lowLatency)`.
- **Swapchain:** with `r_lowLatency` on, `VkSwapchainLatencyCreateInfoNV{latencyModeEnable}` is chained, then `vkSetLatencySleepModeNV(lowLatencyMode, lowLatencyBoost = r_lowLatency 2, minimumIntervalUs 0)`. The console says `VK: NVIDIA Reflex low latency on [+ boost]`.
- **The frame:**
  - `idCommonLocal::Frame` calls `R_LowLatencyFrameStart()` first thing, before `Sys_GenerateEvents`. It is an engine-internal free function, because `idRenderSystem` is the frozen game ABI.
  - That calls `vkLatencySleepNV` + `vkWaitSemaphores` (capped at 100 ms), then marks `SIMULATION_START` and `INPUT_SAMPLE`.
  - One sleep per present: a frame that presented nothing does not sleep again.
- **Markers:** the render frontend's `BeginFrame` marks `SIMULATION_END` + `RENDERSUBMIT_START`. `EndFrame` marks `RENDERSUBMIT_END` before the submit, and `PRESENT_START` / `PRESENT_END` around `vkQueuePresentKHR`. The present carries `VkPresentIdKHR` with the id every marker of the frame named.
  - Each marker is sent once per present id: loading screens draw several frontends per engine frame.
- `com_interpolateAim` reads the mouse again when the camera is built (in UpdateScreen, after the sleep), so aim gets the full benefit.

## L2: AMD Anti-Lag

- **Device:** `VK_AMD_anti_lag` + its `antiLag` feature are enabled when the driver has them (`haveAntiLag`); inert alone. `vkAntiLagUpdateAMD` is resolved and startup prints `VK: AMD Anti-Lag (VK_AMD_anti_lag) available (r_lowLatency)`.
- **The frame:**
  - `LowLatencyFrameStart` (same hook as Reflex) follows `r_lowLatency` each frame. It prints `VK: AMD Anti-Lag on` / `off` on a change, and sends mode OFF once when it goes off.
  - While on, it calls `vkAntiLagUpdateAMD(mode ON, stage INPUT, frameIndex = presentIdNext)`, once per present. The driver sleeps inside that call.
  - `EndFrame` sends the PRESENT stage for the same frame index just before `vkQueuePresentKHR`.
- No swapchain opt-in, present id or semaphore is needed. `presentIdNext` now counts every present, so it doubles as Anti-Lag's frame index.
- Drivers: AMD's own Vulkan driver, and Mesa RADV from 26.3, which implements it natively and replaces Mesa's old anti-lag layer.
- **Test without an AMD card:** the Ryzen's integrated GPU on RADV has the extension. Start with `+set r_vkDevice 1`, the index of the AMD device in the startup `VK: device N:` list. `r_vkDevice` is archived, so set it back to -1 afterwards.

## L3: the submit tag and latency numbers

- **Submit tag (an L1 gap):** the frame's `vkQueueSubmit` now chains `VkLatencySubmissionPresentIdNV` with the frame's present id. The driver uses it to tie the GPU work to the frame, both for its prediction and for the GPU timings below.
- **`r_lowLatencyStats 1`** (NVIDIA only, not archived) prints a line to the console once a second:
  `latency X ms (input -> GPU done) | sim  render  queued  gpu ms | N fps, Reflex on/off`.
  - The numbers are averages from `vkGetLatencyTimingsNV` (the driver keeps the last 64 frames; read every 16th present). The fps is presents per second over the print window.
  - latency = input sampled -> GPU finished the frame. It does not include the present queue and scan-out; vsync adds to those.
  - sim = the game tick. render = frontend + command recording on the CPU. queued = submit -> GPU start.
  - gpu = the driver's GPU start -> end span. It includes the frame's semaphore waits, so it can exceed the frame interval (21 ms at 141 fps below); `r_vkGpuTime` is the real GPU cost.
  - It also works with `r_lowLatency 0`. The swapchain is then created in latency mode with the sleep mode off: markers and timings, no sleep. That gives an on / off comparison measured the same way. Toggling the stats recreates the swapchain like `r_lowLatency` does.
  - AMD has no timings API, so there are no numbers there.
- **No driver-side frame cap.** L3 first handed `com_maxFPS` / the VRR cap to the driver (`minimumIntervalUs`, Anti-Lag `maxFPS`) and skipped the engine limiter. Measured, it changed nothing, so it was removed. Both stay 0 and the engine limiter keeps the cap. The engine limiter already sleeps at the end of a frame, which is right before the next frame reads input.

### Measurements (2026-12-14, RTX 3080 Ti, 2560x1440, VRR on, FIFO)

| Setup | latency | render | queued | gpu span | fps |
|---|---|---|---|---|---|
| Reflex off, VRR cap 141 | 36.1 ms | 7.3 | 7.5 | 21.2 | 141 |
| Reflex on, VRR cap 141 | **26.0 ms** | 1.7 | 7.5 | 16.8 | 141 |
| `com_maxFPS 70`, Reflex off | 38.5 ms | 2.0 | 14.3 | 22.0 | 70 |
| `com_maxFPS 70`, Reflex on, engine cap | 38.6 ms | 2.2 | 14.3 | 22.0 | 70 |
| `com_maxFPS 70`, Reflex on, driver cap | 38.6 ms | 2.1 | 14.4 | 22.0 | 70 |

- Reflex removes about 10 ms when the frame rate sits at the cap of a busy scene: the CPU stops blocking in submit (render 7.3 -> 1.7 ms).
- At a 70 fps cap the CPU and GPU both have slack, so Reflex has nothing to remove and the three ways of capping read the same.
- **Open:** `queued` is one whole frame interval in every row (7.5 ms at 141 fps, 14.3 at 70), whatever the pacing. Something holds each submit back for a frame. Next test: `r_vrr 0`, `r_swapInterval 0` with `com_maxFPS 70`. If `queued` drops to ~0, it is the FIFO present path (the acquire semaphore), not the engine.

## OpenGL

Neither extension exists in OpenGL: Reflex and Anti-Lag are Vulkan / Direct3D only, so `r_lowLatency` is greyed out on GL3. The GL3 backend has no frame-queue limiter of its own today; the legacy `r_finish` (a glFinish every frame) only applies to the legacy backend. The generic GL route would be a fence wait at the top of the frame (at most one frame queued). It costs more frame rate than Reflex, because it waits for the whole previous frame instead of a predicted start time. On NVIDIA's Linux driver, the environment variable `__GL_MaxFramesAllowed=1` does the queue limit with no engine change.

## Fidelity note

Off by default; the rendered image is never affected, only when the CPU starts each frame.
