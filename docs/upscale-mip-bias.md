# Upscaler texture mip bias (`r_upscaleMipBias`)

Status: user-tested 2026-12-14 on `feat/upscale-mip-bias` (from `feat/dlss-sr`). Default off.

In Doom 3 the difference is visible but small; it is clear only at the low-quality presets' render scales. Doom 3's textures are mostly 256-512 px: up close they are already magnified (mip 0 is sampled whatever the bias), so a sharper mip only shows at mid distance. Quake 4's higher-resolution textures should gain more, but that is untested.

## What it does

While FSR2 or DLSS resolves the primary 3D view, the world's material textures sample with a negative texture LOD bias. Without it, the GPU picks mipmaps sized for the render resolution, so after upscaling, textures keep the detail of the lower resolution (at `r_renderScale 0.75`: 1080p texture detail in a 1440p image).

The bias is `log2(render width / display width) - 1 + r_upscaleMipBiasOffset`, clamped to -3..0. This is the value AMD's FSR2 and NVIDIA's DLSS integration guides both recommend. The extra -1 is there because the jittered frames the upscaler accumulates carry the extra texel detail that a single frame would alias on.

| Setting | Bias |
|---|---|
| DLAA / FSR2 native | -1.00 |
| `r_renderScale 0.75` | -1.42 |
| Quality (67%) | -1.58 |
| Performance (50%) | -2.00 |

It is not sharpening: FSR2's RCAS (`r_fsrSharpness`) raises the contrast of the finished image, while the bias samples real texture detail before the upscale. With the bias on, less RCAS may look better. DLSS has no sharpening in DUDE, so this is its only texture-sharpness lever.

## Cvars

- `r_upscaleMipBias` 0/1, default 0. Off is bit-identical: no sampler, descriptor set or set-cache key changes.
- `r_upscaleMipBiasOffset` -1..+1, default 0. It is added to the bias: positive is softer and eases shimmer on fine, high-contrast patterns (grates, text, moire), negative is sharper.
- ImGui: Settings, Antialiasing, "Upscaler Texture Detail", under the DLSS section. It is live while FSR2 or DLSS is selected and shows the bias currently in use.

## How it works

- **Frontend** (`R_SetupProjection`, tr_main.cpp): `viewDef->textureMipBias` is set only when `wantTemporalJitter` holds, the same test as the jitter. That is the main full-window view the upscaler resolves, so subviews, GUI model views, probes, screenshots and the HUD's 2D views get 0. The value is rounded to 0.01 so it stays stable from frame to frame.
- **Backend** (`RB_RHI_DrawView`): `SetTextureMipBias(viewDef->textureMipBias)` is called before the view's draws, and 0 after `EndPass`. GL3 ignores it (it has no temporal upscaler).
- **Vulkan:**
  - `biasedSamplerCache` holds twins of the TF_DEFAULT mipped samplers (the material ones) with `mipLodBias` set.
  - While the bias is non-zero, the per-draw texture set swaps units 0-7 and the parallax height map (binding 11) for the twins. The set is cached under `TexSetKey.biased`.
  - Render targets (TF_LINEAR / TF_NEAREST), shadow-compare samplers, dummies, the tess height map and the bindless (RT) slots keep their own samplers.
  - `ImageRec.sampler` is never changed.
  - The twins exist for one bias value at a time. A new value retires them and the texture-set cache (sets hold sampler handles) into `retiredSamplers` / `retiredTexSets`, which are destroyed in `BeginFrame` after the slot's fence. This is the same rule the live anisotropy rebuild follows, and that rebuild also drops the twins.
  - A bias change can happen mid-frame (at a view boundary). That is safe for the same reason the mid-frame `InvalidateTextureSets` flush is.
- In Vulkan the sampler's `mipLodBias` also applies to explicit-LOD and gradient fetches (`textureLod`, `textureGrad`), so parallax and any material fetch with an explicit LOD are biased consistently with the plain fetches.

## Fidelity note

Off by default. On, it changes the look of every world texture under FSR2 / DLSS: they are sharper, with possible extra shimmer on fine patterns. Not vanilla.

## Test

- Pick FSR2 or DLSS at Render Scale 0.75 (DLSS Custom).
- Compare detailed surfaces with the checkbox on and off: posters, floor grates, wall screens, text.
- Then check for added shimmer while moving.
- Check `r_vkGpuTime 2`: the cost should be within noise, a few more texels per fetch.
