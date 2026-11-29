# PBR materials (roughness / metalness) — design

Design reference for an opt-in **physically based shading path** (GGX specular +
metalness workflow) on the GL 3.3 `opengl3` (RHI) backend. This document is the
**design**; sections graduate to "as-built" as the phases land (see §9 Status). Like
the rest of the enhancement suite it is built on the RHI so it ports to Vulkan rather
than being re-derived.

Like everything in the enhancement suite it is **opt-in and enhancement-gated**
(`R_BackendSupportsEnhancements()` → core profile only; nothing on the legacy ARB2
backend), and **off by default** (`r_pbr 0`). This one deserves the strongest fidelity
flag in the suite so far: an energy-conserving GGX BRDF with Fresnel visibly changes
*every lit surface*, not just adds detail on top. The vanilla LUT/Blinn paths
(`r_shading 0/1`) remain byte-identical and reachable; the Potato preset stays an
exact vanilla frame.

Primary code (built — see §9): BRDF branch in
[`neo/shaders/interaction.frag`](../neo/shaders/interaction.frag), per-draw parameter
fill in [`neo/renderer/rhi/RhiWorld.cpp`](../neo/renderer/rhi/RhiWorld.cpp), per-material
data on `idMaterial` ([`neo/renderer/Material.cpp`](../neo/renderer/Material.cpp),
following the `occlusionmap` pattern), classifier tool under `tools/`
(`pbr_classify.py` + `pbr_make_overrides.py`), cvars in
[`neo/renderer/RenderSystem_init.cpp`](../neo/renderer/RenderSystem_init.cpp), UI in the
Enhancements + Developer tabs and the in-game editor
([`Dhewm3SettingsMenu.cpp`](../neo/framework/Dhewm3SettingsMenu.cpp)).

---

## 1. Why — and why it can't be a straight conversion

The Doom 3 material model gives the interaction pass three inputs: normal map, diffuse
albedo, and an RGB **specular color** map. The specular map answers *"how much light is
reflected"*; a modern roughness map answers *"how blurry is the reflection"*. Those are
different physical properties — chrome, brushed steel, wet mud, and polished marble can
all carry similar specular-map brightness while spanning the whole roughness range.
**There is no unique mathematical conversion** from a Doom 3 specular map to a
roughness/metalness representation (RBDOOM-3-BFG's PBR assets were hand-authored for
exactly this reason).

So this design does **not** try to invent per-texel PBR textures from the originals.
Instead it splits the problem:

1. a **GGX BRDF** in the shader that runs off *scalar* per-material parameters
   (works today, on stock assets, with conservative defaults), and
2. an **offline inference pipeline** that assigns those scalars per material from the
   semantic metadata the assets already carry — producing a *consistent* material set,
   not a physically accurate remaster, while preserving the original artistic intent.
   Original assets stay untouched; the generated table ships as an opt-in overlay.

## 2. What the assets already tell us (measured)

Surveyed `base/pak000.pk4`: **~5,148 material bodies** in the stock `.mtr` set.

- **Declared surface types are sparse but authoritative.** Only ~537 materials declare
  one (`stone` 172, `flesh` 172, `ricochet` 68, `glass` 55, `metal` 26, `cardboard` 19,
  `plastic` 16, `wood` 8, `liquid` 1). Authors only declared a surftype when the
  default didn't fit — so where present it's a **strong override signal**, but it can't
  be the primary classifier.
- **Names/paths are the primary signal.** Material paths
  (`textures/base_wall/cpuwall2b`, `textures/hell/flesh01`), directory categories
  (`metal/`, `rock/`, `skin/`…), and the *texture paths inside the material body*
  (bump/diffuse map names like `rusted_pipe_local`, `steel_grate_d`) carry consistent
  author vocabulary. A token classifier over these should land 90–95% of materials,
  with a hand-written exception list for the rest.
- **The normal maps carry roughness information for free.** The interaction shader
  already exploits mip-shortened (un-renormalized) normals; that same shortening *is*
  a normal-variance signal (Toksvig), usable both offline (per-material statistic) and
  in-shader (per-texel, §4).

## 3. Parameterization — metalness easy, roughness hard

**Metalness is effectively binary** (0 = dielectric: wood/plastic/concrete/skin/cloth;
1 = metal: steel/copper/aluminum) and maps almost directly from the name classifier +
surftype overrides. Expected accuracy: high.

**Roughness is under-determined**, so it's *estimated then clamped to a per-category
plausible range* — the category prior does most of the work; the estimate only places
the material within its band:

**Metalness correction (learned in-game 2026-07-30):** PBR metalness means *bare*
metal at the surface. Painted or coated metal is a **dielectric** — light
interacts with the paint layer, not the steel beneath — and Doom 3's station is
overwhelmingly painted panelling. The first classifier pass marked all of it
metalness 1.0 and the whole world read as gunmetal (and darkened, diffuse being
metalness-killed). Full metalness is reserved for genuinely bare-metal signals
(grates, pipes, machined steel, chrome); painted panelling gets 0.2 (a hint of
scuff-through); rust, itself a dielectric oxide, pulls rusted metal to a 0.4 mix.

| category | metalness | roughness band |
|---|---|---|
| bare steel / chrome / grates / pipes | 1.0 | 0.15–0.35 |
| painted station panelling / coated fixtures | 0.2 | 0.45–0.65 |
| rusted / corroded metal | 0.4 | 0.6–0.9 |
| concrete / stone | 0.0 | 0.8–1.0 |
| plastic / rubber | 0.0 | 0.3–0.6 |
| human heads / faces (`skin`) | 0.0 | 0.40 — tight oily sheen so facial detail pops (user request: Blinn-style face sheen, the firefly clamp preventing burn-out). Detection is **mesh-driven ground truth**: every material referenced by a `models/md5/*head*` `.md5mesh` is skin (unless its declared surftype says gear — helmets stay metal, visors glass), which catches the named cast whose faces live on full character sheets (Betruger, Campbell, Swann, `hsarge`), eyes, teeth, and zombie heads; a head/face name-prefix rule under `models/` backs it up. 83 base / 111 d3xp entries |
| body flesh / hell-growth | 0.0 | 0.5–0.6 |
| glass | 0.0 | 0.0–0.05 |
| wood / cardboard | 0.0 | 0.6–0.9 |
| cloth | 0.0 | 0.7–1.0 |

Estimate inputs, in priority order:

```
material name/path ──► category classifier ──► metalness + roughness band
        surftype ─────┘ (override)                      │
                                                        ▼
diffuse texture (rust hues, wear) ──┐
normal-map variance (Toksvig)  ─────┼──► roughness estimate, clamped to band
specular-map mean luminance  ───────┘
```

Everything is overridable by hand per material (§6).

## 4. Runtime — the GGX branch (Phase A)

New shading path in [`interaction.frag`](../neo/shaders/interaction.frag), selected by
`r_pbr 1` (a master toggle, *not* another `r_shading` value — it changes the data flow,
diffuse energy, and specular-map interpretation, not just the highlight shape):

- **Specular:** Cook-Torrance with **GGX** distribution (α = roughness²),
  **Schlick Fresnel**, and Smith/Schlick-GGX geometry-visibility term.
- **F0:** `mix(vec4(0.04), diffuse.rgb, metalness)` — dielectric base 4%, metals tint
  by albedo. The stock specular map modulates specular *intensity/tint* (it's the only
  per-texel specular data we have) rather than being discarded.
- **Diffuse:** Lambert scaled by `(1 - metalness)` and `(1 - F)` for energy
  conservation.
- **Per-texel roughness (Toksvig), baselined + firefly clamp:** the sampled normal's
  sub-unit length (already preserved — vanilla deliberately doesn't renormalize)
  converts to a variance term that widens GGX α per texel. **Calibration saga
  (in-game A/B, 2026-07-30):** full Toksvig over-widened every highlight — on stock
  DXT5nm assets the variance carries a codec-noise floor (compressed normals decode
  short of unit even at the top mip). A first baseline of 0.5 effectively disabled
  the mechanism, whereupon **white-pixel fireflies** appeared on panel seams and
  grate lips: GGX's peak (~1/α², ≈24× at bare-metal roughness 0.32, plus the
  grazing-angle vis blow-up) is orders of magnitude above the bounded ~2.4× energy
  vanilla Blinn assets were authored against, and edge texels aligning with H clip
  to flat white — exactly the texels Toksvig exists to widen. As built:
  **baseline 0.1** (cancels the codec floor, leaves clean |N| > ~0.91 texels
  untouched, reacts to real seam/edge/mip variance) plus a **firefly clamp**
  `lobe = min(D·vis, 6.0)` (the calibrated dielectric peak ~2.2 at roughness 0.58
  is unaffected; only tight/bare-metal/grazing spikes are bounded). (The A/B ran
  via temporary `r_pbrToksvig`/`r_pbrToksvigBase` debug cvars, folded to constants
  and removed per the trim-debug-cvars policy.)
- **Defaults with no table entry:** metalness 0, roughness `r_pbrRoughness` 0.58
  with `r_pbrSpecScale` 1.66 — calibrated in-game against the enhanced-tier
  Blinn-Phong look (exp 16, `r_specularScale` 1.2) on 2026-07-30. Roughness 0.58
  is also what the analytic `α = √(2/(n+2))` power-to-roughness mapping predicts
  for exp 16; the A/B put the perceptual match between 0.5 and 0.58, and theory
  won the tie. The energy scale moved with the Toksvig tuning (see below): ×3
  matched while near-full Toksvig flattened every lobe; with the final 0.2
  baseline keeping lobes tight, ×1.66 is the confirmed match. Either way the
  physical 4%-F0 dielectric lobe needs boosting against the ×1.2 the Blinn path
  uses — Doom 3's stylized specular is overdriven relative to physical dielectrics.
  Not an exact Blinn match by design — GGX keeps its longer tail and Fresnel
  grazing response. This is the Phase A proving state: dielectric GGX everywhere,
  testable on stock assets before any classifier exists.

Parameter flow: `idMaterial` gains `pbrMetalness` / `pbrRoughness` (occlusionmap-style
non-vanilla fields, inert when off); `RhiWorld.cpp` fills a new `u_pbrParms` vec4 in
`RenderParams` (x = metalness, y = roughness, z = enable, w spare). The UBO tail is
known-good past offset 416, and `u_specularParms` is fully occupied, so a new member is
the clean move.

**HDR pairing (decided): PBR must work correctly with `r_hdr` both on and off** — it
never forces or requires the HDR buffer. On SDR the hot GGX lobe simply clamps at 1.0
per light pass (same clamp vanilla specular already lives with); the look degrades
gracefully, nothing breaks. The existing `max(…, 0.0)` floor in `interaction.frag`
already handles the HDR-target sign issue for any new term added there. HDR remains a
*recommendation* (tooltip note, and presets that enable PBR should enable HDR) because
the >1 highlight energy is what the RGBA16F buffer exists for.

**Relation to `r_shading` (decided):** when `r_pbr 1`, the GGX path **supersedes** the
specular shading model — `r_shading` (LUT/Blinn-Phong) and its tunables
`r_specularScale` / `r_specularExp` are simply not read by the PBR branch. The shader
branches on the PBR enable before the `shadingModel` switch; the cvars keep their
values untouched so switching `r_pbr` back off restores the exact previous look.

## 5. The metals-need-reflections problem (Phase C)

Metalness kills the diffuse lobe — a metal is *defined* by what it reflects — and Doom
3 has near-zero ambient; it's all dynamic lights. Two mitigations, in order:

1. **Phase A safety valve:** the bare-metal category's metalness is set below 1
   (`r_pbrMetalMetalness` 0.8) so metals keep a sliver of diffuse and never go fully
   black between light passes. Under Doom 3's per-light additive model with the GGX
   lobe answering every dynamic light, this reads acceptably in the game's dark
   aesthetic. **(Simplification, 2026-07-31, user request):** this replaced an
   earlier *global* `r_pbrMetalnessMax` clamp that capped every surface's metalness.
   That cross-cutting cap was unnecessary complexity — the metal category now just
   carries a direct sub-1 value like painted/rust carry theirs, and no other
   material is silently clamped. Pinned per-material metalness (table/override/editor)
   now reaches its authored value.

   **Diffuse retention (`r_pbrMetalDiffuse`, added 2026-07-31, user request):**
   the deeper fix for the "metals read dark and off-colour" problem. Physical PBR
   kills the diffuse lobe on metals (`diffuse *= 1 - metal`), moving all the colour
   into reflections stock Doom 3 has no environment to supply — so a metal's
   authored albedo colour mostly disappears. This lever relaxes the kill:
   `diffuse *= 1 - metal·kd` with `kd = 1 - r_pbrMetalDiffuse`, so at retention 0.75
   a metalness-0.8 surface keeps ~80% of its painted colour while the metallic
   specular (F0 = albedo) still rides on top — the colour then shows up *twice*
   (retained diffuse + specular tint) and reads convincingly metallic without going
   dark. Deliberately energy-relaxed (non-physical); `kd`/`r_pbrMetalDiffuse` ride
   the new `u_pbrParms2.x` slot, default retention 0.75. Slider: "Metal Color
   Retention" (Developer tab + the editor's Categories → Bare Metal).
