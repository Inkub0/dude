# CRT monitor post-process (`r_postCrt`)

A clean-room simulation of a 1990s colour CRT, applied as the outermost display
transform over the finished frame (scene + HUD). Pairs with a low internal
resolution for a period-accurate look. opengl3 / Vulkan; off by default,
off = bit-identical.

## Why clean-room

The obvious reference, [SonyMegatron-ReShade](https://github.com/MajorPainTheCactus/SonyMegatron-ReShade),
and its RetroArch original (`libretro/slang-shaders/hdr/shaders/crt-sony-megatron*`)
carry **no license** — no LICENSE file in either repo, no header on the source, and
nothing in the author's dev thread. Default copyright (all rights reserved) therefore
applies, so neither can be copied into DUDE (GPLv3). This implementation is written
from first principles: the phosphor-mask layout, the scanline beam and the barrel
geometry are generated procedurally in `neo/shaders/crt.glsl` and share only the
physics, which is not copyrightable. It is meant to be A/B'd against Megatron for
quality, not derived from it.

## cvars

| cvar | default | meaning |
|------|---------|---------|
| `r_postCrt` | 0 | 0 off, 1 aperture grille (Trinitron/PVM), 2 shadow mask, 3 slot mask |
| `r_postCrtScanline` | 0.5 | scanline darkening, 0..1 |
| `r_postCrtMask` | 0.4 | phosphor-mask strength, 0..1 |
| `r_postCrtScanlinePixels` | 4 | scanline spacing in whole PHYSICAL display pixels — the beam period is snapped to this many pixels so lines land on the panel grid (no beating/bleeding). 2-3 dense, 4-6 chunky; 4 ~= 360 lines at 1440p |
| `r_postCrtCurvature` | 0.01 | barrel curvature, 0 = flat; edges go to black bezel |
| `r_postCrtVignette` | 0.2 | corner vignette, 0 = off |
| `r_postCrtBrightness` | 1.33 | boost to recover mask/scanline light loss, 1 = none |
| `r_postCrtMaskSharp` | 0.3 | aperture-grille stripe sharpness, 0 soft .. 1 crisp |
| `r_postCrtGlow` | 0.25 | horizontal beam bleed — bright colours smear sideways into neighbours, 0 = off |
| `r_postCrtGlowWidth` | 2.5 | beam-bleed tap spacing in display pixels; wider = reaches further |

**Horizontal beam bleed** (`r_postCrtGlow`) is a 7-tap gaussian blur along X only
(`DudeCrtHorizBlur`), combined so only the part brighter than each pixel bleeds in
(`DudeCrtBleed`) — bright colours smear across darker neighbours, flat areas stay sharp.
On Vulkan it runs in the resolve **in HDR, before exposure/tonemap**, so highlights bloom
and then roll off like real phosphor; on GL it runs in display space over the finished
frame. Off (strength 0) = no taps taken.

Scanlines are locked to a whole number of physical pixels (`r_postCrtScanlinePixels`,
snapped in `RB_RHI_FillCrtParms` from `gl_FragCoord.y`) rather than a resolution-
independent line count, so the beam never falls on a fractional pixel boundary — that
fractional landing is what moirés / bleeds against the LCD. The phosphor mask is already
pixel-locked (a 3-pixel triad on `gl_FragCoord.x`).

All `CVAR_ARCHIVE`; none resize a buffer, so none join `ComputeGfxCfgSignature`
(no device-loss risk). `r_postCrt 0` skips the pass entirely.

**UI (F10 DUDE Settings):** the on/off + mask-type selector is in **Graphics ->
Post-Processing** ("CRT Monitor" dropdown); the nine look knobs are live sliders in
**Debugging -> CRT Monitor** (greyed out while CRT is off). Both in
`Dhewm3SettingsMenu.cpp` (`postProcessOptions[]` and `DrawDbgGroup_Crt`).

## Where it runs

The post pipeline differs per backend, so the hook does too:

- **Vulkan** — folded into the HDR-resolve tail (`RB_RHI_HdrResolve`, `hdrresolve.frag`).
  The VK scene image is not sampleable in place, and the HUD has already composited into
  the resolve's source buffer, so the resolve is the one full-frame (scene + HUD) point.
  `r_postCrt` is added to the off-HDR-post gate (`ldrPostWanted`) so the resolve engages
  even with `r_hdr` off, and it disqualifies the fused-SMAA fast path so the fold runs.
- **GL3** — a standalone swap-time pass (`RB_RHI_CrtPass`, `crt.vert`/`crt.frag`),
  modelled on `RB_RHI_GammaBrightness`: snapshot the finished backbuffer, redraw it
  through the CRT. Runs after gamma, before the screenshot capture.

`RB_RHI_FillCrtParms` fills `u_crtParms`/`u_crtParms2` (appended to `RenderParams`)
from the cvars for both paths — one shared `crt.glsl` keeps the look identical.

## Not yet done

- **True low internal resolution.** v1 draws scanlines over a full-res frame
  (`r_postCrtScanlinePixels`). A genuine ~480p 3D render decoupled from FSR2 (which would
  smear the chunky pixels) is a follow-up: it needs a reconfigurable render scale, which
  touches `ComputeGfxCfgSignature` and wants device-loss care.
- Convergence/bleed, halation and NTSC colour-bleed are candidate phase-2 additions.

Branch: `feat/crt-postprocess`.
