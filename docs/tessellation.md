# GPU tessellation (character & prop mesh smoothing) — design

Design reference for **hardware-tessellated enemies and props** on the Vulkan (RHI)
backend. Same enhancement framing as the rest of the M7 suite (HDR in
[hdr-pipeline.md](hdr-pipeline.md), SSAO in [ssao-gtao.md](ssao-gtao.md), SSR in
[ssr.md](ssr.md)): built on the RHI, **opt-in and off by default**, driven by a config
slider.

**Vulkan-only — and why.** GPU hardware tessellation is *not* a Vulkan exclusive (it has
been in OpenGL 4.0 and D3D11 since ~2010). But the `opengl3` backend requests a **GL 3.3
core context** ([`glimp.cpp:452`](../neo/sys/glimp.cpp)), which is below the GL 4.0
tessellation feature level. Bumping GL3 to a GL4 path is out of scope, so in *this*
codebase tessellation is genuinely Vulkan-only. The Vulkan backend already bakes primitive
topology into its pipeline key ([`VulkanBackend.cpp:4262`](../neo/renderer/rhi/vk/VulkanBackend.cpp)),
so a patch-list + tessellation-state variant is a contained extension rather than a rewrite.

## What tessellation actually buys us here

Plain tessellation subdivides each triangle into more **coplanar** triangles — pixel-identical
output — unless the new vertices are moved. Doom 3 ships no *runtime* displacement maps, but
it does ship the **authored `_h` height maps its normal maps were baked from**: 133 of 189
stock character/monster bump stages are `addnormals( X_local.tga, heightmap( X_h.tga, N ) )`
and the `_h` is in the pk4s. So the useful forms are:

1. **PN-triangles / Phong tessellation** *(base feature).* Curves the surface using the
   existing per-vertex normals (cubic Bézier for position, quadratic for normal), rounding
   out low-poly silhouettes — imp shoulders, pinky snout, pipe props — with **no new art
   assets**. This is the real visual win.
2. **Height displacement** *(optional layer).* Push the generated vertices along the
   interpolated normal by a **signed** height field — the authored `_h` where the material has
   one, otherwise a height integrated out of the normal map. Adds real surface relief;
   conservative strength, separately gated. See **Signed displacement** below for why the
   original `1 - N.z` pseudo-height had to go.

Scope: **enemies (md5 skinned) + static props.**

## The constraint that dictates the whole design

Interactions run with **`GLS_DEPTHFUNC_EQUAL`** against a separate **depth prepass** (zfill,
`DEPTHFUNC_LESS`) — see [`RhiWorld.cpp:54`](../neo/renderer/rhi/RhiWorld.cpp) and
[`RhiWorld.cpp:1012`](../neo/renderer/rhi/RhiWorld.cpp). **Any** vertex movement (PN curving
*or* displacement) applied only in the lit interaction pass will fail the depth-equal test
against the flat prepass depth → the monster's lit surfaces vanish or z-fight.

Therefore tessellation **must be applied identically in the zfill depth prepass and the
interaction pass**, with a **deterministic** per-surface tess factor (distance-based LOD is
fine, but both passes must compute the same value from the same inputs). This is not optional;
it is the core correctness requirement of the feature. It means the tess `.tesc`/`.tese` pair
is shared by *both* the `zfill` and `interaction` pipelines.

## Hard list — what gets tessellated *(2026-11-23, issue #38)*

**A surface is tessellated only when its material is named in a tess list and the entity is an
animated md5 model.** Nothing is guessed any more. Until this change `RB_RHI_TessellateSurf`
decided per draw from the entity's model folder (`monsters/`, `characters/`, `chars/`, `heads/`,
`lipsync/`, plus a `cinematics/` rule) minus a list of skip words (`eye`, `teeth`, `helmet`,
`glasses`, `models/weapons/`…), and a few stage rules. Every rigid part that happened to live in
those folders was PN-smoothed: issue #38's Quake 4 air-defense cannon
(`models/monsters/air_defense_cannon/`), RoE's NPC-in-the-locker (the locker is part of
`models/md5/chars/erebus2/spooked.md5mesh`), Quake 4's tanks, turrets and walkers, Doom 3's
sentry bot, Sabaoth's treads, the zombie riot shield, Swann's glasses… Each earlier fix added a
skip word; the sections further down that describe those rules are history now.

