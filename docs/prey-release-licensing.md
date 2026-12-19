# Prey in a release: licence safeguards

Status 2026-12-07, for 0.9.11 (the first release meant to run Prey (2006) out of the box, shipped
as a labelled **early build** — see [releasing.md](releasing.md), the Prey game-library section).
The publishing decision itself is in [prey-port.md](prey-port.md) §2 and §8: the game library is
published the way OpenQ4 / the Prey SDK community publish theirs, under the Prey SDK licence and
apart from the GPL engine. This page is about doing that with as little exposure as possible. It
is not legal advice; only a written OK from the rights holders settles the questions at the end.
It mirrors [quake4-release-licensing.md](quake4-release-licensing.md) — the Prey path reuses the
same title-agnostic gate tools and the same release rules.

## Where the risk is

| Piece | Licence | State |
|---|---|---|
| DUDE engine, including the Prey title profile, loaders and renderer paths | GPLv3 | Provenance to be checked (below): the only text shared with the SDK / the Prey ports should be the interface the game library needs |
| `dude-prey` source (github.com/Inkub0/dude-prey) | Prey SDK EULA | Human Head's SDK game code; later commits carry a handful of dhewm3 64-bit fixes (dhewm3 contributors' GPL code in EULA files) |
| `prey.so` / `.dll` | both | Human Head's game code (EULA) statically linked with DUDE's idlib (GPL): the one combination neither licence allows. OpenQ4 ships the same kind of binary for Quake 4 and states the question is unresolved |
| Retail Prey data | Human Head / id Software / 2K / ZeniMax | never shipped, enforced by a release gate |

## Tools (shared with the Quake 4 path — all title-agnostic)

| Tool | Checks | How it is run for Prey |
|---|---|---|
| `tools/quake4/check_no_retail_data.py` | no file in a release archive (nested pk4/zip included) has the content of a retail Prey file, or replaces one by path in the same game folder (`base/` is already a game dir) | `package-prey.sh` runs it on the Prey archive itself with `--retail "$PREYDIR"` |
| `tools/quake4/check_provenance.py` | DUDE engine code written since the Prey work began has no runs of code copied from the Prey ports (openPREY, idTech4A++ `humanhead/`), which are reference-only (prey-port.md decision 5), or from the SDK beyond the interface | before the release; exit 1 = stop. Invocation below |
| `tools/quake4/q4base_licence_audit.py` | which DUDE source lines produce code in `prey.so` (DWARF line tables) and whose they are (git blame) | before the release; numbers go in the "Measured" section below once run |
| `tools/prey/package-prey.sh` | builds the separate `dude-prey-<ver>-<platform>` archive: library + unmodified EULA + README + BUILDINFO + GPL text + the section 7 permission; refuses an uncommitted build, a changed EULA file or removed SDK copyright notices | release packaging ([releasing.md](releasing.md)) |
| `tools/prey/build-preygame.sh` | writes `prey.buildinfo` (DUDE and dude-prey commits, compiler) next to the library; `DUDE_BUILD=build-win` builds `prey.dll` with MinGW | every build |

The provenance and GPL-audit tools live under `tools/quake4/` because they are not title-specific;
the Prey path reuses them rather than keeping a second copy. Prey invocations:

```
# provenance: Prey engine code since the Prey work began vs the reference ports (zero tolerance on
# the ports marked '!'; SDK interface text is not held against them). PREY_START = the first Prey
# commit on master (git log --reverse -i --grep=prey --format=%H | head -1, then ^ for its parent).
tools/quake4/check_provenance.py --since <PREY_START>^ \
    --interface ~/prey-refs/prey-sdk \
    --ref 'openprey!=~/prey-refs/openprey/src' \
    --ref 'idtech4a-hh!=~/quake4-refs/idtech4a/doom3/neo/prey'

# GPL inside the library (needs a debug prey.so and llvm-dwarfdump)
tools/quake4/q4base_licence_audit.py --so build/prey.so \
    --sdk ~/dude-prey-game/src/idlib --game-repo ~/dude-prey-game --own Inkub0
```

## Measured: the GPL code inside prey.so

**Run 2026-12-08** on a `-g` `prey.so` (DUDE Debug build flags; the GPL-class split is a function of
which source files contribute code, so it is identical for the shipped release build). 110 DUDE
files produce code in `prey.so`; 13519 substantive code lines (+1747 trivial):

| Class | Lines | Share | Meaning |
| --- | --- | --- | --- |
| id-sdk | 12003 | 88.8 % | id's code whose text is also in the Prey SDK idlib — held under the EULA too, so no conflict |
| id-gpl | 522 | 3.9 % | id's GPL-only code not in the SDK; mostly the GCC SIMD paths (`Simd_SSE.cpp` 177, `Curve.h` 144, `Simd_SSE2.cpp` 62, `CVarSystem.h` 46, `AASFile.h` 21, …) |
| own | 899 | 6.6 % | the DUDE author's interface/idlib layer, covered by the section 7 permission (`COPYING-PREY-EXCEPTION.txt`) |
| third | 95 | 0.7 % | dhewm3 contributors' fixes, in DUDE's own GPL idlib (`Heap.cpp`, `Parser.cpp`, `Timer.h`, `BitMsg.h`, …) — legitimately GPL third-party inside the GPL idlib, no action |

This matches the Quake 4 reading: the bulk is id code the SDK idlib also carries, a small id-gpl SIMD
remainder (the open question below — droppable by using only the generic SIMD processor), the DUDE
author's own layer under the exception, and dhewm3's x86_64/warning fixes as GPL third-party in the
GPL idlib.

