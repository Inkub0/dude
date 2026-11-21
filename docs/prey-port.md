# Prey (2006) on DUDE: recon and plan

Status: **P0 recon done 2026-11-21; the five decisions taken the same day (section 8). P1 (title
profile + boot, section 3.1) and P2 (decls and materials, sections 3.2-3.7) done 2026-11-21, each one
commit on local master (`a5028288` P1, with the first decl fixes its map runs needed; P2 on top).
User checks: Prey on GL3 and Vulkan to the menu and into `roadhouse` under the null game ("all
good"); Doom 3 and Quake 4 smoke runs after P1; `lintDecls` over Prey with only the listed retail
quirks left (3.7). Next: P3 (world and renderer).** This document mirrors [quake4-port.md](quake4-port.md): measured facts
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

### 3.1 P1 as built (2026-11-21)

- **Profile** `GAME_TITLE_PREY` in `neo/framework/GameTitle.cpp`, selected by `+set com_title prey`
  or detected. Human Head kept Doom 3's layout, so most engine-owned asset names are Doom 3's:
  `textures/bigchars` (`materials/gfx.mtr`), `splashScreen` (`guis/assets/loading/loading.tga`),
  `guis/assets/white.tga`, cursor and scrollbar art under `guis/assets/` (no `ui/assets/` copy),
  `fonts` (`fonts/english/fontImage_<pt>.dat`, Doom 3's 20,548-byte format; the GUIs also use
  `fonts/menu` and `fonts/alien`), `guis/map/loading.gui`, per-map `efxs/<map>.efx`, flat decl
  folders, sample names with extensions. Overlay font `fonts/menu` (no `fonts/bank`); no-levelshot
  picture `guis/assets/loading/loading`; full-game files `spherebrain.proc` and
  `keeperfortress.proc`; window icon from `prey.exe`.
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
  `notScopeView`, `notSpiritWalk` kept. `glowStage` stages draw as ordinary stages (no glow
  overlay yet). `highres`, `specularExp`, `fragmentParm`, `skipClip`, `lightWholeMesh`,
  `directPortal`, `skyboxPortal`, `hunterClip`, `detail`: parsed past, reported once.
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
  their body mesh. Prey's head `scale` (a `DEFORMTYPE_SCALE` deform) waits for the deforms (P3).
- **Head orientation** (sixth run: Chuck's and Dalton's heads faced backwards): Doom 3's and
  Prey's `idActor::Spawn` put the body on its `ik_pose` frame before `SetupHead` binds the head
  to the joint with orientation, so the head turns with the joint from there: head axis =
  (joint on `ik_pose`)^T x (joint on the shown frame) x body axis. The dressing had used the
  body axis alone, which is right only when the shown frame keeps the `ik_pose` neck. Measured
  offline on `dalton.md5mesh`: `rh_idle_chuck` turns the neck 153.7 degrees from `ik_pose`,
  `rh_idle_dalton` 156.5, plain `d_idle` 0.8. Applied to Doom 3's dressing as well (same game
  rule; no change where the shown frame keeps the neck); Quake 4 keeps its joint-orientation rule.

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

## 4. Phases, gates, estimates

| # | Phase | Scope | Gate | Est. (person-weeks) |
|---|---|---|---|---|
| P0 | **Recon** | this document | user reads it, takes section 8's decisions | done |
| P1 | **Title profile + boot** (done 2026-11-21, section 3.1) | `com_title prey`, `run-prey.sh`, null game, fonts, `default.cfg` | Prey's console and main menu draw on GL3 and VK | 1 |
| P2 | **Decls and materials** (done 2026-11-21, sections 3.2-3.7; `lintDecls` gate passed) | material keywords, macros, shader levels (fallback default), view filters, `hhDeclBeam`, PDA, sound shader flags, `lintDecls` | `lintDecls` reports 0 failures except listed retail quirks; Doom 3 unchanged | 2 |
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