**Files.** Every `tess/*.cfg` the game can see is read and merged (lowest search-path priority
first, so a mod or pack shipping its own `tess/<name>.cfg` merges with the title's), then the
dude folder's `tess/user.cfg` last, so its lines win.

| Title | Shipped list | Notes |
|---|---|---|
| Doom 3 | `base/tess/doom3.cfg` | RoE and LM see it too (base fallback) |
| Resurrection of Evil | `d3xp/tess/roe.cfg` | only what doom3.cfg does not cover |
| The Lost Mission | `d3le/tess/lostmission.cfg` | only what doom3 + roe do not cover |
| Quake 4 | `q4base/tess/quake4.cfg` | installed into the dude folder like `pbr/pbr_materials.cfg` |
| Prey | `prey/base/tess/prey.cfg` | seed, not verified in game yet (the port is in progress) |
| D3HDP texture pack | `base/tess/d3hdp.cfg` | the pack's renamed character materials (`world_arms*`, `campbell_new`); matches nothing without the pack |

Format: one material per line = tessellated; `!name` takes a name back out (a pack or the user
overriding a file loaded earlier); `#` starts a comment. The shipped files also keep every
material that was considered and left flat as `# - name  (reason)`, grouped under the `.md5mesh`
that carries it, so a line can be traced and flipped. Name the material the renderer draws, i.e.
after a skin swap. Unknown names are harmless (a list may name a texture pack's material).

**Runtime.** `idMaterial::IsTessListed()` is set once at parse (`ApplyTessList`) and again by
`reloadTessList` and the in-game edits. `RB_RHI_TessellateSurf` keeps only what the renderer can
do: Vulkan + `r_tessellation`; an md5 entity (`R_TessModelIsMD5`: static props and the world keep
their old exclusion, now structural instead of by folder); not the view weapon (depth hack); the
opaque passes skip translucent surfaces (they cannot seal depth). A listed material gets the same
answer in every pass, so zfill and every depth-EQUAL pass after it always agree — this also means
an opaque body's all-additive glow stage (the imp's burning-corpse ember) now tessellates in the
stage pass exactly like its zfill depth, where the old blend-pass rule drew it flat.
A listed material the renderer cannot tessellate is refused once with a console warning: a material
that is never drawn (`textures/common/shadow`, the shadow-only hull some monsters carry), a GUI
surface, a per-view CPU deform (sprite, tube, flare, expand, move, turbulent, eyeBall; `deform
particle` only emits particles and may be listed), an opaque surface with no lit stage.

**Decal overlays** (blood, wounds) are runtime surfaces with their own decal material, so they
cannot be listed. One overlay surface gathers a decal material's patches from every surface it
was projected onto; it is tessellated (blend pass) when any of them is listed
(`srfTriangles_t::tessFollowsBase`, set in `idRenderModelOverlay::AddOverlaySurfacesToModel` with
the entity's skin). Blood on an imp curves with it; blood on the cannon stays flat.

**Height fields.** The displacement height (`_tessHeight/…`) is now built only for listed
materials. Before, with `r_tessellation` on (Vulkan), every bump material a level parsed (the
world's too) solved one at load, although only the tessellation stages ever sample it — an
unlisted surface binds the 1×1 mid-grey "no displacement" image. Parallax keeps its own height
image and is unaffected. Newly listed materials (in game) get theirs on the spot.

**Editing in game** (writes the dude folder's `tess/user.cfg`, applies at once):

| Command | Does |
|---|---|
| `tessListAdd` / `tessListRemove` | the material under the crosshair (traces animated models, looks past blood/grime decals, the player and never-drawn surfaces such as shadow-only hulls) |
| `tessListAdd model` / `tessListRemove model` | every material of the md5 model under the crosshair |
| `tessListAdd <name> [...]` | the materials named |
| `listTessMaterials [all]` | the md5 models in the level with the materials left flat (`all`: every one; `[T]` tessellated, `[!]` listed but refused) |
| `reloadTessList` | re-read every list file and re-apply |

`r_tessDebug 1` still logs each tessellated material once with its model (and whether it is
listed or a decal on a listed surface). Fold the in-game edits into a shipped list with
`python3 tools/tess_list_seed.py fold --user <dude folder>/<game>/tess/user.cfg --into <list>
[--clear-user]`: an added name is listed (uncommenting its `# - ` line), a removed one is
commented out, or written `!name` when another file lists it.

**Where the heuristics went.** `tools/tess_list_seed.py seed --title d3|roe|lm|q4|prey` is the
only place the old rule survives: it finds the candidates the folder rule admitted (plus the
materials skins swap onto them, from `skins/*.skin` and `def/*.def`), lists the PBR table's
`skin`/`flesh` classes, comments out rigid classes, unlit / GUI / per-view-deform / all-additive
materials and the old skip words, and applies the hand decisions kept in its `MANUAL` table (each
with its reason). It refuses to overwrite a curated list without `--force`; `check` reports
candidate materials a list does not mention (new content, e.g. as the Prey port grows).

Not changed: the deform-once bake (`r_tessDeform`, opt-in) still bakes every md5 mesh at load; only
listed surfaces draw it. Its relief comes from the mesh's own material (before any skin), as
before; that height now exists only when the mesh's own material is listed, so a mesh whose
unlisted material a skin swaps for a listed one deform-once smooths without displacement.

## Fidelity note

This is an opt-in enhancement, **off by default = bit-for-bit vanilla** (no patch pipeline is
ever built, the device feature is left disabled). When on:

- **Shadow *maps* now tessellate** (2026-08-07) — the 2D and cube shadow-map caster passes
  run the same PN + displacement as the lit passes (`shadow_sm.tesc/.tese`,
  `shadow_sm_cube.tesc/.tese`), so a shadow-mapped character casts from its **deformed** surface
  and the shadow hugs the smoothed body. See "Tessellated shadow maps" below.
- **Stencil shadows are CPU-generated from the base mesh**
  ([`tr_stencilshadow.cpp`](../neo/renderer/tr_stencilshadow.cpp)) → under a **stencil-only** light
  (parallel lights, out-of-budget point lights, or `r_shadowMapping 0`) a tessellated/displaced
  monster still casts an **un-tessellated silhouette**. This is architecturally unfixable in the
  CPU-stencil model (the shadow volume is a light-relative silhouette of the flat mesh, position-only,
  no surface to tessellate) — the industry answer is that displaced content uses shadow maps, which
  is exactly what the fix above does. Residual, documented; the elegant cure is the deform-once
  architecture below.
- **Silhouette reshaping.** PN smoothing rounds iconic monster shapes; displacement adds
  crawling relief if the pseudo-height is aggressive. Both ship with conservative defaults.
- **Tangent basis.** The evaluation shader must re-interpolate and renormalize normal, tangent
  and bitangent per generated vertex, or the normal-mapped lighting shifts/crawls.

See the [fidelity note policy](shadow-system.md).

---

## Signed displacement *(fixed 2026-09-24)*

**Symptom.** Concave facial features on tessellated characters turned inside out — most
visibly the skeleton's and zombies' eye sockets, which bulged *outward* instead of receding.

**Cause.** The displacement height was approximated as `relief = 1 - N.z` off the bump map.
`N.z` is `cos(tilt)`, an **even function of the height gradient**, so that expression measures
slope *magnitude* and carries no information about whether a feature is a bump or a pit: a
rising and a falling wall of equal steepness produced the identical push. There was no
concavity test to get wrong — there was none at all.

Measured against the authored height map of the stock skeleton
(`models/monsters/skeleton/skeleton01_h.tga`), on the engine-composited runtime bump:

| quantity | vs. true height |
|---|---|
| `relief = 1 - N.z` (what shipped) | **r = +0.01** |
| deepest 5% of surface | mean relief 0.226 |
| highest 5% of surface | mean relief 0.298 |

So peaks displaced *more* than pits — an active inversion, not merely a blind spot.

**Why that reads as popping eyes.** An eye socket is a steep annular rim around a *flat*
floor. The rim carries all the gradient; the floor and the surrounding brow carry none. With
the old negative strength the rim was carved in hardest while the floor stayed put, leaving
the socket floor standing proud of its own rim — a ring-shaped moat with the eyeball popping
out of it. Modelling an idealised socket at the old `r_tessDisplace -0.25`, the floor ended up
**0.034 world units prouder than its own rim wall**. `r_tessMinEdge` (whose internal comment
read *"anti eye-bulge"*) was a prior attempt to paper over this by gating small triangles out
of tessellation entirely.

**Not the cause:** `dudeTessPN` was cleared. It matches Vlachos et al. 2001 §2.1 exactly, is
plane-reproducing, and is **invariant to the sign of the corner normals** (every term is
`dot(d, ni) * ni`), so it cannot push a socket outward. It is also byte-identical across all
eight `.tesc`/`.tese` pairs and the two mirrors in `Model_md5.cpp`.

**Fix.** Displace by a real **signed** height, `(h - 0.5) * r_tessDisplace`, from a per-bump-stage
image built by `R_CreateTessHeightImage` ([Image_program.cpp](../neo/renderer/Image_program.cpp)):

1. normally, a height **integrated** out of the **combined normal map** by `R_NormalMapToHeightMap`,
   the Poisson solver (`lap(H) = div(slope)`, Jacobi) the parallax path already ships — standard
   gradient-field reconstruction: Frankot & Chellappa, *IEEE TPAMI* 10(4), 1988; survey in
   Queau, Durou & Aujol, arXiv:1709.05940;
2. the **authored `_h`** only when the normal was generated from a height map *alone*
   (a lone `heightmap( _h, N )` with no `_local`), where re-integrating would be a lossy
   round trip of that same `_h`.

This is the same source rule the parallax path uses, and picking it wrong matters: an `_h`
inside `addnormals( _local, heightmap( _h, N ) )` is only a **coarse secondary layer**. On the
stock skeleton's skull the `_h` is nearly featureless (std 6.8/255, deepest pockets 0.06 below
the flat level) while the integrated height carries **2.7× the variation and 3.3× deeper
pockets** (std 18.4, 0.21). Driving displacement from the `_h` there barely moves anything —
which is exactly why the first cut of this fix left the eye sockets still bulging.

Both are re-centred so **0.5 is the flat level**, per the re-centring step in NVIDIA's
"Generating displacement from normal map for use in 3D games" (SIGGRAPH 2011 Talks) — without
it each material carries a different DC bias and inflates or deflates the whole model.

Two details that are easy to get wrong, and were measured rather than assumed:

- **Median, not mean, as the flat level.** A character height map is a UV *atlas* and a large
  fraction is unused filler. On a stock `_h` with 30% black filler the mean moved 38/255 while
  the median moved 2/255 — a mean would shove the entire visible body outward.
- **Authored `_h` keeps its own amplitude.** `heightmap( _h, N )` already encodes an intended
  magnitude; normalizing every material to full range would flatten that distinction and
  amplify subtle maps (2.6× on the skeleton). Only the *integrated* height, being in arbitrary
  units, is normalized. `r_tessDisplace` is the single global amplitude.

This is **not** the parallax height image: that one is `[min,max]`-stretched and high-passed
with a wrap-around blur tuned for *tiling world textures*, which is wrong for a character atlas
(disjoint charts, no wrap continuity). A naive global FFT integration of the skeleton atlas
diverged outright (r = −0.14, ranking inverted), which is why the two stay separate images.

**Binding.** Unit **15** in every tess-eval shader, same slot everywhere so the displaced depth
stays bit-identical and depth-EQUAL holds. Unbound falls back to **mid-grey, not white** — the
shader computes `(h - 0.5)`, so a white dummy would push every tessellated surface out at full
strength. `RB_RHI_BindTessHeight` is called at every tess draw site with `tess` false as well as
true, because `rhiVkUnits[]` persists between draws and a tessellated draw that inherited the
previous surface's height map would displace differently from the prepass and vanish.


## The iris is a decal, not an eyeball *(2026-09-25)*

**Symptom.** Character eyes clipping, at any `r_tessDisplace` including 0.

**What the asset actually is.** `r_tessDebug` identified the character
(`h2.md5mesh`, face skin drawn as `oldscihead02` via a skin remap), and its eye material is:

```
models/characters/common/righthead02
{
    translucent
    noshadows
    deform eyeBall
    sort decal

    { blend filter   map models/characters/common/green.tga }
}
```

It is **not an eyeball**. It is a translucent filter-blend **decal** — an iris that tints the
eye white *painted into the face texture* — and `deform eyeBall` slides it so the iris tracks
the player. It is a 7-vertex card, 0.3 × 1.0 world units, whose rim sits **0.008 units** off
the face skin.

**Why this breaks under tessellation.** PN interpolates its corners but bulges the surface
*between* them, by up to ~0.1 units on a face — more than ten times that 0.008 gap. The face
crosses the card, and the iris is occluded or z-fights.

A decal on a **separate mesh cannot follow the deformation**: PN evaluates a patch from its
own corners and normals, so subdividing the card produces the card's curve, not the face's.
Two meshes only stay glued together if the same function deforms both.

**Fix.** Lift the card clear instead. `R_EyeballDeform` already computes `dir`, pointing from
the eye origin to its focus — straight out of the eye — so the vertices are offset along it by
`r_tessEyeOffset` (default 0.035, tuned in-game — the worst-case bulge is ~0.1, but the
iris sits where the face moves far less). The texcoord projection keeps
using the original position, so the iris does not slide on the eye. Gated on `r_tessellation`
and a backend with tessellation stages, so it is bit-for-bit vanilla otherwise.

### What was tried first, and why it is all a dead end

Everything below attacked the *shape of the face* and is reverted. They are recorded because
each one is individually reasonable and rules out a whole family of approaches:

| approach | result |
|---|---|
| per-vertex PN mask, distance ramp around frozen parts | rim movement 0.067 → 0.007; needed a 1.5u radius, froze 49–64% of the face |
| damp inward normal motion only | wrong: with no clearance there is no safe direction — outward lifts the lid off the card as visibly as inward sinks it |
| damp inward + tangential | tangential is as large as inward (0.102 vs 0.107) and slides the lid margin sideways |
| pin whole triangles touching a frozen part | the only rule that reaches **0.000** at the rim — and it freezes the eyes, nose and mouth, which is the part of a face worth tessellating |
| `r_tessEyes`: tessellate the eye too | inert. `MC_TRANSLUCENT` and no lit stage both reject it from the opaque passes, correctly. And PN on its own two triangles would not follow the face anyway |
| curvature-based cavity detection | a uniform-Laplacian measure called 83% of a head concave, with no separation between sockets and cheeks |

Two facts worth keeping, both established by measurement:

- **Faces are closed at the eyes.** Every head skin has exactly one hole, the neck. The extra
  loops that appear around the eyes on betruger/campbell/swann are **UV seams** — weld
  coincident positions before counting boundary edges.
- **95% of the eye card's edges are below `r_tessMinEdge`** (0.72), a gate tuned specifically
  to keep eyeballs flat.


## Phase 1 — pipeline plumbing  *(planned)*

Make the Vulkan backend *able* to build a tessellation pipeline variant; no visual change yet.

1. **Device feature.** Query `tessellationShader` (and `maxTessellationGenerationLevel`,
   `maxTessellationPatchSize`) at device-select; enable it only when present. Absent → the
   whole feature disables gracefully (cvar clamps to 0).
2. **Shader module table.** Extend the per-shader record (currently `vert` + `frag`,
   [`VulkanBackend.cpp:2393`](../neo/renderer/rhi/vk/VulkanBackend.cpp)) to optionally carry
   `tesc` + `tese` modules, loaded from `shaders/spv/<name>.tesc.spv` / `.tese.spv` when they
   exist.
3. **Offline compile.** Extend [`compile_spv.py`](../neo/shaders/compile_spv.py) so its suffix
   filter accepts `.tesc`/`.tese` (glslang detects the stage from the suffix; the
   `invariant gl_Position` injection stays vertex-only). Targets `vulkan1.4` like the rest.
4. **Pipeline creation.** When a shader has tess modules: add the two stages, attach a
   `VkPipelineTessellationStateCreateInfo` (`patchControlPoints = 3`), and force input-assembly
   topology to `VK_PRIMITIVE_TOPOLOGY_PATCH_LIST`. Add **one pipeline-key bit** for the tess
   variant so cached flat/patch pipelines don't collide.
5. **Descriptors.** Bind the bump map into the **tessellation-eval** stage's descriptor flags
   (displacement samples it in the TES).

**Key files:** [`VulkanBackend.cpp`](../neo/renderer/rhi/vk/VulkanBackend.cpp) (module table,
`CreateShaderModule` loader, pipeline builder, key), [`compile_spv.py`](../neo/shaders/compile_spv.py),
[`RHI.h`](../neo/renderer/rhi/RHI.h) (any new pipeline-desc field).

## Phase 2 — shaders  *(planned)*

1. **`interaction.tesc`** — compute the per-edge/inner tess factor. Screen-space edge-length
   LOD, clamped to `r_tessLevel` and `maxTessellationGenerationLevel`, faded out past
   `r_tessMaxDist`. **Deterministic** so zfill matches.
2. **`interaction.tese`** — PN-triangle position (cubic Bézier from the 3 corner positions +
   normals) and quadratic normal; re-interpolate + renormalize tangent/bitangent; optional
   `#define`-gated displacement sampling the bump-derived height along the interpolated normal,
   scaled by `r_tessDisplace`.
3. **`zfill` tess variant** — the *same* control/eval logic (shared include) so the depth
   prepass produces identical positions. Depth-only, no lighting.

Reuse the existing Vulkan shader prelude ([`prelude.vk.glsl`](../neo/shaders/prelude.vk.glsl)).

## Phase 3 — routing + controls  *(planned)*

1. **Classification.** Tag enemy/prop interaction surfaces (via
   [`MaterialIR`](../neo/renderer/rhi/MaterialIR.h) / entity parms) and route **only** those
   through the tess pipeline; world/BSP geometry stays flat.
2. **Cvars** (in [`RenderSystem_init.cpp`](../neo/renderer/RenderSystem_init.cpp)):
   - `r_tessellation` — master on/off (default `0`).
   - `r_tessLevel` — subdivision cap / slider (e.g. `1`–`8`).
   - `r_tessDisplace` — displacement strength `0..1` (`0` = PN smoothing only).
   - `r_tessMaxDist` — distance beyond which tess factor falls to 1 (LOD/perf guard).
3. **UI.** Slider in the Enhancements tab
   ([`Dhewm3SettingsMenu.cpp`](../neo/framework/Dhewm3SettingsMenu.cpp), `enhancementOptions[]`).
   Wire into a Vulkan-only **Ultra Nightmare** preset tier (name reserved for Vulkan-only tiers).

---

## Risks / open questions

- **Depth-equal prepass (critical).** Covered above — the single thing that silently breaks the
  feature if the zfill pass isn't tessellated identically. Prototype this first.
- **Cost scales per visible monster × tess factor**, re-run every frame on CPU-skinned md5
  geometry. `r_tessLevel` + `r_tessMaxDist` are the throttle; profile with `r_gl3GpuTime`'s
  Vulkan equivalent.
- **Shadow silhouette mismatch** (stencil shadows from base mesh) — accepted for v1; tessellating
  shadow volumes is a possible follow-up.
- **Perforated/alpha-tested surfaces** in the prepass — verify the tess variant still honours the
  coverage the depth prepass seals ([`RhiWorld.cpp:2410`](../neo/renderer/rhi/RhiWorld.cpp)).

## Suggested first step

Prototype **props-only PN, no displacement**, with `zfill` + `interaction` sharing the tess
pair, as a fast visual + depth-equal sanity check before extending to md5 enemies and the
displacement layer.

---

## Status

- **Phase 1 (pipeline plumbing)** — **built.** `tessellationShader` feature gated
  (`haveTessellation`); `ShaderRec` carries optional `tesc`/`tese`, loaded when
  `shaders/spv/<name>.tesc.spv` + `.tese.spv` exist; descriptor set layouts include
  the tess stages; `PipelineDesc::tessellate` drives a patch-list +
  `VkPipelineTessellationStateCreateInfo` variant on its own pipeline-key bit.
- **Phase 2 (shaders) — built (PN + normal-map displacement).** `tess.glsl`
  (PN-triangle eval + crack-free per-edge factor + `dudeTessDisplace`).
  `interaction` / `ambientlight` / `zfill` each got a `.tesc` + `.tese`; their `.vert`
  emit model-space pos+normal (and a bump texcoord) for the PN net. The tese linearly
  interpolates the varyings (matches the flat rasterizer) and recomputes `gl_Position`
  (`invariant`). **Displacement:** each tese pushes the PN position along the
  interpolated geometric normal by `r_tessDisplace` × `(h - 0.5)`, with `h` a **signed**
  height sampled from the material's baked tess height map on **unit 15**, using
  `textureLod(...,0)` so it's derivative-free and identical across passes. Every pass that
  can tessellate binds that same image for that surface (`RB_RHI_TessHeightImage`), so the
  prepass and the lit passes still agree bit-for-bit. `r_tessDisplace 0` = pure PN smoothing.
- **Phase 3 (controls) — built.** `r_tessellation` (0) / `r_tessLevel` (5) /
  `r_tessMinEdge` (0.1) / `r_tessMaxDist` (160) / `r_tessDisplace` (0.10) /
  `r_tessEyeOffset` (0.035) / `r_tessDebug` (0). `RB_RHI_TessellateSurf`
  routes by **asset path** — only `models/characters/` and `models/monsters/` (real skinned
  actors); worldspawn BSP, all `models/mapobjects/` props, view-model, translucent, GUI,
  and the named facial sub-meshes are excluded. Emissive: only **purely** emissive surfaces
  (no lit stage) are excluded — a lit monster that also has a glow/FX blend stage (e.g. the
  imp's conditional "burning corpse" stages over its bump/diffuse/specular) still tessellates. **ImGui**: Enhancements tab →
  "Tessellation (only Vulkan)" = on/off + Level + Displacement (+ Distance); Debugging tab →
  Min Triangle Size + "Log Tessellated Materials" (`r_tessDebug`, prints `name (dm=… idx=…)`
  once each). **Quality presets** (`enhancementPresets[]`): tessellation on from **High** up;
  displacement (`-0.25`) from **Ultra** up. `r_tessDisplace` default is **-0.25** (so a
  hand-enabled toggle displaces; the lower preset tiers pin it to 0).

Branch: `feat/vulkan-tessellation`.

**Verified so far (2026-08-04):** clean build; Vulkan init validation-clean; a full
intro-map load with `r_vkValidation 1` + `r_tessellation 1` `r_tessLevel 8` runs to a
clean shutdown with only the pre-existing benign "attribute not consumed" warnings —
no VUID errors, no pipeline-creation failure, no crash. **Visual verification (does it
smooth silhouettes; winding/cull correct; PN hard-edge cracks; any depth-EQUAL
dropouts on lit surfaces) is still pending — needs an in-engine look.**

### Verified visually (2026-08-04, mars_city1)
- PN smoothing works — low-poly blockiness gone on NPCs/props at the default level.
- **TES winding `cw` is correct** — no inside-out/culling issues.
- **Emissive/GUI dropout found + fixed:** monitors, the info kiosk GUI and emissive
  panels rendered dark and shimmered when tessellated. Cause: those surfaces are
  sealed at the PN-displaced depth by the tessellated prepass but **redrawn flat** by
  their own depth-EQUAL pass (`RB_RHI_RenderShaderStages` ambient/emissive stages, and
  the GUI pass), which isn't tessellated → the flat redraw failed depth-EQUAL. Fix:
  `RB_RHI_TessellateSurf` now excludes any material with a GUI or an `SL_AMBIENT`
  stage; only pure lit surfaces (interaction stages) tessellate.

### Hard-surface inflation + eye-bulge fix (2026-08-04)
- **Static props ballooned.** PN assumes vertex normals encode curvature; hard-surface
  props (file cabinets, crates, chairs) carry lighting-smoothed normals on flat panels, so
  PN inflated them like balloons. This is inherent PN behaviour, not a shader bug. First fix
  gated on `IsDynamicModel() != DM_STATIC`, but a knocked-over moveable becomes a dynamic AF
  ragdoll and leaked it (`chairs/chair3`). Final fix: **gate by asset path** — only
  `models/characters/` and `models/monsters/` tessellate; every `models/mapobjects/` prop is
  excluded regardless of model state.
- **Face-skin distortion.** On heads that bake the eyes into the head-*skin* mesh (e.g.
  `scientist/head02/oldscihead02`), PN distorts the eye-socket/nose region — and the ears you
  want smoothed share that one material, so it can't be name-gated. Handled with the size
  gate instead: `r_tessMinEdge` default **0.72** leaves the dense head detail flat while
  coarse body/limb triangles smooth. Slider lives in the Debugging tab for tuning.
- **NPC eyes bulged** through the lids — the eyeball is a tiny high-curvature cluster,
  the same PN over-inflation in miniature. An offset-clamp relative to edge length did
  *not* isolate it (the eye offset isn't large relative to its own small edges). Fix
  instead: an **absolute minimum edge length** — `dudeTessEdgeFactor` returns factor 1
  for any edge shorter than `r_tessMinEdge` model-space units (default 4), so fine dense
  clusters (eyeballs, detailed features) render as the original flat mesh while big
  low-poly silhouette triangles still subdivide. Crack-free (per shared edge) and
  identical `u_tessParms.w` across all three passes, so depth-EQUAL holds. Tune
  `r_tessMinEdge` **up** (6/8/12) if eyes still bulge, **down** if faces under-smooth.
- **Facial small-bits excluded by name.** The size gate alone couldn't isolate the eyes
  without also flattening other fine detail (ears, fingers), so the small convex facial
  sub-meshes are filtered directly in `RB_RHI_TessellateSurf` by material-name substring
  (case-insensitive): **`eye`, `teeth`, `tongue`, `mouth`, `jaw`, `lashes`, and the whole
  `characters/common/` folder**.
  - Monsters + player name them directly (`cacoeye`, `cacodemon_mouth`, `pinky/teeth`,
    `mtongue`, `zjaw01`, `.../eyes`…). The only non-facial `"eye"` hits (`skcubeyellow`,
    hell `eyeskin` walls) are static/world, already excluded upstream.
  - Human NPC eyes/teeth/tongue are the shared `models/characters/common/` materials
    (`left*`/`right*` eyes, `teeth*`, `tongue`) — all facial bits, no body geometry.
  - `"lashes"` (not `"lash"`) is used so it doesn't match the commando's muzzle flash
    (`mflash`).
  The head *skin* (ears) is a separate material and still tessellates. With this,
  `r_tessMinEdge` can stay low (default **0.66**) to catch ears/fingers while the facial
  bits stay put.

### Rigid headgear excluded + main-character heads included (2026-08-04)
Ground-truthed with `r_tessDebug 1` + `condump` (the log now prints
`material  <-  model` so a surface can be traced to its `.md5mesh`):
- **Rigid headgear** — helmets, goggles/visors, eyeglasses — is hard, thin, near-flat
  shell geometry. PN balloons it and inward displacement cracks the visor/lens open (the
  security guard's goggles broke visibly). It's not organic and gains nothing from
  tessellation, so these material substrings join the skip list: **`gog`** (security
  guard headgear under the regsec skin, `.../security/gog`), **`zsechead`** (the security
  head *shell* itself — `zsecurity/zsechead2`/`zsechead3`, shared by the living guard and
  the zombie-sec; the zsec zombie *body* is `dsecurity`/`zsheild`, not `zsechead`, so it
  still smooths), **`marsec`** (the mars-sec mask), **`helmet`** (`sarge2/helmet`…),
  **`glasses`** (`scientist/head02/glasses2` + its `glasses2_fx` lens pass). `zsgogs`/
  `zsgogs2` also match `gog`. None collide with a body/face material.
- **Main-character heads now tessellate.** NPC heads live under
  `models/md5/characters/npcs/heads/` (matched by `characters/`), but the hero def_heads
  (Betruger, Campbell, Swann, Sarge, player) live under `models/md5/heads/` — which the
  model-path gate missed. Added **`heads/`** to the gate; every `.md5mesh` whose path
  contains `heads/` is a character/zombie head (no props/world geometry), so it's safe.

### Cinematic actors tessellate; unlit skins keep their normals (2026-08-14)
Two bugs kept the **RoE intro (erebus1) cutscene cast** — Dr. McNeil and the helmetless
soldier — flat while a background scientist a few feet away tessellated correctly:
- **Cinematic actors were gated out.** Their meshes live under `models/md5/cinematics/intro/`
  (`mcneil.md5mesh`, `marine.md5mesh`), which the model-path gate deliberately excluded
  (that folder also holds cinematic *scenery* — rocks, walls, clouds — and weapon props
  that must stay flat). But a cinematic **actor** wears a real character/monster **material**
  (`models/characters/mcneil/body`, `.../male_npc/soldier/soldier`, `models/monsters/…`),
  which scenery/props never do. So a `cinematics/` mesh is now admitted **iff** its material
  is a `models/characters/` or `models/monsters/` skin (`cinematicActor` in
  `RB_RHI_TessellateSurf`). The intro cast tessellates; the rocks stay flat.
- **Unlit character sub-meshes lost their normals.** The PN tese reads the per-vertex
  normal; with deferred tangents (`r_useDeferredTangents 1`, default) `R_DeriveTangents` is
  put off to `R_CreateAmbientCache`, which only runs it for materials that
  `ReceivesLighting()`. An **unlit** character material (a cinematic/ambient skin, or a
  `hair`/fx sub-mesh) then reached the tessellator with the `Clear()`ed **zero** normal — PN
  collapsed to flat linear and displacement (along a zero normal) vanished, so the surface
  subdivided but looked identical to the base mesh (and `r_tessDisplace` did nothing).
  Confirmed live: the head `hair` logged `ReceivesLighting=0`, vertex-normal magnitude
  `0.000`. Fixed in `idMD5Mesh::UpdateSurface`: when tessellation is active on Vulkan,
  derive tangents unconditionally (not gated on lighting) so every tessellated surface has
  real corner normals. Cheap — MD5 carries `dominantTris`, so it takes the unsmoothed path.

### SSAO normal prepass tessellates too (2026-08-04)
SSAO (default `r_ssaoNormalBuffer 1`) reads per-pixel normals from a dedicated
**normal-prepass G-buffer** (`RB_RHI_NormalPrepass`, shader `gbuffer`). That pass drew
flat geometry, so on a tessellated character SSAO evaluated occlusion with the *depth* of
the rounded silhouette (`currentDepthImage` already tessellates) but the *normals* of the
faceted mesh — leaving faint polygonal AO hugging the old edges. Fixed by tessellating the
prepass identically: `gbuffer.vert` emits model-space pos/normal; new `gbuffer.tesc`/
`.tese` PN-subdivide + displace (same `tess.glsl` helpers, same bump on unit 0 with the
matching bump matrix, so displacement is bit-identical to `zfill.tese`) and barycentrically
interpolate the view-space tangent frame + texcoords for the fragment normal. Only active
when `r_ssao` + `r_ssaoNormalBuffer` + tessellation are all on. Inspect with `r_ssaoDebug 3`
(the normal buffer should read rounded, not faceted).

### Blood-overlay decals follow the mesh (2026-08-04)
`idRenderModelOverlay` blood decals are added to the monster's model as their own
(translucent) surfaces. They're routed through a **PN tess variant of the `generic`
blend shader** (`generic.tesc`/`.tese`; `RB_RHI_TessellateSurf(surf, /*forBlendPass*/true)`
in the blended stage draw, gated on the entity's **model path** so decals-on-monsters
count as monster geometry). Overlay verts are memset to zero and never got a normal, so
PN produced `normalize(0) = NaN` and the decal vanished — fixed in
[`ModelOverlay.cpp`](../neo/renderer/ModelOverlay.cpp) by copying the base vertex's
normal/tangents onto the overlay vertex. Decals now PN-follow the base (they carry no
bump, so they ride the silhouette but not the displacement — polygon offset hides the
small residual). Classifier gates on `models/md5/monsters/` `models/md5/characters/`
(the md5 file paths) via the `monsters/` / `characters/` substrings.

### Seam welding (2026-08-04) — `r_tessWeldSeams` — **DELETED 2026-09-25**

> Removed, with its `R_WeldSeamNormals` (`tr_trisurf.cpp`) and `r_tessWeldThreshold`. It had been
> superseded long before by the bake-time weld in `idMD5Mesh::BuildGpuSkinData` (see
> [gpu-offload-plan.md](gpu-offload-plan.md), "TBN source"), but the cvars, the function and a
> Graphics-tab checkbox + slider were all left behind — and **nothing ever called the function**,
> so the toggle had done literally nothing since the day the bake weld landed.
>
> Two lessons worth keeping. The bake weld is strictly stronger: welding the *bind* normals means
> coincident verts share a weight run and therefore stay bit-identical at **every** pose, where a
> per-frame weld only fixed the pose it ran on and was silently overwritten whenever GPU skinning
> was on. And its dot-product gate rejected exactly the pairs that crack — the measured offender
> was 49.54°, just past the 45° a 0.7 gate allows — which is why the surviving welds have **no**
> angle gate.

### UV-seam displacement pinning (2026-08-09) — unconditional
The residual noted above turned out not to be small: it is what opens the visible gaps around
hands and shoulders. `dudeTessDisplace` reads its pseudo-height **at the vertex UV**, and a UV
seam is by definition a pair of position-coincident verts carrying *deliberately different*
texcoords. Measured on `imp.md5mesh`: **396 of 891 source verts (44%) sit on a coincident group,
and the UV distance inside a group is 0.36 median / 1.62 max** — the two halves of a seam sample
opposite ends of the atlas. They were never going to agree on a height, so they displace by
different amounts and separate. Welding the bind normals ([gpu-offload-plan.md](gpu-offload-plan.md))
fixed the *direction* the halves move in; nothing fixed the *distance*.

Fix: a per-vertex seam mask. `idMD5Mesh::StampTessSeamMask` writes 0 into `color[3]` for every
vertex of a `dupVerts` pair and 255 elsewhere; the vertex stages forward it as `var_ModelNormal.w`
(the varying was already tess-only, so no new attribute, no new stream, no RHI change), the tesc
passes it through, and each tese interpolates it barycentrically and scales `relief` by it. Both
halves of a seam therefore displace by exactly 0 and stay welded, while displacement ramps back to
full one triangle in. Mirror-seam verts need nothing — `UpdateSurface` replicates them by copying
the whole source vertex, texcoord included, so they already sample the same texel.

**Correction (2026-09-25): that last sentence was the intent, not the behaviour.** `dupVerts` is not
just the UV splits. `R_DuplicateMirroredVertexes` splits every mirror-seam vert but leaves the sil
indexes pointing at the original (its own header says *"Silindexes are unchanged by this"*), so the
`R_CreateDupVerts` pass that runs straight after records each mirror **copy** as a dupVert paired
with its original — and the stamp zeroed both. Every mirrored character was therefore pinned to zero
displacement along its whole centreline: measured **100% of the mirror verts** on betruger /
playerhead / scihead02, forming one exactly-coplanar curve (y-spread 0.000 on betruger) that runs
crown → forehead → nose → chin across the head's full extent.

The stamp now tests the actual condition — *do the two coincident verts disagree on UV?* — instead of
dupVerts membership. A mirror copy has no `st` yet when the stamp runs (the replication that fills it
comes later), so it resolves through `mirroredVerts` to the texcoord it will carry. Bit-identical
texcoords mean the identical texel and therefore the identical height, so such a pair provably cannot
pull apart. Share of source verts pinned, before → after: **imp 49.5% → 44.4%, betruger head 16.9% →
5.3%, player head 13.6% → 0%, scientist head02 40.4% → 0%.** Bodies barely move, because their pinning
really is UV charts; heads go to zero, because on a head essentially every dupVerts pair *was* the
mirror centreline. This matters more since `r_tessMinEdge` dropped to 0.1 and faces tessellate ~100%
instead of ~52%.

Note this was **not** the "line down the middle of the face" — `r_tessDisplace 0` leaves that line
unchanged, and `dudeTessDisplace` is the mask's only consumer. See the elimination ledger for that
separate, older artifact.

The mask must be identical in every pass or depth-EQUAL breaks, so all seven displacing chains
(`zfill` / `interaction` / `ambientlight` / `gbuffer` / `fog` / `shadow_sm` / `shadow_sm_cube`)
carry it; `generic.{vert,tesc,tese}` is left alone because the blend pass never displaced.

**Fidelity:** costs relief in a band around every UV seam, and at 44% seam verts that band is not
narrow. Shipped with no dial regardless — a partial pin leaves a proportionally smaller gap, which
is still a gap, so the only useful setting is the one that closes it; `r_tessDisplace 0` remains
the way to opt out of displacement entirely. The alpha byte is free on md5 base surfaces: verts are `Clear()`ed to colour 0, so vertex colour
would render them black, and no stock character material uses it (every `vertexColor` /
`inverseVertexColor` stage is world/terrain blending, a projected `DECAL_MACRO`, or an additive
spawn effect). RGB is untouched.

### Known prototype limitations (Phase 2+ follow-ups)
- **Static props excluded** (PN is wrong for hard-surface geometry). A curvature-aware
  scheme could re-admit rounded props but won't save boxes — deferred; opt-in later.
- **GUI / emissive / blend surfaces excluded** (they draw flat in a non-tessellated pass).
- **Displacement across a boundary between two separate md5 meshes** (e.g. a `def_head` neck)
  is still unpinned — `dupVerts` only relates verts inside one `deformInfo`. Would need a
  model-level position hash across meshes; unmeasured, and the single-mesh imp doesn't hit it.
- **Stencil-shadow silhouettes** come from the un-tessellated base mesh, for stencil-only lights
  only (shadow-mapped lights now tessellate — see below). Architecturally unfixable in stencil.

### Fog surfaces now tessellate (2026-08-07)
`RB_RHI_FogChain`'s interaction chains run at `DEPTHFUNC_EQUAL`, so a tessellated model's fog was
depth-rejected against the tessellated zfill depth → the model rendered un-fogged (dark silhouette
in fog). Fixed by giving the fog pass its own `fog.tesc/.tese` mirroring zfill (bit-identical
`invariant gl_Position`); the frustum-volume fill pass never tessellates. See
[arb-parity-checklist.md](arb-parity-checklist.md).

### Tessellated shadow maps (2026-08-07)
The 2D (`RB_RHI_ShadowCasterChain`) and cube (`RB_RHI_ShadowCasterChainCube`) shadow-map caster
passes now tessellate. They already streamed the full `idDrawVert` (`VL_DRAWVERT`) — same data as
zfill — so the fix was the established three-line pattern (`RB_RHI_TessellateSurf` +
`RB_RHI_SetTessParms` + `RB_RHI_TessBumpForZfill`, bump on unit 1) plus `shadow_sm{,_cube}.tesc/.tese`
reusing `tess.glsl`. The caster's displaced surface coincides with the receiver's lit surface by
construction (same global tess params + bump). The cube tese keeps `var_LightVec` a *vector* so
per-fragment radial `length()` stays exact. Fixes low-poly shadows for shadow-mapped lights on both
2D and cube. Inert with `r_tessellation` off and on GL3.

The **receiver** (`interaction.tese`) was also updated: it now recomputes the light-space projective
quantities (falloff depth, cookie/shadow UV, cube light-vector) from the *displaced* position instead
of barycentric-interpolating the flat values, so the receiver's shadow reference matches the displaced
caster — otherwise the caster-displaced/receiver-flat asymmetry reintroduces self-shadow acne.

**Flashlight routing fix.** The player flashlight is a narrow projected spot with `flashRadius 400`
(`weapon_flashlight.def`), which tripped the `r_shadowMapStencilRadius` default (255) "oversize → stencil"
cutoff — a rule meant for giant omni sun-lights. So the flashlight cast a *stencil* (un-tessellatable,
low-poly) shadow while every other projected light was shadow-mapped. Exempted the flashlight from the
oversize cutoff (`RhiWorld.cpp`, `!ictx.lightIsFlashlight`) so it takes the 2D-map path and its shadows
tessellate. Side effect: the flashlight shadow is now a soft shadow-map (with `r_shadowMapFlashlightBias`)
instead of a hard stencil edge — consistent with all other shadow-mapped lights.

## Roadmap — "deform once, draw everywhere" (the elegant architecture)

The current design **re-runs** PN + displacement in every pass that needs the deformed geometry
(zfill, interaction, ambient, gbuffer, fog, blend-decal, and now the two shadow-map passes). Each is
a `DEPTHFUNC_EQUAL`/shared-parms site that must stay bit-for-bit in lockstep — fragile (the fog and
shadow passes were both silently low-poly until patched), and it does the deform N times per model.

The stronger architecture is **deform once per frame per model, then every pass draws that one
buffer** with a plain vertex shader — one source of truth, shadows and all passes consistent for
free, and the per-pass replication (and its depth-EQUAL fragility) retired entirely. It also does
the deform *once* on the GPU instead of N times, which is the CPU/GPU-offload direction the engine
wants.

**Chosen mechanism: compute-shader tessellation into a per-frame device-local buffer.** A compute
shader reads the post-skinning `idDrawVert` ambientCache as an SSBO, runs the same PN + displacement
math, and writes an expanded (indexed) displaced vertex+index buffer; every pass then draws it via
`RB_RHI_StreamAmbient` handing back the deform buffer instead of the raw ambientCache. Compute is
Khronos's endorsed replacement for transform feedback and is the natural foundation for the broader
GPU-offload roadmap (GPU skinning, GPU culling, GPU shadow-volume extrusion all reuse the same
compute + SSBO + barrier plumbing).

**Prerequisite — now satisfied.** The RHI was deliberately draw-only when this roadmap was written,
but the **compute lane it needed already shipped** for GPU skinning (docs/gpu-offload-plan.md Phase 1
`cf18e615` / Phase 2): `CreateComputeShader`, `ComputeArgs`/`Dispatch`/`DispatchSync`, `ReadBuffer`,
`BU_STORAGE`, and a device-side `BU_SKIN` (STORAGE|VERTEX) buffer written by a compute kernel and
drawn as a vertex buffer — plus the `COMPUTE→VERTEX` barrier. GPU skinning proves the exact
bake-once/dispatch-per-frame/readback-validate pattern this feature reuses. The only remaining
algorithmic cost is re-deriving the crack-free PN topology in a kernel, which the bake below does.

Transform feedback (`VK_EXT_transform_feedback`) was the deprecated stepping-stone alternative; it is
now moot — the compute lane exists, so the destination design is built directly.

### B-1 — bake + headless validator (built, validate-only, no draw)

Branch `feat/deform-once-compute-tess`. Opt-in `r_tessDeform` (default 0, Vulkan only) + a dev
validator `r_tessDeformTest`. The fixed-function `.tesc/.tese` path is untouched and remains the
fallback. `idMD5Mesh::BuildTessTopology` bakes, at load, a static uniform-level subdivision per mesh:
per generated vertex a barycentric coord + interpolated UV-seam mask (`tessBarySeam`), the 3
source-corner output-vert indices its PN control net reads (`tessSrcTri`), and a CPU-sampled
displacement relief scalar (`tessHeight`, bump blue channel at the interpolated bump UV, seam-scaled),
plus an expanded 32-bit index list (`tessExpandIndexes`, for B-2). A compute kernel
(`cs_md5tessdeform`, `dudeTessPN` + geometric normal + displacement ported bit-identically from
`tess.glsl`) evaluates the deformed vertex; `TessDeformValidate` (once/sec under `r_tessDeformTest`)
`DispatchSync`es it into both a `BU_STORAGE` and a `BU_SKIN` buffer, reads them back, and diffs each
against a CPU reference of the *same* math at the *same* baked bary coords, plus a `BU_SKIN`-vs-`BU_STORAGE`
diff. **This is kernel-correctness only** (GPU vs a CPU port of the same math), not fidelity vs the
hardware tessellator; the visual verdict is B-2's.

Two deliberate design choices, both departures worth stating:

- **Uniform-all subdivision — no per-triangle `r_tessMinEdge` gate.** Every source triangle subdivides
  at the same level `L`, so a shared edge gets `L+1` coincident points from both sides and PN evaluates
  the identical cubic there (edge control points depend only on the two shared endpoints) — **provably
  crack-free**. A per-triangle min-edge gate (subdivide-vs-flat) is *not* crack-free: a subdivided
  triangle sharing a *short* edge with a flattened neighbour T-junctions on that edge (the runtime
  dodges this only because it gates per-*edge*, which a uniform grid can't represent). `r_tessMinEdge`
  therefore stays a fixed-function-path control; the eye/dense-cluster over-inflation it guarded is
  already handled by the classifier's name/path exclusions.
- **Displacement height: baked on the GPU (2026-11-10), CPU as the fallback.** At first the compute
  descriptor set was storage-only (no sampler reachable by a dispatch), so the per-vertex relief was sampled
  from the height map on the CPU at bake (`R_LoadImageProgram`, decode/seam-scale exactly as
  `dudeTessDisplace`) and uploaded as a storage buffer - decoding the image again for every mesh. The compute
  set now has two combined-image-sampler bindings (8-9, `ComputeArgs::images`), and `md5tessbake.comp` bakes
  the per-vertex data on the GPU: one thread per generated vertex, its barycentric in closed form from its
  index (uniform grid, row-major), the corners from the mesh's triangles, the seam mask interpolated, and the
  relief `textureLod( heightMap, uv, 0 ).r - 0.5` - exactly how the fixed-function tessellation samples it,
  from the `_tessHeight` image the renderer already uploaded. It runs on a mesh's first deform, in the frame's
  compute window ahead of the deform jobs (`RB_RHI_FlushTessJobs`), into GPU-only buffers, rebuilding its
  inputs from the texcoords, seam mask and triangles: no CPU arrays (they stayed in RAM for every mesh for
  the whole level), no CPU decode, and a renderer restart simply re-bakes. A height image not uploaded yet
  postpones the bake (fixed-function tessellation meanwhile, which loads it). The expanded index list is
  still built on the CPU (integer arithmetic). The CPU bake stays the fallback (no Vulkan, or the kernel
  missing), queued during a level load and filled on worker threads with each height image decoded once
  (`R_MD5_FlushTessBakes`). The level follows `r_tessLevel` live: a change re-bakes the mesh on its next
  deform (not in a frame where another entity's deform job already read its buffers), so the translucent
  decals the fixed-function passes tessellate on the body (Quake 4's armor badges) stay on it; the Graphics
  slider stores whole levels. The bump matrix is treated as identity (character bumps carry none), so the bump
  UV is the interpolated source `st`. Background: the uniform barycentric grids of NVIDIA's displaced
  micro-meshes (whose HeightmapRTX sample also bakes from a heightmap in a compute shader); the adaptive
  variant (Khoury, Dupuy & Riccio, "Adaptive GPU Tessellation with Compute Shaders", GPU Zen 2, 2019) needs
  recursive key decoding instead.

**Fidelity note:** uniform integer `L` == `equal_spacing`, bit-identical to the shipping
`fractional_odd_spacing` only for **odd** `L` (default `r_tessLevel` 5 is odd). Even `L` shifts the
vertex distribution and drops the smooth LOD slide-in; adaptive/screen-space LOD is out of scope for
this milestone. The bake was load-time (needs the bind pose), so `r_tessDeformTest` had to be set before
the map loads, and an `r_tessLevel` change needed a reload (since 2026-11-10 it re-bakes live, see below).

### B-2 — draw substitution (built, awaiting visual verdict)

Per frame, each classifier-approved tessellated surface is deformed once into a per-surface expanded
`BU_SKIN` vertex buffer (`tessDeformVB`) + a 32-bit `BU_INDEX` buffer (`tessDeformIB`); then **every**
pass that draws it binds those instead of the base geometry and draws **flat** (`pd.tessellate=false`,
expanded index count). The fixed-function `.tesc/.tese` path stays intact as the fallback.

- **Dispatch** (`Model_md5.cpp` `UpdateSurface`): `RB_RHI_AddTessJob` once/surface/frame; the source is
  `gpuSkinVB` when GPU skinning is on (GPU-resident, ordered by the skin dispatch's trailing
  `COMPUTE→COMPUTE` barrier — `RB_RHI_FlushTessJobs` runs right after `RB_RHI_FlushSkinJobs`), else a
  per-frame `R_FrameAlloc` snapshot of the CPU-skinned verts (with current-pose tangents) uploaded by
  the flush. Output/index buffers are (re)allocated on vert-count change; alloc failure tears down and
  **falls back to fixed-function tess** (graceful degrade).
- **Draw** (`RhiWorld.cpp`): `RB_RHI_TessOrDeform(surf, tri, useDeform)` returns the fixed-function
  `tess` bool and sets `useDeform` = classifier-approved **and** deformed. All 7 monster-drawing passes
  (interaction, ambient, zfill, gbuffer/SSAO-normal, 2D + cube shadow-map casters, fog, blend-light)
  bind the deform buffer + expanded count when `useDeform`, so depth-EQUAL holds by construction (one
  buffer, every pass). Classifier-excluded surfaces (eyes/teeth/headgear/facial/viewmodel/world) draw
  **base** geometry — deform never inflates what fixed-function tess correctly skips.
- **Ownership**: `tessDeformVB/IB` mirror `gpuSkinVB` exactly — `R_CreateLightTris` copies the owner's
  handles into every per-light interaction surface, and only the owner (`ambientSurface==NULL`) frees
  them (`tr_trisurf.cpp`).

**Shading-varying contract (user decision, Option A):** the flat vertex shader recomputes the
tangent-space light/half/view vectors at the true displaced vertex, where fixed-function tess
barycentric-interpolates the flat-corner values. Positions / projective / shadow terms still match
exactly (depth-EQUAL and shadows hold); only the lit-vector *evaluation* differs — an accepted, opt-in
fidelity delta (arguably more correct).

**v1 limitations (follow-ups):** the output buffer is **host-visible `BU_SKIN`** (the proven skinning
memory type) — a fully-deformed enemy at `r_tessLevel 5` is ~10 MB across its meshes, so several
enemies pressure the small ~246 MB BAR heap; **device-local** output + a per-frame budget is the next
step (exhaustion degrades gracefully to fixed-function). Bounds are **not** inflated by `r_tessDisplace`
(default `-0.25` carves inward, so the base bounds conservatively cover the displaced silhouette; a
positive displace would want a `|r_tessDisplace|` expansion). Deform is dispatched for classifier-
excluded meshes too (drawn base — minor wasted compute). `r_tessLevel` change needs a map reload.

Adversarial review: B-1 = 1/10 confirmed (CPU-ref precision, fixed); B-2 = 0/5 confirmed. Visual A/B on
a tessellated monster (imp) with `r_tessDeform 1` is the shipping verdict.

### B-2 follow-up fixes (built, awaiting verdict)

User A/B on an imp surfaced two gaps, both fixed:

- **Blood-decal clipping.** An `idRenderModelOverlay` blood decal copies its normals straight off the
  base mesh's CPU `tri->verts` (`ModelOverlay.cpp`), which were **unwelded**, while the body deforms
  from `gpuSkinVB` whose bind normals are **seam-welded** (`BuildGpuSkinData`). So the decal's PN
  silhouette and the body's diverged at seams (worst on the head after a headshot) and the body poked
  through. Confirmed by the user's A/B: `r_gpuSkinning 0` (body also unwelded) → decal correct but model
  seams open; `r_gpuSkinning 1` → no seams but decal clips. Fixed in two parts:
  1. **Union-find weld** of `tri->verts` normals (bind-weld groups, no angle gate, 1e-12 guard, normal
     only) — closed the coincident-seam-split share (~60% of the clip, user-confirmed).
  2. **Exact LBS reconstruction** (the residual ~40%): the weld operates on *geometry-derived*
     (`R_DeriveTangents`) normals, but the body's `gpuSkinVB` normal is an *LBS of the welded bind
     normal* — the two drift a few degrees at multi-joint seams, and `dudeTessPN` bends the surface by
     corner normals only, re-opening a partial clip. So when `r_gpuSkinning` is on, `UpdateSurface` now
     reconstructs on the CPU the *identical* LBS normal the GPU kernel (`MD5_SKIN_SRC`) writes into
     `gpuSkinVB` — walking `skinExpandLocalTBN`/`skinExpandWeights`/`skinWeightStart` with `entJoints`
     (`jrot = idJointMat::operator*(vec3)`, joint index `= skinExpandWDesc/12`) — and stores it in
     `tri->verts.normal`, so the decal copies the exact normal the body carries. The union-find weld
     stays as the fallback for the `r_tessDeform`-without-`gpuSkinning` CPU-deform path.
  Both are no-ops on the drawn body (it draws `gpuSkinVB`, not `tri->verts`) and on the always-on CPU
  consumers (culling/shadow/bounds read xyz only); only the decal copy + the unused ambient cache change.
  `R_DeriveTangents` runs first so `R_CreateAmbientCache` can't re-derive over the written normals.
  Separately, `RB_RHI_RenderShaderPasses` dropped stage-level `privatePolygonOffset` (a real RHI gap that
  affected the *burning-corpse dissolve*, not this live decal which uses material-level `MF_POLYGONOFFSET`)
  — closed: the per-stage offset is now applied in the depth prepasses AND the stage pass, which is what
  confines the ember to the receding edge ([burn-away-ember.md](burn-away-ember.md)).

  **Accepted final residual (user-verified ~99% covered).** After both parts the decal tracks the body
  through animation; the remaining ~1% is the **displacement** gap — the decal carries no bump map so
  `generic.tese` PN-follows the body silhouette but does not apply the normal-map displacement the body
  gets, leaving a hair of clip where displacement pushes the surface off the PN silhouette. This is
  inherent (present in the fixed-function tess path too) and hidden by polygon offset in most spots.
  Closing it would require the decal to sample the body's bump and displace too — not worth it for 1% on
  a translucent splat. Left as-is.
- **Imp death ember vanishing.** The burning-corpse glow is an all-additive `SL_AMBIENT` stage at
  `DEPTHFUNC_EQUAL`, drawn by `RB_RHI_RenderShaderPasses` — the one lit-body pass B-2 hadn't converted.
  It drew base/flat geometry against the deformed zfill depth, so every glow fragment failed the EQUAL
  test. Fix: that pass now routes the body through the deform buffer (`useDeform` gated on
  `RB_RHI_TessellateSurf(surf,false)` — **not** the forBlendPass=true call, whose all-additive exclusion
  would reject the glow — plus `tri->tessDeformVB`), matching the sealed depth. The blood decal (separate
  surface, no deform buffer) keeps its own fixed-function `generic.tese` path.
  **Follow-up (2026-09-30):** the "full-body ember" this restored was itself wrong -- stock confines the
  fire to a thin band at the dissolve edge via the fire stage's `privatePolygonOffset`, which the RHI
  prepass never applied. See [burn-away-ember.md](burn-away-ember.md).

Review: 0/5 confirmed on both. **Known remaining gap:** the four per-stage sub-draw helpers in
`RB_RHI_RenderShaderPasses` (custom-ARB / builtin-ARB / texgen / soft-particle) still draw the base
buffer against the deformed depth — harmless for the imp (its glow is a plain generic stage), but a
mod/other material with such an emissive stage on a deformable body would z-fight/drop until they get
the same deform rebind. Follow-up.
