# Prey (2006) on DUDE: recon and plan

Status: **P0 recon done 2026-11-21; the five decisions taken the same day (section 8). P1 (title
profile + boot, section 3.1) and P2 (decls and materials, sections 3.2-3.7) done 2026-11-21, each one
commit on local master (`a5028288` P1, with the first decl fixes its map runs needed; P2 on top).
User checks: Prey on GL3 and Vulkan to the menu and into `roadhouse` under the null game ("all
good"); Doom 3 and Quake 4 smoke runs after P1; `lintDecls` over Prey with only the listed retail
quirks left (3.7). P3 (world and renderer, 3.8) and P4 (GUI and sound, 3.9) done 2026-11-25 and 2026-11-26,
one squashed commit each (`842ddcda`, `f687be13`). P5 (the game library, 3.10) started 2026-11-26.** This document mirrors [quake4-port.md](quake4-port.md): measured facts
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

37 maps under `maps/game/`: 25 single-player (22 levels; deathwalk1-3 are the spirit-world maps
loaded next to a level) and 12 `dm*` multiplayer maps. AAS comes in per-creature sizes (`aas48`, `aas96`, `aas240`,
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
  values, so the engine needs them per title (Quake 4 did the same for its shotclip bit). Done for what the engine
  reads in P3 step 9 (3.8).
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

### 3.1 P1 as built (2026-11-21)

- **Profile** `GAME_TITLE_PREY` in `neo/framework/GameTitle.cpp`, selected by `+set com_title prey`
  or detected. Human Head kept Doom 3's layout, so most engine-owned asset names are Doom 3's:
  `textures/bigchars` (`materials/gfx.mtr`), `splashScreen` (`guis/assets/loading/loading.tga`),
  `guis/assets/white.tga`, cursor and scrollbar art under `guis/assets/` (no `ui/assets/` copy),
  `fonts` (`fonts/english/fontImage_<pt>.dat`, Doom 3's 20,548-byte format; the GUIs also use
  `fonts/menu` and `fonts/alien`), `guis/map/loading.gui`, per-map `efxs/<map>.efx`, flat decl
  folders, sample names with extensions. Overlay font `fonts/menu` (no `fonts/bank`); no-levelshot
  picture `guis/assets/loading/loading`; full-game files `spherebrain.proc` and
  `keeperfortress.proc`; window icon from `prey.exe` (24-bit, read since 2026-11-29).
- **Three new profile fields**, all `NULL` / unchanged for Doom 3 and Quake 4, because Prey's base
  folder is Doom 3's `base/`:
  - `gameLibrary` `prey` (`prey.so` / `prey.dll`, the future dude-prey library): without it Prey
    would load Doom 3's `base.so`. `fs_game base` also maps to it. With no library, the error says
    to run the null game (no download dialog until dude-prey exists).
  - `userFolder` `prey`: the per-user save and config folders get a `prey/` subfolder
    (`~/.local/share/dude/prey/base/`, `~/.config/dude/prey/base/`, and `.../prey/nullgame/` under
    the null game), so Prey never reads Doom 3's `dude.cfg` or lists its saves. An explicit
    `fs_savepath` / `fs_configpath` and the co-located `<install>/dude` folder are used as they
    are; `dudelog.txt` stays in `~/.local/share/dude/`.
  - `mainScript` `script/prey_main.script` (the SDK's `SCRIPT_DEFAULT`; the entry function
    `prey_main` is game code): the engine compiles no scripts, it only keys the mod-compat
    include dedup on it (Doom 3 `script/doom_main.script`, Quake 4 `scripts/main.script`).
- **Detection**: `probeFile` is now a list, any one matches, and `../` reaches the install folder.
  Prey's: `../prey.exe ../prey.x86 pak101.pk4`. Prey also matches Doom 3's probe
  (`base/pak000.pk4`), so a title sharing Doom 3's base folder wins over Doom 3 when its own
  probe is there. Only `prey.exe` and `pak101.pk4` were seen on a real install; `prey.x86`
  (Icculus' Linux port) is unverified.
- **Doom 3-only rules made explicit** (Prey had been taking Doom 3's side of a "not Quake 4"
  test): gamepad auto-bind (Prey's impulses differ), `com_classicTics` (Prey runs at 60 Hz,
  `USERCMD_HZ`), the HUD-before-PDA savegame rule.
- **New game without an intro** (found in the first gate run: New Game left a black screen
  after `roadhouse` had loaded): after the menu's `startGame`, Doom 3's session shows
  `guis/intro.gui` until that GUI sends `startGame` back. Prey's `intro.gui` is an empty black
  desktop that never does, so its engine went straight into the game. Profile field
  `newGameIntro` (Doom 3 and Quake 4 true, Prey false): Prey exits the menu at once, as the
  intro's own `startGame` would. Prey's skill choice is `gui::wicked` / `gui::casino`, not
  Doom 3's `skill`, so `g_skill` stays 0 (P5).
- **`run-prey.sh`**: `PREYDIR`, then `/mnt/linux-data/Games/Prey`, then Steam libraries
  (`steamapps/common/Prey`; Prey 2017 shares the folder name and is skipped), then GOG / manual
  folders; starts `+set com_title prey +set fs_basepath <install> +set fs_game nullgame`.
- **Boot data checked offline**: every key name in Prey's `default.cfg` is one DUDE knows
  (it binds Prey-only commands, `_attackalt` and `togglehelp`, which only matter when pressed);
  `strings/english001.lang` loads by the language prefix rule; the menu's portal models use plain
  Doom 3 material stages.
- **GUIs, P1 stand-ins (Prey title only)** in `neo/ui/Window.cpp`: Prey's window types
  (`buttonDef` 285 uses, `creditDef` 169, `keyDef` 104, `tabDef` 51, `bindKeyDef` 40,
  `superWindowDef` 37, `tabContainerDef` 14, `splineDef` 1) parse as plain `windowDef`s; event
  blocks a window does not have (`onTabActivate` 80, `onStartup` 11, `onSliderChange` 2,
  `onMaxChars` 1) are skipped whole; an unknown property keeps its whole comma-separated value
  (`margins 25, 25, 7, 0`). Doom 3's parser would read each of these as one-token variables and
  lose its place. Each case is printed once per name (`GUI <file>: Prey ...`).
  `tools/prey/prey_gui_census.py` lists them all offline with idParser's preprocessing
  (`#include` of the 39 `.guifragment` files, `#define` with continued lines, `#if`).
- **What the main menu still lacks (P4)**: the Prey window types' own drawing and behaviour
  (button edge art `leftMat`/`middleMat`/`rightMat` and hover art, `superWindowDef` frames with
  corners and edges, tab containers showing one page, credit scrolling along splines, key-bind
  windows), the skipped events, the script commands `resetCapture` (4 uses) and `inc` (6), and
  `listDef focusColor`. Until then buttons show their text without their art, and every tab page
  of a tab container draws at once.

### 3.2 P2 started: material keywords (2026-11-21)

Found in the first map run (`roadhouse` under the null game drew only a few floating quads):
Doom 3's material parser defaults the whole material on the first keyword it does not know, and
nearly every Prey material has one, usually on its first line (`matter_metal` in 1,799
materials, `glowStage` in 1,026, `decal_alphatest_macro` 163, `scopeView` 363, ...). Census
over all 5,858 Prey materials with `tools/quake4/q4_material_census.py`. Prey title only, in
`neo/renderer/Material.cpp`:

- **Surface types**: `matter_*`, `glass_macro`, `wallwalk`, `forcefield`, `pipe`, `spirit` store
  Prey's own numbers (SDK `surfTypes_t`: Doom 3's first eight, then tile 8, wallwalk 9,
  altmetal 10, forcefield 11, pipe 12, spirit 13), which the Prey game library reads back.
  Their content bits (`CONTENTS_FORCEFIELD`, hunter clip) come with P3's renumbered bits.
- **Macros**: `decal_alphatest_macro` and `scorch_macro` as Doom 3's `DECAL_MACRO`;
  `skybox_macro` = no fragments, opaque, no overlays, no shadows; `overlay_macro` a no-op.
- **Stages**: `shaderLevel1-3` stages dropped and `shaderFallback1-3` kept (decision 3; every
  material pairs level N with fallback N, never two fallback levels; 20 materials have level
  stages only, e.g. `fodder_frozen`, so those extra effects are missing until P9).
  `scopeView`, `shuttleView`, `spiritWalk` stages dropped (views the game library brings, P3/P5);
  `notScopeView`, `notSpiritWalk` kept. `glowStage` stages draw as ordinary stages and again into the
  glow overlay (P5.5, `RB_RHI_PreyGlowOverlay`). `highres`, `specularExp`, `fragmentParm`, `skipClip`, `lightWholeMesh`,
  `hunterClip`, `detail`: parsed past, reported once (`skyboxPortal` drawn since P3 step 2,
  `directPortal` since step 7).
- **Any other unknown keyword, every title**: cvar `decl_skipUnknown` (user, 2026-11-21:
  "All titles, opt-in cvar"; first built as `r_materialSkipUnknown`, widened to every decl parser
  touched here before release). 0 (default) keeps the retail rule: the whole decl is defaulted (a
  material draws nothing). 1 skips the keyword and its values (to the end of the line, and on
  past a trailing comma) and keeps the rest; content retail left blank can then show, a fidelity
  change, hence opt-in. Either way one warning per occurrence names the keyword, the decl, its
  file and line, and what was done ("SKIPPED" / "the WHOLE MATERIAL IS DEFAULTED"). Applies to
  decls parsed after the change (`reloadDecls`). Left in Prey's materials after this pass: 9
  keywords in one material each (test, editor and profiling materials, `animbump_junk`), plus
  the image programs `intensity` and `missiles`.

- **`texgen screen`** (543 stages, 131 of them outside dropped view stages): Doom 3's parser
  rejects it and defaults the material, which blanked every character with a scope-view stage
  (girlfriend, Paul, Ted, the yuppie bodies, eyes, hunters, the rifle). Prey: `TG_SCREEN`, which
  the GL3/Vulkan backend draws.
- **`distance` expression term** (~600 lines in 19 files: near/far stage choices, distance fades,
  coronas, dissolves): Prey's `EXP_REG_DISTANCE`, fed by its renderer through a 13th entity
  shader parm. DUDE cannot add that parm (`renderEntity_t` is frozen by the Doom 3 game
  interface), so `EXP_REG_DISTANCE` is filled from an optional origin `EvaluateRegisters` now
  takes: the entity's origin for surfaces, the light's for lights (as idTech4A++ reconstructs
  it), 0 where no origin is given (RT emissive tables, constant folding). World area surfaces
  measure from the map origin, as an origin-based rule must.
- **An unknown texGen or expression term** blanks a material just as an unknown keyword does;
  both now follow `decl_skipUnknown` with the same warning (skip mode: the texGen is ignored, the
  term reads as 0, an unknown table's `[index]` with it).

### 3.3 Particles (2026-11-21)

Found in the third map run: black squares near `roadhouse`'s slot machine
(`roadhouselightsmoke2`, two `func_emitter`s). 781 of Prey's 783 particle decls start with
`bounds <6 numbers>`, which Doom 3's parser answers with "bad token" and the default particle
(squares of `_default`); an unknown stage keyword does the same less directly (the lexer's error
flag stops the stage, the rest of it then fails at the particle's level). Prey title only, in
`neo/framework/DeclParticle.cpp`:

- `bounds`: read and dropped; DUDE computes the bounds from the stages, as Doom 3 does.
- `lowSkippable 1` (150 stages): read; DUDE draws every stage (Prey leaves these out at low
  particle detail).
- `with <x>` after a value range (`size 5.5 to 26.5 with 0.3`, 192 uses): Prey's random spread
  of that value (`idParticleParm::randomp` in its SDK). Read and ignored for now: adding the field
  would change `idParticleParm`, part of the frozen Doom 3 game interface, so Prey's particles
  are less varied until the spread has a home outside it (fidelity note).
- Unknown keywords, every title: `decl_skipUnknown` as for materials, with the same warning
  (the lexer adds the file and line). Only `particles/examples.prt` (an inline-material test)
  has any left.

### 3.4 Sound shaders and GUI scripts (2026-11-21)

- **Sound shaders**: about 1,300 of Prey's shaders hit a keyword Doom 3's parser rejects, and the
  whole shader then plays the default sound. Prey title only, `neo/sound/snd_shader.cpp`:
  `soundclass` takes Prey's names (SDK `SOUNDCLASS_*`: `SC_VOICEDUCKER` 1, `SC_SPIRIT` 2,
  `SC_VOICE` 3, `SC_MUSIC` 4; 823 uses) and Prey's fifth class (the mixer keeps
  `SOUND_CLASS_SLOTS` 5 internally; the game-facing `SOUND_MAX_CLASSES` stays 4 and Doom 3 /
  Quake 4 shaders are still held to it). `noReverb`, `noPortalFlow`, `omniWhenClose`, `jawFlap`
  read, not acted on yet; `subtitle*` and `bleep` read past (subtitles and profanity bleeps, P4);
  `if (...)` (one shader, unfinished in retail by its own comment) read past, every sample kept.
  Unknown keywords, every title: `decl_skipUnknown`, with the same warning.
- **GUI scripts** (`neo/ui/GuiScript.cpp`, Prey title only): `inc <var> [amount]` (the roadhouse
  card and slot games count bets with it) and `resetCapture <window>` (releases the mouse capture
  under that window, `idWindow::ResetChildCapture`). Elsewhere both stay unknown, as in retail.
- **Shared code**: `framework/DeclLenient.h` (engine-only) holds `decl_skipUnknown` and the
  value skipper the material, particle and sound shader parsers use.
- **Still listed for P4**: the jukebox's `shear 0, "gui::amplitude"` (an expression where Doom 3
  reads a number; the shear stays 0) and the credits' parenthesised values (the credits page).

### 3.5 Null-game dressing (2026-11-21)

Found in the fifth map run (`roadhouse` bathroom: a stall missing, its posters and decals
floating; characters without heads). `neo/nullgame/NullGameDressing.cpp`, Prey title only (the
null game reads `com_title`):

- **`"inline" "1"` statics** (the stall partitions `func_static_566` ... `602`, 8 brushes each):
  Doom 3's dmap merges inline statics into the world and its game hides them, so the dressing
  skipped them. Prey's dmap keeps an `inline 1` static's own `.proc` model, and its game draws
  it as a render entity on the world with a clip model and no game entity
  (`hhGameLocal::InhibitEntitySpawn`); other `inline` values were merged. The dressing now draws
  `inline 1` statics (unless `neverInline`).
- **Heads**: Prey names the head's model in `model_head` (Doom 3: `def_head`), at `head_joint`
  (`neck`) plus `head_offset`, on the body's axis, wearing the body's skin (its SDK's
  `idActor::SetupHead`). All four roadhouse characters resolve; the hunters' heads are part of
  their body mesh. A scaled body's head (Prey's `DEFORMTYPE_SCALE`) sits at the scaled joint and
  wears the same scale (P3 step 5).
- **Head orientation** (sixth run: Chuck's and Dalton's heads faced backwards): Doom 3's and
  Prey's `idActor::Spawn` put the body on its `ik_pose` frame before `SetupHead` binds the head
  to the joint with orientation, so the head turns with the joint from there: head axis =
  (joint on `ik_pose`)^T x (joint on the shown frame) x body axis. The dressing had used the
  body axis alone, which is right only when the shown frame keeps the `ik_pose` neck. Measured
  offline on `dalton.md5mesh`: `rh_idle_chuck` turns the neck 153.7 degrees from `ik_pose`,
  `rh_idle_dalton` 156.5, plain `d_idle` 0.8. Applied to Doom 3's dressing as well (same game
  rule; no change where the shown frame keeps the neck); Quake 4 keeps its joint-orientation rule.
- **Up and down** (P3 step 7, 2026-11-23): Prey's `ParseSpawnArgsToRenderEntity`, which its
  physics axis also comes from, reads `"angle" "-1"` as pointing up and `-2` as down (the
  editor's buttons; pitch -90 / +90), else `pitch`, `angle`, `roll`. The dressing had taken them
  as yaws of -1 and -2 degrees: 175 campaign entities without a `rotation` use them (49
  `func_raindrop`, 53 cilia on floors and ceilings, 34 emitters / fx / smoke, 13
  `trigger_gravityswitch`, 8 portals, 5 `info_null`, 3 alarm lights, 10 others).

### 3.6 P2: beams, deforms, FX (2026-11-21)

From a census of every Prey decl folder against DUDE's parsers (AF, skins and EFX parse clean;
`intensity(` / `missiles(` in the material census were description strings):

- **Beams** (`beams/*.beam`, 4 files, 78 decls): DUDE's own `idDeclBeam`
  (`framework/DeclBeam.{h,cpp}`, engine-only), `DECL_BEAM` appended to the decl enum and
  registered for the Prey title only, so `lintDecls` covers them. Prey's engine keeps the class
  (the SDK has only its header); the grammar is taken from the retail files: `numNodes`,
  `numBeams`, one `<material> { ... }` per beam (at most 8) with `thickness`, `taperEnds`, `flat`,
  `quadOrigin/EndShader`, `quadOrigin/EndSize` and the node commands (`SplineLinearToTarget`,
  `SplineArcToTarget`, `SplineAdd n (v)`, `SplineAddSinTime n (v) (v)`,
  `SplineAddSinTimeScaled n (v) (v)`, `ConvertSplineToNodes`, `NodeLinearToTarget`,
  `NodeElectric (v)`). An offline check of the grammar over all 78 decls found no problem. A
  Prey-only decl type has no retail rule to keep, so an unknown keyword there is always skipped
  with the warning. P5 facade note: Prey's enum puts `DECL_BEAM` after `DECL_PARTICLE`, so its
  `DECL_AF` and later are one higher than Doom 3's.
- **Material deforms** `beam` (63), `corona` (22), `jitter` (9): Doom 3's parser defaults the
  material ("Bad deform type"). Prey: drawn undeformed, two-sided, shadowless until the renderer
  has them (P3), as idTech4A++ does. Every title: an unknown deform follows `decl_skipUnknown`
  with the clear warning.
- **FX**: Prey's `useAxis` (352 uses; how an effect is oriented) and `dontRemoveWhenUnbound` (3)
  are read and not kept: Doom 3's `idFXSingleAction` has no field for them and is part of the
  frozen game interface, so the game library's facade will need them (P5). Unknown FX keywords
  are now named in the warning (retail said "bad token" and read their values as keywords; at the
  decl level it said nothing); `decl_skipUnknown 1` skips their values. Doom 3's and RoE's 69 FX
  files have no unknown keyword, so their logs do not change.
- **Gate**: `lintDecls` in the Prey console (typed, not `+lintDecls`, which skips the menu).

### 3.7 P2 gate: `lintDecls` (2026-11-21)

First run (`./run-prey.sh +lintDecls all +quit`): 13,770 decls over 16 types; failures only in
table (1), material (11) and particle (165); skin, sound, entityDef, model, fx, AF, mapDef and
beam all 0.

- **Particles, 165 -> expected 0**: Prey writes negative values unquoted (`speed -154.000`,
  `distribution sphere 0 -1 -1`). The lexer splits off the sign; Doom 3's value-range rule then
  took `-` for a table name and read the number as a keyword (164 particles), and its value-list
  rule counted `-` as a value of its own (one line over the limit; where a line still fitted, the
  values were shifted silently). Prey title only, both rules now read the sign; an offline
  emulation over all 783 particles leaves no line over its limit and no unreadable value.
- **Retail quirks, listed** (none of these materials appears in any of the 37 maps' `.proc`):
  - table `tabletest` (`materials/shaderdemo.mtr`, a test table);
  - `cjr/portal`, `cjr/portal2` (`portalRenderMap`, developer tests; subviews are P3),
    `shaderdemos/skyboxrendermap` (`skyboxRenderMap`), `shaderdemos/shadowdrawlight`
    (`shadowDraw`), `gui/profilegraph` (`profileMap`, the profiling graph);
  - tables the retail data names but does not ship: `ember1` (`shaderdemos/alphatestwithadditive`,
    `...ignore`), `fireballtable` (`shaderdemos/spectrumdecal`), `cbloodflow`
    (`textures/feedingtower/oozetube2`), `animbump_speed`
    (`textures/organic_trim/chitinwall5trim1anim`);
  - `textures/tech_light/biotech5_trim1_distance_500`, an example material (its comment says so)
    with `bumpforceHighQuality` / `diffuseforceHighQuality` / `specularforceHighQuality` lines
    and no stage braces;
  - FX `fx/explosion` in `fx/obsolete.fx` writes `scale` with commas (warnings only, the FX parses);
    the same file names two Maya `.ma` models the data does not ship.
- **Second run (2026-11-21 15:36): gate passed.** particle 0 failed (781 checked); the only failures
  left are the 11 materials and 1 table listed above; no particle warning remains.

### 3.8 P3 plan and progress (started 2026-11-21)

The campaign is 22 levels (`def/maps.def`, `"singleplayer" "1"`) plus the three `deathwalk`
spirit-world maps loaded next to them: 25 maps (the P0 count of 27 was wrong; the other 12 of the
37 compiled maps are multiplayer). A survey of every entity in the 25 maps, by the spawnclass
Prey's defs give it, sets the order:

1. **Map sweep** - `tools/prey/smoke-maps.sh [vulkan|opengl3] [map ...]`: every map in the null
   game, one run each, logs under `logs/prey-sweep-*`, the title-independent
   `tools/quake4/smoke_summary.py` summary. Done.
2. **Skybox portals** (`func_skybox_portal` / `hhSkybox`, 63 in 16 maps; usually one
   `cameraTarget` per map): the null game puts the portal sky camera on the first visible
   portal's target, and a Prey `skyboxPortal` material (`textures/editor/skyboxportal`, retail
   `blend add _black`) draws the captured sky in screen space instead, opaque and sorted first,
   as RoE's `portal_sky` does: retail draws the sky first and these surfaces keep it while writing
   depth. Built, user check pending (e.g. `lotaa`, `feedingtowera`). Maps whose portals name two
   targets (`feedingtowerb`, `harvestera`, `harvesterb`) get the first one's sky everywhere.
3. **Spirit visibility** in the dressing: `onlyVisibleInSpirit` (61) hidden,
   `onlyInvisibleInSpirit` (22) shown, as outside spirit walk. Built.
4. **Material deforms** `beam`, `corona`, `jitter` (94 materials): CPU deforms beside Doom 3's
   (`tr_deform.cpp`, `DFRM_CORONA` / `DFRM_JITTER` appended). `corona <size>` (22 materials;
   map surfaces in lotaa, lotab, lotad, spherebrain, spindlea, spindleb): each quad becomes a
   view-facing glow, half-size = centre-to-corner distance x 2 x size, pulled toward the viewer by
   up to that much; two-sided, shadowless. `jitter <expr>` (10; the spirit-bridge fade-on in maps):
   not random - the expression's integer (jacobLadder holds 4097, 4098, 4050, ...) is bit flags,
   0x01/0x02 x +-1, 0x04/0x08 y, 0x10/0x20 z, 0x1000 doubles the shift, 0x40/0x80/0x100 stretch
   x/y/z by 1.1. Behaviour as openPREY's renderer implements it (its corona code claims no
   origin, its jitter comment says retail; its beam code says "recovered from PREY.exe"), the code
   DUDE's own (decision 5). `beam` (62 materials, all used by beam decls) moves to step 8: the
   beam render model. Built; user check pending (a corona_i in lotad is a 448-unit quad that
   becomes a ~1,270-unit glow - the size to compare with retail).
