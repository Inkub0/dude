# Prey (2006) on DUDE: recon and plan

Status: **P0 recon done 2026-11-21; the five decisions taken the same day (section 8).** Nothing is
built yet; P1 is next. This document mirrors [quake4-port.md](quake4-port.md): measured facts
first, then the architecture, the phases with their gates, and the decisions.

Sources measured:

- the retail install at `/mnt/linux-data/Games/Prey` (3.4 GB, `base/` + `pb/`; the Lutris prefix at
  `~/Games/prey-2006` only holds Wine and Steam, no game data);
- the Prey SDK from `https://code.idtech.space/human-head/prey-sdk`, cloned to `~/prey-refs/prey-sdk`
  (two commits, "as released 2006-10-09" and "2006-10-13"; the ReadMe calls it the "pure 1.02 code");
- idTech4A++ (`~/quake4-refs/idtech4a`, commit `ce49510`), whose sparse checkout now also holds
  `doom3/neo/prey` and `doom3/neo/humanhead`;
- the Doom 3 GPL release (`git show fb1609f5:neo/...`, this repository's first commit) as the baseline.

## 0. TL;DR

- **The file formats did not drift.** Every world file carries Doom 3's header: `.map` `Version 2`,
  `.proc` `mapProcFile003` (same sections: `model`, `shadowModel`, `interAreaPortals`, `nodes`),
  `.cm` `CM "1.00"`, `.aas*` `DewmAAS "1.07"` with Doom 3's settings keys, `MD5Version 10`. Quake 4
  needed new loaders for all of these; Prey needs none.
- **The engine drifted instead.** Prey's engine is a Human Head fork of an id Tech 4 from before
  Doom 3 1.3 (`GAME_API_VERSION` 7, Doom 3 1.3.1 is 8) with its own additions: game portals in the
  render world, about 20 new vertex deforms, spirit-walk and scope-view visibility, beams, material
  fragment programs with shader levels, renumbered content bits, collision maps appended at run time
  (deathwalk), and a larger sound interface (subtitles, voice ducking, spirit-walk effect).
- **The gameplay is in the SDK.** Wall-walking, gravity switches, portals as gameplay, vehicles and
  shuttles, spirit walk, the spirit bow and the AI all live in the SDK's game code (`src/game` 143,606
  lines + `src/Prey` 95,081 lines). So the long pole is the engine interface the game expects, not
  reverse engineering. There is no BSE-sized runtime to write: Prey uses Doom 3's particles and FX
  plus a beam model.
- **The licence matches Quake 4's.** The SDK EULA allows free, non-commercial mods that only run with
  Prey and ship with the EULA, so the game code goes in its own repository (like `dude-q4`) and the
  engine stays GPL.
- Rough size: **18 to 26 person-weeks** for a playable campaign (section 6), against 22 to 30 planned
  for Quake 4. The engine interface and the renderer additions are the bulk.

## 1. Evidence

### 1.1 The install

| pk4 | Files | Contents |
|---|---|---|
| `pak000` | 3,318 | maps (37), defs, materials (88 `.mtr`), scripts, GUIs, FX, `ppm/` (1,442) |
| `pak001` | 6,270 | `dds/` precompressed textures |
| `pak002` | 5,337 | models: 837 `.lwo`, 604 `.ase`, 99 `.md5mesh`, 1,756 `.md5anim` |
| `pak003` | 4,111 | sound (2,707 `.ogg`, 1,056 `.wav`, 181 `.sndshd`) |
| `pak004` | 3,739 | textures (`.tga`) |
| `pak005`, `pak006`, `pak020` | 141 | patches: strings, GUIs, a few maps and models (`pak020` holds `__MACOSX` junk) |
| `pak040` | 468 | Japanese localisation |
| `pak101` | 1,770 | `dds/` (1.8 GB) |
| `game00`..`game03` | | `gamex86.dll` / `gamex86.so` / Mac bundle, `binary.conf` |

37 maps under `maps/game/`: 27 single-player (deathwalk1-3 are the spirit-world maps loaded next to
a level) and 10 `dm*` multiplayer maps. AAS comes in per-creature sizes (`aas48`, `aas96`, `aas240`,
`aasCreatureX`, `aasDroid`, `aasDroidIndoor`, `aasFodder`, `aasGasbag`, `aasJetpack`), all `1.07`.
`.ppm` files are a binary precompiled-model cache (header `0x0139`, then the model path): every one
of the 1,441 has its source `.lwo` (837) or `.ase` (604) shipped next to it, so the engine can ignore
them and load the source models, as Doom 3 does.

### 1.2 Engine interface drift (SDK headers vs the Doom 3 GPL release, comments stripped)