2. **Phase C — environment specular.** Investigation killed the original sketch:
   the "ambient cubemap" is a 2×2 cube encoding a *constant direction vector*
   (a normalization-cubemap substitute), not environment colors — **stock Doom 3
   has no environment image content to reflect anywhere**. Phase C therefore
   splits:
   - **C.1 — light-glow environment floor (built 2026-07-30):** approximate the
     environment a metal reflects as the current light's own energy arriving
     omnidirectionally: `spec += F0 · metalness · r_pbrEnvScale · (1 − rough/2)`
     inside the interaction branch, riding the shared `light × color` combine so
     it scales with the light's projection, falloff and shadow — metals glow
     near lights and still go dark in darkness, preserving the game's aesthetic.
     `r_pbrEnvScale` (default 0.3, `u_occlusionParms.w`, Developer-tab "Metal
     Environment Glow" slider). With it up, `r_pbrMetalMetalness` can rise toward 1.
   - **C.2 — screen-space reflections (v1 built 2026-07-30, docs/ssr.md):** the
     real feature. `r_ssr` (default off): the SSAO normal g-buffer gains a second
     MRT attachment carrying each surface's resolved roughness/metalness (same
     priority chain as the lit path, shared `RB_RHI_ResolvePbrMaterial`), and an
     additive fullscreen pass at the translucent split point marches
     `_currentDepth` along the per-pixel reflection ray and composites the
     `_currentRender` scene copy weighted by Schlick Fresnel × gloss — mirrored
     fixtures on the ceramic floors, corridors reflected in bare metal. v1 was
     sharp-only; **C.2.1 is now complete: resolution scale (`r_ssrResScale`),
     Hi-Z traversal (`r_ssrHiZ`), temporal accumulation (`r_ssrTemporal`, on by
     default) and glossy roughness-blur (`r_ssrGlossy`, built 2026-08-12 — a reflection
     mip pyramid sampled at a roughness-proportional LOD; default off pending A/B then
     Ultra+).** Roughness now blurs the reflection, not just dims it; `r_ssrMaxRoughness`
     still gates the cutoff. The rough/metal MRT now
     also rides the merged SSAO depth prepass when that path is on. Works with
     `r_pbr` and `r_hdr` each on or off. Full design, cvar table and limitations:
     docs/ssr.md.

## 6. Offline pipeline — classifier + table (Phase B)

A standalone script (`tools/pbr_classify.py`) that:

1. parses every `.mtr` in the pk4 search path (materials + surftype + stage texture
   paths);
2. classifies category via token lists over material path, directory, and stage
   texture names, with declared surftype as override;
3. estimates roughness (normal-map variance + specular luminance, computed by reading
   the pk4 textures), clamps to the category band;
4. emits a plain-text table, one line per material:
   `textures/base_wall/cpuwall2b  metal 1.0 0.32`, plus a coverage/confidence report
   for auditing.

**File roles (reorganized 2026-07-31, user request).** The classifier only
*bootstraps* — `pbr_materials.cfg` is now the **main authored config**: the
classifier baseline with the in-game hand-tuning baked into it, and the shippable
artifact. `pbr_overrides.cfg` is a **per-game delta file**, loaded second and
winning on collision — the in-game editor writes here, and it's empty in the base
game (the base tuning lives in `pbr_materials.cfg`). Re-running `pbr_classify.py`
overwrites `pbr_materials.cfg` with a fresh baseline and **discards** the baked
tuning, so the workflow is: bootstrap once → tune in-game (writes overrides) →
**bake** the overrides down into `pbr_materials.cfg` and reset the override to
empty:

```
python3 tools/pbr_bake_inplace.py --dry-run     # what would change
python3 tools/pbr_bake_inplace.py --reset       # bake, verify, reset the dude-folder override file
git commit base/pbr/pbr_materials.cfg -m "pbr: bake the live material overrides of <date> into pbr_materials.cfg"
```

`pbr_bake_inplace.py` edits the table **in place** — an overridden material's row is replaced
where it stands (tagged `# baked from live overrides <date>`), new materials are appended in a
dated section, `@cat` category-default rows are updated in the head block — so the diff *is*
the edit. Nothing is written unless the result is **runtime-identical**: table + overrides and
the baked table alone must parse to the same values under the engine's rules (later row wins,
an override row replaces the whole entry). By default it reads the override file the editor
actually writes, in the dude folder (`~/.local/share/dude/base/pbr/pbr_overrides.cfg`), which
shadows the tracked stub. Don't use `pbr_make_overrides.py --bake` for this: it regenerates and
reformats the whole table and predates the `@cat` rows (it refuses to run when it sees them).

**RoE / mods — one common config, DRY (option 2).** Only `base/` is the shipped
config, and a mod's file search falls back to `base/`, so **RoE keeps no
`pbr_materials.cfg` of its own** — it inherits `base/pbr/pbr_materials.cfg`. Its
**`d3xp/pbr/pbr_game.cfg`** (tracked and shipped since 0.9.10; The Lost Mission reads
it too through `fs_game_base d3xp`) is a **slim delta**: only game-only materials plus
deliberate per-game edits, never a copy of the base table. Regenerate it against
the parent with `tools/pbr_make_overrides.py --parent base/pbr/pbr_materials.cfg
--table <game classifier baseline> --out d3xp/pbr/pbr_game.cfg`, which keeps
an entry only if the parent lacks it *or* it's a genuine edit differing from both
the game's classifier baseline and the parent's value. Fold RoE editor edits into it
with `tools/pbr_bake_inplace.py --table d3xp/pbr/pbr_game.cfg --overrides
<dude folder>/d3xp/pbr/pbr_overrides.cfg --reset`.