5. **Entity deforms** (Prey's `DEFORMTYPE_*` in shader parms 9-11: its game writes `deformType`,
   `deformParm1/2` there, ranges translated as its `SetDeformationOnRenderEntity` does, and a
   `scale` key or the game's `SetDeformation` makes it a scale deform; parm 10 = 0 turns it off).
   The null game now writes them the same way. In the 25 maps: `scale` on 51 entities (props:
   feedingtowerb's 16 light pods at 2x, salvageboss's truck tyres at 2.2x, lotaa's firepit at
   1.25x, ...) plus every actor whose def scales it (`monster_droid` 2x, `monster_droid_indoor`
   0.7x, `monster_wraith` 0.75x, `monster_recharger` 1.8x); ripple (type 4) on 83 shrubs
   (spherebrain, deathwalk1-3); pod (16) on `object_pod` and gasbags; portal (20) on
   `object_portal`; ripple centre (14) on a hidden trigger.
   - **Scale, built** (2026-11-22), on the GPU where the data already lives, nothing per frame on
     the CPU: `R_EntityDeformScale` (Prey only, static meshes and MD5s; Prey's beams, sprites and
     MD3s use parms 8-11 for themselves) sets `idRenderEntityLocal::deformScale` in
     `UpdateEntityDef`. An MD5's joint palette is scaled (all 12 floats of each joint matrix) before
     `InstantiateDynamicModel`, so the CPU position skin (culling, traces) and the GPU skin kernel
     both pose the scaled mesh, weight offsets included; normals are renormalised as before. A
     static mesh is drawn through a per-entity copy scaled once (Quake 4's masked-model path,
     rebuilt only when the scale changes; it then sits in the vertex cache like any static model).
     Culling bounds: a static model's scale with it; an MD5's come from the game, which scales them
     (Prey's `idAnimator::GetBounds`, so the null game does too). Ray tracing keeps one BLAS per
     model and puts the scale in the instance matrix (`R_EntityStaticModelMatrix`; the hit shaders
     normalise `mat3(ObjectToWorld) * n`); the emissive table and the perforated-caster boxes use
     the same matrix. The scale is about the model origin. Prey's SDK scales an actor's bounds
     with `hhUtils::ScaleBounds`, which also moves the box's centre onto the model origin (a
     standing actor's box then reaches below its feet and stops short of its head); the null game
     scales them about the origin, as the mesh. Its `SetupHead` puts a scaled actor's head at the
     scaled joint, which the null game follows. D3/Q4: the scale is always 1, every path unchanged.
   - **Built (2026-11-23): ripple, pod, ripple centre** (`tr_preydeform.cpp`, Prey only). Retail's renderer deformed
     these entities on the CPU when the game re-presented them (its `TwentyHertzCallback` / `SixtyHertzCallback`);
     the meshes are tiny (a bush 67 vertices, a pod 138, a pod wall 116), so DUDE does the same rather than the GPU
     kernel planned below: an entity whose shader parm 9 holds 4, 14 or 16 on a static model gets, every frame it is
     seen, a copy of its model whose vertices are moved and whose indexes, silhouette and edge data are the
     model's own (shared, as an MD5's surfaces share their deform info), so stencil shadows, interactions and the
     depth passes all draw the moved mesh. Its culling box grows by the largest move. The laws, from the clips
     (t in seconds, the view's time; parm1, parm2 = shader parms 10, 11):
     - ripple (4): each vertex along its card's facing (the average of its triangles' normals, not the vertex
       normal, which `r_preyLitFoliage` points up), by 0.19 x parm2 x (height over the root / model height) x
       sin( parm1 t + phase ), phase = the card facing's yaw (a two-sided card's flipped normal gives the same
       move); an `xl` tip then moves +-0.35 units;
     - pod (16): each vertex away from the model's vertical axis by 0.5 x parm2 x sin( parm1 t + k z ), k =
       5.2 rad over the model's height (the top leads), faded in over the bottom 15% (the very bottom stays);
     - ripple centre (14): each vertex along its normal by parm2 x sin( parm1 t - k r ), r its distance from the
       model origin, k = 2 pi / 64 units (rings running outward; the spacing is a guess until an oblique clip),
       the normals and tangents tilted to match (the frontal clip read the motion mostly as shading).
     Fidelity notes: retail moved the bushes at 20 Hz, DUDE every frame; ray tracing (shadows, reflections, GI)
     keeps each model's one undeformed BLAS, so a moved mesh's RT shadow is the still one (0.35-2.5 units off).
     The pod walls carrying the ripple centre are `hhDamageTrigger`s (`trigger_pod_gack`), which the null game
     used to skip with every trigger: a Prey trigger whose model is a mesh (a file or a model def, not its own
     brush volume) is now dressed, as Prey's triggers do not hide themselves - the 6 pod walls, the 37 gravity
     switches' shoot targets (`trigger_gravityswitch`; the invisible variant wears `skins/invisible`) and the 20
     sphere-boss force-field panels.
     **Portal (20)**: 245 portals carry it and no clip shows it apart from the opening anims: still undrawn.
   - **Ripple, pod, portal, ripple centre** (the plan before the build): not drawn yet (the meshes stand undeformed). No
     reference renders them (openPREY and idTech4A++ have no entity deforms), so their look comes
     from retail (section 6.1); the plan is a compute kernel per deformed entity writing a vertex
     buffer the raster and the RT BLAS both read, as `gpuSkinVB` does for skinned meshes. The defs
     name the parms: pod "frequency" 3, "scale" 1 (gasbag 0.5); ripple centre "Frequency" 3,
     "Amplitude" 2.5; the shrubs' ripple parm1 follows their size (m 1, l 1.15, xl 1.25), parm2
     0.75 (m) to 1.85 (xl).
   - **Ripple, measured from retail** (2026-11-23: the user's two spherebrain clips, 1080p60, 9-13 s each, analysed
     frame by frame with ffmpeg + numpy; the user's word for it: "breathing"):
     - period **5.0 s**: the image repeats after 5.03-5.05 s of real time in both clips, and at no shorter lag. Both
       clips show `xl` bushes (parm1 1.25), and 2 pi / 1.25 = 5.03 s: the pod's law, parm1 the angular speed in
       radians per second (corrected 2026-11-23; first read as "the period does not follow the size parms", but
       both bushes were the same size). An `l` bush (1.15) then breathes in 5.46 s, an `m` (1) in 6.28 s;
     - small and not rigid: between the two opposite poses (half a period apart, each averaged over two cycles)
       different parts move different ways - the top about 2 px left, the middle-left right, the bottom centre right
       while the bottom right goes left, everything slightly up - so neither a sway (the mean shift is a fifth of the
       mean motion) nor a clean swell from the base. It fits the blade cards pushed in and out along their own
       facing, each with its own phase;
     - size: about +-1-1.5 px at the tips on a bush some 480 px tall (one tracked blade near the top: 5 px peak to
       peak); for an `xl` (127 units tall) about +-0.3-0.4 units. The root stays put;
     - stepped: the picture changes every 3-4 video frames, the SDK's `TwentyHertzCallback` re-instantiating the
       entity at 20 Hz; DUDE would move it every frame (smoother; fidelity note when built);
     - the models: 67 vertices each (a few blade cards), `xl` 127 x 132 units, `l` 74, `m` 45, `s` 24 tall.
     For DUDE: displace each vertex along its card's own facing by sin(2 pi t / 5 s + its own phase), scaled by its
     height over the root so the root stays, sized so an `xl` tip moves about +-0.35 units (parm2 1.85, presumably
     in proportion for `l` / `m`). With `r_preyLitFoliage` the vertex normals point up, so the facing must come
     from the geometry (the card's triangle normal), not the vertex normal.
   - **Pod, measured from retail** (2026-11-23: two feedingtowerb clips of `object_pod_4`, 1080p60, 9.3-9.5 s; the
     user: "stretched horizontally from top to bottom every few seconds"):
     - period **2.094 s** = 2 pi / parm1 (`object_pod`: parm1 3, parm2 1): the image repeats at 2.10, 4.18 and 6.28 s
       in both clips, so parm1 is the angular speed in radians per second;
     - a width change, not a shift: per horizontal band of the pod the left and right edges move opposite ways
       (correlation -0.99 near the top), the pod swelling and thinning about its vertical axis;
     - it travels from top to bottom: each band peaks later the lower it is, the phase falling steadily by about 300
       degrees from the top of the pod to its bottom, so a bulge takes about 1.75 s to run down and about one is on
       the pod at a time;
     - size: about +-0.5 units per side mid-pod (+-2 px on a 206 px wide pod = +-2% of its 24-unit radius), more near
       the narrow top cap (up to about +-0.8), less near the bottom, the very bottom still;
     - smooth: the SDK's `SixtyHertzCallback`, every frame;
     - the model: `models/mapobjects/floatpod/floatpod.lwo`, 138 vertices, 48 x 37 units, 38 tall.
     For DUDE: displace each vertex horizontally, away from the pod's vertical axis, by
     parm2 * 0.5 units * sin( parm1 * t + k * z ), k making the phase run about 300 degrees (5.2 rad) from the top
     of the model to its bottom with the top leading (presumably the same law for gasbags, parm2 scaling the
     amplitude: gasbags use 0.5).
   - **Ripple centre, measured from retail** (2026-11-23: two frontal feedingtowerb clips of `ftbPodGack1`, the
     organic membrane over `door_biolab_3`, `mapobjects/pod_wall/pod_wall_biodoor.lwo`, parms 3 / 2.5 - the def calls
     them "Frequency" and "Amplitude"):
     - it is the wall's idle movement, always running (the SDK's `TwentyHertzCallback`): period **2.094 s** = 2 pi /
       parm1, the image repeating at 2.12, 4.17 and 6.27 s; the same law as the pod's parm1;
     - the whole membrane moves, mostly toward and away from the viewer: seen frontally it reads as shading and
       highlights changing (up to 113 grey levels at a pixel) with little sideways motion (median 0.3 px, a few spots
       up to 4 px, nearly all horizontal); no uniform swell about a centre (fit R2 0.03), and the ring layout and
       their speed cannot be read from the front (an oblique clip would show the out-of-wall motion sideways);
     - for DUDE: displace along the surface normal by parm2 (2.5 units) * sin( parm1 * t - k * r ), r = the distance
       from the entity's origin (the ripple's centre), rings running outward; k to be set by eye against the clips
       (or measured from an oblique one);
     - triggered (`trigger ftbPodGack1`, the gack): the middle of the membrane dissolves away within about a second,
       leaving the goo strands that frame the door, then about a second later `door_biolab_3` slides open: game-side
       (a material dissolve and the door, P5), not this deform.
   - **Portal opening, recorded in retail** (2026-11-23: feedingtowera, `trigger ftaExitPortal2`, the closed exit
     glow portal, 140 units ahead; the view tilts up as it opens, so heights are rough):
     - 0-0.5 s: the opening fx, a glowing spark at the portal's centre that lights the room orange (the glow
       shrinking from about 112 to 50 px wide), then the ring appears (`model_object_portal`'s `open` anim fires
       `showGlowPortal` at frame 21 of 45, 0.875 s at 24 fps);
     - the ring grows from about 13% to full width in 0.23 s, nearly linearly (55-60 px per 1/30 s), easing out at the
       end, with a ragged flame halo that fades over about 0.5 s into a crisp glowing ring;
     - it settles elastically: the width wobbles about +-4% with a roughly 0.5 s rhythm for about a second;
     - open, it loops: the image repeats every 4.00 s (the `opened` / `idle` anim, 97 frames at 24 fps = 4.04 s), with
       weaker repeats every second (the rim material's flipbook stages), and now and then lightning sparks across the
       inside (`EV_PortalSpark`);
     - size: about 390 x 450 px at 140 units, some 76 x 88 units for `object_glowportal`.
     The growth, settle and loop are the MD5's `open` and `idle` anims (game-side, P5: the null game poses frame 0);
     the type 20 deform cannot be told apart from them in the clip - it most likely warps the portal's inside, which
     the game shows alone while opening (`skin_onlyWarp`): look again when step 7 draws the view through portals.
   - **Gasbag, recorded in retail** (2026-11-23: one spawned in lotaa, floating and then shot dead):
     - it carries no deform of its own (no deform keys in `monster_gasbag`); its float - a gentle bob and the
       tentacles swaying, repeating about every 3.0-3.1 s in the clip - is the MD5's `idle` / `fly` anims (3.71 s /
       3.38 s at 24 fps): game-side. ("Pods on gasbags" are its launched pod projectiles, which pulse as `object_pod`.)
     - its death (`hhGasbagSimple::Killed`): the `death` anim (10 frames, 0.42 s) with `skin_death`, a glowing yellow
       body for about 0.75 s, then it bursts (`fx/gasbag_death`) into a large yellow-green acid cloud that spreads and
       fades over some 2 s; the body is disposed at once, so the type 17 deform it sets (from 2.5 s after death, for
       8 s) never shows on a gasbag;
     - the type 17 deform shows on a monster killed by acid that has `acidburn` (Hunters, fodder, mutates, harvesters,
       keepers): `skin_acidburn`, and the deform from 2.5 s after death for 8 s. The acid is the acid sprayer's
       (`projectile_acidspray`, `missile_acidspray` "acid" 1) or a dying gasbag's cloud (`missile_acidspray_gasbag_death`).
   - **Acid-burn death, recorded in retail** (2026-11-23: a spawned Hunter killed with the acid sprayer, key 6, the
     Hider Weapon's primary fire, in lotaa): it drops into its death pose about 1.4 s in, wearing
     `skins/monsters/hunter_acid` (`models/monsters/hunter/hunter_hidermelt`: pale green with dark blotches); a yellow
     puddle spreads beside it; from about 2.5 s after death the body dissolves IN PLACE - holes open across it in a
     blotchy pattern, upper body first, feet last - and is gone about 3.3 s later (13,000 changed pixels at 3.5 s,
     9,000 at 4.5, 2,700 at 6.0, none at 7.25); the puddle fades slowly after. That is the material's Doom 3 burn-away
     (`alphaTest 0.01 + 0.3 * (time - parm7)` over `models/monsters/shared/melted_body`, reaching 1 at 3.3 s; a
     greenish trailing stage behind it), driven by parm7 = the time of death the game sets (P5): DUDE renders it as it
     renders Doom 3's burning corpses. The type 17 deform's own share is not visible at this distance: the outline
     keeps its size, nothing sinks or swells - a subtle vertex effect at most; left until a closer look is wanted.
6. **Screen-space stages**: 131 kept Prey stages use `texgen screen` with their own texture; the
   GL3/Vulkan path samples `_currentRender` for every screen stage (right for Doom 3's data only).
   - **Survey** (2026-11-23): of the 537 `texgen screen` stages, the 131 kept are 108 `textures/sfx/mp_damageoverlay`
     (the multiplayer bodies' damage flash, `*_mp` materials), 16 `textures/sfx/grandfather_glow` (the spirit glow
     on the liquid Jen and grandfather: `girlfriend_liquid_lota`, `grandfather_liquid_lota` / `_lotad` and their
     heads, two additive layers drifting slowly in screen space, rgb 0.025-0.085), 8 shuttle-cockpit growth stages
     (`shuttlecockpit`, `railshuttleinterior`: `maskcolor` + `alphaTest` with `makealpha(cockpitgrowth)`, driven by
     the game's parms) and the bow vision (`textures/sfx/bowvision`, game-spawned). Doom 3, RoE and Quake 4 ship no
     such stage: RoE's `screen` stages map `_currentRender` (its portal sky) or `_scratch2` (its x-ray).
   - **What DUDE did**: every non-mirror screen stage went to the portal-sky program, which samples `_currentRender`
     pinned to the far plane, so on a character it drew nothing (and asked for a `_currentRender` copy).
   - **Built** (2026-11-23): Doom 3's fixed-function `TG_SCREEN` (`draw_common.cpp` `RB_PrepareStageTexturing`) took
     s, t, q from the clip-space position through the stage texture matrix and looked the stage's own image up
     projectively. A screen stage whose image is not an engine capture (`_currentRender`, `_portalSky`,
     `_currentDepth`, `_scratch`, `_scratch2`, `_accum`) and not a render map now draws through the generic stage
     path with `generic_screen` (`generic.vert` / `.frag` / `.tese` under `DUDE_GENERIC_SCREEN`; `MaterialIR.cpp`
     `IR_ScreenMapStage`): same colour, blend, alpha test, HDR handling, deform-once buffer and tessellation as any
     other stage (the liquid bodies are on Prey's tessellation list), only the coordinates differ. Vulkan's clip
     space matches GL's (the scene flips through the viewport), so the image is the same way up on both. Without
     the define the generic shaders preprocess to what they were; Doom 3, RoE and Quake 4 data never reach it.
   - **Gap**: the depth prepass tests an alpha-tested stage's coverage with the mesh's own coordinates, so the
     shuttle cockpit's screen-space growth would cut its depth holes in the wrong place; it only runs when the game
     drives it (P5), to be looked at then.
7. **Game portals** (`hhPortal` 210 in 22 maps, `hhPortalFrame` 117): `directPortal` surfaces show
   the paired portal's view; visibility flows through them.
   - **Survey** (2026-11-23, the 22 maps): 189 portals name a target, 21 name none, 8 name an entity that is not in the
     map. Of the 182 resolved in the 19 maps the area check reads (the deathwalks' `.proc` files have no BSP nodes),
     146 lead to another `hhPortal` and 36 to an `info_null` marker (one-way views), 36 targets are turned (4 upside
     down, 32 on their side: the wall-walk portals), and every target origin is inside one of the map's areas. No
     portal's target aims at a `target_null`, so idEntity's re-aim rule (`Event_UpdateCameraTarget`) never fires. The
     surfaces are always entity models: no `.proc` surface (world or inline) uses a `directportal` material. Six
     materials do: `textures/portals/portal`, `textures/portals/directportal`, `textures/editor/directportal`,
     `textures/portals/bio_ring`, `models/mapobjects/portal/portal_innerwarp` (the glow portal MD5's inside),
     `models/mapobjects/portal/hiderportal_innerwarp`; all but the editor one say `directportal parm5`
     (`object_portal`: parm5 600, parm6 400; the stages fade the view to black between parm6 and parm5 and draw it
     black past parm5).
   - **How the game sets it up** (SDK, `game_portal.cpp`, `Entity.cpp`, `game_renderentity.cpp`): the portal's
     `cameraTarget` is its `partner` (deprecated) or `buddy` key, else its own `cameraTarget` key; a buddy that is an
     `hhPortal` gets this portal as its `cameraTarget` (one portal of a pair carries the key; both carrying it is a
     map error), except from a monster portal with a `closeDelay`. While the portal is in the player's PVS,
     `Present` sets `renderEntity.remoteRenderView = cameraTarget->GetRenderView()`: the target's origin and axis,
     fov 120. `startActive 0` hides the portal (`PORTAL_CLOSED`) until triggered; a glow portal that starts open
     cycles its `opened` anim (= `idle.md5anim`, which the dressing already poses).
   - **How the renderer draws it** (behaviour after openPREY's reading of the retail binary, `tr_subview.cpp`
     `R_PortalSubviewBySurface`; written again in DUDE's own code, decision 5):
     - material: `directPortal <expr>` keeps its expression register, sorts `SS_SUBVIEW`, coverage opaque, no shadows
       (as Doom 3's `mirror`); D3/Q4 never parse it;
     - per surface, in `R_GenerateSurfaceSubview` beside the mirror: no view without a `remoteRenderView`; the
       distance gate (the register, truncated: below 0 no view, 0 always, above 0 no view once the eye is farther
       than that from the portal's origin); the facing gate (the eye must be in front of the plane through the
       portal origin along its axis 0, moved 16 units back for the player's view and 4 units forward inside a
       subview); then the view: the entity's origin and axis are the surface frame, the camera frame is the remote
       view's origin with axes ( -axis0, -axis1, axis2 ), and the eye goes through them with `R_MirrorPoint` /
       `R_MirrorVector` (a proper rotation, so the view keeps its parent's handedness); one clip plane through the
       remote origin facing its axis 0 (what lies behind the exit does not draw); the flood starts at the remote
       origin (all 182 targets checked are inside an area); `viewID` 0 as for mirrors; the scissor is the
       surface's;
     - the parent keeps the subview's picture where the portal surface is (the depth fill's `SS_SUBVIEW`
       modulate, already there for mirrors), and the material's stages draw over it (the distance fades);
     - Prey only: the render-map subviews (remote screens) are generated before the direct ones, retail's order,
       so a screen's bottom-left crop cannot overwrite a portal's picture; D3 and Q4 keep one walk in sort order;
     - nesting: as Doom 3's mirrors, no view through a surface already being looked through, no other depth limit
       (openPREY found none in retail either);
     - fidelity notes: retail clears `isMirror` on a portal view (wrong culling for a portal seen in a mirror;
       openPREY keeps the parent's, as does DUDE); DUDE's portal sky is drawn only for the top-level view, so a
       portal's view shows the sky the player's view captured, at the same screen spot: right when the pair keeps
       the view's direction, turned wrong when it rotates it (retail renders the sky again inside the portal view).
       A sky view per portal needs its own capture image (`_portalSky` is one per frame, and the sky view clears
       the colour buffer it shares with the portal's picture): left until 6.1 shows where it matters;
     - every mode: a portal's view is a subview, drawn as Doom 3's mirrors are (the RT, temporal and screen-space
       passes stay with the player's view).
   - **Null game**: for each dressed `hhPortal`, resolve the target as above (warning on a missing target or a
     double `buddy`) and hand the renderer a `renderView_t` kept with the dressing (the target's origin and
     `SpawnAxis`, fov 120, the dressing time); `startActive 0` portals stay out (as hidden ones; `nullgame_dressing
     2` shows them, open). Visibility needs nothing more in the null game: the subview floods from the exit, and the
     game-PVS calls (`RegisterGamePortals`, `FindGamePortal`, `SetPortalState` on a game portal) belong to the game
     library (P5). Other `cameraTarget` users (2 `hhConsole`, 1 `idCameraView`, 2 `idSpawnableEntity`; the 63
     `hhSkybox` are handled in step 2) wait for P5.
   - **Built** (2026-11-23, `feat/prey-p3-world`): `Material.cpp` (`directPortal`, `GetPreyDirectPortal`),
     `tr_subview.cpp` (`R_PreyPortalViewBySurface`, Prey's subview order), `NullGameDressing.cpp`
     (`PreyPortalTargets`, `PreyPortalView`, closed portals hidden, Prey's up / down spawn angles - see 3.5). Checked
     offline: on `feedingtowera`'s 1b -> 1a pair the view comes out 90 units behind the exit, looking out of it,
     upside down (the exit is), and on `salvage`'s turned pair the line through the entrance's centre maps onto
     the exit's centre at the same distance; the clip plane keeps what lies in front of the exit; the gate refuses an
     eye behind the entrance. Both portal meshes face +x in idTech 4's winding (`smallportal.ase`'s front quad,
     the glow portal MD5's `portal_innerwarp`), the axis the gate uses. D3 / Q4: the keyword is never parsed there
     and the subview walk is unchanged. Load message: `null game: N game portals show their camera target's view,
     M show nothing`. User check in game pending.
   - **Test**: `map game/feedingtowera`, `setviewpos 3398 3044 -2576 0` (`object_glowportal_ftaextra_1b`, 90 units
     ahead; its exit `..._1a` is upside down) and `setviewpos 3320 3040 -2478 270` (`..._2b`, 140 ahead, down 10;
     exit `..._2a` upside down too); `map game/salvage`, `setviewpos 828 -2228 418 270` (`thin_thing_portal`, 140
     ahead, down 10; exit `thin_thing_office_portal`, turned 90 degrees). Fly up to each and through it: the view
     must line up with the exit's surroundings, without a pop at the plane; back off past 400-600 units: the fade
     to black. `r_skipSubviews 1` A/B.
   - **Fixed 2026-11-24, the white wash** (user's screenshots, `feedingtowera` 2b: the view washed out pale
     blue-white, clear up close, solid white from about 140 units, much milder on the Potato preset): the view's
     camera sits behind the exit by the eye's distance from the entrance, and its clip plane was applied, Doom 3's
     way, only in the depth fill. That stops the opaque surfaces behind the exit (their lit passes test depth
     equal) but not the blended ones: behind exit 2a stand `lightbeam1.prt` light shafts and
     `ftlight_dust1_color.prt` dust 148-160 units back, which drew over the whole view once the camera had passed
     them, and the HDR target's boost of additive stages made that a white wash. A Prey portal's view
     (`viewDef_t::preyPortalView`) now has its clip plane as the projection's near plane (an oblique frustum,
     `tr_main.cpp` `R_PreyPortalObliqueNearPlane`, as openPREY does for its mirrors and portals): every pass
     cuts what lies behind the exit. Only the projection's depth row changes (screen positions, light
     scissors and culling stay); on Vulkan the GL-to-Vulkan depth remap keeps the same plane; checked offline
     (behind the exit clipped, the room kept out to 5,000 units, depth still increasing). Mirrors, remote
     cameras, x-ray views, Doom 3 and Quake 4 unchanged. Fidelity note: retail's renderer clipped only its depth
     fill too, so its portals likely show a faint version of this leak (6.1).
   - **Fixed 2026-11-24, black at grazing angles and a moving diagonal line** (user's screenshots after the fix
     above; `dude_rtx 0` did not remove the line): the small portal (`smallportal.ase`) is not a flat quad but a
     recess 16 units deep - a 48 x 48 back face and four slanted sides, no front face (hence the 16 units the
     facing gate allows behind the portal's plane). The G-buffer took it as a lit surface, so SSAO, SSR, RT
     reflections and the lighting composite were computed on the recess and laid over the portal's picture: its
     back face's two triangles carry differently leaning vertex normals, which creased the view-dependent effects
     along their diagonal, and seen obliquely the recess read as deeply occluded, which blacked the picture out.
     A Prey portal surface now writes the G-buffer's mask as 0, the view weapon's flag, which every consumer
     (SSAO, SSR, RT reflections, RTGI, RTAO, RT shadows, the ReSTIR DI apply) skips; it is still drawn there, so
     nothing behind it shows through. `RhiWorld.cpp` `RB_RHI_NormalPrepass`.
   - **Found 2026-11-25 (user bisect + `r_preyPortalDebug`, a temporary print since removed):**
     - the diagonal bands are the exit room's own particles - `lightbeam1` light shafts, `dryice_floor` fog,
       `ftlight_dust1_color` dust in front of exit 1a (`r_skipParticles 1` removes them, `r_skipInteractions 1` keeps
       them; the user's clip shows the misty room): real content, seen close from the camera behind the exit;
     - from the void the user's own view floods every area, builds those particle systems first (once a frame) with
       their sprites facing the user, and the portal view reuses them edge-on: they vanish. A Doom 3 quirk mirrors
       share; minor, left;
     - black at a steep angle: Doom 3's `R_PreciseCullSurface` (written for flat mirrors; openPREY keeps it) drops
       the whole surface as soon as one triangle faces away. The small portal's recess has walls slanting about 27
       degrees off its axis, so from more than about 63 degrees off-axis one wall faces away and the view is not drawn
       (portal 2b at 77 units, 49 in front of the gate plane: culled). Retail most likely does the same.
     - **Fixed 2026-11-25, the bands were a broken effect** (user: "soft particles deactivated seem to make the
       whole effect more subtle and dark"): the exit room's light shafts (`textures/particles/lightbeam1`: `blend add`,
       `vertexcolor`, `rgb 0.05`) drew 20 times too bright on the soft-particle path, which set the stage colour to 1
       whenever a stage used vertex colour (and took `inverseVertexColor` as plain vertex colour). The GL3/Vulkan soft
       path (`RhiBackend.cpp` `RB_RHI_RenderSoftParticleStage`) now fills the colour exactly as the generic stage
       path does. Every title: Prey has 72 particle materials with vertex colour and a stage colour (blood, chunks,
       trails, the shafts); Doom 3 and RoE one, `textures/particles/p_lightning6`, now at its vanilla level. Gap: the
       legacy ARB2 renderer's soft-particle code (`draw_common.cpp`, from The Dark Mod) has the same habit; left.
     - **Fixed 2026-11-25, black dots on the walls in mirrors (every title)** (user: the roadhouse restroom mirror's
       reflected wall in a dither of fully dark pixels that shift with the viewing angle; the wall seen directly
       fine, the hand dryer in the mirror fine; none of `r_shadows`, `dude_rtx`, `r_shadowMapping`, `r_ssao` changed
       it). A subview's clip plane was applied in the GL3/Vulkan depth fill with `gl_ClipDistance`, which re-slices
       every triangle crossing the plane; the lit passes draw those triangles uncut and keep only fragments of
       EQUAL depth, and a sliced triangle's interpolated depth differs from the uncut one in its last bits, so the
       walls running through the mirror's plane lost their light pixel by pixel (the dryer, wholly in front of the
       plane, was never cut). `zfill.frag` / `zfill_bda.frag` now discard behind the plane per fragment, as Doom 3's
       alpha-notch clip did, so the triangles stay whole (`zfill.vert` / `.tese` / `zfill_bda.vert` pass the
       distance). Doom 3's and Quake 4's mirrors share the fix.
     - **Changed (user, 2026-11-25: "Draw it there too")**: for a Prey portal, `R_PreciseCullSurface` leaves out only
       the triangles facing away and culls the surface only when none faces the eye, so the view is drawn at steep
       angles as well. Fidelity note (an improvement over the likely retail black, chosen by the user); Doom 3
       mirrors keep their rule.
     - **Changed 2026-11-27, a portal draws as its opening** (user, P5.5 `feedingtowerb`: from a grazing angle on
       the opening's side "I start seeing the back of the portal lining, which should NOT act like a portal but
       simply be 100% transparent and show the geometry behind. The small visible inner lining of the portal
       however, should keep working as a portal"; from behind and beside, the same lining drew black or as a
       portal). Both portal meshes are recesses of inward-facing walls behind the opening (the small portals 16
       units deep, the glow portal's inner warp a 20 unit funnel), so the eye could see the lining's far walls
       from outside the opening's outline. The view is a screen-space picture, so the lining's shape only decides
       which pixels show it: `tr_deform.cpp` `R_PreyPortalCapDeform` draws a `directPortal` surface as its opening,
       a fan across its rim (the vertices at its front, ordered round their centre), facing the front. Exactly
       the pixels seen through the opening show the view; the lining's back is transparent; from behind the cap
       faces away and nothing draws. Checked offline: every portal ASE's rim is its 4 front corners over its whole
       outline (the flat `bio_ring` and `deathWalkPortal` stay the same quad), and the glow portal's inner warp has
       a 17 vertex rim, flat and over its whole outline, in the bind pose and all 97 frames of `idle`. Three
       earlier tries that day (hiding the surface behind the gate, beside the ring, behind the opening plane)
       are reverted. Fidelity note: retail drew the lining (6.1 "Game portals").
       User check: good, except (1) no ring from behind: retail's ring and mist materials are single-sided (the
       ring's `twosided` is commented out in `portals.mtr`), so retail most likely showed none either; left as is;
       (2) a dotted fade where the ring, swirl and mist overlap the opening: they lie on the front plane and the
       cap sat 0.1 units behind (the inner warp's rim), so they fought it for depth (the funnel had been 20 units
       deeper). The cap now sits a unit behind the rim, its outline unchanged.
8. **Beams** (`hhBeamSystem` 47): a beam render model from `idDeclBeam`.
   - **Survey** (2026-11-23, the 25 maps): 342 `hhBeamSystem` entities (the 47 above counted something else), 90 on
     at spawn in 10 maps (`keeperfortress` 28, `spindleb` 11, `shuttleb` 11, `biolabsa` 10, `spindlea` 8, ...; 22
     `keepercan`, 14 `forcefield`, 11 `blGunEnergy1`, 8 `turbineMedium`, ...), 252 `start_off` (scripts switch them
     on). 341 name a `target` (300 `info_null`, 21 `script_controlpoint`, 12 `beam_droidarc`, 8 `gun_turbine`), 34
     are bound with `bindOrientated`. Most decls wobble: sine waves of the time on the spline points and electric
     jitter on the nodes. One retail decl, `beams/thunder_bolt` (a weapon's), asks for 64 nodes where Prey's
     `hhBeamNodes_t` holds 32: kept to 32 with a warning.
   - **How it works in retail** (SDK `prey_beam.cpp`, `declPreyBeam.h`, `RenderWorld.h`): the game runs the beam
     decl's commands every tic, in world space - `SplineLinearToTarget` (6 control points origin to target),
     `SplineAdd` (a fixed offset, world axes), `SplineAddSinTime[Scaled]` (`offset * sin(phase * t)` on the beam's
     axes, t = (time - a random start up to 5 s) / 100 ms), `ConvertSplineToNodes` (Catmull-Rom through the control
     points, straight where two are within 4 units; node i at 6 i / numNodes control points, so the last nodes of a
     long beam sit on the target), `NodeLinearToTarget`, `NodeElectric` (random jitter on all but the end nodes) -
     then puts the nodes in the entity's space (X toward the target) and hands them to the renderer in
     `renderEntity.beamNodes`, with the decl in `declBeam`; its beam model draws them.
   - **Built** (2026-11-23):
     - `Model_preybeam.cpp`: `idRenderModelPreyBeam`, the model for a `beams/<name>.beam` name (Prey only), drawn from
       an entity's nodes: per beam a ribbon of three rows (the middle on the nodes, the outer two half the
       thickness to either side on local Y and half down on Z unless `flat`; t 0 / 0.5 / 1, s a thousandth per unit
       of length; `taperEnds` closes the ends), plus the end quads facing the viewer. Layout as openPREY reads it
       from the retail binary, DUDE's code;
     - `deform beam` (`DFRM_BEAM`, `tr_deform.cpp` `R_BeamDeform`): turns the ribbon round the beam so its broad
       side faces the eye, same source;
     - `idRenderWorld::SetPreyBeamNodes` (appended, like `SetPortalSkyCamera`): Doom 3's frozen `renderEntity_t`
       has no `beamNodes`, so the nodes go on the entity def (`idRenderEntityLocal::preyBeamNodes`), and
       `R_EntityDefDynamicModel` builds the ribbons from them. The game library's facade will call it too (P5);
     - the null game spawns the beams that are on at spawn and runs the decl commands every tic (`Think`, from its
       `RunFrame`): the retail behaviour above, DUDE's code. Its clock is the null game's; the arc vector only the
       game sets (`SplineArcToTarget`) is taken as straight; bound beams stay where they spawned.
     D3 / Q4: no `.beam` model or `deform beam` is ever made there; `SetPreyBeamNodes` is never called.
   - **Open question**: the order of `SplineAddSinTime`'s two vectors. DUDE (and openPREY) read (offset) (phase),
     the order of `beamCmd_t`'s fields; nothing in the files proves it. The other reading swaps how far and how
     fast each beam wobbles (6.1).
9. **Content bits**: check what the engine itself reads; the rest is the game library's (P5).
   - **What the engine reads** (2026-11-23): material content keywords (the material parser), the brush contents in
     `.cm` files, stored as names (`ContentsFromString`), and the area-portal / no-CSG strip when it builds collision
     from materials (map brushes when a `.cm` is missing or stale, render models used as clip models). Everything
     else (trace masks, AAS, triggers) is the game's.
   - **Found**: Prey's own content keywords fell to Doom 3's and Quake 4's table - `areaportal` and `qer_nocarve`
     on Doom 3's bits 20 / 21 (Prey's are 18 / 19), `vehicleclip` on Quake 4's 19 (Prey's 23), `hunterclip` ignored,
     `forcefield` a surface type only, still solid - and the `.cm` loader dropped the names it did not know:
     retail's force-field brushes, stored as `forcefield,block_radiusdamage,shootable` (59 + 6 in the shipped maps)
     or `forcefield` (3), loaded with no contents at all; its 53 `hunterclip` brushes too; its 88 `vehicleclip` ones
     came in on Quake 4's bit.
   - **Built** (2026-11-23, Prey only): `Material.h` `PREY_CONTENTS_*` (Prey's numbering from bit 16);
     `CheckSurfaceParm` gives `forcefield` force field + block radius damage + shootable and clears solid,
     `forcefield_nobullets` force field alone (both surface type 11, as before), and `areaportal`, `qer_nocarve`,
     `vehicleclip`, `hunterclip` Prey's bits - exactly what retail's `.cm` data shows for them; the `.cm` loader
     reads (and writes) Prey's names for bits 16 and up, and Doom 3's first 14 names, never Quake 4's; the
     collision builder strips Prey's area-portal / no-CSG bits. The null game's moveable drop names the force-field
     bit. D3 / Q4 unchanged (the tables and the strip are chosen by title).
10. **Gate**: the sweep on GL3 and Vulkan, all 25 maps load and render; screenshots of
    `roadhouse` and a portal map.
    - **Sweep passed** (2026-11-23, steps 5-9 built, `logs/prey-sweep-vulkan-20261123-221551`,
      `logs/prey-sweep-opengl3-20261123-221815`): on both renderers 25/25 maps load and quit cleanly, 0 errors,
      2-6 s a map; the same 86 distinct warnings on both, all known (Prey's main menu GUI and its multiplayer cvars,
      P4; the jukebox's `gui::amplitude`, 2 maps), none from P3's work; every model key loads (the beams' did not
      before step 8). The dressing reports 90 beams on in 10 maps (the survey's 90) and 95 open game portals with
      their target's view in 17 maps, 7 showing nothing (no target, or one not in the map).
    - **Left**: the user's screenshots of `roadhouse` and a portal map, and the visual checks of steps 5-9 (6.1).

**Order from here** (2026-11-22; the user: "you choose the best order of doing things based on what can block what").
Steps 6-9 do not wait on each other: the game portal materials (`textures/portals/*`, `directportal parm5`) have the
renderer draw the paired view itself, and their stages are plain overlays (distance fades, `blend add _black`), not
screen texgen; the 131 screen stages are what is left after the scope, shuttle, spirit-walk and shader-level stages are
dropped (155 of the 236 `texgen screen` stages are `scopeView`); beams and content bits touch neither. The one outside
blocker is the retail look of the moving deforms (step 5: ripple, pod, portal, ripple centre), which nothing documents:
those three observations (6.1, "Entity deforms that move") are asked for at the start, not in the end pass, so they
are in before the work that needs them. Checked again 2026-11-22 (openPREY at that day's tip, idTech4A++): both only
declare the `DEFORMTYPE_*` enum and the parm slots the game library writes; neither draws ripple, pod, portal or
ripple centre, so retail stays the only source. openPREY does implement game portals (`RenderWorld_portals.cpp`:
`RegisterGamePortals`, `FindGamePortal`, `DrawGamePortals`; `tr_subview.cpp`: `directportal`), reconstructed from the
retail binary (it cites its `sub_...` functions): a behaviour reference for step 7, written again in DUDE's own code
(decision 5), with its `docs/dev/prey-subviews.md`.

1. Step 7, game portals: the phase's risk and its biggest piece, and the gate needs a portal map. The portal's opening
   deform (type 20) goes with it if its retail look is in by then, else with the other deforms.
2. Step 6, screen-space stages: small, and it fixes surfaces across many maps.
3. Step 8, beams, with the `beam` material deform moved there from step 4.
4. Step 5's moving deforms (ripple, pod, ripple centre, and portal if still open), built from the retail notes.
5. Step 9, content bits: small; only what the engine itself reads (the null game's moveable drop maps Prey's
   `MASK_SOLID` by hand meanwhile). Before the gate, since P5 starts from it.
6. Step 10, the gate. The pending user checks (skybox portals, corona size) join the end pass of 6.1.

**Side quest, any time** (user, 2026-11-22: "baking ORM files so we can test PBR and occlusion"): P7's PBR and baked AO
pulled forward. No P3 step blocks it (both bakes work per texture or per model, in model space, so the scale deform
and the moving deforms do not touch them). What it needs:
- ORM sidecars: `tools/pbr_extract_maps.py --map` over Prey's maps and pk4s (check Prey's normal maps use Doom 3's
  green sign, -1), a Prey runner beside `tools/bake_pbr_sidecars.sh` and a `pack_pbr_sidecars_prey.sh`; the PBR
  classes for Prey's texture families (`tools/pbr_classify*.py` has Doom 3's and Quake 4's).
- Baked AO: a `bake_ao_prey.sh` beside `bake_ao_q4.sh` (`com_title prey`, `fs_basepath` = the Prey install,
  `bakeAOFolder models`) and a pack script. The user runs the bakes (they launch the game).
- Where the files live: Prey's folder is named `base/` like Doom 3's, so nothing of Prey's goes under the repo's or
  Doom 3's `base/pbr` / `generated/aomaps`; Prey's user folder is `~/.local/share/dude/prey/<game>/` (profile
  `userFolder`), and the packs are Prey's own artifacts.
- No head start from openPREY (checked 2026-11-22): it ships no PBR maps and no baked AO for Prey. Its PBR is
  openQ4's opt-in `pbr` material block, which "does not convert retail PREY materials", with no Prey content authored
  yet (its `docs/user/pbr-materials.md`); its image files are menu and loading-screen art; its "baked" lighting is
  openQ4's per-map irradiance grid, not texture maps. Its `ormMap` packs R occlusion, G roughness, B metal, the same
  order as DUDE's `_orm` sidecars.

**Open, to revisit** (user, 2026-11-22: "keep this problem in the todo list"):
- **Mappers' fake bounce lights on the GI tiers.** `lotaa`'s overhang ceiling is lit by `light_299`, an unshadowed
  light under the floor that fakes the sun's bounce; on Ultra / Nightmare RTX the ray-traced GI adds the real bounce
  on top, so the underside reads brighter than the retail scene. Retail check pending (section 6.1, "Lit overhang
  ceiling"). If retail is dimmer: an opt-in per-map list of fake bounce lights to fade where RTGI runs (the light
  editor's deletes only reach Path Tracing today). A heuristic detector is not reliable.

### 3.9 P4 plan: GUI and sound (started 2026-11-25)

P3 closed 2026-11-25 (gate passed; master `842ddcda`, two all-title fixes before it). P4 is on `feat/prey-p4-gui-sound`.
Who owns what, from the SDK: Prey's window types are the engine's (its SDK has none of them), so DUDE writes them; the
sound system's effects and subtitle storage are the engine's too, but the game switches them on and draws the
subtitles on its HUD (`hhSound`, `game_player.cpp`), so those parts only show once P5's game library calls them.
openPREY draws the window types in its `Window.cpp` (button segments, frames, tab pages, credits): a behaviour
reference, rewritten in DUDE's own code (decision 5).

**GUI** (counts from `tools/prey/prey_gui_census.py`, the main menu and its 39 fragments):
1. `buttonDef` (417): edge art `leftMat` / `middleMat` / `rightMat` (+ the `*HoverMat` set), `edgeWidth`,
   `hoverBorderColor`, `hoverMatColor`. **Built 2026-11-25** (`Window.cpp` `idWindow::DrawPreyButton`; every window
   now carries its Prey type, `PREY_WIN_*`, set by the parser): left cap `edgeWidth` wide (half the height without
   one), stretched middle, right cap or the left one mirrored, in `matColor`; over it, the hover set and
   `hoverMatColor`. `hoverBorderColor` not drawn yet. **Did not draw until item 3's fix**: the parser sets the type
   before a window's `Parse`, whose `CleanUp` (run on every GUI load, which parses with rebuild) ends in `CommonInit`
   and cleared it, so every Prey window had type 0 (the hover animation the user saw is the scripts'). `Parse` now
   keeps the type through `CleanUp`, as openPREY keeps its def type there; and a Prey window with no children or
   scripts no longer becomes an `idSimpleWindow` (`IsSimple`), which would drop its art. User check pending.
2. `superWindowDef` (64): frames from `cornerMat` / `topMat` / `leftMat` with `cornerSize`, `edgeSize`, `margins`.
   **Built 2026-11-25** (`idWindow::DrawPreySuperWindowFrame`, the fill in `DrawBackground`), as openPREY's
   `DrawRetailSuperWindowFrame`: `cornerMat` in the four corners `cornerSize` big (mirrored right, flipped
   bottom), `topMat` between them top and bottom `edgeSize` deep (the menu's `window_top` band is 38% of its
   image, 1.5 units at 4 - the claw's own rail at 32), `leftMat` down both sides; all in `matColor`. The fill
   (`backcolor`, `background`) keeps inside `margins` "left, right, top, bottom". A window no taller than its
   corners draws only the bottom row (the panels' slide-in starts 32 high). Two families in the 37: the menu
   panels (`window_cornerUL` claws, no `leftMat`, `_black` fill at 0.5-0.7) and the picture frames
   (`pictureframe_*`, 4-unit corners). Checked offline: the Options panel's claws, rails and fill land where
   the layout puts them. User check pending. The panels' black fill vanished from the High tier up on Vulkan (user,
   2026-11-25): an all-zero-alpha image (`_black`) sampled alpha 0 on VK's uncompressed tiers where GL samples 1;
   fixed for all titles in the Vulkan upload (docs/vulkan-backend.md M4, "All-zero alpha"). **User check passed
   2026-11-25** (claws, rails and fill on the bottom bar). The earth halo behind the menu banded on Medium (DXT3's
   16-level alpha): textures are now uncompressed by default in every title and preset, compression an opt-in
   (feat/textures-uncompressed-default); user: smooth.
3. `tabContainerDef` (23) / `tabDef` (80): one page shown at a time, the tab buttons' art (`button*Mat`,
   `buttonActive*Mat`, `buttonEdgeWidth`), `activeColor`, `hoverMatColor`, `seperatorLines`, `tabHeight`,
   `horizontal`, `activeTab`, the `onTabActivate` events. **Built 2026-11-25** (`Window.cpp`, `idWindow::PreyTab*`,
   `DrawPreyTabs`, `DrawPreyTabOutline`): the container shows the tabDef `activeTab` names and hides the others
   (picked at parse, followed every frame, so the multiplayer scripts' `set "MainTabs::activeTab"` works); its
   buttons fill a strip `tabHeight` deep (20 without one) along the top, or down the left side with `horizontal 1`,
   shared equally between the `tabMargins` ends; a press on one shows its page and runs its `onTabActivate` (the new
   `ON_TABACTIVATE` event, appended after Quake 4's and parsed for Prey only), its commands queued as a timeline
   event's are. Button art as a buttonDef's along the strip (`button*Mat`, `buttonActive*Mat` on the shown tab,
   `buttonEdgeWidth`, half the depth without one); top tabs naming no art use `guis/assets/menu/tabedge` /
   `tabstrip` (+ `active`), which ship with Prey and no script names. Label = the tab's `text`, centred across the
   button, moved by `textAlignx/y`, in `activeColor` / `hoverColor` / `foreColor`; the tab no longer prints it on
   its page. `seperatorLines` outlines each page in `sepcolor`, left open along the shown tab's button. Retail
   assumptions in 6.1 (Main menu). First build drew nothing (the type cleared by `CleanUp`, item 1). Then compared
   with openPREY's `UpdateTabContainerState` / `DrawTabContainerTabs` / click path end to end and aligned: the
   default end piece is 8 units (was half the strip), the state is re-read at the top of every event as well as every
   frame, an out-of-range `activeTab` is written back as the tab shown. openPREY's invented fill colours for tabs
   with no art and no `backcolor` are not taken (no retail source). Checked offline (no game) with the engine's own
   `ui/*.o` and stand-in services: every container shows only its first page; clicks on Video, its Advanced side tab,
   Controls and its Profiles side tab each show that page and return `play guisounds_menu_tabflip` (Profiles adds
   `scanforprofiles`); the whole menu redraws. **User check passed 2026-11-25** ("Tabs work").
4. `bindKeyDef` (39, `groupColor`) and `keyDef` (104, the help screen's keyboard: `key`, `pressedImage`,
   `highlightImage`). **Built 2026-11-25**, both only in `guis/help.gui` (the game opens it; P4 shows it with
   `testGui guis/help.gui`). `bindKeyDef` is Doom 3's `bindDef` (`idBindWindow`: the keys bound to its `bind`
   command, a click binds the next key - the screen says "Click on the bindings below to associate a key with an
   action"; openPREY reads it the same way), typed `PREY_WIN_BINDKEY` for its `groupColor`. `keyDef`
   (`idWindow::DrawPreyKey`) draws one of three caps: held down, its `pressedImage` in white; bound to the command
   of a binding the screen shows (a `bindKeyDef` on the shown tab), its `highlightImage` in that binding's
   `groupColor` (Movement red, Combat blue, ...); otherwise its `background`. Without them the engine's own art,
   shipped with Prey and named by no script: `guis/assets/help/key` (the outlined cap) and `keyhighlighted` (a white
   cap made to be tinted). openPREY draws `keyDef` as a plain window, so this is DUDE's reading of the art (6.1).
   `testGui` now fills a Prey GUI's bindings (`SetKeyBindingNames`) and prints the `bind` command a click returns;
   the game runs it (P5). Found on the way: P1's value-list parse joined a quoted `"-"` (help.gui's minus key) with
   the next token, swallowing its closing brace, so every later key nested inside the minus key; a `-` or `,` now
   joins only as punctuation (only that one value in Prey's GUIs). `Binding_Zoom` is commented out in the file (39,
   not 40). Checked offline (`build/branch-snapshots/prey-gui-tree/run_help.sh`): 104 keys and 39 bindings typed,
   every binding found by name, W / S / Space lit movement red on the Movement tab, a held S white. **User check
   passed 2026-11-25** (`testGui guis/help.gui`: "all good").
5. `creditDef` (333) / `splineDef` (2): the credits along splines (`splineIn`, `trailOffset`, `trails`,
   `splinePoints`, `duration`) and their parenthesised values. **Built 2026-11-25** (`Window.cpp`,
   `PreyCreateCreditVars` / `PreyRunCreditTick` / `DrawPreySplineText`), from the user's video of the retail credits
   and the scripts: the credits page scrolls up 5300 units in 130 s; a script setting `onCallEnable` /
   `onCallDisable` / `onCallReset` on a creditDef raises "Enable" / "Disable" / "Reset" across the GUI ("Call
   disable on all windows"); "Enable" arms every creditDef, which starts its timeline (from its `noTime`) when it
   scrolls up to screen y 350 (the first heading sits there; the video: titles enter at ~344). Titles then slide
   in by script (`xvalue` 1000 -> 150 in `rect`, `shear 0, ("shearvalue")` -0.6 -> 0.6 -> 0); names and headings
   set `onStart`, which starts the fly-in when `splineIn` is on: each letter from a scattered start over the
   screen along a curve through `splinePoints` points over `duration` ms, slowing as it lands and brightening,
   `trails` copies `trailOffset` of the flight behind it, fading toward the tail; once landed the line draws whole
   while the trails finish. Defaults where a window gives none (openPREY's, retail unknown): `splineIn` 1,
   `duration` 1000, `trailOffset` 0.01, `splinePoints` 5, `trails` 10. Prey's `shear` now takes expressions (also
   item 7's jukebox `shear 0, "gui::amplitude"`). Checked offline (`run_credits.sh`, the real script at 60 fps):
   every line starts at y 349.4-349.9, a title's name 0.48 s after it (video: ~0.35-0.5 s), a name's fly-in lasts
   1.12 s, the title shear runs -0.6 -> 0.5 -> 0 as it lands. User check 1: the letters showed only inside their
   line's own 320x20 box (each window draws inside its clip rect) - they now fly out of it, clipped only by the
   page's clipper (`VirtualPageClipper`, the panel between its title and bottom bars). **User check passed
   2026-11-25** ("Perfect. credits solved").
5b. Cursors (user, 2026-11-25: retail's menu cursor is a white figure). **Built 2026-11-25** (`DeviceContext.cpp`
   Init, `Window.cpp`): Prey ships three cursor images and its GUIs number them - `cursor 1` on the elevator buttons,
   `cursor 2 // Earth cursor` on the Roadhouse screens' desktops. DUDE reads 0 = Prey's default, `guicursor_menu` (the
   figure, the retail menus), 1 = `guicursor_hand`, 2 = `guicursor_arrow` (the plain "Earth" arrow for the bar on
   Earth); openPREY puts the figure at 2, which would make the Roadhouse's Earth cursor the alien figure. `cursor N`
   is parsed for Prey (Doom 3 never read it); a desktop's cursor is its GUI's default, a window that names none
   (no `cursor`, no `onAction`, whose hand Doom 3 gives it) keeps its parent's. Checked offline: jukebox desktop 2,
   elevator button 1, main menu desktop 0 and its buttons the hand. User check 1: right figure, "huge in comparison" -
   Prey draws its cursors at half Doom 3's size, 16 units on a menu (measured on the user's retail screenshot: button
   pitch 27 units = 81.8 px, figure 21x27 texels of 32 shown ~30x34 px, so ~1.45 px per texel = ~16 units), in-world
   screens 32 in proportion (`idUserInterfaceLocal::DrawCursor`). **User check passed 2026-11-25** ("Right size").
6. Events and odd properties: `onStartup` (11), `onSliderChange` (2), `onMaxChars` (1); `listDef focusColor` (16).
   **Built 2026-11-25**: the three events appended after `onTabActivate` (`ON_SLIDERCHANGE`, `ON_STARTUP`,
   `ON_MAXCHARS`, parsed for Prey only), each run through `idWindow::RunScriptCommands`, which queues the commands its
   script sets (a window's `cmd` is otherwise cleared unread by its next `Time()`). `onStartup`: the desktop's, run by
   `idUserInterfaceLocal::CallStartup` - Prey's `idUserInterface::CallStartup`, which its game calls once it has set an
   entity's GUI parms (SDK `Entity.cpp`; P5's facade calls `UI_CallStartup`); `testGui` calls it for Prey.
   `onSliderChange`: when the player's move writes the slider's cvar (Options > Audio's volume tick). `onMaxChars`:
   a key typed into a full editDef (the CD-key boxes). `focusColor`: a listDef's outline around the selected row
   while the list has focus, instead of Doom 3's `borderColor` at alpha 1; alpha 0 (the chat history) draws none.
   Found with them: `volumeslider 1` (Options > Audio's volume) - the slider shows a linear 0..1 volume while its cvar
   `s_volume_dB` holds dB, converted as Doom 3's sound system converts (`dB2Scale`: 6 dB a doubling, silent at -60);
   without it the slider wrote 0..1 dB into the cvar. And item 1's `hoverBorderColor`: a buttonDef's border with the
   mouse over it (the radio buttons, whose hover colour is their border colour, so nothing shows). **User check
   passed 2026-11-25** ("All good": volume tick and position, list focus outline, forcefield onStartup).
7. Expressions in property values: the jukebox's `shear 0, "gui::amplitude"` and the HUD's colour arithmetic (health,
   spirit outlines) - check what DUDE's parser makes of them; the HUD itself is shown by the game (P5), here only
   through `testGui`. **Done 2026-11-25**: every Prey GUI (106 `.gui`) parsed offline with the engine's own parser
   (`build/branch-snapshots/prey-gui-tree/run_all_guis.sh`): no parse warning left once the harness's own (no string
   table, no cvars) are set aside. The `gui::` arithmetic sits in properties Doom 3 already evaluates as expressions
   (`rect` 348, `matcolor`/`forecolor`/`bordercolor`/`backcolor` 183, `rotate` 9, `textscale` 1); `shear` (22, the
   jukebox's and the credits') takes expressions since item 5; Prey's `matscale x, y` sets `matScaleX`/`matScaleY`.
   Startup warnings the user found (2026-11-25): Prey's menu draws a still of the game when it opens during play
   (`noIntro`: ScreenShotBackground, material `guis/assets/menu/menuscreenshot` = image `_menushot`, until the portal
   has opened) - the image did not exist, so the default image showed for half a second; `_menushot` is now
   registered for Prey and `StartMenu` captures the game's frame into it (640x480, as `StartWipe` captures
   `_scratch`). `guis/gameover.gui` (Doom 3's session loads it, nothing shows it, Prey has none) and the scrollbar
   art Prey does not ship (horizontal bar, arrows: never drawn) are no longer asked for. User check 1: the still
   was squeezed from 16:9 into the 4:3 menu (r_scaleMenusTo43) - a window whose background shows `_menushot` now
   draws with the 4:3 fix off, over the whole screen. User check 2: uncropped, the capture (the game's 1920x1080
   at the user's render scale) sat in a corner of a 4096x2048 power-of-two texture - the still showed small, bottom
   left; back to StartWipe's crop, `CropRenderSize( 640, 480, true )`, which is the whole screen in physical pixels
   rounded down to powers of two (2048x1024 on 2560x1440), so the capture fills its texture. User check 3: long
   yellow streaks in the still only (r_skipParticles removed them, r_fsr 0 did not) - StartMenu ran during event
   processing, before BeginFrame, so tr.frameCount had not moved and the game's view reused the last frame's
   dynamic models, whose frame-temporary vertices were already released (the particles drew from garbage). StartMenu
   now only asks for the still (`menuShotPending`); the next frame's `Draw` captures it first, inside the frame, then
   draws the menu. Doom 3's own `StartWipe` renders outside the frame the same way (a latent hazard for a wipe over
   particles; not changed). **User check passed 2026-11-25** ("Clean now": the still fills the screen, no streaks).
   Also from that screenshot (lotaa): the cyan "Perch" box was an `info_talon_perch` marker - the null game now
   hides the Prey classes whose Spawn ends in an unconditional `Hide()` (SDK survey: `hhTalonTarget`, `hhTalon`,
   `hhSunCorona`, `hhTrackMover`, `hhDebrisSpawner`, `hhHand`; `hhFuncEmitter` hides only with `start_off`, already
   honoured).

**Sound** (engine side; the game's calls come with P5's facade):
8. Shader flags acted on: `noReverb`, `noPortalFlow`, `omniWhenClose`. **Built 2026-11-25**: Prey's SDK flags
   (`SSF_VOICEAMPLITUDE` 10, `SSF_OMNI_WHEN_CLOSE` 11, `SSF_NOREVERB` 12, `SSF_NOPORTALFLOW` 13) collide with Quake
   4's bits 10-13 in DUDE's `sound.h`, so the engine keeps them at bits 17-20 (`SSF_PREY_*`); P5's facade moves the
   game library's. The shader parser sets them (258 `noReverb`, 126 `omniWhenClose`, 204 `jawFlap`, 1
   `noPortalFlow`); the mixer (`snd_world.cpp`) sends a `noReverb` sound to no EFX slot, and plays an
   `omniWhenClose` sound omnidirectional (listener-relative, every speaker alike) within its `minDistance`.
   `noPortalFlow` keeps a sound out of game portals, which carry no sound in DUDE yet (Prey's "sound through
   gameportals", HUMANHEAD - a feature of its own, not in this plan). To hear (corrected 2026-11-25: the Mother
   Sphere's lines are `speaker_spherevoice`s, which wait for a trigger, so no map speaker plays a `noReverb` sound at
   spawn): an A/B on the room's reverb send, live with `s_alReverbGain` (default 0.5) indoors (`roadhouse`): at 1
   and at 0, `testSound ftc_tom_sphere01` (no flag) changes and `testSound ftc_sphere01` (`noReverb`) does not.
   The Mother Sphere's lines carry their own echo in the recording (user 2026-11-25: "it seems both have reverb";
   `ftc_sphere01.ogg` has no silence between words and a ~1 s smooth tail from -18 to -60 dB, Tommy's line gaps
   and a cut end), which is why their shaders keep the room's reverb off. `omniWhenClose` is on weapon and creature sounds
   the game plays (P5), and on the crawlers' spawn sound (`weapon_crawler_grenade_pickup`, 5 in `feedingtowerc`).
   **User check passed 2026-11-25** (`noReverb`, the A/B above in `roadhouse`): "tommy's line changes while the
   sphere01 sounds stays the same".
8b. **Map speakers in the null game (built 2026-11-25; user-noticed: "I don't hear any music or map sounds")**. The
   null game started no sounds at all. It now starts what the map's entities start as they spawn
   (`neo/nullgame/NullGameSpeakers.cpp`, all titles, used only under the null game): every entity whose spawn args
   (map keys over its entityDef) name an `s_shader` and do not set `s_waitfortrigger` (`idEntity::Spawn`'s
   auto-start), from an emitter at its origin with the parms `idGameEdit::ParseSpawnArgsToRefSound` reads
   (`s_volume`, `s_mindistance`, `s_maxdistance`, `s_omni`, `s_looping`, `s_occlusion`, `s_global`,
   `s_unclamped`, `s_soundClass`, `s_diversity`); a speaker's `wait` / `random` timer (`idSound`); Prey's `hhSound`
   extras from its SDK's behaviour: `s_useRandomDelay` (first start after `s_minDelay`..`s_maxDelay` seconds, then a
   check every such delay that starts it again when quiet - its SDK adds the start's boolean result, 1 ms, not the
   sound's length), `s_useRandomVolume` (`s_minVolume`..`s_maxVolume` dB per start), `s_useRandomPosition`
   (`s_minRadius`..`s_maxRadius` times a vector of three -1..1 values off the origin, per start), and the channel
   stopped before each immediate start. In Prey's 25 single-player maps: 2314 entities play at spawn (2249
   speakers, 61 crawlers, 3 lights, 1 console; `feedingtowerc` 145, `roadhouse` 34), 11 with the random delay and
   volume, 4 with the random position, none with `wait`. Load message: `null game: N speakers started (M of them play again
   on a timer)`. Not done: `s_justVolume`, `s_leadthrough`, `s_plain` (on most speakers; no SDK code reads them - editor
   keys); what waits for a trigger (the voices: `speaker_tommyvoice`, `speaker_spherevoice`,
   `speaker_grandfathervoice` set `s_waitfortrigger` in their defs); music, which the scripts and the jukebox start
   (only 3 single-player speakers carry music: `feedingtowerd`'s music box, two in `harvesterb`); the lights a
   speaker targets taking its emitter for their sound-driven shaders (`hhSound::Event_SetTargetHandles`, 197
   speakers in all maps name targets) - the dressing's lights have no emitter yet. Skill-filtered entities (`not_easy`...)
   play as on any skill. Doom 3 and Quake 4 run the null game only with `fs_game nullgame`; their own game
   libraries are unchanged. Heard in `roadhouse` as part of item 9's check (its ambience loops dipped and
   muffled), 2026-11-25.
9. `SetVoiceDucker` (the voice-ducker class lowers the rest while voices play) and `SetSpiritWalkEffect` (the spirit
   world's filter), `SetSlowmo` / `SetEnviroSuit` alongside. **Built 2026-11-25**, behaviour from openPREY's
   write-ups of retail `PREY.exe` (`docs/dev/audio-modernization.md`, `retail-audio-reverb.md`; copies in
   `build/branch-snapshots/prey-p4-item9/`) and the SDK's callers:
   - `idSoundWorld` gains `SetSpiritWalkEffect` and `SetVoiceDucker`, appended (frozen ABI). `SetSlowmo`,
     `SetSlowmoSpeed` and `SetEnviroSuit` were already there (Resurrection of Evil); Prey never turns the suit on.
   - **Voice ducker**: the normal (0) and spirit (2) classes fade to `s_voiceDuckVolume` (-4.5 dB) over
     `s_voiceDuckFadeTimeOut` (0.2 s), and back to 0 dB over `s_voiceDuckFadeTimeIn` (0.5 s); voice (3) and music
     (4) keep their level. The game calls it around a dialogue (`hhPlayer::DialogStart` with voice ducking,
     `DialogStop`); the engine also calls it as a voice-ducker class (1) line starts and again as it plays out,
     while a stopped line leaves the duck in place (233 shaders, the Tommy and grandfather lines among them).
   - **Spirit walk**: while it is on, every mono normal-class source takes `s_lowPassSpirit` (-3000 mB EAX
     occlusion) whatever its flags; the game adds a -8 dB fade of the normal class over 1 s (back to 0 dB over
     0.5 s). EAX occlusion is read as OpenAL Soft's EAX emulation reads it, with EAX's default ratios: the
     direct path low-passed to gain 0.42 with high frequencies at -30 dB, the reverb send to 0.075 and -45 dB.
     Needs EFX (`s_useEAXReverb 1`), as the enviro suit's filter does.
   - Under the null game, Prey's own console commands of the same names drive them (`spiritwalkmode <1|0>`,
     `dialogmode <1|0>`, cheats, as in its SDK). D3/Q4: nothing calls them, and the mixer's added terms are
     Prey-only.
   To hear, indoors in `roadhouse` near an ambience loop: `spiritwalkmode 1` (the room goes quieter and muffled
   over a second), `spiritwalkmode 0`; `dialogmode 1` (a -4.5 dB dip in 0.2 s), `dialogmode 0`; `testSound
   ftc_gf_spiritwalk` (a 6.6 s voice-ducker line: the room dips while it plays and comes back after). **User check
   passed 2026-11-25** ("ok 'sounds' good").
   Found while reading for item 9, retail sound rules DUDE does not follow yet (openPREY's
   `retail-audio-reverb.md`), candidates for their own items: the reverb per area by area number, then by the
   location the game registers for it (`RegisterLocation` from `info_location`; most of Prey's `.efx` files name
   locations, e.g. `roadhouse womens bathroom`), then `default` - DUDE looks up the area number and the listener's
   area name, and the null game names none; voice and voice-ducker lines sent to the reverb 600 mB lower;
   `s_quadraticFalloff` on by default; sound flowing through game portals (with `noPortalFlow`); music scaled by
   its own volume in place of the master volume (done in the P4 gate, `s_musicVolume_dB`).
10. Subtitles: each shader's `subtitle*` lines stored per shader (`GetSubtitleIndex`, `SetSubtitleData`,
    `GetSubtitle`, `GetSubtitleList`); `bleep` (profanity) with `com_profanity`. Read 2026-11-25: the engine shows
    them, not the game (the SDK's game code never calls the four; retail `prey.exe` names `guis/subtitles.gui`,
    `subtitleText%i` / `subtitleAlpha%i`, `g_subtitles` "Display subtitles", `com_profanity` "if off, blocks
    profanity", `MAX_SUBTITLE_CHANNELS`), so it can be checked now under the null game with `testSound`.
    `subtitles.gui` has five slots (1-3 normal lines, 4 combat, 5 mid-screen). In the shaders (33 files, comments
    left out): 1239 `subtitleN <seconds> "#str_..."` lines, 17 `subtitlecombatN`, 56 `bleep <index> <seconds>
    <seconds>` (index 0 on 52, 11 on 4: the sound's profanity index, delay and duration in `soundShaderParms_t`). The English strings
    mark 46 lines `<PROFANITY>...</PROFANITY>`. openPREY's reading: a 1-based table handle in the parms (0 none),
    a cue lasts until the next starts and the last until the channel ends. The Options menu's Subtitles choice
    writes `g_subtitles`. The game's own subtitles (`hhSound` "subtitle" key, `hhMonsterAI`, `hhTarget_Subtitle`)
    go through the HUD's `DisplaySubtitle` (P5).
    **Built 2026-11-25**, behaviour after openPREY's reading of retail (its `snd_shader.cpp` / `snd_system.cpp` /
    `snd_emitter.cpp` / `LangDict.cpp`), retail's own cvar table and strings; DUDE's own code:
    - **Parse** (`snd_shader.cpp`): `subtitleN [cK] <seconds> "<text>"` and `subtitlecombatN ...` into the shader
      (`preySubtitles`, appended to `idSoundShader` after Quake 4's data), in number order; N none = 1, K 1-4 the
      line, a combat line three lines further down, a repeated N replaces the earlier line; a malformed line warns
      and is skipped. `bleep <entry> <delay> <duration>` into `preyBleep*`. Checked offline against every shader:
      all 1256 lines read (none names a `cK`: dialogue is on line 1, combat lines on line 4); 1173 of their 1174
      keys are in `english001.lang` (the other is a blank `" "`). A bleep's entry is the shader's sample, 0-based:
      the four `player_pain_*` shaders bleep entry 11, their twelfth sample (`tommypain12.wav`).
    - **Show** (`Session.cpp` `DrawPreySubtitles`, `snd_prey.cpp`): each frame, over the game view (after the
      game's own drawing and its HUD, before the wipe and console), every sound playing in the current sound world
      whose shader has subtitles (looping ones aside) puts its last line whose time has come on that line; a line
      lasts until the next one's time, the last one until the sound ends. `guis/subtitles.gui` (Prey's file, loaded
      for Prey only) gets `subtitleTextN` (the key's string) and `subtitleAlphaN` 1, or "" and 0; drawn only while
      a line shows. `g_subtitles` (new, retail's flags and default: archived, **0**; the localized default configs
      set 1, the English one nothing) off empties them.
    - **Profanity** (`com_profanity`, new, retail's default **1**, archived, no cheat): with 0, the subtitle text
      shows `#str_41028` ("!@#$", the string retail keeps beside its `<PROFANITY>` marks) in place of each marked
      part (45 of the 46 marked strings are subtitles), and the mixer silences a bleep's entry from its delay for
      its duration (`PreyBleepSilences`; 56 shaders, e.g. `gen_tom_diefucker05` 0.4 s for 0.6 s). OpenAL takes a
      channel's gain once per mix block (4096 samples, 93 ms), so every block overlapping the window is silent: the
      word never shows through, up to a block on either side goes too. With 1 the words stay in text and sound.
    - D3/Q4: the parse and draw are Prey-only and the bleep test sits behind the title check; the two cvars exist
      (and are archived) in every title, read only by Prey's code.
    To check, in `roadhouse` with `g_subtitles 1` (or Options > Game > Subtitles): `testSound rh_tom_mirror1`
    (Tommy at the mirror: four lines bottom centre, changing at 1.4, 2.9 and 6.0 s, the last until he stops);
    `testSound gen_tom_diefucker05` with `com_profanity 1` ("[Tommy] Die Fucker!", heard whole), then `com_profanity
    0` ("[Tommy] Die !@#$!", the word silent); `g_subtitles 0`: no text. **User check passed 2026-11-26** (the
    `testSound` checks above: "they work fine").
    **After P4, on its own branch (user, 2026-11-26)**: this layer becomes the one subtitle layer for the titles whose
    lines the engine can see. Quake 4 feeds it from its lipSync decls: each of the 2268 has the name of the voice
    line's sound shader and a `text` key; one block per line; opt-in, since retail Quake 4 showed none. One DUDE
    "Subtitles" setting writes each title's own switch through the mod cvar shim: Prey `g_subtitles`, Phobos
    `g_showSubtitles`, Doom3[CC]'s. Mods whose lines live in their own game library keep drawing them as they do:
    - Phobos: 307 `sys.showSubtitle(name, text)` script calls timed by `sys.wait`, its own `subtitles.gui`.
    - Doom3[CC]: per-map caption files keyed by the sample's name, hooked into `idEntity::StartSoundShader`.
    Doom 3 and RoE ship no transcripts.
11. `jawFlap` / `SSF_VOICEAMPLITUDE`: the voice amplitude the game reads for lip movement. **Built 2026-11-26**:
    - What the game does with it (SDK `hhAnimatedEntity::JawFlap`, every frame for actors, monsters, the player):
      it reads `CurrentVoiceAmplitude( SND_CHANNEL_VOICE )` from the head's emitter, then the body's. Each
      `jawbone_*` joint turns by `jawflapR_*` and moves by `jawflapT_*` times the amplitude past its `jawflapRMin_*` /
      `jawflapTMin_*`. `g_jawflap` (game) and `noJawFlap` (spawn arg) switch it off.
    - The engine side: `idSoundEmitter::CurrentVoiceAmplitude( channel )`, appended to the interface (frozen ABI;
      P5's facade maps Prey's own slot to it). It is Doom 3's `CurrentAmplitude` measure (`FindAmplitude`: the
      raw sample, volume and distance aside, its peak-to-peak over the next 512 samples through atan - 0 silent, 1
      at half the full range, ~1.4 at most) over the channel's sounds whose shader carries `jawFlap` only (the SDK:
      "include in findamplitude queries"); 184 of the 204 such shaders have all their samples in the paks, and 20
      name files Prey does not ship (`rh_gf_quitscrewin`, `rh_dalton_sitdown`, ...).
    - `FindAmplitude` gains a required-flags argument (default none: Doom 3's and Quake 4's calls unchanged).
    - Under the null game nothing animates a jaw yet (P5). To check it, the console command `testVoiceAmplitude
      <shader>` (Prey only, cheat, like `testSound`) plays the shader as `testSound` does and prints the amplitude
      every 0.1 s as a bar. Offline, the same measure on `rh_tom01`'s sample ("Doesn't anyone ever clean this
      place?", 1.6 s): 0.9-1.2 on the words, 0.16 and 0.02 in the two gaps (0.7 s, 1.2 s), 0 at the ends.
    To check, in `roadhouse`: `testVoiceAmplitude rh_tom01` (bars that rise on the words and drop in the gaps,
    about as above, a block later); `testVoiceAmplitude rh_tom_mirror1` (no `jawFlap`: it says so, 0 throughout).
    **User check passed 2026-11-26** ("seems to work as intended"): `rh_tom01` read 0.7-1.3 on the words and
    0.03 / 0.02 in the gaps at 0.8 s and 1.3 s, the offline curve 0.1 s later; `rh_tom_mirror1` 0.00 for its 15.5 s.

**Order**: the GUI first (1-7), because the main menu shows it now in the null game and the user can check it; then
the sound engine side (8-11) with console tests; the game-driven parts wait for P5. **Gate**: the main menu navigable on
GL3 and Vulkan (buttons, frames, one tab page at a time, credits, key binds), the HUD GUIs drawing through `testGui`,
the sound features verified by console tests.

**Gate run** (started 2026-11-26, all eleven items passed the user's checks):
- **Offline** (`build/branch-snapshots/prey-gui-tree/run_all_guis.sh -- --list .../all_guis.txt`, D3BASE the Prey
  install): all 106 GUIs parse with the current build, output identical to item 7's run; only the harness's own
  warnings (no cvars, no string table).
- **Sound**: items 8-11's console tests passed (the user, on Vulkan); the sound code does not depend on the renderer.
- **Main menu, by hand on GL3** (the items were checked on Vulkan): `./run-prey.sh +set r_graphicsAPI opengl3`;
  button art and hover, the Options panels' frames, one tab page at a time (Video and its Advanced side tab,
  Controls and Profiles), Options > Audio's volume tick, the credits, the cursor; `testGui guis/help.gui` (bindings
  lit by group).
- **In-game GUIs, both renderers**: `tools/prey/smoke-guis.sh vulkan`, then `opengl3`. One run each: the menu, then
  15 GUIs through `testGui` (`hud`, `mphud`, `vehicles/shuttlehud` / `railhud` / `shuttle1`, `weapons/auto_cannon` /
  `hider` / `sniperoverlay` / `soulstripper`, `wallwalk`, `help`, `scoreboard`, `chat`, `spectate`, `map/loading`),
  a screenshot of each; `summary.txt` lists each GUI's warnings and its screenshot. Without the game library the
  HUDs show their empty state (no health, no ammo). The first run (Vulkan, 2026-11-26) crashed 0.3 s in: the script
  passed its sequence as 88 `+` commands, and Doom 3's `ParseCommandLine` keeps 32 (`com_consoleLines`) without
  checking. Line 33 landed on the console's cvars (`con_notifyTime`, `con_noPrint`; core dump) and
  `RegisterStaticVars` read a NULL name. The script now writes the sequence to `nullgame/smoke-guis.cfg` in its
  config copy and passes one `+exec`. The engine drops `+` commands past the 32nd with a warning, and
  `idCmdArgs::AppendArg` drops arguments past its 64 / 2 KB (all titles: branch `fix/cmdline-bounds` off master,
  twin `a9f14c1f` here; checked offline against the built idlib: 100 long arguments stop at 11, 100 short ones at
  64, nothing past the object written).
- **Before the P4 squash**: merge the all-title branches into master and leave their twins out of the squash:
  `fix/vk-zero-alpha-opaque` (twin `959d4a54`), `feat/textures-uncompressed-default` (twin `07cb2b03`),
  `fix/cmdline-bounds` (twin `a9f14c1f`).
- **Smoke runs passed their log check (2026-11-26)**: `logs/prey-guis-vulkan-20261126-090420` and
  `logs/prey-guis-opengl3-20261126-090431`. Both exit 0 and reach the end; 0 warnings on the menu and on all 15 GUIs
  on both renderers. The startup's warnings are the 31 known menu settings above, each printed twice. 16 screenshots
  each (Vulkan `shot00002`-`00017`, GL3 `shot00018`-`00033`). Each run took ~4 s, so each GUI was up for only about
  0.1 s before its screenshot: the console's `wait` counts command-buffer passes, which the engine makes once per
  input event as well as several times a frame (stock Doom 3), not frames. The script now waits 600 passes per
  GUI (about a second) and twice that on the menu, so a GUI that fades or slides in is settled when its screenshot
  is taken. The screenshots are the user's to check. Rerun with the longer waits (`logs/prey-guis-vulkan-20261126-090737`,
  `logs/prey-guis-opengl3-20261126-090846`, ~26 s each): clean again, 0 warnings on the menu and all 15 GUIs.
- **Gate passed 2026-11-26** (user: "done" - the screenshots, the GL3 main menu pass, the music and master sliders
  against the menu's overture). Squash preconditions checked read-only: the three all-title branches each sit
  one commit on master `842ddcda`, each twin is the same patch (`git patch-id`), and the three stack on master
  without conflict (7 files); P4's own change on top is 30 files, +2736 / -43.
- **Open, raised by the user at the gate's end (2026-11-26)**:
  1. **Prey's loading screens show no picture in DUDE.** Prey ships one loading GUI, `guis/map/loading.gui`,
     whose backdrop is `background "gui::image"` and whose title is `gui::friendlyname`; DUDE's
     `LoadLoadingGui` sets neither for Prey (it fills Quake 4's `loading_bkgnd` / `loading_levelname` from a mapDef
     `loadimage`, which no Prey mapDef has), so the screen loads with no picture and no level name. Retail's
     lookup (openPREY's reading of `idSessionLocal::LoadLoadingGui` / `idFileSystemLocal::FindMapScreenshot` in
     `PREY.exe` 1.4, `docs/dev/levelshot-capture.md`): a loading save's own screenshot; then
     `guis/assets/loading/<map>` (Prey ships 33, `.tga` and `dds/`); then an addon pak's copy; then the generic
     `guis/assets/loading/loading`. The title: the mapDef's `name`, localized, else the map's name (openPREY's
     `Session.cpp`). Engine-side, so it can be done and checked under the null game. **Built 2026-11-26** (user:
     fix it in P4 first), in `idSessionLocal::LoadLoadingGui`, Prey only: `gui::image` is a loading save's own
     screenshot (`savegames/<save>.tga`, its images reloaded as the load menu does), else
     `guis/assets/loading/<map>` when its `.tga` is there, else `guis/assets/loading/loading`; `gui::friendlyname`
     is the mapDef's `name`, localized, else the map as named to the load. Not done: retail's copy out of an addon
     pak not mounted yet. Checked offline (the paks' file list, `def/maps.def`, `english001.lang`): all 22 levels
     get their own picture and their chapter title (`roadhouse` "Last Call", `feedingtowera` "Escape Velocity", ...
     `spherebrain` "Mother's Embrace"); the three deathwalk maps, which retail appends to the level rather than
     loading alone, get the generic picture and their map path. The GUI is a `menugui`, so it keeps 4:3 as the
     menus do. A save's screenshot can only be checked once saving works (P5). To check: `map game/roadhouse` from
     the console or menu (the roadhouse key art, "Last Call" across the top), `map game/lotaa` ("Rites of
     Passage"). User check pending.
  2. **Recapturing the loading pictures, maybe, with openPREY's method**
     (github.com/themuffinator/openPR06, `docs/dev/levelshot-capture.md`; a copy in `build/refs/openprey`).
     Retail's art is 4:3 (1024x1024 squares holding a 4:3 view). openPREY recovers each picture's camera from the
     art: probes with linear depth, RootSIFT matches, PnP with RANSAC, solves at 0.2-0.5 px; seeds from the player
     starts, cube-face probes for the multiplayer views. It then re-renders the set there with every light shadow
     mapped, 1.4x supersampled, plus left / right / top / bottom tiles continuing the view's projection plane, so
     a wide or tall screen shows real scene instead of stretched edges. 31 sets ship. Two are held back
     (`loading` and `roadhouse` are key art), and `feedingtowera`'s is staged in a copy of `roadhouse`, frozen at
     43.4 s. The retail cameras are in its `poses.json`. For DUDE this would be generated art
     (the assets repo, like the PBR and AO packs), captured with DUDE's renderer; which renderer settings
     (retail-like or DUDE's own) is the user's call. **Built after the P4 squash** (user, 2026-11-26: "recreate the
     loading images as 21:9 ... behind a CVAR", "taken at Nightmare Path Tracing"), branch `feat/prey-wide-loading`:
     - `tools/prey/loading-cameras.txt`: openPR06's 32 solved retail cameras (its `poses.json` at `d2510380`,
       GPLv3, attributed); `feedingtowera` is left out (a scripted moment of roadhouse's end that openPR06 stages in
       a copy of roadhouse; the null game runs no scripts), `roadhouse` and `loading` are key art.
     - `tools/prey/capture-wide-loading.sh [set ...]` (the user runs it): per set, the null game on Vulkan at
       `dude_preset 5` + `dude_rtx 2` (Nightmare, Path Tracing) rendered at native resolution (`r_renderScale 1`;
       the preset's own 0.75 is for frame rate), a 2520x1080 (21:9) window under XWayland, the camera held at
       the retail camera for 3 s of game time (Path Tracing's lighting has settled by then; user, 2026-11-26: 5 s, then 3), then
       `screenshot guis/assets/loading/wide/<set>.tga` and quit. The null game's hor+ field of view (90 degrees at
       4:3, widened) gives the 21:9 picture retail's vertical field of view, so the retail 4:3 picture is its
       middle. The pictures are packed into `~/.local/share/dude/prey/base/z_prey_wide_loading.pk4` (a rerun of
       some sets replaces only theirs); `summary.txt` flags a run that was not path traced (no ray query, or
       `dude_rtx` not 2), a preset other than 5, another render scale or SDL video driver, a missing picture or a
       wrong size.
     - Null game: `viewShot <delayMsec> <file> <x y z pitch yaw roll> [command]` (holds the camera, ignoring
       input, takes the screenshot after the delay in game time, then runs the command), and `setviewpos` takes
       a roll (two multiplayer cameras are rolled: `dmescher` 86 degrees, `dmtunnelrat_8` 180).
     - `com_preyWideLoading` (archived, default **1** since 2026-11-29, user: "active by default but only if your monitor
       is wider than 4:3"; was 0): on a screen wider than 4:3 (aspect above 1.4, where menus fit to 4:3, as Quake 4's
       widescreen loading screen) a level whose wide picture is installed loads over it, the same view whose 4:3
       middle is retail's; a 4:3 screen keeps retail's picture, and 0 keeps it everywhere. Fidelity: the widened
       picture is DUDE's; retail stretched its 4:3 one. A save's own screenshot still comes first, as retail, and fills the screen the same way (since 2026-11-29: it is captured at the screen's shape, 1280x720 on a 1440p screen, and the 4:3 menu squeezed it; the load menu's thumbnail is unchanged). The picture fills the
       whole screen (`idWindow::DrawBackground`, as the menu's still of the game does), cut to the screen's shape
       rather than stretched: a 16:9 screen shows its middle 16:9, a 32:9 screen its middle band. The title bar
       and the progress bar stay where the 4:3 layout puts them.
     - Not done: retail's two-pass camera work for staged scenes; the multiplayer maps were never loaded in the
       null game before (the P3 sweep covered the 25 single-player maps), so their runs are the first.
     - First run (2026-11-26, `logs/prey-wide-loading-20261126-092939`): all 32 written and path traced, user: "good
       results" except two. Every picture came out 2226x1097, not 2560x1097: SDL ran on Wayland, where a window is
       sized in the desktop's scaled units, and the main display (2560x1440 at scale 1.15) is 2227 of them across, so
       KWin narrowed the window (and stretched its 2226 pixels to the display). The null game widened its view to the
       window it got, so the pictures are undistorted but 2.03:1, and the scene was rendered at the preset's 75% and
       upscaled by FSR2. The session reads each picture's own shape from its TGA header (`imageAspect` in the GUI
       state) and crops to that, whatever window the capture got. For the second run (user, 2026-11-26: "images with
       a height of 1080"): 2520x1080 by default, the runs under XWayland (`SDL_VIDEODRIVER=x11`; KDE's
       `[Xwayland] Scale=1.15`, "apply scaling themselves", gives X windows the display's own pixels, 2560 across)
       and at `r_renderScale 1`. Trial on `biolabsb` (`logs/prey-wide-loading-20261126-142402`): SDL x11, window,
       swapchain and picture 2520x1080, render scale 1, 10.9 s; user: "trial looks right". Its two warnings are
       `r_fullscreenDisplay` naming a monitor XWayland does not report by that name, which only a fullscreen
       window would use. Second run (2026-11-26, `logs/prey-wide-loading-20261126-142547`, 3 s at each camera): all
       32 at 2520x1080, SDL x11, render scale 1, path traced, exit 0, 6.5-10.5 s each (4 min 19 s in all); 50
       ragdolls posed from their saved bodies across 7 maps; the pack is 145 MB. `girlfriendx`'s one MD5 in bind
       pose is a model with no animation to pose from, as in the first run, not a ragdoll.
       - T-posed bodies: `env_ragdoll_*` (Prey's `hhAFEntity_WithAttachedHead`, 33 figure classes) lie where their
         map saved them ("body <name>" keys, idAF::LoadState); the null game, having no physics, drew them in bind
         pose. It now poses them from those bodies as idAF does (`AFRestPose` in NullGameDressing.cpp; the load line
         counts "ragdolls in their saved pose"). Ragdolls in front of a capture camera: `biolabsb` (the closest,
         211-358 units), `biolabsa`, `feedingtowerb`, `superportal`, `salvageboss`. **User check passed
         2026-11-26** on the `biolabsb` trial capture ("5 ragdolls in their saved pose, 0 in bind pose").
       - Black sky: `dmshuttle1`'s Earth window (openPR06's notes name this view: a black fog light,
         `fogs/basicfog` `_color 0 0 0`, wraps the `textures/editor/skyboxportal` brush above it). The sky camera is
         found; DUDE's fog passes (GL and Vulkan) fog only lit surfaces, as retail, and the sky portal surface is
         unlit. User bisect: `r_skipFogLights 1` brings the Earth back. Cause: the fog pass also draws the volume's
         far side (back-face caps, depth LESS) wherever it lies in front of the depth buffer, and the Vulkan/GL3
         depth prepass left the sky window out as a far-plane sky (`RB_RHI_IsSkyMaterial`: unlit, screen texgen),
         so the black caps painted over it. Retail (and openPR06, from `PREY.exe`) draws the sky view first and the
         window keeps that colour while writing its own depth, which stops the caps. Fixed for Prey's
         `skyboxPortal` only (`idMaterial::IsPreySkyboxPortal`): it seals its depth in the prepass, its stage draws
         at that depth instead of pinned to the far plane, and the G-buffer marks it as the game portals are (AO
         mask 0), so SSAO, SSR, RT reflections, RTGI, RTAO, RT shadows and the ReSTIR / path-tracing apply leave it
         alone. RoE's `portalSky` is unchanged. Effect in every Prey sky-portal map (16): a window now hides what
         lies behind it, as in retail. GL3 and Vulkan; the legacy ARB2 path always wrote it. First build of it
         (user: "even worse, now even skipfoglights won't show the sky"): the stage's program, `portalsky`
         (RoE's portal-sky shader), pins every vertex to the far plane (z = w), so against the window's own depth
         nothing drew. `portalsky.vert` now leaves z alone when `u_localParam0.w` is set, which only the Prey window's
         stage sets, and that stage tests its depth LEQUAL (both transform its vertices with the same invariant
         `u_mvpMatrix * position`, so the depths match). **User check passed 2026-11-26** (`dmshuttle1`: "Earth
         shows").
     To make them: quit the game, then `tools/prey/capture-wide-loading.sh` (32 runs of ~15 s; keep hands off
     while each window is up); then `com_preyWideLoading 1` and `map game/biolabsa`. Captures and the look are
     the user's to judge.
- **Settings Prey's menu names that DUDE lacks**: the one warning class left in a Prey run's log (32 settings, from
  `mainmenu.gui` and `mpmain.gui`; P3's gate left them to P4). Classified from Prey's SDK and from the static cvar
  records in retail `prey.exe`:
  - 20 are the game library's (SDK `SysCvar.cpp`), there once P5 loads it: `g_crosshair`, `g_decals`,
    `g_mapCycle`, `g_password`, `g_runMapCycle`, `g_showHud`, `g_useDDA`, `r_aspectRatio`, `si_fragLimit`,
    `si_gameType`, `si_maxPlayers`, `si_name`, `si_pure`, `si_spectators`, `si_teamDamage`, `si_timeLimit`,
    `si_usepass`, `si_warmup`, `ui_autoSwitch`, `ui_showGun`.
  - 12 are retail's engine's, missing in DUDE (retail default, menu place):
    - `s_musicVolume_dB` 0 (Audio: music volume). Retail scales a music-class sound by it in place of
      `s_volume_dB` (openPREY, read from `PREY.exe` 1.4). **Built 2026-11-26** (user: add it to P4): the cvar with
      retail's default and flags (sound, float, archived; in every title, read only by Prey), and the mixer
      (`AddChannelContribution`) takes it in place of `s_volume_dB` for Prey's music class (4), so the master volume
      no longer moves the score. Music-class sounds: 126 shaders, the score (`sound/music/score/`) and the main
      menu's overture (`guisounds_menu_music`); the jukebox and the `mapload_*` music are other classes and keep the
      master volume, as in retail. To check, at the main menu: Options > Audio's music slider changes the overture
      as it moves, the master volume slider leaves it alone (`s_musicVolume_dB` / `s_volume_dB` in the console show
      the values written).
    - `g_levelLoadMusic` 1 (Audio: music during level loads; the `mapload_*` shaders).
    - `s_useOpenAL` 0 and `s_deviceName` "" (Audio: sound system, device). DUDE always uses OpenAL and picks the
      device with `s_device`.
    - `in_freeLook` 1 (Game: free look). DUDE has no such setting; mouse look is always on.
    - `r_shaderLevel` 0, `r_normalizeBumpmap` 1, `r_correctSpecular` 1, `r_useFastSkinning` 0,
      `r_lowParticleDetail` 0, `r_skipGlowOverlay` 0 (Video > Advanced). These are Prey's renderer's options;
      DUDE's renderer has its own settings (decision 3 keeps the `shaderFallback` stages).
    - `gui_filter_pb` 0 (multiplayer browser: PunkBuster filter), P9.

### 3.10 P5 plan: game library (started 2026-11-26)

P4 closed 2026-11-26 (master `f687be13`). P5 builds Prey's game library from the SDK the way Quake 4's was built
([quake4-port.md](quake4-port.md) 5.6, its Q5): the pristine SDK in a repository of its own, DUDE's headers only, a
measured compile-error inventory, then the idlib layer, the engine interfaces, the loader and the first level.
DUDE side on `feat/prey-p5-game`.

**What differs from Quake 4.** Prey's game is id's Doom 3 game code with Human Head's changes (`src/game`, 137 files)
plus Human Head's own classes (`src/Prey`, 329 files), written against a pre-1.3 Doom 3 engine (`GAME_API_VERSION`
7). Most of what it asks of the engine is therefore Doom 3's interface, which DUDE already is; Quake 4 reshaped far
more (sounds by world id, collision models as objects, effects). Prey's additions are the ones section 1.2 lists, and
P2-P4 built most of their engine side (deforms, beams, game portals, spirit visibility, sound flags, subtitles,
ducking, the spirit-walk effect): P5 hands them to the game. The retail data should run on the SDK's game: openPR06's
script audit (`docs/dev/retail-script-parity.md`) found all 1,028 events and 259 per-class event tables of retail
`gamex86.dll` in the SDK's game code, by name, argument format and return type.

**Repository** (decision 2): `~/dude-prey-game`, local git (published as `dude-prey` when the user decides):
- `4a5ecf3` the SDK as released 2006-10-13 (code.idtech.space `b96d945`; the ReadMe's "pure 1.02 code"), line
  endings normalised and nothing else changed (all 649 files checked against the original with CRs stripped), the
  EULA and ReadMe byte for byte, `examples/` left out;
- `bf2178a` Linux include paths: `src/idLib` becomes `src/idlib` (the name 236 sources include it by), 94 includes
  in 22 files spelled in their file's case, and two includes Visual C++ found through the including file's folder;
- `3825a6a` CMake (the 231 sources of Human Head's `2005game.vcproj`, its Windows spellings resolved regardless of
  case; `HUMANHEAD` and `_D3SDK` as its Release build; DUDE's flags and idlib; output `prey.so`, the library the
  Prey title loads) and `src/idlib/precompiled.h` as an adapter to DUDE's headers (DUDE's idlib, engine interfaces
  and `framework/Game.h`, then Human Head's profiler macros, compiled out as in retail, and Human Head's idlib
  additions); the three engine headers game code includes directly forward to DUDE's;
- `6535d1a` README: licence, layout, building, provenance;
- `cb8937c` and `10a3254`: P5.2's game-repository half (below).

DUDE: `tools/prey/build-preygame.sh [--inventory]`, Quake 4's script for Prey (`PREYGAME_DIR`, default
`~/dude-prey-game`; `prey.so` built with `base.so`'s flags; `prey.buildinfo`). The inventory is
`tools/quake4/q4game_inventory.py`, which knows no title.

**Steps and gates** (Quake 4's, renumbered):

0. **P5.0 dhewm3 ABI.** `tools/check_dhewm3_abi.py`: 0 breaks on 2026-11-26 (P1-P4 only appended: virtuals at the
   end of `idCommon`, `idDeclManager`, `idRenderWorld`, `idSoundWorld`, `idSoundEmitter` and others). Gate: 0 after
   every P5 step.
1. **P5.1 build skeleton** (done 2026-11-26): the repository and the script above. First inventory: 231 of 231
   sources fail, 1,000 distinct errors (errors early in `Game_local.h` hide the ones after them; Quake 4's count
   rose before it fell). By work package (each error counted once, in the package it reads as):

   | Work package | Distinct errors | Largest items |
   |---|---|---|
   | **Human Head idlib layer** (P5.2) | 393 | `idBitMsg::ReadBool` / `WriteBool` 193, `ReadVec3` / `WriteVec3` 16, `PreyStack` and `prey_interpolate.h` templates that only Visual C++ accepts (two-phase lookup) 59, `TRUE` / `FALSE` / `BOOL` / `DWORD` 84, `idMsgQueue`, `idVec3::hhToMat3` / `DirectionMask`, `MASK_POSX`... |
   | **Renderer interface** (P5.3) | 171 | render entity fields `beamNodes` / `declBeam` / `onlyVisibleInSpirit` / `onlyInvisibleInSpirit` / `lowSkippable` / `eyeDistance`, `renderLight_t::lowSkippable`, `renderView_t::viewSpiritEntities`; `DEFORMTYPE_*` 36, `SHADERPARM_ANY_DEFORM*` / `SHADERPARM_MISC` 41; `hhBeamNodes_t`, `MAX_BEAM_NODES`, `BEAMCMD_*`; `SetScopeView` / `SetShuttleView` / `IsScopeView`; game portals (`IsGamePortal`, `NumGamePortalsInArea`, `GetSoundPortal`); `GuiTrace` with `guiPoint_t::frac`; `IntersectBounds`; `FindBeam` |
   | **Game interface** (P5.3) | 114 | the engine-facing half of Prey's `game/Game.h` (`SCRIPT_DEFAULT*`, `GAME_PLAYERDEFNAME*`, `USERCMD_ONE_OVER_HZ`, `BUTTON_ATTACK_ALT`, `idGameEdit::ANIM_GetAnimFromArgs`, `MemInfo_t::animAssetsTotal`) and its cascades (`gameLocal` 40) |
   | **Content bits and surface types** (P5.3) | 92 | Prey's `CONTENTS_*` from bit 16 (`SHOOTABLE` 25, `FORCEFIELD` 17, `GAME_PORTAL` 8, ...), `SURFTYPE_WALLWALK` / `FORCEFIELD` / `PIPE`, `NUM_SURFACE_TYPES`, `idCollisionModelManager::ContentsName` |
   | **Common, decls, files, GUIs, sys** (P5.3) | 68 | `idDeclManager::Set/GetInsideLevelLoad`, `idFXSingleAction::useAxis` / `dir` and `fxAxis` (Prey's FX decl fields), `MaterialKeyForBinding`, `FixupKeyTranslations`, `SetGameSensitivityFactor`, `OpenExplicitFileAppend`, `idUserInterface::CallStartup` / `Translate`, the Logitech G15 keyboard display (`idSys::LGLCD_*`, stubs), Human Head's build switches (`GERMAN_VERSION`, `ID_VERSIONTAG`, `CD_BASEDIR`) |
   | **Visual C++ leniency** (game patches) | 59 | a temporary bound to a non-const reference 30, extra qualification 8, ambiguous conversions 5, protected access, narrowing |
   | **64-bit casts** (dhewm3's x86_64 fixes) | 44 | pointer to `int` in the event system (`gamesys/Class.h`), `AAS_routing`, `prey_script_thread` |
   | **Sound interface** (P5.3) | 27 | `soundShaderParms_t` subtitle and profanity fields, `SSF_VOICEAMPLITUDE`, `SOUNDCLASS_NORMAL`, `RegisterLocation` / `ClearAreaLocations`, `GetSoundParms`, `CurrentAmplitude`'s Prey form, `idSoundShader::GetVolume`, `hhSoundShaderParmsModifier` |
   | **x86 inline assembly** | 6 | `Pvs.cpp`'s stack-overflow trap, compiled only when `GOLD` is 0 (Human Head's development builds); with Human Head's build switches it drops out |
   | Other / cascades | 26 | incomplete types and parse errors behind the above |

   Three game methods hide DUDE virtuals instead of overriding them (they would compile and never be called): Prey's
   `ServerClientConnect( int )` (no GUID), `ClientPrediction( int, const usercmd_t * )` (no `lastPredictFrame`) and
   `GetBestGameType` returning an `idStr`: API 7's signatures, for the Prey game interface to take as they are.
2. **P5.2 Human Head idlib layer.** Split as Quake 4's Raven layer was: Human Head's methods on id's classes
   (`idBitMsg` bool and vector calls, `idVec3` helpers, ...) go into DUDE's idlib, non-virtual and without data so
   the ABI check stays at 0, checked bit-identical against Human Head's own implementations with a scratch harness
   that is not committed; Human Head's own types (`hhSinOscillator`, `PreyStack`, the interpolators, `CRC8` /
   `CRC16` / `Honeyman`) and build switches (`licensee.h`: `GOLD`, `GERMAN_VERSION`, ...) stay in the game
   repository as Human Head wrote them, with the template fixes standard C++ needs. Gate: no idlib error left.
   **Done 2026-11-26: 1,000 -> 587 distinct errors, none in idlib code; the ABI check at 0 breaks.**
   - DUDE's idlib, written for DUDE with Human Head's code read for what it does: `idBitMsg::WriteBool` /
     `ReadBool` (one bit), `WriteVec3` / `ReadVec3` and `WriteMat3` / `ReadMat3` (the floats in order, rows of a
     matrix; read one statement per float, since argument order is unspecified), `idVec3::hhToMat3` (forward, left
     and up from `NormalVectors`), `DirectionMask` (two bits per axis, negative then positive) and the static
     `FromDirectionMask`. Human Head's `idVec3( int directionMask )` constructor is not taken: a constructor from
     `int` would also accept a float (`idVec3( 1.0f )` would become a mask), so its one caller in the game
     (`game_shuttle.cpp`, the shuttle's thruster directions) names `FromDirectionMask`. A scratch harness (DUDE's
     new code against Human Head's, not committed) checked 2,696,667 cases with 0 differences: `DirectionMask` on
     1,000,000 vectors including zeros, signed zero, infinities and NaN; every mask from -4096 to 4096 through
     `FromDirectionMask`, and the round trip of the 27 axis directions; `hhToMat3` on 1,000,000 directions,
     bit for bit; 20,000 random messages of bools, bits, vectors and matrices written byte-identical both ways and
     read back the same, including a bool read past the end (both true).
   - Game repository (`cb8937c`): Human Head's retail build switches in `precompiled.h` (`GOLD` 1,
     `GERMAN_VERSION` 0, game portals pass PVS and sound, the deathwalk map loads with every level, the in-game
     entity inspector on; `INGAME_PROFILER_ENABLED` 0, the one difference from retail, because the profiler is an
     object of Prey's engine; it only profiles), Windows' `BOOL`, `DWORD` (32 bits) and `TRUE` / `FALSE`;
     `hhStack` in standard C++ (`this->`, its top through `operator[]`, since DUDE's `idList` keeps its storage
     private); `hhSinOscillator::SetMaxValue` wrote a misspelled member, a function nothing calls.
   - Game repository (`10a3254`): `src/idlib/PreyIdlib.h` / `.cpp` with what Human Head's idlib gave only the
     game, as Human Head wrote it: the direction-mask macros, `FLOAT_IS_INVALID` (on DUDE's 32-bit-safe
     `FLOAT_IS_*`), and its copy of id's network message queue `idMsgQueue` with its `WriteToMsg` / `ReadFromMsg`
     / `GetDirect`; and `AI_pathing.cpp`'s queue offset as `offsetof`, dhewm3's x86_64 fix of the same id code.
3. **P5.3 Prey game interface.** As Quake 4's `neo/quake4/`: where Prey asks a shared interface for more, appended
   virtuals and enum values; where Prey reshaped a type, a Prey version under a name of its own in `neo/prey/`
   (`renderEntityPrey_t`, `renderViewPrey_t`, `soundShaderParmsPrey_t`, `idGamePrey` with API 7's signatures, ...),
   converted to the engine's structs by the facade, with a header only the game library includes mapping Human
   Head's names onto them, so a Doom 3 struct handed where a Prey one is expected is a compile error. The content
   bits and surface types as Prey numbers them (P3 step 9 reads them engine-side already), the deform enum and the
   `SHADERPARM_*` names Prey's deforms read. 64-bit: dhewm3's x86_64 fixes of the same id event and script code,
   hunk by hunk as for Quake 4, then openPR06's audit's two checks (each event callback's C++ parameters against its
   format string, and `LOCALSTACK_SIZE` for 64-bit slots). Gate: `prey.so` compiles and links; Doom 3, RoE and
   Quake 4 smoke runs by the user; the ABI check at 0.
   **As built (2026-11-26): every game source compiles against DUDE's headers (inventory 587 -> 0), and `prey.so`
   links (debug build 47 MB): its undefined symbols are libc, libm and pthread only, `GetGameAPI` its one export.
   The ABI check at 0 breaks. **Gate passed 2026-11-26**: the user's Doom 3, RoE and Quake 4 smoke runs on this
   build ("all three fine").** Linking took two more steps: `idDeclSkin::RemapShaderBySkin` inline in its header (the game
   calls it; a game library cannot link the engine's functions, as Quake 4's `idDeclTable::TableLookup`), and
   Human Head's `prey_math.cpp` (its `hhMath` helpers) built with the game.
   - DUDE (`f0a1208f`): `neo/prey/GamePrey.h` (`idGamePrey`, Doom 3's API 7 with Human Head's changes; the
     engine-facing half of Prey's `Game.h`; `refSoundPrey_t`; Prey's buttons: `BUTTON_ATTACK_ALT` is bit 3, which
     moves scores and mouse look up a bit; surface types past Doom 3's first eight; the FX orientation names),
     `RenderWorldPrey.h` (render entity / light / view / GUI point / model trace with Prey's fields and 13 shader
     parms, `idRenderWorldPrey` with game portals and sound areas, inline conversions to the engine's types for the
     engine calls the game makes directly), `SoundWorldPrey.h` (sound parms with the subtitle line and profanity
     mute, the parms modifier, emitters and worlds, Prey's flag numbering and its conversion to the engine's bits
     17-20), `GameNamesPrey.h` (the game's names for all of it, Prey's content bits onto the engine's
     `PREY_CONTENTS_*`, and the beam commands onto the engine beam decl's). Prey's `PS_BLOCK_SOUND` is bit 8, the
     bit the engine already floods for Quake 4's gravity zones. Appended engine calls (implemented): decl manager
     `Set/GetInsideLevelLoad` (the manager's own flag), `FindBeam`; collision `ContentsName`,
     `WillUseAlreadyLoadedCollisionMap`, `AppendMap` (the deathwalk append: warns once, not built yet, P5.5); render
     system scope and shuttle views (recorded; the material stages limited to them come with P5.5) and
     `LogViewRender` (none); render model `IntersectBounds` (liquids) and `SetGameUpdatedModel` (no-op); common
     `FixupKeyTranslations`, `MaterialKeyForBinding` (HUD tip key pictures, 6.1), `SetGameSensitivityFactor` (the
     rifle zoom's look factor, in the user command generator on mouse and stick; 1 unless Prey's game sets it);
     GUIs `CallStartup`, `Translate` (not drawn yet), `GetMouseState`, `Set/DebuggerInteractive`; file system
     `OpenExplicitFileAppend`. Non-virtual: the Logitech G15 keyboard display calls on `idSys` (no-ops),
     `idSoundShader::GetVolume` and Prey's form of `GetParms`. Decl data: `idDeclFX::preyActions` (each action's
     `useAxis`, by name or number, and its `axis` vector, appended to the engine-allocated decl and listed in the
     ABI checker's appendable records), `idDeclBeam`'s command field named `index` and the `SplineAddSin` keyword
     (no retail beam uses it; the game has a case for it).
   - Game repository (`4c1103c`, `93f23b3`, `e1b6537`): `game/Game.h` split, as Quake 4's; `idEntityPtr`'s
     definitions below `gameLocal` and `gameError` for the script header (dhewm3's fix); the engine's model and
     particle calls with the engine's own entity and view; FX orientation and beam commands through the engine
     decls; dhewm3's eight x86_64 commits of the same id code, hunk by hunk (the ones Human Head's edits moved placed
     by hand), script slots `intptr_t` and the local stack doubled (openPR06's second check); pointers carried
     whole through an anim event's argument; the Visual C++ leniencies, each keeping retail's behaviour (const
     reference parameters, event tables, NULL event arguments as 0, null tests, `Max`). Retail quirks kept as
     retail built them (6.1): three float assignments to vectors that Human Head's `idVec3( int directionMask )`
     turned into direction masks, the debris spawner's blood directions, the rocket launcher's broadcast.
   - Not yet checked: openPR06's first check (each event callback's C++ parameters against its format string) is
     the P5.4 load's job, where the engine can list them.
4. **P5.4 load.** `run-prey.sh` starts `prey.so` instead of the null game: `GetGameAPI`, `Init`, the main menu with
   the game's cvars (the 20 game-library settings of 3.9's gate list resolve), a clean quit. Gate: boot and quit on
   both backends, no new warnings.
   **Built and first run 2026-11-26.** First boot: `prey.so` loaded, 1,028 event definitions (retail's count) and
   366 classes, then the script compile stopped at `map_roadhouse.script` line 1796 (`float waterPosLowest =
   waterPos_z`): dhewm3's x86_64 fix types a vector's components "vector float", which the compiler's initializer
   check compared with `float` by pointer; fixed in the game repository (`c9d0a49`; dhewm3's own compiler has the same
   comparison, never hit by Doom 3's scripts). Second boot (Vulkan): the main menu (user), every script compiled
   (2,987 functions, 92,650 statements), a clean quit; the 20 game-library settings of 3.9's list resolve, and the
   11 warnings left are retail's engine options DUDE replaces (3.9). Cosmetic: the compile line prints "-nan ms".
   GL3: the same (user). **P5.4 gate passed 2026-11-26.**
   - `neo/prey/GamePrey.cpp`: `GamePrey_Load` hands the library `gameImportPrey_t` (the engine's systems; its sound
     system is the engine's, the game only mutes it) and installs adapters as the engine's `game` / `gameEdit`:
     `idGame` onto `idGamePrey` (Prey faces of the session's render and sound worlds; connect without a GUID,
     prediction without the last-frame flag, the best game type copied out; no main-menu hook or map loading GUI
     query, which API 7 lacks) and a subclass of `idGameEdit` onto `idGameEditPrey` (the engine defines
     `idGameEdit`'s own bodies once, for Quake 4). `LoadGameDLL` takes this path for the Prey title unless the null
     game is asked for; `UnloadGameDLL` frees the faces.
   - `neo/prey/RenderWorldPrey.cpp`: entities keep the game's own description; the engine gets a converted copy
     (emitter, beam nodes packed for `SetPreyBeamNodes`), deferred callbacks go through a trampoline that converts
     the view, lights are kept as the game gave them, traces hand back the game's own entity. GUI traces take the
     game's interactive mask and report the hit's fraction (`idRenderWorldLocal::GuiTraceMasked`, Doom 3's rule
     otherwise). Not yet: spirit visibility (an `onlyVisibleInSpirit` entity is drawn in no view, as outside spirit
     walk), game portals and the sound areas through them (none reported; the ordinary portal graph), lowSkippable,
     eyeDistance, render demos - P5.5.
   - `neo/prey/SoundWorldPrey.cpp`: emitter faces per engine emitter index; Prey's flags moved to the engine's
     bits 17-20; the parms modifier sets the playing channels' fields, 0 dB included (`Snd_PreyModifyChannels`), a
     channel's parms and amplitude are read from the engine's (`snd_prey.cpp`). Not yet: area locations
     (RegisterLocation), the local reference sound.
   - User commands: `_attackalt` (Prey's MOUSE2 binding) is a button; under the Prey title the generator sets Prey's
     bit layout (alt attack bit 3, scores 4, mouse look 5).
   - `run-prey.sh` starts `prey.so` (`PREY_NULLGAME=1`: the null game, which the capture and smoke scripts ask
     for). Since 12-19 a missing library no longer falls back to the null game (players took the spectator for a
     broken Prey): the engine's missing-library dialog offers the dude-prey download instead.
   - openPR06's first check: `tools/prey/check_event_callbacks.py` reads the game sources and compares each event
     handler's C++ parameters with its event's format (a float travels in another register than an int on x86-64).
     1,621 handlers; the three it found are the three openPR06 reported, none used by retail data, fixed in the game
     repository (`c2035c1`). The same `int framedelay` for an `"ssssdf"` event sits in DUDE's own Doom 3 and RoE game
     code (`idAnimated::Event_LaunchMissiles`): a latent x86-64 bug of dhewm3's, outside this phase.
5. **P5.5 roadhouse.** Spawn, HUD, weapons, AI, scripts, wall-walking, portals, deathwalk, save and load, through to
   `salvage` (section 4's P5 gate); an ASAN pass.
   **Started 2026-11-26.** Found before the first run: deathwalk is the engine's to start. Retail's session puts
   `shouldappendlevel` and `deathwalkmap` in the server info, from the level's mapDef ("deathwalkmap"
   "maps/game/deathwalk1" for the levels, "none" for the deathwalk maps themselves); the game then appends the
   spirit world's collision (`AppendMap`) and spawns its entities (`hhGameLocal::SpawnAppendedMapEntities`), and the
   spirit world's geometry has to be in the level's render world too. DUDE sets neither key yet, so levels load
   without deathwalk (dying ends as Doom 3's does) until the render and collision append exist.
   **Deathwalk append written 2026-11-27** (not yet tried in game). The session sets both keys from the mapDef
   (Prey only, and only when the deathwalk `.map` and `.proc` exist). The collision manager's `AppendMap` loads
   the deathwalk `.cm` after the level's (its models are already named `dw_`, world included: `dw_worldMap`),
   or builds it from the `.map` when the `.cm` is stale. The render world appends the deathwalk `.proc`
   (`SetAppendedMap`, appended to `idRenderWorld`'s vtable; `AppendProcFile`). That `.proc` is one area with no
   portals and no BSP, so its `_area0` becomes the level's last area (`_area<N>`, the name every per-area
   lookup and the RT world use), and a new BSP root on an axis plane between the two worlds' bounds sends that
   side to it. The plane goes where the gap is widest: z for all 17 levels with a deathwalk map (gaps 75 000
   to 117 000 units; the spirit worlds sit at z 118 000 to 123 500). Retail's engine is not public; this is
   built from what its data and game code need. Render demos record the level alone.
   First try (user, feedingtowerc): the spirit world loads and the player revives, but no wraiths. They were
   spawned but never drawn: `monster_deathwraith` is `onlyVisibleInSpirit`, and the facade drew such entities in
   no view. Reviving without shooting is retail: the deathwalk power fills by itself (10 every 0.1 s to 1000);
   wraiths only add to it and give health or spirit.
   **Spirit visibility** (2026-11-27): an `onlyVisibleInSpirit` entity is drawn only in views whose renderView has
   `viewSpiritEntities` (the player's, while spirit walking or deathwalking), an `onlyInvisibleInSpirit` one only in
   the others. Doom 3's frozen `renderEntity_t` / `renderView_t` have no room, so the engine's entity
   (`preySpiritVisibility`, set by the facade's `SyncSpirit`) and view (`viewDef_t::viewSpiritEntities`) carry
   them; `AddAreaEntityRefs` and the ray scene (`R_RtEntitySuppressedInView`) leave a hidden one out. Mirrors and
   the portal sky keep their parent view's flag, a remote camera's view has its own (false). Spirit-only things
   cast no shadow (`noShadow`, as before), so their shadows don't show in views where they are hidden.
   **Game portals in the game's PVS** (2026-11-27): the engine keeps Prey's game portals
   (`RegisterPreyGamePortals`, `RenderWorld_portals.cpp`, after openPREY's reading of retail): a link from each
   portal, sky window, console or portal flow marker's area to its target's. The facade lists them after an area's
   ordinary portals (`NumPortalsInArea`, `GetPortal`, `NumPortals`), so the game's PVS floods through them and its
   network sync counts them; their handles follow the ordinary portals', and `SetPortalState` / `GetPortalState`
   on one set only its own state (no render connectivity changes). `FindGamePortal`, `IsGamePortal`,
   `GetGamePortalSrc/Dst`, `DrawGamePortals` (`g_showGamePortals`) and the AI's `NumGamePortalsInArea` /
   `GetSoundPortal` read the same list. The renderer's own flood and area connectivity ignore them. Load line:
   `N game portals (M dropped: ...)`.
   **Sound through game portals** (2026-11-27, retail `GAMEPORTAL_SOUND`): DUDE's sound world (`snd_world.cpp`
   `ResolveOrigin`, Prey only) walks them too, as openPREY reads retail's: sound in the area a portal leads out of
   goes to its source point, through it as through a closed door (`s_doorDistanceAdd`), and on from its
   destination point; not for an emitter playing a `noPortalFlow` sound, nor through a portal back into its own
   area. Any portal closed to sound (Prey's `PS_BLOCK_SOUND`, bit 8: a portal pair until it opens, an artificial
   portal with its sound off) carries none; Prey's doors close with `PS_BLOCK_VIEW` only, so they still muffle as
   in Doom 3. Bit 8 is Quake 4's gravity bit, hence Prey only. The sound code reads the list through
   `renderer/PreyGamePortals.h`. First try (user): nothing came through. Doom 3's emitter drops a sound whose straight-line
   distance to the listener is past its range before any portal walk (`Spatialize`), right for doorways, but a
   game portal's ends can be anywhere, so nearly everything it carries was dropped there. A sound past its range
   now still walks the portals when some open game portal could bring it within range (`R_PreyGamePortalMayCarry`:
   sound to the portal's source plus its destination to the listener, a lower bound).
   **Savegames** (2026-11-27): saving and loading already worked (user). A save made while deathwalking loaded
   fine but crashed on the way back (assertion in `idClip::Rotation` from `hhPhysics_Player::IterativeRotateMove`,
   a zero player axis): the game saves none of the place to return to (`hhPlayer::deathwalkLast*` are not in its
   `Save` / `Restore`), and retail never wrote such a save: its session asked the game `PlayerIsDeathwalking`
   before saving (the interface's comment: "Check if we're deathwalking for game saves"). DUDE's session now
   refuses a save while deathwalking with the "must be alive" message (`#str_04311` / `#str_04312`), as for a dead
   player (`GamePrey_PlayerIsDeathwalking`). Deathwalk saves made before this keep crashing on return. A save
   made before deathwalk existed (7ea64850) stores no deathwalk, so dying in it ends as in Doom 3 until the
   next level load.
   User save tests, all passed (2026-11-28): deathwalk (refused), spirit walk (feedingtowerc's training room: the
   ramp and the railing that opens in spirit form keep their visibility), a portal pair not yet open, a sky level,
   mid-conversation lip sync, a level change with its start autosave, quicksave and quickload keys.
   **View-limited material stages** (2026-11-28): Prey tags stages with the views they draw in: `scopeView` (9
   stages, the rifle zoom's glowing blood and gibs) / `notScopeView` (3), `shuttleView` (61, the cockpit),
   `spiritWalk` (31) / `notSpiritWalk` (15). DUDE dropped the tagged stages and always drew the `not` ones. Now
   `ParseStage` keeps them and ANDs the stage's condition with a view register (`EXP_REG_PREY_SCOPE` /
   `_SHUTTLE` / `_SPIRIT` after `distance`), which `EvaluateRegisters` fills from the game's `SetScopeView` /
   `SetShuttleView` (render system state) and the view's `viewSpiritEntities`; every backend already skips a stage
   whose condition is 0. Retail's spirit tag may have followed the player's spirit state rather than the view's
   (a mirror or a camera seen while spirit walking): 6.1.
   User check: the rifle zoom's whole-body orange glow on monsters matches retail (screenshots side by side);
   retail's glow is yellower with a halo (its `glowStage` overlay, then not built in DUDE). Both stretch the 4:3
   zoom overlay to the screen.
   **Glow overlay** (2026-11-28, retail's `RB_STD_GlowOverlay` as openPREY reads it): the view's `glowStage` stages
   (2,034 in 56 `.mtr` files: the scope's glowing monsters, lights, wounds) are drawn a second time, alone, over
   black; that picture is shrunk to 256 x 256, blurred once across and once down (`r_glowSteps` 8 taps per side,
   each one 256th of the view apart; a tap adds alpha x alpha of the glow, alpha starting at `r_glowAlpha` 0.55 and
   multiplied by `r_glowAlphaChange` 0.85 per step; taps off the view add nothing; the sum clamped to 1) and added
   to the scene at `r_glowStrength` 0.5. `r_skipGlowOverlay` 1 turns it off (retail's option). All five are
   retail's cvars with its defaults, archived. The stages still draw in the scene too. DUDE runs it at the end of
   a world view's forward stage (`RB_RHI_DrawViewForward`: after fog and the post-process surfaces, before the
   post chain, FSR2 and the HUD), not in subviews; `RB_RHI_PreyGlowBegin` captures the scene (`_preyGlowScene`)
   and blacks the view out, the shader passes draw only the glow stages with their own depth test against the
   scene's depth and no depth writes, `RB_RHI_PreyGlowEnd` captures them (`_preyGlow`), puts the scene back,
   box-filters the glow to 256 x 256 and runs the blur and the composite (`preyglow.frag`, two RGBA8 targets).
   OpenGL 3 and Vulkan. Differences from retail in 6.1.
   **4:3 fixes for widescreen mode** (2026-11-28, user's choice: the menus' setting, renamed): `r_scaleMenusTo43`
   ("4:3 fixes for widescreen mode" in Settings > Graphics) now also fits Prey's full-screen weapon overlay
   (`guis/weapons/sniperoverlay.gui`, the list in `Window.cpp` `preyFit43Overlays`) to 4:3; its backdrop window,
   which covers the whole overlay (the scan lines and the turning ring, `models/weapons/rifle/scopeview`), is drawn
   over the whole screen with its texture widened around the centre (`DrawBackground`), so the ring
   stays round and the scan lines reach the edges. Fidelity note: retail stretches the overlay; the setting stays
   on by default (user's decision, dhewm3's default for the menus), and 0 gives retail's look back.
   **Location reverb** (2026-11-28, retail rule as openPREY reads it): an area plays the `.efx` effect named after
   its number, else after the location the game registered for it (`RegisterLocation`: the `info_location`
   entity's name, Human Head dropped the `location` key), else `default`; names match ignoring case (the map's
   `RoadHouse Womens Bathroom` plays `roadhouse womens bathroom`). DUDE used the HUD's location text the game
   passes to `PlaceListener` and matched case-sensitively, so the 14 levels whose `.efx` names effects by location
   played `default` nearly everywhere. The locations live in `snd_prey.cpp` (`Snd_PreySetAreaLocation`); the game
   adapter clears them before every map. Retail's game registers them only when a new map spawns, so a loaded game
   played `default` in every room until the next level: a retail bug, fixed without a setting (user's decision).
   After a savegame loads, the adapter rebuilds the table as the game's `SpreadLocations` does
   (`Snd_PreyRebuildAreaLocations`: each `info_location` of the level's and the appended deathwalk map's `.map`,
   in spawn order, takes the area at its origin unless an earlier one holds it, and every area reached from there
   without crossing a location boundary). The boundaries come from the map's `info_locationSeparator` entities, the
   portal a 32 unit box at each touches (`FindPortal`), as they draw them at spawn: the class saves nothing, so a
   loaded game has them open (the first try flooded `roadhouse` with one location). Checked offline on `roadhouse`:
   4 separators, 5 locations over its 17 areas, each bathroom its own area. User check passed (2026-11-28, a restroom save loaded,
   `developer 1`): "5 locations rebuilt after the load (4 boundaries)", then area 9 `RoadHouse Mens Bathroom`, area
   10 `RoadHouse Womens Bathroom`, `default` between them.
   **ASAN pass** (2026-11-28, `tools/run-asan.sh --prey`): three id bugs fixed in the game repository - the script
   compiler printed from a freed file name (also fixed in Doom 3's game code), `idPVS::Shutdown` freed `new[]`
   arrays with `delete`, `idMD5Anim`'s destructor was not virtual while Human Head's `hhMD5Anim` is deleted through
   it. Warnings found on the way: Prey's `depthsprite.vfp` (the `*_depth` steam, ice and dirt cloud particles)
   writes `result.depth`, which the ARB-to-GLSL converter refused, so the stage was skipped on GL3 and Vulkan; it
   now becomes `gl_FragDepth` (`RB_ResultDepth`). Every other Prey program converts except `refraction.vfp` and
   `membrane.vfp` (`result.color.primary` / `.secondary`), used only in `shaderLevel` stages (P9).
   `sound/elements/mepowerup01.ogg` is the one of Prey's 2707 OGG files `stb_vorbis` cannot decode (floor 0). Offline: of the named effects, all but some `a`/`b` variants (designers'
   leftovers retail cannot reach either) match a location; `dw_deathwalk` matches the deathwalk maps'
   `dw_DeathWalk`. `developer 1` logs each change: `reverb: area N plays '<effect>'`.
   **First runs 2026-11-26:** `map_roadhouse.script` failed to compile ("bad initialization for 'waterPosLowest'",
   game c9d0a49); then the title card stayed up and the mouse looked only sideways (Prey's mlook button is bit 5, not
   Doom 3's; GUI text shadows kept full alpha while the text faded: 3f7c2ac6). After those, **roadhouse plays to its
   end** (user, Nightmare Path Tracing). Two notes from that run:
   - The jaws trailed the voices (user: "maybe 200ms too late"). The engine part: a sound's trigger time is a mix
     block (4096 samples, 93 ms) ahead of when OpenAL really starts it, and the amplitude was measured from the
     trigger. Fixed for every title (measured from the source's start; Doom 3's sound-driven lights and
     shakes trailed the same way). What remains is the render's own latency (game frame to screen).
     User re-check: no change, and `g_jawflap 0` changes nothing either: only 12 of roadhouse's 212 lines carry
     `jawFlap` (the def calls it the "fallback jawflapping technique"); the conversations are baked facial
     animations whose first frame starts the line (`frame 1 sound_voice rh_conv2_dal01`, heads_*.def). The retail
     mixer played a sound from its trigger time, a block after the game asked; the OpenAL path starts at once,
     so the voices ran ~93 ms ahead of the faces. Prey's voice and second voice channels now get their trigger
     time `s_preyVoiceDelay` ms ahead and wait for it (the end-of-line check, amplitude and bleeps follow the
     trigger time). With 93 (the original mixer's) the user found it "marginally better" and asked for another
     block: default **186**, which also covers the faces' own way to the screen. Fidelity: 93 is retail; the
     extra block is a DUDE compensation. A next line started on the same channel at once would cut the
     previous line's last 186 ms (retail: 93), where lines end in silence.
   - The mirror: grainy around moving edges = aliasing with anti-aliasing off (user: an AA mode removes it; not
     FSR, RTX, SSAO or tessellation). Tommy's pupils looked stretched diagonally while moving (other characters'
     eyes fine): Doom 3's eyeball deform reads its origin triangle at the wrong index (triangle number, not
     number x 3), on Tommy's eyes three eyelid-weighted card vertices, so the iris projection rolled with the
     lids; his oval iris (`centerscale 1.10, 0.38`) shows the roll. Fixed for Prey (retail read the right one,
     as openPREY's deform does); Doom 3 and Quake 4 unchanged.

## 4. Phases, gates, estimates

| # | Phase | Scope | Gate | Est. (person-weeks) |
|---|---|---|---|---|
| P0 | **Recon** | this document | user reads it, takes section 8's decisions | done |
| P1 | **Title profile + boot** (done 2026-11-21, section 3.1) | `com_title prey`, `run-prey.sh`, null game, fonts, `default.cfg` | Prey's console and main menu draw on GL3 and VK | 1 |
| P2 | **Decls and materials** (done 2026-11-21, sections 3.2-3.7; `lintDecls` gate passed) | material keywords, macros, shader levels (fallback default), view filters, `hhDeclBeam`, PDA, sound shader flags, `lintDecls` | `lintDecls` reports 0 failures except listed retail quirks; Doom 3 unchanged | 2 |
| P3 | **World and renderer** | content bits, deforms, game portals (render + visibility), portal skybox, spirit visibility, beams, null-game dressing | null game renders all 25 SP maps (22 levels + 3 deathwalk) on GL3 and VK; user screenshots of `roadhouse` and a portal map | 4-6 |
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

### 6.1 Retail comparison list

Things to compare against retail Prey (the Lutris Wine prefix at `~/Games/prey-2006`) in one pass
at the end (user, 2026-11-22). Each item says where to look, the console commands for both games,
and what DUDE does now; a difference from retail is a bug or a fidelity note. New items are added
here as the port goes on.

**Setup**

- **Retail**: add `+set com_allowConsole 1` to the game's arguments (Lutris: Configure > Game
  options > Arguments). The console opens with `~` (`Ctrl+Alt+~` if `~` alone does nothing).
  `map game/<map>` loads a level; `noclip`, `god` and `notarget` let you look around undisturbed
  (single player allows them); `g_showHud 0` and `ui_showGun 0` clean up screenshots;
  `getviewpos` prints where you are.
- **DUDE**: `./run-prey.sh +map game/<map>`; the null game is already a free camera.
- `setviewpos <x> <y> <z> <yaw>` puts the eye at the same spot facing the same way in both
  (retail takes the player's view height off itself). DUDE's also takes a pitch after the yaw,
  negative looking up; in retail, look up with the mouse. Retail runs the level's scripts and its
  characters move; DUDE's null game does neither, so a character may stand elsewhere in retail
  (`teleport <name>` puts the retail player on an entity, e.g. `teleport rhChuck`).
- Positions come from the map files; if a spot shows a wall instead of the thing, `noclip` a few
  steps and keep the direction.

**Can be compared now:**

- [ ] **Corona size** (the sun glows in the skies; DUDE makes each glow quad about 2.8 times its
  authored size, openPREY's rule):
  - `map game/lotaa`, `setviewpos 2096 368 296 278`, look 22 degrees up
    (DUDE: `setviewpos 2096 368 296 278 -22`);
  - `map game/lotad`, `setviewpos 1440 1056 304 283`, 5 degrees up;
  - `map game/lotab`, `setviewpos -456 792 272 258`, 6 degrees up;
  - `map game/spherebrain`, from wherever the sky shows, yaw 281, 62 degrees up.
  Compare the glow's size against the sky around it. (These coronas have no fade parameters, so
  their fading stage never draws, in retail as in DUDE.)
- [ ] **Sky, `feedingtowera`** - `map game/feedingtowera`, `setviewpos -1406 -96 2382 180` (the
  start, facing the Earth's side), then look out of the windows: black space all round, Earth one
  flat picture on the -X side (the sky room holds a single `earth3` quad). Stars or scenery
  elsewhere in retail would mean something is missing.
- [ ] **Sky moving with the player** - `map game/lotaa`, `setviewpos 2096 368 296 278`, then
  `noclip` and fly about 1,000 units in a straight line while watching the sky scenery. DUDE keeps
  the sky camera fixed on its target, so its sky only turns; check whether retail's also shifts.
- [ ] **Sky with two cameras** - DUDE shows the first camera's sky through every window; note
  which windows show which sky in retail:
  `map game/feedingtowerb` + `setviewpos -1792 -2984 304 180`,
  `map game/harvestera` + `setviewpos 11984 -8288 -968 0`,
  `map game/harvesterb` + `setviewpos 12608 -416 3512 0`.
- [ ] **No sky at the start of `salvage`** - `map game/salvage`, `setviewpos 72 -7780 -688 0`:
  its only skybox portal starts hidden (a script shows it), so the null game shows no sky. Retail
  should show none until the script runs (P5).
- [ ] **The roadhouse restroom mirror's grime** - `map game/roadhouse`, the start view's mirror
  (`textures/sfx/mirror_rh`): a `blend gl_zero, gl_one_minus_src_color` stage darkens the reflection where its texture
  is bright (scratches and dirt toward the edges). Compare how much of the mirror it covers and how strong it is. (The
  "black artifacts" the user noticed 2026-11-25 were not this grime but a renderer bug, fixed: see 3.8 step 7.)
- [ ] **Glow stages** (1,026 materials; DUDE draws them as ordinary stages, no glow overlay) -
  `map game/roadhouse`, a beer sign: `setviewpos 436 -230 143 0`; another:
  `setviewpos 83 -124 70 90`. In retail toggle `r_skipGlowOverlay 0` (glow on, the default) and
  `r_skipGlowOverlay 1`: DUDE should look like retail with it off.
- [ ] **Shader detail** (DUDE draws the `shaderFallback` stages, decision 3) - `map game/roadhouse`,
  in front of Chuck: `setviewpos 418 151 60 135`, Dalton: `setviewpos 435 187 60 180`. In retail
  set `r_shaderLevel 0` (Low), then `1`, `2`, `3` (Highest), with `vid_restart` if nothing
  changes: DUDE should match `r_shaderLevel 0`. 20 materials with only program stages (e.g.
  `fodder_frozen`, the egg spawner) lose those effects in DUDE.
- [ ] **Distance fades on glass** (the `distance` term, measured from the entity's origin) -
  `map game/roadhouse`, the bar's glass: `setviewpos 205 91 128 180`, then step back
  (`setviewpos 405 91 128 180`, `setviewpos 605 91 128 180`); the window's rain glass:
  `setviewpos 383 160 91 90`, then back to `setviewpos 383 -140 91 90`. Reflections fade out
  within 300 units.
- [ ] **Specular and texture sharpness** (`specularExp` on 36 stages and `highres` on 404 are
  ignored) - `map game/roadhouse`, the bathroom start `setviewpos -282 -340 68 180` and the bar
  `setviewpos 436 -230 100 180`: highlights on tiles, metal and wood; texture detail up close.
- [ ] **Particle variety** (the `with` random spread is ignored; `lowSkippable` stages always
  draw) - `map game/roadhouse`, the light smoke by the slot machines: `setviewpos 0 -328 120 0`.
  In retail `r_lowParticleDetail 0` (every stage, as DUDE) and `1`.
- [ ] **Heads' skins** (DUDE keeps the head model's own skin, e.g. `chuck_head.skin`; retail
  copies the body's skin onto the head) - `map game/roadhouse`, Chuck `setviewpos 418 151 60 135`
  (retail: `teleport rhChuck` if he has moved), Dalton `setviewpos 435 187 60 180`, Grandfather
  `setviewpos 248 -40 60 180`, Jen `setviewpos 357 19 68 180`. Compare the faces.
- [ ] **Overall brightness and fog** - type `r_brightness` and `r_gamma` alone in both consoles to
  print them (DUDE starts at retail's `r_brightness 1`); the roadhouse start
  `setviewpos -282 -340 68 180` sits inside its smoke fog (`rhSmokeFog`): compare its density.
- [ ] **Window icon** - `prey.exe`'s program icon (its first icon group: the talon emblem, 48, 32 and 16 px,
  24-bit with a transparency mask); DUDE's loader read 32-bit icons only and showed its Doom 3 icon until
  2026-11-29. Compare with retail's window and taskbar icon (cosmetic, no command).

- [ ] **Scaled models** (P3 step 5; DUDE scales about the model origin, so a prop stays on its
  base and a droid's origin stays put). Compare the size against the surroundings and whether the
  thing floats, sinks or shifts:
  - `map game/salvageboss`, `setviewpos 1160 -900 540 266`: two truck tyres at 2.2x and the bus
    wheel (`busWheel`, a `func_rotating`) at 2.3x;
  - `map game/lotaa`, `setviewpos 896 1450 240 90`: the firepit at 1.25x (the fire column above it,
    a `func_smoke` with `scale 1.5`, is a particle system: DUDE draws it unscaled);
  - `map game/spindlea`, `setviewpos -5776 -4556 -10784 270`: `monster_droid_1`, 2x by its def
    (retail: `notarget` first; `teleport monster_droid_1` and step back if it has flown off); turn
    until it sits at the edge of the screen: it must not vanish before it leaves the view (bounds);
  - `map game/harvesterb`, `setviewpos 12264 1800 4168 90`: `monster_droid_indoor_2`, 0.7x.
- [ ] **Decals lit through a plain diffuse stage** (34 `DECAL_MACRO` materials: `salvage`'s Keeper glyph
  `textures/decals/glyphdecal3`, the warning signs, the puddles, `lotaa`'s cave paintings
  `textures/dreamworld/cavepaint1-6`). Retail's decal macros (`DECAL_MACRO`, `SCORCH_MACRO`, `OVERLAY_MACRO`) make
  the material translucent (openPREY's reading of PREY.exe), so each light adds the lit picture onto the wall and a
  black background adds nothing; Doom 3's `DECAL_MACRO` draws such a decal opaque, a black panel (user, 2026-11-29,
  `salvage`; first seen on the cave paintings 2026-11-22, then fixed for their own blend only). DUDE now applies
  Prey's macro state (`Mtr_PreyDecalMacro`). Check: the cave paintings (`map game/lotaa`, `setviewpos 880 1640 300 0`,
  the east wall by the torches: pale figures on bare rock, their brightness; in spirit walk they glow) and the glyph
  on `salvage`'s wall (no black square). `DECAL_ALPHATEST_MACRO` is also translucent in retail; DUDE keeps it alpha
  tested (its cut-out), as DUDE's lit translucent surfaces have no alpha test.
- [ ] **Lit overhang ceiling, `lotaa`** (user-noticed 2026-11-22: "the shadow on the far walls should continue on the
  ceiling") - `map game/lotaa`, `setviewpos 352 96 34 74`, look up about 16 degrees (DUDE: `setviewpos 352 96 34 74 -16`),
  the alcove with two torches. The underside of the overhang (`nurock7.ASE`) faces away from the sun; its light is the
  mapper's fake bounce `light_299` (no texture -> `lights/squarelight1`, unshadowed, its emission point 348 units under
  the floor), which by the stock math gives the ceiling up to 0.36 of its warm colour (median 0.21). DUDE draws it with
  the stock math; on the GI tiers (Ultra / Nightmare RTX) the ray-traced bounce adds to it. Compare the ceiling's
  brightness against the far walls in retail; DUDE: also with `r_rtgi 0`.
- [ ] **Moveables on the floor** (null game; user-noticed 2026-11-22: "these props are lifted off the ground"). The map
  places Prey's `hhMoveable` props a few units up; without `nodrop` the game's physics puts them on the floor at spawn
  (`idMoveable::Spawn` -> `DropToFloorAndRest`). The null game has no physics: at map load it sweeps each one's
  collision model straight down once, against the world, the solid statics and movers and the moveables already down,
  and draws it where that stops (the console says how many: "null game: N moveables put on the floor"). In `lotaa`:
  14 `movable_pottery1`-`3`; `map game/lotaa`, `setviewpos 900 1780 320 69` (DUDE: `setviewpos 900 1780 320 69 20`),
  three pots by the wall. Compare where each one rests: none sunk, none hanging in the air or off a ledge. Not
  emulated: a pot settling tilted on a slope (DUDE keeps the map's orientation), bound moveables, gravity zones.
- [ ] **Hand-tinted bushes, `lotaa`** (user-noticed 2026-11-23: bushes as bright in shadow as in light, and no
  shadow of their own). `models/mapobjects/lota/shrub*` is unlit by authoring: one alpha-blended stage, `colored`,
  `noshadows`. Each of the 97 bush `func_static`s carries a hand-picked `_color` (84 of them, about 0.3 to 0.77) that
  stands in for its light, and DUDE draws exactly that. `map game/lotaa`, `setviewpos -40 350 60 0`: bushes
  `func_static_10132` / `_10133` at 39 350 28, and any bush inside a cliff's shadow. Check that retail shows them
  equally flat (their brightness = their tint, whatever light falls there) and shadowless. DUDE's opt-in lit look,
  `r_preyLitFoliage 1` (default 0 = as authored; 2026-11-23): the two bush materials (`shrub`, `shrub_dw`, the only
  ones of that shape, and the only vegetation the campaign draws: `shrub` in lotaa, lotab, lotad, spherebrain, `shrub_dw`
  in deathwalk1-3; spherebrain's and the deathwalks' carry the ripple entity deform of step 5, which must keep the
  lit bushes' up normals; Prey's other plant materials, all lit already, are in no campaign map) are parsed as lit cutouts (diffuse, alpha test 0.35) whose surfaces take the ground's normal,
  straight up (lit by their own sideways blade cards they came out dark everywhere), so a bush is as lit as the ground
  it grows from, in shadow or sun, on every path (raster, G-buffer / Path Tracing, RT scene). They keep `noshadows`:
  stencil volumes (the sun with `r_shadowMapSun 0`) cannot test alpha and would cast solid cards, while shadow maps
  (`r_shadowMapPerforated`) and ray-traced shadows (`r_rtPerforatedShadows`) cast the blades through the perforated
  override. Tinted by the hue of their `_color` without its darkness, times 1.5 (the user's pick on lotaa: at 1 the
  shaded ones read too dark). Takes effect at once (the `reloadPreyFoliage`
  command re-parses the materials, reloads the bush models and rebuilds the world). Trade-off: the blades' soft
  blended edges become cutout edges (FSR2 / TAA smooth them).

**After the step or phase that owns it:**

- [ ] **Entity deforms that move** (P3 step 5, not drawn yet; DUDE shows the meshes still). Watch
  for a while and describe the motion (speed, how far, which part moves, whether it is the same on
  every shrub), since DUDE's version will be built from this. Short videos (2026-11-23: the user records them; 5-15 s
  each, camera still, 60 fps if possible, `noclip`, `notarget`, `god`, `g_showHud 0`, `ui_showGun 0`, and the
  `getviewpos` of each clip). Viewpoints computed against each map's world geometry (clear line of sight, room
  around the camera; `tools/prey/viewpoints.py` also checks the camera is inside one of the map's areas); retail's `setviewpos` takes no pitch, so look down the given few degrees by hand:
  - ripple (type 4) on shrubs, always running (RECORDED 2026-11-23, measured in 3.8 step 5: 5.0 s period): `map game/spherebrain`, then `setviewpos 344 -6414 50 0`
    (`func_static_302`, an `xl` bush 220 units ahead; down 6), `setviewpos -363 -6283 48 45` (`func_static_288`,
    `xl`, 140 ahead; down 10), `setviewpos 86 -6766 16 240` (`func_static_10084`, `xl`, 220 ahead; down 6). Its
    parms follow the bush size (`m` 1 / 0.75, `l` 1.15 / 1.25, `xl` 1.25 / 1.85). Optional, the same deform on
    `shrub_dw`: `map game/deathwalk1`, `setviewpos -686 -456 120890 0` (`dw_windPlant15`, `xl`; its ground is
    models, step aside if one is in the way);
  - pod (type 16), always pulsing (RECORDED 2026-11-23, measured in 3.8 step 5: 2 pi / parm1 = 2.094 s, a swell running top to bottom): `map game/feedingtowerb`, `setviewpos 1258 5349 1479 240` (`object_pod_4`,
    140 ahead; down 10) or `setviewpos 1623 5647 1519 225` (`object_pod_5`); parms 3 / 1;
  - ripple centre (type 14), the pod wall's idle movement (RECORDED 2026-11-23 frontally, measured in 3.8 step 5: 2.094 s; an oblique clip would give its rings): same map, `setviewpos 883 5875 1536 225`
    (`ftbPodGack1`, the organic wall by `door_biolab_3`), then `trigger ftbPodGack1` (it also opens that door);
    parms 3 / 2.5;
  - portal opening (type 20) (RECORDED 2026-11-23, timeline in 3.8 step 5; the deform itself to recheck with step 7): `map game/feedingtowera`, `setviewpos 3332 4560 -2472 0` (the closed level-exit glow
    portal `ftaExitPortal2`, 140 ahead, facing it; down 10), then `trigger ftaExitPortal2`; a second `trigger`
    closes it again;
  - gasbag (RECORDED 2026-11-23: no deform of its own, see 3.8 step 5). The death effect (type 17; RECORDED 2026-11-23: a
    material burn-away, the deform not visible, see 3.8 step 5) needs a monster
    killed by ACID instead: `map game/lotaa`, `setviewpos 500 700 300 0`, `notarget`, `spawn monster_hunter`, `give
    all`, the acid sprayer, kill it and keep recording about 12 s (the deform starts 2.5 s after death and runs 8 s).
    How the gasbag clip was made: the placed ones are no use (salvage's
    float hidden, `hide 2`, in a huge dark open space: almost no geometry within 250 units, lights 900-2700 units
    off - the user saw only black). Spawn one in daylight instead: `map game/lotaa`, `setviewpos 500 700 300 0` (the spawn point there has 160+ units of open air all round),
    `spawn monster_gasbag` (retail's spawn puts it 180 units ahead, facing you; with `notarget` it idles), record it
    floating, then kill it (`give all`, a weapon; `killMonsters` removes monsters without the death effect).
- [ ] **Moving deforms, as built** (P3 step 5, from the clips above; the same viewpoints):
  - the bushes' breathing - `map game/spherebrain`, `setviewpos 344 -6414 50 0` and `setviewpos -363 -6283 48 45`
    (`xl` bushes, one breath per 5.0 s, about +-0.35 units at the tips, the root still); also whether
    neighbouring bushes of one size breathe in step (DUDE: yes, no per-bush offset) and an `m` bush's slower
    6.3 s (`func_static_306`, near 538 -6476);
  - the pods' pulse - `map game/feedingtowerb`, `setviewpos 1258 5349 1479 240` (`object_pod_4`): a swell running
    down the pod every 2.1 s, about +-0.5 units mid-pod;
  - the pod wall's ripple - same map, `setviewpos 883 5875 1536 225` (`ftbPodGack1`): DUDE's rings run out from
    the bottom middle of the membrane (its model origin), 64 units apart, moving it +-2.5 units; compare the
    shading's rhythm (2.1 s) and how the rings sit (spacing and centre are guesses);
  - newly drawn (Prey triggers with a mesh): the pod walls themselves, the gravity switches' shoot targets
    (`trigger_gravityswitch`, e.g. `salvage` `trigger_gravityswitch_5` at 2236 -3362 456, `feedingtowerc`
    `trigger_gravityswitch_5` at 240 5200 1804, on walls and ceilings) and the sphere boss's force-field panels.
- [ ] **Screen-space stages** (P3 step 6, built): the spirit glow on the liquid grandfather - `map game/lotad`,
  `setviewpos 908 212 54 180` (`ladGrandfather`, 140 units ahead; look down 10). Two faint layers of
  `grandfather_glow` drift slowly over his body in screen space (they stay put on the screen as he or the view
  moves, and brighten and dim at random); compare the pattern's size on screen, its drift and how bright it is.
  The same on `lotab`, `setviewpos 600 124 51 180` (`labGrandfather`), and on Jen's liquid form where retail shows it.
- [ ] **Game portals** (P3 step 7, design in 3.8): the view through each portal, its frame, the portal sky.
  - the views: `map game/feedingtowera`, `setviewpos 3398 3044 -2576 0` (`object_glowportal_ftaextra_1b`, 90
    units ahead; its exit is upside down) and `setviewpos 3320 3040 -2478 270` (`..._2b`, 140 ahead; look down 10);
    `map game/salvage`, `setviewpos 828 -2228 418 270` (`thin_thing_portal`, 140 ahead; look down 10). For each:
    what the portal shows (which way up, how far it lines up with the exit's room), the fade to black when backing
    off (DUDE: from 400 units, black at 600), what shows when walking up to and through it (a pop, a black frame);
  - the sky through a portal that turns the view (DUDE shows the player's sky picture at the same screen spot,
    retail renders it again inside the portal's view): any portal in an outdoor map with sky behind its exit (lotad
    has 12 portals; to pick one once DUDE draws them);
  - the light shafts through portal 1b (`feedingtowera`, `setviewpos 3398 3044 -2576 0`) and in that room itself
    (`setviewpos 4060 -1808 -720 0`): faint shafts after the soft-particle colour fix (3.8 step 7); compare their
    brightness with retail;
  - a portal seen from a steep angle (more than about 63 degrees off its axis, e.g. `feedingtowera`, walk along the
    wall up to `..._2b`): retail most likely shows it black (Doom 3's cull rule, one recess wall facing away); DUDE
    draws the view there too, by the user's choice;
  - the bio ring portals (`object_portal_bio_ring`, `map game/biolabsb`, `blbRingPortal` at -178 716 6 and
    `blbRingPortal2` at -1416 3064 124, opened by the level's script): whether the view fills the whole disc or
    only the ring the material's `bio_ring_mask` cuts (DUDE: the whole surface, as for a mirror);
  - the portal opening's type 20 deform (see "Entity deforms that move"): look at the inside while it opens.
  - what retail shows through a portal when there are light shafts or dust behind its exit (`feedingtowera`,
    `setviewpos 3320 3040 -2478 270`, then back off to about 200 units): a faint haze over the view would be the
    depth-fill-only clip retail shares with Doom 3; DUDE now cuts those surfaces.
- [ ] **Beams** (P3 step 8, built): beam shapes and the `beam` deform.
  - `map game/spindlea`, `setviewpos -8668 -3860 -30896 180` (the force-field beams `beam_forcefield_1` and its
    neighbours, 140 units ahead; look down 10): DUDE draws each as two thin beams (6 and 2 units) with a 5-unit
    flare at either end, wobbling about 1.5 units sideways; compare their thickness, how far and how fast they
    wobble, the flares' size;
  - `map game/spindleb`, `setviewpos -27756 30948 28538 180` (`spnTurbineBeamLow1`, a turbine beam 150 units thick
    with 120-unit flares, 140 ahead; look down 10): how wide, how much it writhes and crackles;
  - for both: walk round the beam - it should always show its broad side, never go edge-on.
  If the wobble is far too large or too fast somewhere, the two vectors of `SplineAddSinTime` are the other way
  round (3.8 step 8, open question).
- [ ] **Jitter** (P5): the only map surface with it is in a multiplayer map; the rest are
  game-spawned (keeper flash, bow vision, spirit bridge fade-on).
- [ ] **Main menu** (P4): button art, one tab page at a time, credits scrolling, `resetCapture`;
  the loading screen and its pictures. Tabs (Options; and Multiplayer, Help), assumptions to compare (3.9 item 3):
  - the four top tabs (Controls, Game Options, Video, Audio) name no art; DUDE draws Prey's unused
    `guis/assets/menu/tabedge` / `tabstrip` art behind their labels, a 10-unit end piece each side (half the
    20-unit strip) - does retail show plates behind them, and that shape?
  - tab labels are centred across their button (no tab sets `textalign`) and sit `textaligny` below the button's
    top edge (top-aligned text): the Options side tabs at 15 or 30 units down - compare where the words sit;
  - the side tabs take `buttonEdgeWidth 16` end pieces top and bottom (`tabtop` / `tabbottom`) with the strip
    stretched between; the active tab its `*active` art;
  - each page is outlined by 1-unit lines in `sepcolor`, open along the shown tab's button; `seperatorMargin`
    (0, 1, 50 or 81 in the scripts) is not used - look for a gap or offset in retail's lines that it could be;
  - switching tabs plays `guisounds_menu_tabflip` (its `onTabActivate`); the page shown when Options first opens
    plays nothing and does not run its `onTabActivate` (the Video page's `resetTime "OVN_QualityLevels"` only runs
    on a click) - compare;
  - a hovered tab's art takes `hoverMatColor` (0.7 grey), its label `hoverColor`; the shown tab ignores hover.
  Panels (`superWindowDef`, 3.9 item 2), assumptions to compare:
  - the claw corners and rails take the panel's `matColor`, so they are as see-through as its black fill
    (0.5 on Options, 0.7 on the others) - or does retail draw the frame solid?
  - the menu panels name no `leftMat`, so their sides have no rail between the claws - compare;
  - the black fill stops `margins` in from the edges (Options: 25 left and right, 7 at the top, none at the
    bottom), inside the claws;
  - as a panel slides in it starts 32 units high and shows only its bottom claws and rail until it grows.
  Help screen keyboard (`keyDef`, 3.9 item 4), assumptions to compare (P5, when the game opens `guis/help.gui`;
  until then `testGui guis/help.gui`):
  - keys bound to an action of the SHOWN tab light up in that tab's colour (`keyhighlighted`, or the spacebar's
    `highlightImage`), other keys show the outlined cap (`key`) - or does retail light every bound key, all
    colours at once, or only on hover?
  - a key held down turns white (`pressedImage` / `keyhighlighted`); does retail also flash the action's title
    (each title has an `onTrigger` that flashes it, which DUDE never runs)?
  - the binding text has no drop shadow (Doom 3's bindDef ignores `shadow 1`).
  Credits (`creditDef`, 3.9 item 5), against the user's retail video (`2026-11-25 15-25-28.mp4`, from ~4 s):
  - the letters' curves are DUDE's: a start within 280 units either side of the line's centre and 180 above to
    80 below it, the points between pulled toward the landing spot, slowing in (ease-out, power 2.5), alpha 0.15 ->
    1 over the flight, trail copies at 0.6 fading to the tail - compare the spread, the curl and the brightness;
  - the entry line is 350 (titles in the video enter at ~344);
  - the hidden bonus page's `splineDef` texts (7 s flights, `trails 0`) are untested (shown only after a
    `bonus` trigger).
  Cursors (3.9 item 5b): the figure everywhere a window names no cursor; over a menu button (an `onAction`) the hand,
  as Doom 3 does - does retail switch to the hand over the main menu's buttons? In-world: the Roadhouse screens'
  "Earth cursor" is the plain arrow here (P5, when the game shows them); in-world cursors drawn 32 units (half Doom 3's
  64, as the menus' 16 is half its 32) - compare their size.
- [ ] **Jukebox** (P4 + P5) - `map game/roadhouse`, `setviewpos 470 -30 80 0` (`rhJukeBox`, the
  east wall): its screen plays songs and pulses with the music. Prey's game code
  (`game_jukebox.cpp`) plays the songs and writes `gui::amplitude` every frame, so under the null
  game it stays still (P5); its GUI shears with that amplitude (`shear 0, "gui::amplitude"`),
  an expression DUDE's GUI parser does not read yet (the "expected float value, found
  'gui::amplitude'" warnings, P4). User-noticed 2026-11-22.
- [ ] **Sound** (P4): `noReverb`, `noPortalFlow`, `omniWhenClose`, `jawFlap`, subtitles, bleeps;
  the music sound class.
- [ ] **Voice ducker and spirit walk** (P4 9): read from openPREY's notes on retail, not heard in retail here.
  Compare: whether the duck stacks with a class fade the game set (DUDE: a fade of its own, multiplied) or
  replaces it; how muffled the spirit world is (DUDE: EAX occlusion through OpenAL Soft's mapping, default
  ratios; retail ran on EAX hardware or its emulation); retail applies the spirit low-pass only while
  `s_useOcclusion` is on and sums it with the suit's -1150 (DUDE: always, and the suit's filter wins - Prey
  never turns the suit on).
- [ ] **Subtitles and bleeps** (P4 10): read from openPREY's reading of retail and retail's cvar table, not seen in
  retail here. Compare: where and how the lines show (DUDE: Prey's `subtitles.gui` as it is, set when a line
  changes, no fade); whether a line shows for any sound playing (DUDE: any non-looping sound in the current sound
  world, however far or quiet) and whether `testSound`'s local emitter counts; two sounds on one line (DUDE: the
  later emitter's); the bleep's edges (DUDE: whole 93 ms mix blocks around the window, silent) and whether retail
  plays a tone there (DUDE: silence, as openPREY reads it); the subtitle text's stand-in (DUDE: `#str_41028`).
- [ ] **Jaw flapping** (P4 11, P5 to see): DUDE measures Prey's voice amplitude as Doom 3 measures a sound's
  amplitude (raw sample, peak-to-peak over 512 samples, atan; up to ~1.4). Compare the jaws' movement with retail
  once P5 animates them: if retail used another scale, the jaws open too far or too little. Also their timing
  against the voice (P5.5: the engine's amplitude trailed the sound by a mix block, fixed).
- [ ] **Tommy's eyes in the mirror** (P5.5, `roadhouse` intro): the game never aims the player's eyes (only
  creatures set eye joints), so `deform eyeball` points the irises where his head's animation points them,
  not at the viewer. Compare turning in front of the mirror with retail. The user also saw the eyes look
  stretched at times; not tessellation, SSAO, FSR or RTX (user bisect 2026-11-26), and the deform is Doom 3's
  stock one (openPREY's is the same). While he speaks, the jaw flap also moves his cheeks and drops his brows
  (`def/player.def`: `jawflapT_MidBrow` "0 0 -0.25" past amplitude 0.5), which narrows the eyes; how far
  depends on the amplitude scale (the jaw flapping item above).
- [ ] **Game portals in the game's PVS** (P5.5): which entities link their area to a target, and how, follows
  openPREY's reading of the retail binary (a spawned entity with `cameraTarget`, a portal monster's `portal_buddy`,
  an `info_portalflow`'s `portalTarget`; one way and open, a monster pair both ways and closed; an end outside
  every area drops the link). The winding the PVS clips with is openPREY's guess: a 64 unit square at the source
  facing away from its front, which for a sky window whose entity has no rotation can face the wrong way.
  Compare with retail: things seen through a portal or a sky window should move as they do in retail (feedingtowerb's
  hunter in the sky camera area), and `g_showGamePortals 1` against `g_showPVS`. Sound through game portals
  follows openPREY's reading of retail (from the area a portal leads out of, one door's `s_doorDistanceAdd`, on
  from its target): listen next to a portal pair's exit, and near a sky window or portal flow marker. The monsters
  that shoot through a portal read `GetSoundPortal( area, i ).areas[0]` as its destination; DUDE lists an area's
  game portals first there, destination first, so that loop finds them. DUDE draws a portal as its opening
  (`R_PreyPortalCapDeform`), not its recessed lining: compare a grazing look into a glow portal, and the look from
  behind and beside, with retail.
- [ ] **Saving while deathwalking** (P5.5): DUDE refuses it, as the game interface's `PlayerIsDeathwalking` says
  retail's session did ("Check if we're deathwalking for game saves"), with the dead player's message, "You must
  be alive to save the game." (`#str_04311`, title `#str_04312`). Compare what retail shows when saving (menu and
  quicksave key) in the spirit world: the same message, another one, or nothing.
- [ ] **View-limited stages** (P5.5): the rifle's zoom shows `scopeView` stages (blood and gibs glow) and hides
  `notScopeView` ones; the shuttle cockpit shows `shuttleView` stages; `spiritWalk` / `notSpiritWalk` follow the
  view's spirit flag (a remote camera seen while spirit walking counts as not spirit). Compare zooming at blood
  splats and gibs, the shuttle's cockpit, and spirit walk's look with retail.
- [ ] **Loading screen** (P4 gate): DUDE fills Prey's `loading.gui` as openPREY reads retail. Compare a level load
  (picture, title text and its place) and a save's load (the save's screenshot as the backdrop); a map without
  a mapDef name shows its path in DUDE, retail's text unknown.
- [ ] **Map ambience** (P4 8b, null game): the speakers that play at spawn, compared with retail standing at the
  same spot: which loops play, their loudness and falloff, the random-delay speakers' spacing. Retail also plays
  what triggers and scripts start, which the null game does not.
- [ ] **Play feel** (P5): run or walk by default (Prey binds no run key), the difficulty choice
  (`gui::wicked` / `gui::casino`), FX orientation (`useAxis`).
- [ ] **Retail quirks kept by the game library** (P5.3, game repository `e1b6537`, `93f23b3`): Human Head's
  `idVec3( int directionMask )` constructor turned these into direction masks, and DUDE builds them the same way:
  - gravity zones touching each other (`game_zone.cpp`): the trace that decides which zone wins ends at a direction
    mask of the distance x 512, mostly the world origin, not 512 units toward the other zone;
  - the camera's degenerate case (`prey_camerainterpolator.cpp`, view straight along the up vector): the new view
    vector is (-1 0 0), (0 0 0) or (-1 -1 -1);
  - the spirit proxy's eye offset (`prey_spiritproxy.cpp`, the body left behind in spirit walk): (1 0 0) for a
    72-unit body, so its eye height is 0 (where monsters look at it);
  - the debris spawner's blood splats (`game_debrisspawner.cpp`): directions 0, 0, (-1 -1 -1), 0, 0, from
    `( 1, 0, 0 )` written as the comma operator.
  Also: the rocket launcher's blood FX broadcast (it passed `false` where an FX pointer goes). Fixing any of these
  would be an opt-in, the user's call.
- [ ] **HUD tip keys** (P5.3, P5.5 `idCommonLocal::MaterialKeyForBinding`): the rules follow openPREY's reading of
  retail (2026-11-28): mouse buttons, wheel, arrows, enter, backspace, tab, menu and shift have their own picture;
  any other key the plain key picture with its name, the wide one for Print Screen, Pause, Caps Lock, the Windows
  keys, Ctrl, Alt, Space, the keypad and names longer than three characters; an unbound binding the wide picture
  with "<empty>" in lower case. DUDE's own: the key shown is the first bound one of the device last used (a
  controller button after one was pressed), and a controller button shows the plain key picture with its name
  without "Pad " ("A"), as retail had no controller. Compare each tip's look with retail.
- [ ] **Gamepad layout** (P5.5, DUDE's own: retail Prey had no controller support): `Com_BuiltInGamepadBindings`
  (Common.cpp), loaded at the first start without pad bindings (`in_gamepadAutoBind`) and by Settings' "Reset
  Gamepad Bindings": sticks move and look, RT fire, LT alt-fire (rifle zoom), A jump, B crouch, X lighter, Y spirit
  walk, shoulders and D-pad left/right weapons, D-pad up crawler grenade, stick clicks walk/run and centre view.
  Built in, as a Prey run reads Prey's install, not DUDE's `base/gamepad.cfg`. Nothing to compare: the user tunes it.
- [ ] **Glow overlay** (P5.5, `RB_RHI_PreyGlowOverlay`): compare the halo's size, colour and strength with retail
  (the rifle scope on a monster, a light panel, a wound), and these choices:
  - retail renders the glow view straight into a 256 x 256 corner of the back buffer; DUDE draws it at the view's
    size and box-filters it down (smoother, no aliasing of small glowing details);
  - a blur tap adds alpha x alpha of the glow (openPREY's OpenGL reading of retail: `glColor4f( a, a, a, a )` under
    a `SRC_ALPHA, ONE` blend); openPREY's own Vulkan shader adds alpha x the glow, a larger halo;
  - retail's glow view drew the sky box subview's glow stages first (openPREY: `game/dmshuttle1`'s light cones
    tint the sky through the window); DUDE does not;
  - in an HDR frame the glow is clamped to 1 (as retail's 8-bit buffers held it) but the scene it is added to is
    not, so a glow over a bright surface adds instead of saturating;
  - glow stages keep their own depth test against the scene's depth (retail's after its depth fill); a glow stage
    on a surface that is not in the depth buffer (a decal, a particle) draws wherever it is not hidden.
- [ ] **FX `axis` vector** (P5.3): DUDE keeps it normalized (as Doom 3 normalizes it for the action's axis); if
  retail kept it as written, oriented effects with `useAxis customlocal` could differ.

## 7. Provenance

Every count above was measured on 2026-11-21 from the files named at the top: pk4 listings and
headers with `unzip`, header diffs with comments stripped, keyword census over the extracted
`.mtr` files against the keywords `neo/renderer/Material.cpp` accepts. Scratch outputs were not kept.

### 7.1 openPREY re-expression audit (2026-12-08)

Before the 0.9.11 Prey debut the title-agnostic provenance gate (`tools/quake4/check_provenance.py`,
k=24 token windows) was run with openPREY (`github.com/themuffinator/openPR06`, cloned to
`~/prey-refs/openprey`) as a zero-tolerance reference, DUDE's pre-Prey tree (`79cdbc88`) subtracted as
the baseline. It confirmed decision 5 had **not** held for the engine-side Prey work: several of our
reconstructions were openPREY's code with identifiers renamed, not rewrites. Runs captured under
`build/branch-snapshots/prey-provenance/`.

**Licence context.** openPREY's own `LICENSING.md` places the engine and engine-authored support
code (everything under `src/` outside `src/game`, `src/Prey`, `src/preyengine`) under **GPLv3** — that
includes the renderer reconstructions this audit touches (deforms, game portals, the beam render
model, the HUD tip-key lookup). Only the game library is Prey-SDK-EULA. So the renderer provenance
question is GPL-to-GPL; decision 5 is about DUDE carrying its **own** provenance for behaviour that
openPREY reverse-engineered from the retail binary, not about a licence leak. (The game library stays
in `dude-prey` under the EULA regardless — decision 2.)

**Re-expressed from behaviour** (branch `prey-reexpress-openprey`; exact deform/parse arithmetic
preserved, so output is bit-identical; never runtime-tested — Prey features are user-confirmed):

| Site | Commit | What changed |
| --- | --- | --- |
| `RenderWorld_portals.cpp` — game-portal spawn/orient/link/register, `GetPortalState` | `8c6a5fe0` | endpoint-indexed arrays, bool `GetMatrix`/`GetString` overloads, a 4-corner square helper; 84→2 windows |
| `Common.cpp` — `MaterialKeyForBinding`, tip-key paths, `FixupKeyTranslations` | `89cf593a` | factored `PREY_TIP_DIR` prefix, leaf-name plate table; 92→25 windows (residual = forced method signatures) |
| `tr_deform.cpp` — `R_CoronaDeform`, `R_BeamDeform` | `acf6729d` | quad-count + corner-offset/texcoord tables; along/side/face frame named for intent; 91→40 windows (residual = stock plumbing) |
| `Model_preybeam.cpp` — `R_PreyBeamVert` | (this branch) | `mat3_identity` rows + `idDrawVert::SetColor`; run gone |

**Accepted residual** ("left as is" — not re-expressible without changing behaviour, the decl-file
contract, or an ABI/vtable; and not PREY.exe-recovered creative logic):

- **Shared id/Doom 3 GPL ancestry** present in openPREY only because it too is a Doom 3 fork, several
  verified verbatim in `upstream/master` (e.g. `tr_subview.cpp` `*parms = *tr.viewDef` mirror setup;
  `FileSystem.cpp`; `Material.cpp` texGen/expression-eval; `DeclParticle.cpp` stock keywords). Also the
  stock GUI/model/session/idlib subsystems (`Window.cpp`, `Model.cpp`, `Session.cpp`, `BitMsg.h`,
  `Vector.cpp`, `SliderWindow.cpp`) — subsystems Prey used unchanged, so not binary reconstructions.
- **Forced game data** — the Prey content-flag enum (`Material.h` `PREY_CONTENTS_*`), the `DFRM_*`
  deform enum, `UsercmdGen.cpp` button bits: fixed values that must match retail.
- **Forced interface/vtable declarations** — the virtual-method rows in `RenderWorldPrey.h`,
  `GamePrey.h`, `SoundWorldPrey.h`: the signatures are the engine↔game ABI, so they cannot differ.
- **Forced parser / stock plumbing idioms** — `!token.Icmp("keyword")) { field = ParseExpression(src); }`
  decl branches (the keyword strings are the `.mtr`/`.prt`/`.beam` file contract), and the house deform
  plumbing every deform shares (`R_FinishDeform(surf,newTri,ac)`, `surf->geo` guards, `_alloca16`).

So the gate's realistic end-state for Prey is a **documented residual**, not literal `exit 0` — the
same reasoning that made the Quake 4 gate scope its openQ4 reference to the decompile-derived `bse/`
subtree. openPREY's Prey reconstructions are scattered across engine files rather than a single
subtree, so the residual is recorded here instead. Re-run: `python3 tools/quake4/check_provenance.py
--since 79cdbc88 --ref 'openprey!=/home/peppe/prey-refs/openprey/src'`.

**Decision (user, 2026-12-08):** accept the documented residual above as the gate's end-state — the
non-zero exit is expected and explained, and the Prey debut is not blocked on it. The reference was
not scoped. This 7.1 belongs next to `docs/prey-release-licensing.md`, which currently lives on the
unmerged `prey-linking-exception` branch; fold it in when the branches reconcile.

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
