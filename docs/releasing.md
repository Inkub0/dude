# Release checklist

How a DUDE binary release is built and what it MUST contain. First done for 0.9,
overhauled for 0.9.1 (2026-08-19: portable Linux build + embedded shaders); repeat
for every release.

> **STRICT RULE (since 0.9.12): every DUDE release builds, tags and publishes the game library of
> every game, for every platform, in its own repository: `dude-q4` and `dude-prey`, tag `vX.Y`, a
> GitHub release `vX.Y` with both archives (`linux-x86_64.tar.gz`, `win64.zip`).** No release goes
> out with a library skipped, reused from the previous release or attached only to the DUDE release:
> the engine downloads the library of its own version from that repository's release (pinned in
> `game-library-registry.cfg`), and offers it to every player whose library reports another
> version (`DUDE_GameLibraryVersion`). A missing library release means a failed download for every
> player who updates. Order, because the pins need the archives' hashes:
>
> 1. Bump `DUDE_VERSION` (step 1), commit.
> 2. Build both libraries against that commit, both platforms; package the four archives (step 3);
>    check each library reports `X.Y` (`nm -D --defined-only q4base.so | grep DUDE_GameLibraryVersion`
>    is there, and the archive's library is the one just built).
> 3. Add the `gameLibrary` pins for `X.Y` (`sha256sum dist/release-X.Y/dude-{q4,prey}-X.Y-*`) to
>    `game-library-registry.cfg` and the baked copy in `neo/framework/ModRegistry.cpp`; commit; build
>    the release binaries from that commit (the libraries need no rebuild: they use DUDE's headers only).
> 4. Tag `vX.Y` in all three repositories (user action).
> 5. Publish the `dude-q4` and `dude-prey` releases first, then DUDE's, then push master (the hosted
>    registry goes live with the push). User actions.
> 6. Verify: download each of the four assets from its release and compare its SHA-256 with the pin.

## 1. Version

- Bump `DUDE_VERSION` in `neo/framework/DudeVersion.h` ("X.Y"; `ENGINE_VERSION` in `Licensee.h` is
  "DUDE " DUDE_VERSION — window title + console). Leave `BUILD_NUMBER` (id's 1305) alone: it's
  compatibility-relevant. The Quake 4 / Prey libraries record the same number when built against the
  bumped checkout (`DUDE_GameLibraryVersion`), so rebuild them after the bump: a library reporting another
  number makes the engine offer the matching release's download.
- Commit, merge, push before tagging so the release tag points at the bump.

## 2. Build both platforms

```
./build-linux-release.sh   # PORTABLE Linux -> build-linux-release/{dude,base.so,d3xp.so}
./build-win.sh             # Windows       -> dist-win/dude.exe + runtime DLLs
```

`build-linux-release.sh` builds in a rootless Ubuntu 22.04 bwrap sandbox
(self-provisions `deps-linux-release/` on first run): glibc floor 2.34,
libstdc++/libgcc/shaderc static, RUNPATH `$ORIGIN/lib`. **Never ship `build/dude`
(the dev build) in a release** — it needs the host's rolling-release glibc.

It also configures with `-DCURL=OFF`: **the Linux `dude` must not link libcurl.** Steam
starts every program (Launch Options, non-Steam shortcuts) with its runtime's
`LD_LIBRARY_PATH`, which puts a pinned `libcurl.so.4` exporting only `CURL_OPENSSL_3`
ahead of the system's; a binary built against Ubuntu's libcurl needs `CURL_OPENSSL_4` and
the loader refuses to start it (0.9.8 shipped that way). libcurl only served multiplayer
pak downloads from servers (`ID_ENABLE_CURL`, `FileSystem.cpp`).

**Always build a release with `-c` (clean) when a shader was added or renamed since the
last build.** Both scripts reconfigure CMake only when their build dir has no cache, and
the SPIR-V/embed steps key off a `file(GLOB)` captured at configure time — so an
incremental rebuild silently omits new `.comp`/`.vert`/… from the embedded table. The
binary then builds fine but runs without those shaders (e.g. the GPU-skinning kernels went
missing on Windows this way, disabling skinned motion vectors). `./build-win.sh -c` and
`./build-linux-release.sh -c` wipe and reconfigure. Verify (see below) that any new shader
is embedded: `strings <bin> | grep spv/<name>`.

Sanity — BOTH binaries, EVERY release (a stale sandbox build once shipped without
the embedded shaders → black screen on GL3/VK):

```
strings <binary> | grep "DUDE 0\."          # must print the new version
strings <binary> | grep -c "spv/interaction" # must be >0: embedded shader table present
```

Linux only, also:

```
readelf -d build-linux-release/dude | grep -c curl   # must be 0 (no libcurl, see above)
```

## 3. Package — every archive ships ALL of this

Staging layout (`dist/release-X.Y/`), one folder per platform, then zip/tar it:

| File | Windows zip | Linux tar.gz |
|---|---|---|
| `dude.exe` / `dude` | ✓ | ✓ |
| `base.dll`, `d3xp.dll` / `base.so`, `d3xp.so` | ✓ | ✓ |
| runtime DLLs (SDL2, OpenAL32, libstdc++, libgcc, libwinpthread, libssp) | ✓ | — (distro packages) |
| `lib/libvulkan.so.1` — CURRENT loader from the sandbox's Vulkan-Loader build (≥ the engine's VK baseline; an old loader here hard-fails VK init) | — | ✓ |
| **`base/zz_dude_menu.pk4`** — see below | ✓ | ✓ |
| **`d3xp/zz_dude_roe_menu.pk4`** — the RoE menu, see below | ✓ | ✓ |
| `base/gamepad.cfg`, `base/gamepad-d3xp.cfg`, `base/mods-cvar-translation.cfg` | ✓ | ✓ |
| `base/pbr/pbr_materials.cfg`, `base/pbr/pbr_overrides.cfg` (else PBR classifies nothing) | ✓ | ✓ |
| `d3xp/pbr/pbr_game.cfg` — the RoE-only PBR rows, also read by LM (since 0.9.10), **loose**; take it from git | ✓ | ✓ |
| `base/tess/doom3.cfg`, `d3xp/tess/roe.cfg`, `d3le/tess/lostmission.cfg` — the tessellation hard list (docs/tessellation.md "Hard list"; without it nothing tessellates), **loose**; take them from git | ✓ | ✓ |
| `base/emissive/game/*.cfg` — the authored per-map emissive-lights setups behind Graphics > Lights & Atmosphere > Emissive Lights (mars_city1 since 0.9.10; admin, alphalabs1-4, enpro, mars_city2, mc_underground since 0.9.11), **loose**; take them from git, never any `.cfg.recovery` | ✓ | ✓ |
| `base/def/*.def`, `d3xp/def/*.def`, `d3le/def/*.def` — the `g_extraLights` def overrides (since 0.9.7), **loose** (see below) | ✓ | ✓ |
| `COPYING.txt`, `COPYING-QUAKE4-EXCEPTION.txt`, `COPYING-PREY-EXCEPTION.txt` (since 0.9.11), `README.md` | ✓ | ✓ |

Shaders (GLSL + SPIR-V) are **embedded in the binary** since 0.9.1
(`shaders/embed_shaders.py`, loaders fall back VFS → dev tree → embedded) — no
shader pk4 exists and none must be added.

**Def overrides (since 0.9.7):** the tracked `base/def`, `d3xp/def` and `d3le/def` files are
full copies of stock defs with the `g_extraLights` tags. They ship **loose**: a game folder's
loose files outrank its own paks, so they win without a `zz_` pk4 - and a `d3le/` folder must
never get a pk4 from us, or it shows up in the Mods menu for players without Lost Mission
(`ListMods` lists any folder holding a pk4). Take them from git (`git ls-files <dir>/def`), not
the working tree.

**Never include in the platform archives:** game pk4s (`pak000`–`pak008`, `game0x`),
`arbtool.exe`, `vulkan-1.dll` (ships with GPU drivers), the dev `base`/`d3xp` symlinks
from `dist-win/`.

**Separate optional assets — the baked-AO packs (decoupled since 0.9.8):** baked AO is no
longer attached to each version release. It is a standalone, independently-versioned artifact on
its own `vN` axis, re-published only when the baker changes (algorithm, parameters or format) —
one pack serves many DUDE releases. It never goes in the repo or the platform archives. Each
pack is a single drop-in `.pk4`:
- Doom 3 family — one merged `z_baked_ao.pk4` into `base/` (covers Doom 3, RoE and LM via the
  d3xp/d3le → base search fallback; one pack in `base/` means `d3le/` never gets a pk4, so it
  cannot show up as a mod for players without Lost Mission). Built by `pack_ao_d3.sh vN`.
  Published as a dedicated **Baked AO** GitHub release on `Inkub0/dude`, on the AO `vN` axis.
- Quake 4 — `z_baked_ao.pk4` into `q4base/`. Built by `pack_ao_q4.sh vN`. Published on
  `Inkub0/dude-q4`. Never attach AO (or any data) generated from Quake 4 maps to a DUDE release.

Each version's release notes link to the current recommended pack with a one-line drop-in note;
the packs are not rebuilt or re-uploaded per version.

**Create every Baked AO release with `--latest=false`** (`gh release create baked-ao-vN ...
--latest=false`), on both repositories. GitHub otherwise marks the newest release *Latest*,
and the website (which reads the latest release, section 4) would then find the AO release,
which has no DUDE archives, and keep its fallback links.

**PBR sidecar packs (optional):** the same model as the baked AO, on their own `vN`
axis, re-published when the baker or its channel adjust changes. Built by
`tools/pack_pbr_sidecars_d3.sh vN` into `dist/d3-pbr-sidecars/`, one drop-in `.pk4` per game with a
`BUILDINFO.txt` inside and a `.sha256` next to it: `z_pbr_sidecars.pk4` into `base/`,
`z_pbr_sidecars_roe.pk4` into `d3xp/`, `z_pbr_sidecars_lm.pk4` into `d3le/`. Unlike the AO they are
not merged into `base/`: RoE and LM redefine some Doom 3 materials, and a sidecar is named after its
diffuse. The LM pack is the only thing that creates `d3le/`, and only players with The Lost
Mission download it. Never in the repo or the platform archives; create the release with
`--latest=false` too. From v2 each sidecar pack also carries its game's baked AO maps, without
duplicates (RoE needs the Doom 3 pack, LM the Doom 3 and RoE packs; the Quake 4 pack carries all of
Quake 4's), so PBR players install one file per game; the release notes must say so and that the
old `z_baked_ao.pk4` can be deleted. Keep the AO-only packs published for players without PBR.

### zz_dude_menu.pk4 — rebuild from the repo every release

The DUDE main menu + high-res logo. Users get it merged into their `base/`:

```
cd base && zip -q ../dist/release-X.Y/zz_dude_menu.pk4 \
  guis/mainmenu.gui \
  guis/dude/mainmenu.gui \
  guis/_dude_anchor.pd \
  guis/assets/mainmenu/dude_logo.tga \
  fx/teleporter.fx fx/teleporter1.fx fx/teleporter1_fly.fx \
  fx/teleporter2.fx fx/teleporter3.fx \
  models/mapobjects/doors/techdoor1/*_emit.tga \
  models/mapobjects/doors/techdoor2/*_emit.tga
```

The `zz_` prefix is load-bearing: it must sort after `pak000` and `zWideGuis_D3` so it
wins the search-path priority. If the menu ever grows new asset dependencies, add them
here — test with a clean-sandbox launch (fresh `fs_basepath` with only stock pk4s +
this pk4, fresh `fs_savepath`) before shipping.

**FX overrides (since 0.9.6):** DUDE's loose `base/fx/teleporter*.fx` (the dimmed,
reddened monster spawn-in flash) are packed into this same pk4 — they only override the
stock pak00x copies if they ship behind the load-bearing `zz_` prefix, so a release that
omits them silently reverts the spawn flash to stock white. The RoE copies go in the RoE
menu pk4 below.

**Emissive `_emit` textures (since 0.9.11):** DUDE's loose `base/models/mapobjects/doors/techdoor{1,2}/*_emit.tga`
(the door-frame neon self-illumination masks behind the `_emit` sidecar feature) are packed into this same pk4.
Unlike the FX overrides they are NEW files, not stock overrides, so load order does not matter — they only need
to live in a shipped pk4 at all (the engine finds `<diffuse>_emit.tga` via the search path at material parse). A
release that omits them silently drops the door-frame neon. The per-map authoring that drives emissive mode ships
**loose** instead — see `base/emissive/game/*.cfg` in the ship table above. Keep these textures uncompressed (no
`.dds`), per the no-compression rule.

**Prey shares `base/` (GitHub #47):** a DUDE archive extracted into a Prey install puts this pk4 in Prey's `base/`,
where its `guis/mainmenu.gui` would replace Prey's menu (black screen after the splash). The engine skips
`zz_dude_menu.pk4` for every title but Doom 3 (`AddGameDirectory`, FileSystem.cpp), so players need not delete it.

Note on `dude_logo.tga`: copyright-protected id/Bethesda logo artwork, shipped as a
deliberate exception — see the "Known exception" paragraph in docs/publishing.md.

### zz_dude_roe_menu.pk4 — the RoE menu (since 0.9.5)

The Resurrection of Evil port of the DUDE System options menu. Ships in `d3xp/`, so
RoE players get the same modern options screen. Built from the git-tracked
`d3xp/guis/mainmenu.gui` plus a clean anchor:

```
# stage: the RoE menu + a clean copy of DUDE's own anchor under the name the
# .gui #includes (guis/_cst_anchor.pd) — so the .gui is untouched and no
# CstDoom3/fva-derivative content ships.
mkdir -p /tmp/roemenu/guis
cp d3xp/guis/mainmenu.gui   /tmp/roemenu/guis/mainmenu.gui
cp base/guis/_dude_anchor.pd /tmp/roemenu/guis/_cst_anchor.pd
cd /tmp/roemenu && zip -q <repo>/dist/release-X.Y/zz_dude_roe_menu.pk4 \
  guis/mainmenu.gui guis/_cst_anchor.pd
# then the RoE spawn-flash FX overrides (since 0.9.6), from the repo d3xp/:
cd <repo>/d3xp && zip -q <repo>/dist/release-X.Y/zz_dude_roe_menu.pk4 \
  fx/teleporter_96.fx fx/teleporter1_96.fx fx/teleporter1_vulgar.fx \
  fx/teleporter2_96.fx fx/teleporter3_96.fx
```

The RoE `.gui` also `#include`s `guis/test/grid2b.pd` + `grid3b.pd`; those are stock id
files resolved from `base/pak000.pk4` via the d3xp→base search fallback, so they need not
ship. `zz_` sorts after `zWideGuis_RoE.pk4` (lowercase `z` > uppercase `W`) so it wins the
search-path priority. Test on a clean-sandbox launch that the RoE Options screen loads.

### Quake 4 game library — its own archive (since 0.9.8)

The Quake 4 game library is under the Quake 4 SDK licence, not the GPL, so it never goes in
the platform archives above; it gets its own per platform. Rules and reasons:
[quake4-release-licensing.md](quake4-release-licensing.md).

```
# gates first (exit 1 = stop)
tools/quake4/check_provenance.py --interface ~/quake4-refs/q4sdk-frisk-initial \
    --ref 'openq4-bse!=~/quake4-refs/openq4/src/bse' \
    --ref 'idtech4a-bse!=~/quake4-refs/idtech4a/doom3/neo/raven/bse' \
    --ref q4sdk=~/quake4-refs/q4sdk-frisk-initial
# both repositories committed and tagged vX.Y, then the library from those commits, with
# the release binaries: build-linux-release.sh builds q4base.so in its sandbox (same glibc
# floor as dude) when ~/dude-quake4-game exists (Q4GAME_DIR); Windows with MinGW, like dude.exe
./build-linux-release.sh
DUDE_BUILD=build-win tools/quake4/build-q4game.sh
Q4DIR="/path/to/Quake 4" tools/quake4/package-q4.sh X.Y linux-x86_64 build-linux-release/q4base.so
Q4DIR="/path/to/Quake 4" tools/quake4/package-q4.sh X.Y win64 build-win/q4base.dll
# -> dist/release-X.Y/dude-q4-X.Y-linux-x86_64.tar.gz, dude-q4-X.Y-win64.zip
# every archive of the release, DUDE's included: nothing from retail Quake 4
python3 -I tools/quake4/check_no_retail_data.py --retail "/path/to/Quake 4" dist/release-X.Y/*.tar.gz dist/release-X.Y/*.zip
# for the notes: the GPL code inside the library (record the class table)
tools/quake4/q4base_licence_audit.py --so build/q4base.so --sdk <pristine SDK source/> --game-repo ~/dude-quake4-game
```

- The Quake 4 part of the notes and the dude-q4 release page carry **no donation link**.
- Name Quake 4 only as what DUDE runs ("runs Quake 4 — not included"); no Quake 4 logo or art.
- Never attach baked AO, env probes or other data generated from Quake 4 maps.
- The dude-q4 archive carries two DUDE data files, `q4base/pbr/pbr_materials.cfg` (DUDE's
  Quake 4 PBR table, GPLv3, since 0.9.10) and `q4base/tess/quake4.cfg` (the tessellation hard
  list, since 0.9.11): package-q4.sh takes them from git HEAD and the README says what they are.
  They hold DUDE's numbers and choices keyed by material names, no game data.
  Optional Quake 4 PBR sidecar packs follow the baked-AO rule: published on Inkub0/dude-q4 only.

### Prey game library — its own archive (since 0.9.11, EARLY BUILD)

The Prey (2006) game library is built from Human Head Studios' Prey SDK and is under that SDK's
End User License Agreement, **not** the GPL (non-commercial, Prey-only, pass on free of charge with
the EULA attached). So, exactly like Quake 4, it never goes in the GPLv3 platform archives above —
it gets its own archive per platform, from the separate `dude-prey` repository
(`github.com/Inkub0/dude-prey`). The engine's permission to link against it is
`COPYING-PREY-EXCEPTION.txt` (shipped in every platform archive, like the Quake 4 one).

The engine itself already runs Prey via the `prey` title profile (`com_title prey`); it is on
`master` from phase P5. What the archive adds is the game library `prey.so` / `prey.dll` built from
the SDK game code.

```
# both repositories committed and tagged vX.Y, then the library from those commits; prey.so is
# built by build-linux-release.sh in its sandbox (same glibc floor as dude) when ~/dude-prey-game
# exists, and by build-preygame.sh directly; Windows with MinGW, like dude.exe
./build-linux-release.sh
tools/prey/build-preygame.sh                         # Linux prey.so from ~/dude-prey-game
DUDE_BUILD=build-win tools/prey/build-preygame.sh    # Windows prey.dll (MinGW)
# provenance + GPL audit for the notes (title-agnostic Q4 tools, run with Prey arguments -
# invocations in docs/prey-release-licensing.md), then package each platform:
PREYDIR="/path/to/Prey" tools/prey/package-prey.sh X.Y linux-x86_64 build-linux-release/prey.so
PREYDIR="/path/to/Prey" tools/prey/package-prey.sh X.Y win64 build-win/prey.dll
# -> dist/release-X.Y/dude-prey-X.Y-linux-x86_64.tar.gz, dude-prey-X.Y-win64.zip
```

- Rules and reasons: [prey-release-licensing.md](prey-release-licensing.md). `package-prey.sh`
  runs the no-retail-data gate (`tools/quake4/check_no_retail_data.py`, title-agnostic) on the Prey
  archive itself and refuses an uncommitted build, a changed EULA file or removed SDK copyright
  notices — same guarantees as `package-q4.sh`.
- The Prey part of the notes and the dude-prey release page carry **no donation link**.
- Name Prey only as what DUDE runs ("runs Prey — not included"); no Prey logo or art.
- Never attach baked AO, env probes, emissive tables or other data generated from Prey maps.
- Unlike Quake 4, the Prey archive carries **no** DUDE data cfg: the Prey PBR sidecar pack,
  baked AO and wide-loading pictures (`z_prey_wide_loading.pk4`) are optional packs published on
  `Inkub0/dude-prey` only (`--latest=false`), never in the repo or the platform archives, and are
  the user's call to publish.

**Early-build status (0.9.11).** Prey is shipped as a labelled early/preview build to gather
bug reports from early adopters: the roadhouse opening level plays end to end, and saves/loads,
deathwalk, spirit visibility, game portals, sound, lip-sync and the glow overlay are all working;
the rest of the campaign (phase P6) is not yet validated level by level, and shader-detail stages
(P9) are deferred. The release notes MUST say plainly that Prey is an early build, roadhouse is the
validated slice, and feedback/bug reports are wanted.

**Still to do before the first Prey archive (user actions + the two audits):** push the `dude-prey`
repo to `github.com/Inkub0/dude-prey` and tag both repositories `vX.Y`; build `prey.so`/`prey.dll`
for release; run the provenance check and the GPL-class audit and fold their results into the notes
and `docs/prey-release-licensing.md`'s "Measured" section. See that doc's "Still to do" list.

## 4. Release notes + publish (user action, never the agent)

Notes template: `dist/release-0.9/notes.md` (highlights, bring-your-own-game-data —
classic not BFG, per-platform setup incl. "copy the **contents** next to `base/`",
known limitations, source link + commit hash). Link the website's install guide
(https://inkub0.github.io/dude/install.html) in the setup section, and use the site link on
ModDB and other announcements: links in are what search engines rank the site on.

```
git push
gh release create vX.Y dist/release-X.Y/*.zip dist/release-X.Y/*.tar.gz \
  --title "DUDE X.Y" --notes-file dist/release-X.Y/notes.md --draft
# review in the browser, then Publish (it must end up marked Latest)
```

**One file, one name (user rule, 2026-11-20).** A release carries only the versioned archives
(`dude-X.Y-win64.zip`, `dude-X.Y-linux-x86_64.tar.gz`, `dude-q4-X.Y-win64.zip`,
`dude-q4-X.Y-linux-x86_64.tar.gz`): no copies under other names (the fixed-name copies made by the
old `release-fixed-names.yml` workflow, removed for 0.9.10). The website links the versioned files
directly. Its download links are templates (`data-asset="dude-VER-win64.zip"`) that
`site/assets/js/site.js` fills from the GitHub API's latest release (link, file name, size), so the
site needs no edit when a release is published. Its HTML carries the links of the release it was
last edited for as the no-JavaScript fallback: bump those (`v0.9.10` / `0.9.10` in the hrefs and
names, `data-latest` version and date, the MB figures) when a release goes out, and bump the
`site.js?v=N` cache-buster whenever site.js changes.

(`gh repo set-default Inkub0/dude` once per clone — two remotes exist.)

Quake 4 (since 0.9.8) and Prey (since 0.9.11): tag `vX.Y` in the dude-q4 / dude-prey repository,
push it, and publish a **dude-q4 / dude-prey release `vX.Y`** with that game's two archives (the
strict rule at the top; attaching them to the DUDE release as well is fine, but never instead). The
release pages carry no donation link. Prey ships as an **early build** (see the Prey game-library
section in step 3).

Game-library download (since 0.9.12): the missing-library dialog downloads the archives from the
**dude-q4 / dude-prey releases** (not the DUDE release), so each must have a `vX.Y` release carrying
its two archives. Then add a `gameLibrary` block per library for `X.Y` (URLs + `sha256sum
dist/release-X.Y/dude-{q4,prey}-X.Y-*`) to `game-library-registry.cfg` **and** the baked copy in
`neo/framework/ModRegistry.cpp`; the hosted file reaches engines already out, the baked copy works
offline. Verify the hashes against the uploaded assets, not only the local copies.