- **RenderWorld.h**: 13 global shader parms (12), named parms for deforms and distance;
  `DEFORMTYPE_*` (20: scale, sphere, ripple, plant sway, flatten, vibrate, squish, turbulent, rays,
  alpha glow, fatten, melt, pod, death effect, wind blast, pinch point, portal and more); render
  entity fields `declBeam` / `beamNodes`, `onlyVisibleInSpirit` / `onlyInvisibleInSpirit`;
  `forceUpdate` became a bool; a game-portal API: `FindGamePortal`, `RegisterGamePortals`,
  `DrawGamePortals`, `IsGamePortal`, `GetGamePortalSrc/Dst`, `NumGamePortalsInArea`,
  `CheckAreaForPortalSky`, sound portals per area.
- **Material.h**: subviews `SC_PORTAL`, `SC_PORTAL_SKYBOX`; deforms `DFRM_BEAM`, `DFRM_CORONA`,
  `DFRM_JITTER`; `SL_SHADER` stages with 8 vertex and 8 fragment parms (`fragmentParms`); specular
  exponent and brightness per material; stage flags `isGlow`, `isScopeView`, `isShuttleView`,
  `isSpiritWalk` and their negations; material flags `MF_USESDISTANCE`, `MF_LIGHT_WHOLE_MESH`,
  `MF_SKIPCLIP`; 13 entity shader parms.
- **Content bits are renumbered** from bit 16: Doom 3 has `AREAPORTAL` = 20 and `NOCSG` = 21; Prey
  has `FORCEFIELD` 16, `SPIRITBRIDGE` 17, `AREAPORTAL` 18, `NOCSG` 19, `BLOCK_RADIUSDAMAGE` 20,
  `SHOOTABLE` 21, `DEATHVOLUME` 22, `VEHICLECLIP` 23, `OWNER_TO_OWNER` 24, `GAME_PORTAL` 25,
  `SHOOTABLEBYARROW` 26, `HUNTERCLIP` 27. The compiled `.cm` / `.aas` / `.proc` data uses Prey's
  values, so the engine needs them per title (Quake 4 did the same for its shotclip bit).
