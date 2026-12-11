# VHS tape post-process (`r_postVhs`)

The finished frame (scene + HUD) as a worn VHS recording played back on a consumer deck. It runs **before** the CRT monitor (`r_postCrt`, [crt-post.md](crt-post.md)): the tape is the signal, the CRT displays it, so the two combine like a rental tape on an old TV. opengl3 / Vulkan; off by default, off = bit-identical.

## Clean-room

Written from first principles in `neo/shaders/vhs.glsl`. No third-party VHS shader code was used. It shares only the physics and public standards: the NTSC YIQ matrices (FCC 1953), the format's luma and colour-under bandwidths, and how a helical-scan deck fails (timebase error, head switching, mistracking, oxide dropouts). The integer hash is the public-domain "lowbias32" mixer.

## cvars

| cvar | default | meaning |
|------|---------|---------|
| `r_postVhs` | 0 | 0 off, 1 on |
| `r_postVhsLines` | 480 | vertical resolution in lines: 480 = an NTSC frame, 240 = one field (chunkier); 0 = the display's own rows |
| `r_postVhsBleed` | 0.7 | colour bleed: how wide colour smears sideways and how far it lags to the right of its object |
| `r_postVhsSharpen` | 0.7 | the deck's detail enhancer: light / dark halos ringing beside edges |
| `r_postVhsSaturation` | 0.9 | worn tape loses colour; 1 = unchanged, 0 = black and white |
| `r_postVhsNoise` | 0.5 | snow along the lines plus colour noise (per-line hue wobble, blotches) |
| `r_postVhsTracking` | 0.3 | line jitter, a slow skew, the head-switching tear along the bottom, and a noisy band rolling down the picture now and then |
| `r_postVhsDropouts` | 0.05 | short white streaks where oxide has shed |

The defaults are the user's in-game tuning (2026-12-11): a much-played tape with strong colour bleed, halos and snow, steady tracking and rare dropouts. For a badly worn tape raise tracking and dropouts to ~0.5 and lower saturation to ~0.75; for a good tape lower noise and tracking to ~0.15.

All `CVAR_ARCHIVE`, read live. Only `r_postVhs` allocates anything (the Vulkan target below), so only it joins `ComputeGfxCfgSignature`.

**UI (F10 DUDE Settings):** the on/off checkbox is in **Graphics → Post-Processing** ("VHS Tape", listed before CRT Monitor); the seven look knobs are in **Debugging → Post & Temporal → VHS Tape**.

## The model

Per output pixel, in this order:

1. **Line.** The picture is cut into `r_postVhsLines` lines; every per-line effect keys on the line index, and the line is sampled at its centre.
2. **Timebase errors** shift the whole line sideways:
   - jitter: a random ±1.5 px per line per field (the deck's timebase never locks exactly);
   - skew: a slow smooth bend down the picture, drifting over time;
   - head switching: the bottom 1–2.5% of the picture, where the drum swaps heads, tears to the right;
   - mistracking: a noisy band (sigma 3.5–6.5% of the height) rolling down the picture every ~17 s, fading in and out on a slow noise so it comes and goes.
   Where a line shifts off the edge, the deck outputs black.
3. **Luma** (`Y`): a 7-tap gaussian along the line, about 240 TV lines of resolution. The detail enhancer adds back the narrow average minus a wider one, which rings as halos beside edges.
4. **Colour** (`I`, `Q`): a 9-tap triangle smear 0.5–3% of the width wide, sampled to the left of the pixel so colour spills to the right of its object (colour-under lags luma). Then a per-line hue rotation (chroma phase error), soft blotches along each line, and the saturation.
5. **Snow:** noise stretched along the line (~2 px "grains"). The mistracking band and the head-switch tear add heavy noise and lose most of their colour.
6. **Dropouts:** per line per field, a small chance (`0.6% × r_postVhsDropouts`) of a white streak 2–14% of the width long.
7. **Levels:** `Y × 0.93 + 0.035`, so the tape never reaches true black or full white.

Distances are fractions of the picture width, so the look is the same at any display resolution. Noise changes per video field (59.94 Hz) on the wall clock, whatever the game's frame rate. The tape clock wraps every 10 minutes (the rolling band jumps once then).

Cost: 16 texture taps per display pixel, one fullscreen pass.

## Where it runs

- **GL3:** a swap-time pass (`RB_RHI_VhsPass`) right after gamma and **before** `RB_RHI_CrtPass`, so the CRT pass shows the tape. Both use the shared snapshot-and-redraw helper `RB_RHI_SwapPostPass`.
- **Vulkan:** CRT is folded into the HDR resolve's tail, but a tape needs its neighbours along the line and the backbuffer can't be sampled. So when VHS is on, the resolve writes its finished frame into a display-size RGBA16F target (`rhiVhsRT`) instead of the backbuffer, with the CRT left out. `RB_RHI_HdrVhs` then reads that target through `vhs.frag` onto the backbuffer and applies the CRT on top in the same pass. The fused-SMAA resolve is skipped while VHS is on (as for CRT), and `r_postVhs` engages the off-HDR post route so it works with `r_hdr 0`.
- **Orientation:** on Vulkan a post pass sampling a colour target cancels the scene flip, so the quad's uv.y = 0 is the top of the screen; on GL it is the bottom. The shader gets a flag (`u_windowCoord.y`) so the head-switching tear sits at the bottom on both.

## Differences between backends

- **CRT beam bleed under VHS (Vulkan):** skipped. The bleed needs a blur of the picture it shows, and the combined pass only has the tape's source; the tape's own horizontal smear is several times wider anyway. On GL the CRT pass bleeds over the tape picture as usual.
- **Worldless frames (main menu, cinematics):** like CRT, Vulkan applies VHS only to frames that go through the resolve (gameplay); GL's swap pass applies it to every frame.
- **`r_pbrDebugView`:** Vulkan shows the stored values untouched (no VHS); GL still applies it.

## Verification (user)

1. `r_postVhs 0`: identical to before (no `vhs` draw).
2. `r_postVhs 1` on Vulkan: colour smears to the right of saturated objects (a red barrel's colour spills past its right edge); edges have halos; the bottom few lines tear to the right and flicker; snow and occasional white streaks.
3. The tear must be at the **bottom** of the screen on both backends. If it is at the top on one, the orientation flag is wrong for it.
4. Wait ~20–60 s: a noisy band should roll down the picture now and then.
5. `r_postCrt 1` together: the CRT mask and scanlines sit on top of the tape picture; with curvature, the bend applies to the tape picture as a whole.
6. Same on GL (`r_renderer opengl3`).
7. `r_hdr 0` on Vulkan: still works.
8. Cost: one fullscreen pass of 16 taps; compare frame time with it on and off.

Branch: `feat/vhs-postprocess`.