*Why a third file (2026-11-19):* until then the RoE delta lived in
`d3xp/pbr/pbr_overrides.cfg`, which was gitignored and never shipped. It could not
simply be shipped under that name either. The editor writes `pbr_overrides.cfg` in
the dude folder, starting from an empty file when none is there, and the VFS loads
only the highest-priority copy of a path. A player's first RoE edit would therefore
have hidden all 413 shipped RoE rows. Shipped data and user edits now use different
file names, so edits only layer on top.

Runtime loads `pbr_materials.cfg` at material-parse time (name-keyed lookup), then
`pbr_game.cfg` if the game has one, then `pbr_overrides.cfg`, each later file winning
on collision. Both share one format — a **superset** of the
original generated columns, one line per material:

```
<material>  <metalness>  <roughness>  <category>  <wetness>  <env>
```

Any numeric column may be `*` (inherit). Unlike the generated table, an override
entry **may still carry a category** — a real class (§6.1: `solidmetal`,
`hollowmetal`, `concrete`, `rock`, `skin`, `glass`, …) makes the line *track its
class's live preset*; `none` (or an absent category) **pins** the
explicit metalness/roughness numbers so a hand-tuned surface always wins. `wetness`
(per-material specular-energy multiplier — the wet/sweat/slime film) and `env`
(per-material metal env-glow multiplier over `r_pbrEnvScale`) are override-only
per-material knobs, `*` = inherit. `tools/pbr_make_overrides.py` emits a *full
snapshot* override (every material, current classification, `wetness`/`env` = `*`)
from the generated table, so the whole set is hand-editable in one file; unedited
lines can be deleted (the generated table still supplies the default). Lines in a
**class** get `*` for metalness/roughness too — those columns are ignored at draw
time (the class preset wins), so writing `*` keeps them from going stale when a preset
changes and matches what the in-game editor writes. Only pinned `none` rows carry
explicit numbers, because those *are* read. (Before §6.1 the long tail — glass, wood,
cloth, cardboard, plastic, liquid — was not a live class and carried its numbers;
every one of those rows held exactly its class default, so they became plain classes
with no visual change.)

**Surfacing the no-bump gap.** With `--root`/`--game`, the generator also appends,
as *commented* ready-to-edit lines, every **lit material the classifier left
unclassified that has no bump map**. These are the real blind spot: Doom 3 omits
the normal map on flat surfaces, so they miss both a table entry *and* any Toksvig
roughness cue and sit on the matte global fallback — even when the surface is
smooth/polished (granite counters, glass). But no-bump is *not* a reliable
"polished" signal on its own: the same set includes flat-matte paper (magazine
pages, post-its) and signage decals, which must stay matte. So they're surfaced
for a human decision, not auto-glossed; the `no bump, spec` flag narrows the list
to the shiny candidates. Bump-mapped unclassified materials render acceptably on
the generic fallback and are left out to keep the list focused. (First pass:
`textures/object/cabinettop_*`/`cabinetside*` hand-tuned to polished dielectric —
metalness 0, roughness 0.30; paper/signage left commented.) Both ship in
an **optional pk4** so the enhanced material set is a separate
opt-in download/generation, and the base game stays untouched; with no table present,
`r_pbr 1` still works on Phase A defaults. Note `fs_savepath` shadows `fs_basepath`
for pk4s (see pk4-savepath notes) — document where the table pk4 must live.

## 7. Per-texel maps — authored sidecar textures (Phase D, built 2026-11-12)

The modder-facing guide is [pbr-texture-maps.md](pbr-texture-maps.md); this section is the design.

A packed texture sitting next to a material's **diffuse map** overrides that material's
table metalness/roughness per texel. No `.mtr` edit: the file's name is the opt-in.

| file | R | G | B | origin |
|---|---|---|---|---|
| `<diffuse>_orm.tga` | AO | roughness | metalness | glTF / Unreal / Substance "ORM" |
| `<diffuse>_rmao.tga` | roughness | metalness | AO | RBDOOM-3-BFG; also what the community `batch_orm.py` writes, despite its name |

**Alpha = parallax height** (optional, both orders; added 2026-11-17): white = top, read in the
diffuse's texture space, with its baked depth in `pbr/height/*.cfg`. Detected by the image's
load-time `alphaVaries` stat; the parallax pass marches it instead of the runtime height field.
Design in [parallax.md](parallax.md) Phase F.

Both orders are accepted because both are in circulation and a swapped file reads as
"metal where it should be rough"; the suffix says which one the author meant. A `foo_d`
diffuse also finds `foo_orm` / `foo_rmao` (same rule as the `_ao` convention). Lookup tries
`.tga`, then `.jpg`, then `.dds` (what `R_LoadImage` falls through for a `.tga` request).