- **CollisionModel.h**: `AppendMap`, `WillUseAlreadyLoadedCollisionMap` (deathwalk loads its map's
  collision next to the level's), `ContentsName`, optional inlined proc clip models.
- **Model.h**: `IntersectBounds`; render-demo hooks; an optional new mesh-transform path.
- **sound.h**: sound flags `VOICEAMPLITUDE`, `OMNI_WHEN_CLOSE`, `NOREVERB`, `NOPORTALFLOW`;
  subtitles; voice amplitude; local reference sound volume and fades; area location registration;
  `SetSpiritWalkEffect`, `SetVoiceDucker`; device listing; `BeginLevelLoad( reloadingSameMap )`.
- **Game.h**: `prey_main` script entry; `PlayerIsDeathwalking`, time played, `PrintMemInfo`,
  `ANIM_GetAnimFromArgs`; the pre-1.3 network calls (`ServerClientConnect` without guid,
  `ClientPrediction` without `lastPredictFrame`).
- Smaller diffs in `UserInterface.h`, `ListGUI.h`, `DeclManager.h`, `FileSystem.h`, `CVarSystem.h`,
  `CmdSystem.h`, `UsercmdGen.h` and the decl headers; new decls `hhDeclBeam` and `DeclPDA` changes.

### 1.3 Materials

Keywords in Prey's 88 `.mtr` files that Doom 3's parser does not accept (count = uses; names that
are only surface parms or image programs left out):

- `glowStage` (1,945), `fragmentParm` (1,059), `highres` (391), `specularExp` (44);
- shader levels: `shaderLevel1/2/3` (205), `shaderFallback1/2/3` (341), `shaderDemos` (66);
- view filters: `scopeView` (334), `notScopeView`, `shuttleView` (61), `spiritWalk` (31),
  `notSpiritWalk` (15);
- surface types `matter_metal` (1,836), `matter_flesh` (591), `matter_stone`, `matter_glass`,
  `matter_wood`, `matter_altmetal`, `matter_pipe`, `matter_cardboard`, `matter_tile`;
- built-in macros `decal_alphatest_macro` (165), `glass_macro`, `scorch_macro`, `skybox_macro`,
  `overlay_macro` (fixed expansions inside Prey's engine; idTech4A++ reproduces them);
- `skipClip`, `wallWalk`, `forceField`, `directPortal`, `skyboxPortal`, `portalRenderMap`,
  `lightWholeMesh`, `growIn` / `growOut`.

Prey materials carry **two versions** of their lighting: `shaderLevel3` stages draw with Prey's own
ARB programs (`blend shader` + `program skin.vfp` and `fragmentParm`s: subsurface skin, liquids,
membranes), and `shaderFallback` stages are plain Doom 3 `bumpmap` / `diffusemap` / `specularmap`.
The fallback stages are what DUDE's interaction, PBR and RT paths understand, so they are the natural
default (Quake 4 did the same with its GLSL stages). 31 `.vfp` and 7 `.vp` programs ship; on Vulkan
they would go through DUDE's runtime ARB translator, which the Windows build lacks (shaderc gap).

### 1.4 What stays game-side

From the SDK, compiled in the separate repository: player physics with wall-walking and gravity
(`game_gravityswitch`, `physics_*`), game portals as gameplay (`game_portal`, `game_portalframe`),
shuttles and vehicles, spirit walk (`prey_spiritbridge`, `prey_spiritproxy`, `prey_spiritsecret`,
spirit bow), beams (`prey_beam`), AI, weapons, scripts, GUIs' game hooks. The engine only has to
offer the calls the game makes.

## 2. Licensing

- The SDK EULA (`EULA.Development Kit.rtf`) grants the right to make "New Creations" that "shall
  operate only with PREY", to distribute them free of charge to end users, and to copy the SDK free of
  charge with the EULA. No commercial use; no reverse engineering of Prey's binaries.
- Plan: same split as Quake 4 ([quake4-release-licensing.md](quake4-release-licensing.md)): the
  engine work is DUDE's own GPL code; the game library is built from the SDK in its own repository,
  shipped as a separate free download with the EULA, needing the user's retail Prey.
- **openPREY** (`github.com/themuffinator/OpenPREY`, created 2026-02, active: last push
  2026-11-21): a Prey source port on openQ4's engine (Vulkan + OpenGL, Windows / Linux / Steam Deck /
  macOS). Engine GPL-3; its SDK-derived game library (`src/game`, `src/Prey`, `src/preyengine`) stays
  under the SDK EULA in the same repository; it keeps a source provenance inventory
  (`docs/dev/source-provenance.md`, `game-source-provenance.md`). Use it as **inspiration, not a base**
  (user, 2026-11-21: "we can definitely do better"): its `docs/dev/` write-ups are the best written
  description of Prey's engine behaviour and are safe to read (`prey-subviews.md`,
  `prey-screen-effects.md`, `classic-deform-domain-modernization.md`, `retail-prey-decl-audit.md`,
  `retail-script-parity.md`, `material-constant-registers.md`, `retail-audio-reverb.md`,
  `savegame-compatibility-policy.md`); its GPL engine code may be ported with credit where it is
  id-derived or its own work, the same rule as openQ4 for Quake 4. Check a file's provenance entry
  before porting it; anything that reconstructs Prey's closed engine falls under the next bullet.
- idTech4A++'s `humanhead/` and `prey/` trees: check the provenance of each file before reading it
  for more than behaviour. Its engine-side Human Head code (beam model, Prey GUI windows, material
  macros) cannot come from the SDK (the SDK has no engine sources), so it is a reconstruction; treat it
  like Quake 4's decompile-derived code: reference for behaviour, rewritten in our own code.

## 3. Architecture

- **Title profile** (Quake 4's `com_title` mechanism): `com_title prey`, `run-prey.sh` finding the
  install, `prey_main` script entry, Prey's content bits, material keywords and macros, sound flags.
  Every Prey rule is gated on the profile so Doom 3 parsing stays bit-identical (Quake 4 rule).
- **Game interface facades**: the Prey game library is compiled against Prey's headers (API 7 with
  the additions above). As with Quake 4, the engine offers it its own facades and leaves Doom 3's
  frozen ABI alone (dhewm3 1.5.5 mod binaries, game API 9, must still load).
- **Renderer**: Prey deforms in the front end (CPU first, then the deform-once compute path where it
  pays); game portals as a subview kind next to mirrors and portal skies, with the area graph
  extended through them for visibility; spirit/scope/shuttle stage filters; beam render model;
  `shaderFallback` stages by default, `shaderLevel3` programs as an opt-in later.
- **Collision**: per-title content bits; `AppendMap` for deathwalk.
- **Sound**: the added flags and calls on top of DUDE's sound system (subtitles, ducking, spirit-walk
  filter via EFX).
- **GUI**: Prey's window types (`SuperWindow`, `TabContainerWindow`, `TabWindow`, `ButtonWindow`,
  `BackgroundImage`) and `.guifragment` includes.
- **Null game** first (as Quake 4): render every map with dressing before any game code runs.

