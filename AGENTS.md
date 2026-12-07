# AGENTS.md — DUDE (dhewm3 fork)

This repo is **DUDE**, an engine-only GPL fork of dhewm3 (Doom 3 / Resurrection / Lost Mission, plus the Quake 4 and Prey ports) with a Vulkan + ray-tracing renderer. Public fork: `github.com/Inkub0/dude`. `master` is ~60 commits ahead of `origin/master` and ~2121 ahead of `upstream/master`.

## Git / publishing rules

- **Never push.** The user publishes. Commit as `Inkub0`. One branch per change, named after it.
- Uncommitted work sits on master and the user reviews it separately (with Claude) — **do not touch it without asking**. Do not prune or convert `.claude/worktrees/` without asking either.

## Build / run / test

- `./build.sh` → `build/dude` (the single canonical binary). `./build-win.sh` (mingw cross-compile), `./build-linux-release.sh` (rootless bwrap sandbox, glibc floor 2.34).
- `./run.sh` / `./run-q4.sh` / `./run-prey.sh` launch `build/dude`. `./crashlog.sh` for the device-loss hunt (Khronos validation layer on).
- Offline tests: `tools/tests/test_emissive_author.sh` (never starts the game). Bench: `tools/bench/timedemo-ab.sh`. Checks: `tools/quake4/check_*.py` (ABI, engine strings, provenance, no-retail-data).
- **Always build with `-c`** after adding/renaming a shader — SPIR-V is embedded via CMake configure-time `file(GLOB)`. Verify with `strings <bin> | grep spv/<name>`.

## Working rules (verbatim from docs/rtx-lighting-project.md)

- **Never launch the game or view frames** — ask the user for screenshots and `r_vkGpuTime 2/3` readouts.
- Everything opt-in behind a default-off cvar, off = **bit-identical**; flag fidelity impact; trim diagnostic cvars once tuned.
- Reconfiguring cvars (buffer sizes) join `ComputeGfxCfgSignature` or the VK device is lost mid-frame.
- On any device loss, check the LACT profile / clocks first (Xid 79 is hardware), then `r_vkCrashLogging 1`.
- GL3 strict Doom 3 math first; the RT tier is VK + ray query only, primary view only.

## Doc map

- `docs/index.md` maps the 77 docs by area. **START HERE** docs: `docs/rtx-lighting-project.md` (the RT project), `docs/todo.md` (roadmap), `docs/known-bugs.md`, `docs/vulkan-port.md` (renderer hub).
- Code quality: `docs/rhi-code-quality-review.md`, `docs/code-quality-review-3.md`. Releasing/publishing: `docs/releasing.md`, `docs/publishing.md`.

## Licence

- **No game assets are included or redistributable** — the game data is proprietary id/Bethesda content; bring your own copy.
- DUDE-authored source is GPLv3 (`COPYING.txt`) + a Quake 4 SDK linking permission (`COPYING-QUAKE4-EXCEPTION.txt`); Dear ImGui, VMA, FSR2, NRD, SMAA, stb keep their original licences.

## Current state pointers

- `docs/todo.md` = roadmap, preset lever table, and the "Not to re-propose" list.
- `docs/known-bugs.md` = deferred bug ledger.
- `docs/rtx-lighting-project.md` = RT project status + working rules.