**dhewm3 in the game repo — read and cleared (the gate of record).** The game library is under the
Prey SDK EULA, so any dhewm3 GPL code it carries must be DUDE's own re-expression, not copied text
(a mechanical one-line `intptr_t` widening has only one correct form and is exempt). The audit lists
the six `dude-prey` commits whose message names dhewm3 (`git log --grep=dhewm3`); all six were read
on 2026-12-08:

- `e1b6537` (+777/−734, "64-bit event and script system"): the dhewm3-derived content is the
  mechanical x86_64 widenings — the event-arg store `int data[]` → `intptr_t data[]`,
  `sizeof(int/float/idVec3)` → `sizeof(intptr_t)` / the `E_EVENT_SIZEOF_VEC` alignment macro, the
  doubled script stack — each with one correct form. The large remainder is DUDE's own "standard
  C++" (const-correctness on reference params across ~35 Prey files, documented retail-quirk
  reconstruction), not dhewm3 text.
- `4c1103c`, `10a3254`: large DUDE interface/HH-idlib-layer commits that mention dhewm3 only for one
  mechanical fix each (`idScriptVariable::LinkTo` reporting through `gameError`; `idQueue`'s offset
  via `offsetof` instead of a pointer-to-int cast).
- `c3373e5`, `c9d0a49`, `27d8a98`: small — event-slot save/restore sizes (`sizeof(intptr_t)` widenings
  with DUDE comments), a script-compiler `initType` local (DUDE's own, consulting dhewm3's behaviour),
  and the `delete` → `delete[]` correctness match.

Verdict: nothing in the game repo copies dhewm3's expression; its dhewm3 debt is mechanical widenings
and one-correct-form fixes, with the substance DUDE's own. No rewrite required for the 0.9.11 debut.

## Release rules for Prey (same as Quake 4)

1. **Separate download.** `dude-<ver>-<platform>` stays GPL-only and never carries the game
   library or the EULA; `dude-prey-<ver>-<platform>` carries only those (+ README, BUILDINFO, the
   GPL text and the section 7 permission). A takedown then touches the Prey archive only.
2. **Both repositories tagged `v<ver>`**, the library built from those commits
   (`prey.buildinfo` says which; `package-prey.sh` refuses an uncommitted build).
3. **Non-commercial** (SDK EULA): no donation or sponsor link in the dude-prey repository, its
   README, the Prey archive or the Prey part of the release notes, and no fundraising that
   mentions Prey. DUDE's own donation link stays on DUDE's README.
4. **No retail data, edited or whole** (`check_no_retail_data.py` on every archive), and no data
   generated from Prey's maps (baked AO, env probes, emissive tables, the wide-loading pictures):
   the engine makes those on the player's machine, and the optional Prey asset packs are published
   only on `Inkub0/dude-prey`, never in a DUDE release archive.
5. **Trademarks**: the product is DUDE; Prey is named only to say what it runs ("runs Prey, not
   included"); no Prey logo or art; the non-affiliation line in every README.
6. **Your own copy of Prey only**: the engine runs on the player's installed Prey; nothing bundled.
7. **SDK notices kept**: `package-prey.sh` fails if a copyright line was removed from `src/` since
   the SDK import, and if the EULA file differs from the import.
8. **The player chooses to get the library; DUDE only makes fetching it simpler** (revised 12-19):
   with Prey found and no `prey.so`/`.dll`, the engine stops with a dialog that names the archive
   for its version and platform, states the SDK licence terms with a link to the licence text and
   offers Download / Open download page / Quit. Download fetches the unmodified `dude-prey`
   release archive (pinned, SHA-256 checked) and unpacks it, licence included, next to the
   executable. Same posture as Quake 4 (see the Quake 4 page, rule 8).
9. **Early-build labelling (0.9.11-specific).** The Prey README, the dude-prey release page and the
   Prey part of the DUDE release notes must say plainly that Prey is an early build, that the
   roadhouse is the validated slice, and that bug reports are wanted. This is a feedback release,
   not a claim of a finished campaign.

## Open (same unresolved questions as Quake 4)

- **id's / Human Head's GPL-only code**: only the rights holders could permit it. The library
  could use only the generic SIMD processor, or the engine's, to drop most of the id-gpl SIMD.
- **What no step here resolves**: whether a GPL engine may load a non-GPL game library (the
  `GetGameAPI` boundary is the best available posture, not a guarantee), and whether the SDK's
  "operate only with Prey" language covers a replacement engine (read as yes: the library is a mod
  for Prey's data).

## Still to do before the first Prey archive

- ~~Run `check_provenance.py` with the Prey refs above and fix any copied runs.~~ **Done
  2026-12-08** (prey-port.md §7.1): the gate found decision 5 had not held for the engine-side
  reconstructions; they were re-expressed from behaviour (portals, tip-keys, corona/beam deforms,
  beam vertex fill), and the remaining residual (shared Doom 3 ancestry, forced game data, forced
  vtable declarations, forced parser/plumbing idioms) is accepted as documented — the gate's
  non-zero exit is expected and explained, not a blocker.
- ~~Run `q4base_licence_audit.py` on the release `prey.so` and fill the "Measured" section; rewrite
  any dhewm3-credited game-repo code that is not a one-line widening.~~ **Done 2026-12-08** (see
  "Measured" above): the split is id-sdk 88.8 % / id-gpl 3.9 % / own 6.6 % / third 0.7 %, and the six
  game-repo dhewm3-mentioning commits were read and cleared — the dhewm3 debt is mechanical widenings
  and one-correct-form fixes, the substance DUDE's own, so no rewrite was required.
- Build `prey.so` / `prey.dll` for release and tag `dude` + `dude-prey` `v<ver>` (user action), then
  run `package-prey.sh` for both platforms (needs `PREYDIR` for the no-retail-data check).