## 4. Phases, gates, estimates

| # | Phase | Scope | Gate | Est. (person-weeks) |
|---|---|---|---|---|
| P0 | **Recon** | this document | user reads it, takes section 8's decisions | done |
| P1 | **Title profile + boot** | `com_title prey`, `run-prey.sh`, null game, fonts, `default.cfg` | Prey's console and main menu draw on GL3 and VK | 1 |
| P2 | **Decls and materials** | material keywords, macros, shader levels (fallback default), view filters, `hhDeclBeam`, PDA, sound shader flags, `lintDecls` | `lintDecls` reports 0 failures except listed retail quirks; Doom 3 unchanged | 2 |
| P3 | **World and renderer** | content bits, deforms, game portals (render + visibility), portal skybox, spirit visibility, beams, null-game dressing | null game renders all 27 SP maps on GL3 and VK; user screenshots of `roadhouse` and a portal map | 4-6 |
| P4 | **GUI and sound** | Prey window types, `.guifragment`, subtitles, ducking, spirit-walk effect | main menu and HUD GUIs navigable; sound plays with subtitles | 2 |
| P5 | **Game library** | separate repo, build script, facades for API 7 + additions, `AppendMap`, ASAN pass | `roadhouse` playable through to `salvage`: spawn, HUD, weapons, AI, scripts, wall-walk, portals, deathwalk, save and load | 5-7 |
| P6 | **Campaign pass** | per-map issue log, shuttles, spirit puzzles, gravity rooms, bosses, ending | user finishes the campaign on one backend, then the other | 3-4 |
| P7 | **DUDE enhancements** | presets, PBR classes for Prey textures, baked AO, RT on Prey content, FSR2 motion vectors for deforms and portals | per-tier user screenshots; fidelity notes on every new toggle | 1-2 |
| P8 | **Packaging** | Prey game library download, docs, release notes | clean-machine install on Linux and Windows from the README | 1 |
| P9 | Later | multiplayer, `shaderLevel3` programs on all backends, mods | | |

Total P1-P8: **18-26 person-weeks**. P3 (portals) and P5 (game library) carry the risk.

## 5. Risks

- **Game portals** touch visibility, subview rendering, RT (rays through portals), FSR2 history
  (camera jumps through a portal) and sound flow. The RT and temporal passes already needed care for
  Quake 4's portal sky; game portals are the same problem, but visible to the player in motion.
- **Deforms** run per frame on the CPU in Prey; on DUDE they must also feed motion vectors and the
  RT animated BLAS, or the modern paths will smear or show the undeformed mesh.
- **Pre-1.3 game API**: the network calls differ from Doom 3 1.3; single player is unaffected, but
  MP later needs its own facades.
- **`shaderLevel3` look**: the fallback stages are Prey's lower-quality path (no subsurface skin,
  simpler liquids). DUDE's own skin shading and PBR should cover most of it; flag it per the fidelity
  policy.
- **Retail version**: the SDK is 1.02-era code; check the installed patch level against it before P5
  (the `gamex86.dll` in `base/` shows `1.8` / `2.2` version strings, meaning unknown yet).

## 6. Verification

Reuse the Quake 4 harness: `lintDecls`, the null-game map sweep, ASAN runs, Vulkan validation, a
Doom 3 regression smoke on every merge, and the user's play-testing against retail Prey under Wine
(the Lutris prefix) as the look and behaviour reference.

## 7. Provenance

Every count above was measured on 2026-11-21 from the files named at the top: pk4 listings and
headers with `unzip`, header diffs with comments stripped, keyword census over the extracted
`.mtr` files against the keywords `neo/renderer/Material.cpp` accepts. Scratch outputs were not kept.

## 8. Decisions taken (user, 2026-11-21)

1. **One executable** with a title profile (`com_title prey`), as Quake 4.
2. **Game library in a new `dude-prey` repository**, built from the SDK under its EULA, like
   `dude-q4`.
3. **`shaderFallback` stages by default** (they work with PBR, RT and every DUDE path);
   `shaderLevel3` programs later, opt-in (P9), with a fidelity note.
4. **Multiplayer later** (P9), as for Quake 4. Meanwhile engine work must not depend on
   single-player-only call paths (the Quake 4 multiplayer rule).
5. **Reconstructed Human Head engine code** (idTech4A++ `humanhead/`, or any openPREY file whose
   provenance points at Prey's binaries): reference for behaviour only, rewritten in our own code.

Also: **openPREY is inspiration, not a base** (section 2). DUDE keeps its own renderer and
enhancement stack; where openPREY's docs describe retail behaviour, they are a checklist for ours.
