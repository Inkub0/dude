# Low-latency frame pacing (`r_lowLatency`): NVIDIA Reflex, AMD Anti-Lag

Status: L0 + L1 (NVIDIA Reflex) user-tested 2026-12-14 on `feat/low-latency`: on / off / boost toggled live, clean log and quit, FPS impact negligible. The ImGui row is user-tested too. Default off.

## Why

When the GPU is the bottleneck, which is DUDE's usual case on every quality tier, the engine reads input, runs the game tick and builds the frame, then waits inside the renderer (the slot fence, then acquire) for the GPU. The frame it built carries input that is one to two frames old by the time it is shown. Reflex moves the wait to the top of the frame, before input is read. The driver holds the CPU until it predicts the GPU is about to be free, so the frame reaches the GPU with fresh input. The latency cut is typically large when GPU-bound and uncapped, at a frame-rate cost of a percent or two. With a frame cap below what the GPU can do, the CPU already sleeps at the end of the frame (com_maxFPS), so the gain is smaller.

There is no NVIDIA SDK or code: it uses the Khronos-registered extension `VK_NV_low_latency2` (the one DXVK-NVAPI maps Reflex to). AMD's counterpart is `VK_AMD_anti_lag` (Windows driver; RADV since Mesa 26.3), planned for L2.

## Cvar

`r_lowLatency`: 0 = off (default), 1 = on, 2 = on + boost (asks the driver to keep the GPU clocks up). Vulkan only. It does nothing where the driver lacks the extension; the console says so at startup.

- With 0, the swapchain is created exactly as before (no latency create info, no present ids, no markers), so the frame is unchanged.
- ImGui: Graphics, Display, "Low Latency (NVIDIA Reflex)": Off / On / On + Boost, right under Vertical Sync. It is greyed out unless the Vulkan device has the extension (`RHI::LowLatencyAvailable`), and the tooltip says what is missing.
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
- The frame cap stays `com_maxFPS` / the VRR cap for now (`minimumIntervalUs` 0). Letting the driver cap is L3.

## Plan

- **L2:** AMD Anti-Lag via `VK_AMD_anti_lag`: `vkAntiLagUpdateAMD` with the INPUT stage at the frame start (it sleeps itself) and the PRESENT stage before the present. Same cvar.
- **L3:**
  - The frame cap through the driver: `minimumIntervalUs` / `VkAntiLagDataAMD::maxFPS` from `com_maxFPS` or the VRR cap, with the engine's limiter skipped while the option is on.
  - `r_lowLatencyStats`: `vkGetLatencyTimingsNV` per-frame input-to-present latency, for an on/off A/B in numbers.

## Fidelity note

Off by default; the rendered image is never affected, only when the CPU starts each frame.