**Runtime** (`R_PbrTextureMap`, RhiWorld.cpp). Resolved once per material and cached
(`reloadPbrTable` clears the cache, so a dropped-in file is picked up without a restart; a
changed file's *pixels* need `reloadImages`, as any texture).

**Loading** (`R_PrecachePbrTextureMaps`, `r_pbrTextureMapPrecache` 1, since 0.9.10). At level load,
with the occlusion map and decal precaches, every material the level parsed is asked for its
sidecar while the image manager is still inside the level load. Until then a sidecar was requested
by the first draw that used its material, which cost twice: a read, decode and upload on the render
path the first time each material came into view, and an image that no level load ever freed,
because the image manager keeps anything first referenced outside a level load for the whole
session (`referencedOutsideLevelLoad`). Every sidecar a session had shown stayed in video memory,
up to the whole pack: about 600 MB for Doom 3's, 770 MB for Quake 4's. Precached, they load on the
parallel loader with the level's textures and the next level frees the ones it does not use. The
pass drops the per-material cache first, so a loose file added since the last level is found
without `reloadPbrTable`. Still lazy: a material first parsed after the load (a late spawn), and
any level loaded with the precache or `image_preload` off.

**Per-texture edits** (`R_PbrSidecarEditsLoad` / `Get` / `Save`, RhiWorld.cpp; since 0.9.10). The
editor's channel edit can be saved as a step in `pbr/edits/<game>.cfg`. Every `pbr/edits/*.cfg` is
read (one file per game folder, so a mod's list adds to the base game's), and so is every
`pbr/edits_baked/*.cfg`, the steps each installed pack contains. Per image and channel the baked
steps are matched from the front; what is left is pending, and `RB_RHI_FillOrmAdjust` applies it
through the same uniforms as the editor's live edit (`u_ormAdj*`, after the global step), so no
shader or uniform block changed. One pending step per image and channel can be previewed; the
editor never writes more. The baker side is in docs/pbr-texture-maps.md.

Loaded `TD_HIGH_QUALITY`
(never block-compressed: DXT would bleed one channel's edges into the others) with the
diffuse stage's wrap mode, since the sidecar tiles with it. It rides **unit 10** in place of
the occlusion map, so no new sampler binding on either backend; `u_ormParms` (appended last
to `RenderParams`, now 1120 bytes) carries x = layout (0 = plain AO map, 1 = ORM, 2 = RMAO)
and y = override roughness/metalness. `dudeUnit10Ao` / `dudeUnit10RoughMetal` in
`renderparms.glsl` do the swizzle.

- **interaction.frag** (r_pbr branch): the texture's roughness/metalness replace
  `u_pbrParms.yx`, sampled with the parallax-offset diffuse UV. The decal metal mask, the
  Toksvig widening and the film path still apply on top. Wetness and env (per material or
  per category) still apply: the texture only replaces the two scalars it carries.
- **AO channel**: with `r_occlusionMaps` on it **replaces** every other occlusion source for
  that surface (explicit `occlusionmap` stage, `_ao` file, generated bake), in the ambient
  and direct terms alike, on world geometry too (the generated bake skips the world BSP; an
  authored map is the author's call). Author white AO if the surface should keep none.
  **Exception, `r_pbrModelBakedAO` 1 (default, "Accurate Model Baked AO" under Baked Occlusion Maps in the Ambient Occlusion & GI group,
  2026-11-19):** on a model (not the static world) that also has its own baked map, that map
  gives the AO and the sidecar only roughness / metalness. A sidecar belongs to a texture, so
  on models its AO is the baked maps averaged over every mesh sharing the texture (or flat white
  where the extractor refused the copy); the baked map is exact per mesh. Parallax never runs off
  the static world, so the sidecar moves to unit 11 (`u_parallaxMap`) and the baked map takes
  unit 10: `u_ormParms.y = 2` (`RB_RHI_ModelAoOverSidecar`, forward and G-buffer paths).
- **gbuffer.frag** (SSR / RT reflections / ReSTIR DI material attachment): the same
  per-texel values, so reflections and the deferred DI shade agree with the forward pass.
  When the albedo capture is off the pass fills the diffuse texture matrix itself
  (`RB_RHI_DiffuseStageMatrix`) so `var_TexCoverage` is the diffuse UV.
- **Not covered**: secondary RT hits (RTGI bounce, RT reflection hit shading) still use
  the per-material scalars; they have no per-texel material fetch.

`r_pbrTextureMaps` (default 1) gates it all. **Fidelity note: none on stock assets** — no
`_orm` / `_rmao` file ships with Doom 3, RoE, LM or Quake 4, so the feature is inert until a
modpack adds them; roughness/metalness only matter under `r_pbr`, AO only under
`r_occlusionMaps`.

**Editor**: `editPbrMaterial` on a surface with a sidecar shows "Material set by texture:"
with the file and its channel order, and greys the Metalness / Roughness sliders (Wetness
and Env glow stay live). With `r_pbrTextureMaps 0` it says the texture is ignored and the
sliders apply.

**Authoring tool**: `tools/pbr_pack_orm.py` packs `<base>_roughness` / `_metallic` / `_ao`
maps into `<base>_orm.tga` (or `--layout rmao`), filling missing channels with constants,
with an optional `--rough-from-spec` starting point. `tools/pbr_extract_maps.py` derives
first-pass sidecars for stock materials straight from the pk4s (roughness from the specular
map, metalness from bright specular on an unsaturated diffuse, gated by the table class and
name tokens, AO from height-field crevices; Quake 4 guides expanded, its darker specular maps
gained 1.47) plus editable per-channel maps and preview sheets. Synthesizing per-texel maps from stock
specular maps *at runtime* stays a non-goal (§1): the spec map has no unique PBR meaning,
which is also what the modders who tried it concluded; it takes a hand pass, especially for
metalness masks.

**Phase D backlog, found during Phase B calibration** — stock assets whose
*material decls* (not the engine) block the PBR treatment; all fixable with a
modpack `.mtr` that redefines them with lit stages, zero engine work:

- **Combat blood splatter** (`textures/decals/splat1–20`, `wallsplat*`,
  `bloodyfilmred`, `bloodspray`, `drip*`, `smear01`, `handprint*`): single-stage
  filter decals with no bump — they never enter the lighting pass, so the flesh
  wetness treatment can't reach them (they do multiply-inherit the gloss of the
  surface beneath). Fix: redefine with a generic blood normal map + the existing
  splat art as diffuse/spec mask. (Curiously `gobdrip` already has full stages —
  use it as the template.)
- **Eyeballs** (`models/characters/common/left*/right*`): unlit translucent
  `deform eyeBall` filter decals — same situation; a lit redefinition would
  enable true flashlight catchlights (the `eyes` category + slider already wait
  for it; currently only teeth respond).
- **Weapon viewmodels** (`models/weapons/*`, currently excluded from the table):
  re-add via a curated per-part pass (the `models/md5/weapons/*.md5mesh` shader
  scan gives ground truth) once Phase C env specular makes metal viewmodels
  viable.

## 8. Cvars and UI

| cvar | default | purpose |
|---|---|---|
| `r_pbr` | 0 | master toggle, GGX path + table lookup |
| `r_pbrRoughness` | 0.58 | fallback roughness (no table entry); Blinn-Phong exp-16 width via `α = √(2/(n+2))`, confirmed by in-game A/B (perceptual match sits between 0.5 and 0.58) |
| `r_pbrSpecScale` | 1.66 | artistic energy scale on the GGX lobe — the PBR counterpart to `r_specularScale` (deliberately not shared with it). **Dielectric-weighted**: fades to 1 as metalness rises, because metal F0 comes from the already-bright albedo and boosting it again blew out bare-metal highlights (grate-floor finding, 2026-07-30). Calibration history: 3 matched the Blinn look while full/near-full Toksvig flattened every lobe; once the 0.2 baseline restored tight peaks, 1.66 became the confirmed perceptual match |
| `r_pbrMetalMetalness` | 0.8 | metalness of the bare-metal category (below 1 keeps a diffuse sliver; no global cap) |
| `r_pbrMetalDiffuse` | 0.75 | metal albedo-colour retention: relaxes the physical diffuse-kill so metals keep their painted colour (1 = keep all, 0 = physical) |
| `r_pbrToksvigBase` | 0.08 | normal-variance baseline before Toksvig widening — the anti-firefly vs highlight-tightness trade (§4). Recalibrated 0.2 → 0.08 in the 2026-08-01 reflection retune: with SSR intensity halved and glass on probes, the softer widening reads right and the extra spike energy is absorbed by the raised firefly clamp |
| `r_pbrFireflyClamp` | 12 | GGX lobe ceiling — spike suppression; also the bounded core skin rides at (§4). Raised 6 → 12 with the 0.08 baseline (same retune): hotter highlight cores, spikes still bounded |
| `r_pbrEnvScale` | 0.3 | Phase C.1 light-glow environment floor for metals |
| `r_pbrTextureMaps` | 1 | Phase D: `<diffuse>_orm` / `_rmao` sidecar textures override the table metalness/roughness per texel, and their AO channel feeds `r_occlusionMaps` (§7). Inert without such files |
| `r_pbrDebugView` | 0 | Debug view of the material attachment over the frame: 1 AO, 2 roughness, 3 metalness, 4 ORM (R AO, G rough, B metal); sidecar values per texel, table values elsewhere. Forces the normal prepass's material attachment while on, and bypasses exposure / eye adaptation / bloom / tonemap / gamma so greys are exact values. `pbrDebugViewNext` cycles; settings menu Debug Views > PBR Material View |
| `r_ssr*` | off | Phase C.2 screen-space reflections — own cvar family, see docs/ssr.md §4 |

**Per-category live values** (same Developer-tab section): each table entry is
tagged with its category column, and for the main classes the values come from
the **per-category defaults table** at draw time — so the Categories grid retunes the
bulk of the game live. This applies to override entries too, **when they carry a
category**: an override line tagged `metal` follows the metal row, one tagged `none` (or
with no category) pins its explicit numbers. The long-tail categories (wood, glass, cloth,
liquid…) map to `none` internally, so they keep their baked table numbers. Per-material
`wetness`/`env` columns are honored when set to a number, else inherit the category row, and
so are `metalness`/`roughness` on a classed row since 2026-11-29 (Prey's rows whose roughness
comes from retail's `specularExp`): a number overrides that one column, `*` tracks the class. The
baker anchors to the same values, and the material editor shows them and keeps them on save
while the material still tracks its class.

### 6.1 One class vocabulary for every title — Quake 4's materialType names (2026-10-28)

Quake 4 declares a gameplay **materialType** (impact decals/sounds) on its materials:
19 types in `q4base` `materials/types/types.mtt`, each with an `rgb` that also colours
the per-pixel "hit" maps (`materialImage`). DUDE's PBR classes now **use those names**,
so a Quake 4 material's declared type and its PBR class read the same, and DUDE's own
classes are kept as **refinements** of a Quake 4 type or for what Quake 4 has no type for:

| group | classes (Quake 4 name / *DUDE addition*) | was (Doom 3 table) |
|---|---|---|
| Metal | solidmetal, hollowmetal, monstermetal, *rust* | metal, metal_painted, —, metal_rust |
| Mineral | concrete, *ceramic*, rock, dirt, sand, gravel | stone (split), ceramic_sheen |
| Organic | flesh, *skin*, *eyes*, *wood*, *cloth*, *cardboard* | same names |
| Synthetic | armor, electronics, plastic, rubber | plastic |
| Glass / liquid | glass, bpglass, water, oil, gelatinousfluid | glass, liquid |

Quake 4's `none` (no decals / no effects) is not emitted as a PBR class; `none` keeps its
DUDE meaning (pinned explicit numbers). **Every class is live** (its own `@cat` preset row,
editable in the Categories grid and selectable in the material editor) — the old 8-live /
long-tail split is gone. Enum: `pbrCategory_t` in `Material.h` (the first nine keep their
values, new ones appended); names, labels and UI groups: `pbrCategoryInfos[]` in
`Material.cpp`, mirrored for the tools by `tools/pbr_classes.py`.

**Migration (zero visual change, verified by resolving every material before/after:
3,488 Doom 3 + 3,884 RoE materials identical).** `metal`→`solidmetal`,
`metal_painted`→`hollowmetal` (station panelling is thin plate — Quake 4's definition),
`ceramic_sheen`→`ceramic`, `metal_rust`→`rust`, `liquid`→`water`; Doom 3's `stone` split
by name into `concrete` (brick, tile, cement, trims, stairs, pillars — and the default),
`rock` (rock/cliff/cave/lava/ice tokens, `textures/rock*`, `caves/cav*`, the rest of
`hell/`), `sand`, `dirt` (only names *starting* dirt/mud — `skpanel11_dirt` is a dirty
panel) and `gravel`, all five seeded from stone's preset. Old names stay accepted as
**aliases** on load (older override files, the user's dude-folder deltas); an old
`@cat stone` row seeds all five split classes. The editor's next save rewrites them
under the new names, and `pbr_bake_inplace.py` canonicalizes on bake.

**Quake 4 table** — `q4base/pbr/pbr_materials.cfg`, generated by
`tools/pbr_classify_q4.py` from the retail pk4s (deterministic; Raven's material guides
expanded first — 5,167 materials, 3,178 lit, 3,131 in scope). Signals, strongest first;
every row's comment names the one that decided it:

| signal | rows | how |
|---|---|---|
| declared `materialType` | 416 | authoritative |
| hit map (`materialImage`) | 336 | per-pixel types.mtt colour histogram, dominant type (grey 128 placeholder and off-palette pixels ignored; a retired brown type → cloth) |
| texture-share | 99 | same diffuse / normal map as a declared or hit-mapped material |
| variant | 50 | `_ut`/`_glow`/`_slime` suffixes, `textures/common_*/c_X` copies, left/right twins |
| name / folder rules | 1,981 | tokens + directory priors (weapons excluded, as in Doom 3) |
| head mesh | 14 | `models/lipsync/marine_head/` meshes (+ skins swapping them) → eyes/teeth |

Refinements on top: declared `flesh` on a head mesh → `skin` (gear words such as helmet
excluded), eye/teeth tokens → `eyes`, rust tokens on metal → `rust`, tile on concrete →
`ceramic`. 2,896 rows classified, 235 listed commented-out (mostly `models/weapons`,
`textures/test`, decals) for hand editing. Retail labelling decides the look: Raven types
most walls `solidmetal` (so do the folder priors that follow its majority — 1,875 rows)
and the marine bodies, fatigues and two helmets `flesh` (blood decals); the Quake 4 table
carries its own `@cat` presets, so those classes tune per title. **Shipping (since 0.9.10):**
`tools/quake4/package-q4.sh` puts it (from git HEAD) in the `dude-q4-<ver>` archive as
`q4base/pbr/pbr_materials.cfg`, not in DUDE's own archive, so a Doom 3 install never gets a
`q4base/` folder. Development install: a copy in the dude folder
(`~/.local/share/dude/q4base/pbr/`) shadows the shipped one, so re-copy it after every bake.

Raven wraps about one diffuse map in eight in `downsize( <image>, <levels> )`. It only marks
that the image may load smaller at lower texture quality, so both the engine's sidecar and AO
lookups (`RB_RHI_PlainImageName`) and the extractor treat it as `<image>`.

### Per-category defaults — a table, not cvars (refactored 2026-08-12)

The per-category values are **no longer individual cvars**. Each category (8 at the time; every class since §6.1) is a
preset of **four** values — `{metalness, roughness, wetness, env}` — held in a table
(`pbrCatDefaults[]` in `Material.cpp`, `R_PbrCategoryDefaults`/`R_PbrSetCategoryDefault`)
and persisted as `@cat <name> m r w e` rows in `pbr/pbr_overrides.cfg` (the dude-folder
delta; later files win, same as material rows). Edited via the **8×4 grid** in the
Developer tab and the material editor's Categories tab (a "Save Category Defaults" button
writes the `@cat` rows). The 14 old per-category cvars (`r_pbrSkinRoughness`,
`r_pbrMetalMetalness`, `r_pbrCeramicMetalness`, …) were **removed**.

Seed defaults (unchanged look from before the refactor):

| category | metalness | roughness | wetness | env | notes |
|---|---|---|---|---|---|
| Bare Metal | 0.8 | 0.32 | 1.0 | 1.0 | grates/pipes/chrome; <1 metalness keeps a diffuse sliver |
| Painted Metal | 0.2 | 0.55 | 1.0 | 1.0 | station panelling bulk |
| Ceramic Sheen | 0.2 | 0.45 | 1.0 | 1.0 | painted floors + washroom tile; light-streak look |
| Rusted Metal | 0.4 | 0.78 | 1.0 | 1.0 | named rust/oxid/corro/dirty/stain |
| Stone/Concrete | 0.0 | 0.90 | 1.0 | 1.0 | rock/concrete/brick/plaster |
| Skin (faces) | 0.0 | 0.40 | 1.0 | 1.0 | tight oily face sheen (firefly clamp caps the core) |
| Eyes/Teeth | 0.0 | 0.15 | 1.0 | 1.0 | cornea/enamel catchlights; stock eyeballs unlit → teeth only (Phase D) |
| Flesh/Gore | 0.0 | 0.55 | 1.0 | 1.0 | flesh/blood/gib; organic spec fallback binds diffuse when spec is black |

**wetness** = a specular-energy multiplier (the sweat/water/slime/gore film; **not**
metalness — metallic organics tint like bronze). **env** = a multiplier over the global
`r_pbrEnvScale`. Both default to a neutral 1.0. For uniformity every category exposes all
four, but **env only does anything on metals** (`F0·metal·envScale`) and metalness on the
organic categories is a bronze-skin dial — available but near-inert where not physical.

Weapons caveat: `models/weapons/*` is deliberately **excluded from the table**
(no entries at all) — the viewmodel is the closest, most-stared-at surface in
the game, mostly painted/polymer, and the early bare-metal prior read badly
with no environment reflections at point-blank view. Weapons render on the
global dielectric fallback until Phase C makes metal viewmodels viable
(barrels/receivers would then be natural env-specular showcases).

Rust caveat: the asset vocabulary is sparse (~29 named-rust materials in base) —
most of Doom 3's rusty *look* is painted into the diffuse art of neutrally-named
panels, so the **Painted Metal** sliders are the mass lever for the grungy-panel
appearance; the Rust sliders drive the explicitly-named set. Getting the truly
rusty panels into the rust category automatically would need the Phase-B.2
diffuse-texture analysis (rust-hue detection) from the original pipeline sketch.

All of the above are live per-draw uniforms, tunable in-game from the
**Developer tab → "PBR Materials (GGX)"** section (sliders + a Reload PBR Table
button); values apply instantly, no `reloadShaders` needed.

(The Phase-A-only `r_pbrMetalness` debug global was removed when the Phase B
table landed, per the trim-debug-cvars policy; per-material metalness now comes
from the table, correctable per material via the override file.)

Console: **`reloadPbrTable`** re-reads both table files and re-applies to every
parsed material — override entries tune live in-game, no restart. Pair with
`r_showSurfaceInfo 1` to read the material name under the crosshair.

**In-game material editor** (`editPbrMaterial`, bind it to a key): traces the
surface under the crosshair (`R_PbrPickCrosshairMaterial`, a `reloadSurface`-style
trace) — **skipping `SS_DECAL` overlays** so grime/scorch decals like
`textures/decals/stainwall` (coplanar with the wall via `polygonOffset`, and not
lit anyway) are ignored and the pick lands on the lit wall behind them; the trace
gained a `skipDecals` flag for this, with a non-skip fallback for standalone
decals — and opens a floating ImGui window with the
material's name, a category dropdown, and metalness/roughness/wetness/env sliders.
**Fork-on-edit model (2026-08-12):** all four sliders are **always editable** (no
greying). When a material tracks a category they're **pre-filled from that category's
live values**; the moment you drag *any* of them the material **auto-detaches to
"none (pinned)"**, snapshotting the other three so the look is preserved — only that
one material forks, the rest of the category is untouched. Re-selecting a category in
the dropdown re-attaches it (and re-fills the sliders from that preset). Dragging
previews **live** (`idMaterial::SetPbrLive`, bypassing the table). **Save** writes the
line into `base/pbr/pbr_overrides.cfg` (`R_PbrWriteOverrideLine` → the `fs_savepath`
copy — the dude-folder delta), replacing the material's existing active *or* commented
entry in place, or appending to a "live edits" section, then reloads the table.
**Revert**/close discards unsaved live edits (`ApplyPbrTable` restores the file
values). The window has two tabs: **Material** (the per-material editor above) and
**Categories** — the **8×4 defaults grid** (metalness/roughness/wetness/env per
category) plus Metal Color Retention; a "Save Category Defaults" button writes the
`@cat` rows. Changing a grid cell moves *every* material tagged with that category at
once (they read the table live at draw time), while pinned `none`/custom materials are
untouched.
Window wiring: `D3_ImGuiWin_PbrEditor` in
[`sys_imgui.cpp`](../neo/sys/sys_imgui.cpp); UI + command in
[`Dhewm3SettingsMenu.cpp`](../neo/framework/Dhewm3SettingsMenu.cpp).

Enhancements tab: one "PBR materials" toggle (+ advanced sliders in Developer section).
When it's on, the superseded controls grey out via the existing
`ImGui::BeginDisabled()` pattern (see the AA-quality selector in
[`Dhewm3SettingsMenu.cpp`](../neo/framework/Dhewm3SettingsMenu.cpp)): the "Specular
Shading Model" combo (`r_shading`) plus "Specular Scale" / "Specular Exponent"
(`r_specularScale` / `r_specularExp`) in `enhancementOptions[]`, with a tooltip note
that PBR replaces the specular model. Their values are preserved, not overwritten —
toggling PBR off restores the previous look exactly. The HDR toggle stays independent
(never forced); the PBR tooltip recommends it.

Preset placement (as shipped in `Dhewm3SettingsMenu.cpp`'s preset table): PBR is
**on from High up** (High / Ultra / Nightmare), alongside HDR from Medium up and SSR
from Ultra up — Potato/Low stay a faithful id-render. The calibration is done, so PBR
graduated from "candidate" to a shipped tier. Per trim-debug-cvars policy, the
calibration-only cvars were folded once tuned.

## 9. Status

- **Phase A — GGX BRDF branch** (scalar params, Toksvig per-texel roughness, defaults
  on stock assets): **built + extensively in-game A/B-calibrated** (the whole §4/§5
  calibration saga — Toksvig baseline, firefly clamp, spec scale, metal diffuse
  retention — was tuned in the running engine, much of it user-driven). As built:
  GGX branch in `interaction.frag` (Schlick Fresnel, Smith-Schlick-GGX combined
  visibility `G/(4·N·L·N·V)`, Toksvig variance folded into α², π-free convention so
  metalness-0 diffuse matches vanilla brightness exactly). `u_pbrParms` **and** a
  second `u_pbrParms2` vec4 now live in `RenderParams`, which has since grown to
  **928 bytes** (46 vec4 + 3 mat4; `static_assert`-guarded in
  [`RenderParams.h`](../neo/renderer/rhi/RenderParams.h)) as later features added
  members. The Phase-A-only `r_pbrMetalness` debug global has been **removed** (per
  trim-debug-cvars). Enhancements-tab toggle greys the three superseded specular
  controls via `BeginDisabled`, values preserved. Vanilla path only reordered
  (identical multiplication order); GLSL validated both stages.
- **Phase B — classifier + table + overrides**: **built + in-game tuned.** As built:
  `tools/pbr_classify.py` (signals per §6, plus substring-token matching for compound
  names like `sopanel`/`rustpanel`, and `models/mapobjects/<sub>` fixture priors) emits
  `base/pbr/pbr_materials.cfg` (currently **~3,430 active lines** with the in-game
  hand-tuning baked in — see §6). The first cut marked all station panelling metalness
  1.0 — "world of gunmetal", corrected per the §3 painted-metal note. **RoE keeps no
  `pbr_materials.cfg` of its own** — it inherits `base/`'s via the mod file-search
  fallback (§6 DRY decision); there is no `d3xp/pbr/pbr_materials.cfg`. Runtime:
  name-keyed `idHashTable` in `Material.cpp` loads table + `pbr_overrides.cfg` (override
  wins) lazily at first material parse; `idMaterial` carries `pbrMetalness/pbrRoughness`
  (-1 = no entry); the interaction fill uses them with global fallbacks; `reloadPbrTable`
  re-applies live. **Override files are now slim baked deltas** (not the full snapshots):
  `base/pbr/pbr_overrides.cfg` ~141 active lines, `d3xp/pbr/pbr_game.cfg` (was
  `d3xp/pbr/pbr_overrides.cfg` until 2026-11-19) ~413
  (game-only materials + deliberate per-game edits; regenerate/bake per §6).
- **Phase C — environment specular for metals**: C.1 light-glow floor **built**
  (`r_pbrEnvScale`); C.2 screen-space reflections **built** (`r_ssr`, docs/ssr.md),
  now with **C.2.1 fully shipped**: resolution-scale + Hi-Z + temporal accumulation
  (`r_ssrResScale`/`r_ssrHiZ`/`r_ssrTemporal`) **and glossy roughness-blur**
  (`r_ssrGlossy`, built 2026-08-12 on `feat/ssr-glossy`, default off pending A/B →
  Ultra+); the rough/metal MRT can ride the merged SSAO prepass. Together C.1/C.2
  decide the metalness clamp's fate.
- **Phase D — per-texel maps**: **built 2026-11-12** as `<diffuse>_orm` / `_rmao` sidecar
  textures (§7, `r_pbrTextureMaps`), forward + G-buffer paths, editor notice. Not yet
  checked in-game with real assets. The Phase-D backlog of asset-decl blockers in §7 is
  still open.
- **Category-model refactor — built 2026-08-12 on `feat/ssr-glossy`** (pending in-engine
  verify). The 14 per-category cvars were replaced by a per-category **defaults table**
  ({metalness, roughness, wetness, env} × 8, `Material.cpp`), persisted as `@cat` rows in
  the pbr config, edited via an 8×4 grid in the Developer tab + editor Categories tab. The
  editor Material tab became **fork-on-edit** (all sliders live, no greying; editing a
  category material detaches it to a pin). Behaviour-preserving: table seeded with the old
  cvar defaults. Ceramic metalness also decoupled (was borrowing painted). Build clean both
  backends; VK 5750 frames validation-clean, PBR table loads (3431+141).

Sequencing rationale: A first because it's testable immediately and de-risks the BRDF;
B is pure data work that's meaningless until the BRDF it feeds exists; C is the
open-ended piece and benefits from A+B being observable in-game first.
