# Mod library auto-download

A way for DUDE to fetch a mod's game library (`<fs_game>.so` / `<fs_game>.dll`) on demand,
from a pinned GitHub release, when the mod is selected but its library is not installed. The
first mod it serves is Doom 3: Phobos (`tfphobos`, published at
github.com/Inkub0/dude-sdk, branch `tfphobos`), but the mechanism is a general **mod registry**, not a
Phobos special case.

It downloads mod *code* only. Game *data* (pak files) is never auto-downloaded: those assets
belong to their authors. When the paks are missing the engine tells the user to install the
mod's game data itself.

## Goals and non-goals

Goals:

- When `fs_game` names a known mod and its library is absent locally, offer to download the
  right per-OS, per-arch library and place it where the normal loader finds it.
- Make this safe: it is native code execution, so integrity and consent are load-bearing.
- Keep the engine's link-time dependencies unchanged (in particular, do not re-introduce a
  libcurl link on Linux, which broke Steam launches: see `docs` note on the Steam libcurl
  symbol conflict).
- Be a general registry so more mods can be added without an engine rebuild.

Non-goals:

- Downloading game data / assets.
- Auto-updating an already-installed library (v1 only fills a missing one).
- A package manager. This is a single-file fetch with a hash check.

## Trust model

Downloading and loading a native library is arbitrary code execution, so the design is built
around three anchors:

1. **Transport over HTTPS** with certificate validation, to a host that is pinned in the
   registry (github.com / its release CDN), never an arbitrary URL from untrusted input.
2. **A pinned SHA-256** for every downloaded library. The engine refuses to place or load a
   file whose hash does not match. This is the real integrity guarantee: it holds regardless
   of how the bytes arrived, so the choice of download transport cannot weaken it.
3. **Explicit user consent** before any download, plus a cvar to pre-authorize or disable the
   whole feature.

The registry file itself (which carries those hashes) is authenticated by the HTTPS fetch and
the pinned repository path: whoever controls the DUDE repository controls the registry, which
is the same trust boundary as the engine binary's own source. The engine also ships a baked-in
default copy of the registry, so it works offline and has a known-good fallback if the remote
fetch fails or looks malformed.

## The mod registry

A JSON file, hosted in the main DUDE repository and fetched over HTTPS, e.g.:

```
https://raw.githubusercontent.com/Inkub0/dude/master/mod-registry.json
```

A copy ships with the engine as the baked-in default (and offline fallback). The engine
fetches the remote copy when it needs to resolve a missing mod library; if the fetch fails,
times out, or does not parse, it uses the baked default. When the remote copy is used, it is
merged with the baked one: a mod listed in both takes the remote entry (a newer release), and a
mod only the baked list has is still offered, so a remote copy older than the running build
(e.g. a build made before the repository was pushed) cannot hide mods that build knows.

Format (illustrative):

```json
{
  "version": 1,
  "mods": {
    "tfphobos": {
      "name": "Doom 3: Phobos game library",
      "repo": "Inkub0/dude-sdk",
      "release": "v1.0.0",
      "license": "GPLv3",
      "needsGameData": "Doom 3: Phobos (Team Future) - not downloadable",
      "assets": {
        "win64": {
          "url": "https://github.com/Inkub0/dude-sdk/releases/download/tfphobos-v1.0.0/tfphobos-win64.dll",
          "sha256": "<hash>"
        },
        "linux-x86_64": {
          "url": "https://github.com/Inkub0/dude-sdk/releases/download/tfphobos-v1.0.0/tfphobos-linux-x86_64.so",
          "sha256": "<hash>"
        }
      }
    }
  }
}
```

Notes:

- The `release` is a **pinned version**, never "latest": a future mod release could target a
  different game API, and pinning keeps the SHA-256 meaningful. Pointing DUDE at a newer mod
  library is a one-line registry edit, no engine rebuild.
- Platform keys match the engine's `D3_ARCH` / OS (e.g. `win64`, `linux-x86_64`). An entry with
  no asset for the running platform means "not available here", and the engine says so.
- Adding a mod is adding an entry. The code path is identical for every mod.

## Asset shape

Each platform asset is the **bare library file** (`tfphobos-win64.dll`,
`tfphobos-linux-x86_64.so`) published on the mod's release, and the registry pins that file's
SHA-256. One file, verify, place, no extraction step. Releases carry nothing else (no zip /
tar.gz archives): a manual install is the same file, renamed to `<mod>.dll` / `<mod>.so`, and the
licence and source are the release's branch. Alongside the downloaded library the engine writes a short
`LICENSE-<mod>.txt` pointing at the mod's repository and license, so the GPL notice travels
with the binary.

## Download transport

No new link-time dependency, and in particular no libcurl link on Linux:

- **Windows:** WinHTTP (a system component, linked with `-lwinhttp`). No extra runtime DLL.
- **Linux / macOS:** spawn the system `curl` (or `wget`) as a child process. If neither is
  present, fall back to the manual path (show the URL and where to put the file).

Why this avoids the libcurl conflict we hit before: the Steam launch failure came from DUDE
being *linked* against a distro libcurl whose versioned symbols (`CURL_OPENSSL_4`) are absent
in the libcurl Steam injects via `LD_LIBRARY_PATH`, so the dynamic loader killed the process at
startup. Here **DUDE never links or dlopens libcurl at all** - it runs a separate `curl`
process. That child has its own address space, and we launch it with a **sanitized
environment** (clearing `LD_LIBRARY_PATH` and `LD_PRELOAD`) so even the child resolves the real
system libraries instead of Steam's injected ones. On Windows, WinHTTP has nothing to do with
curl.

Because integrity rests on the SHA-256 pin, the transport only affects whether the download
*succeeds*, never whether a wrong or tampered library could be loaded.

## Flow

In `idCommon::LoadGameDLL` (neo/framework/Common.cpp), after the existing local search
(`fs_gameDllPath`, then `fs_savepath/<fs_game>`, then `fs_basepath/<fs_game>`) fails to find
`<fs_game>` + the platform library suffix, and before the fallback to the base-game library:

1. If `fs_game` is not in the registry, or `com_allowModDownload` is 0, keep the current
   behaviour (fallback / error). No change for unknown mods.
2. Resolve the registry (remote fetch over HTTPS merged with the baked default, else the baked
   default alone) and look up `fs_game`; a mod in neither is logged and left to the fallback;
   otherwise check the current platform. No asset for this platform -> clear message, stop.
3. Consent dialog via `SDL_ShowMessageBox` (the game menu does not exist this early):
   name the mod, the source (`repo` + `release`), the size, the license, and that the user
   still needs the mod's own game data. Yes / No.
4. On Yes: HTTPS GET the pinned asset to a temporary file.
5. Compute SHA-256 and compare to the pinned value. Mismatch -> delete, error, stop. Never
   place or load unverified bytes.
6. Move the verified library into `fs_savepath/<fs_game>/` and write `LICENSE-<mod>.txt`.
7. Retry the normal load. It now finds the library through the ordinary search path, so the
   download path and the load path stay decoupled.

### Windows: the registry library always wins

dhewm3 ships every Windows mod DLL as 32-bit, which 64-bit `dude.exe` cannot load, so on
Windows a registry mod does not wait for the search to fail. Before searching, the loader checks
the library the downloader keeps in `fs_savepath/<fs_game>/` against the pinned SHA-256:

- it matches: that library is loaded, before any other copy (next to the exe, in the mod folder);
- it is missing or different (an older release, any other build): the consent dialog offers to
  download it, or to **Update** the installed one; the verified download replaces it and is loaded;
- declined or failed: the normal search runs as before (a 64-bit build found elsewhere still
  loads), without asking a second time.

`fs_gameDllPath` set (a modder testing their own build) skips this, as does
`com_allowModDownload 0`. The resolved registry is cached for the session, so a reloadEngine or
mod switch does not fetch it again. On Linux, dhewm3's own 64-bit mod libraries load as they are,
so there the registry is consulted only when no library is found.

## Consent and cvars

- `com_allowModDownload` (CVAR_ARCHIVE, default ask): `0` disables auto-download entirely
  (engine only reports the missing library and the manual URL); `1` allows it after the
  per-time consent dialog. A value that means "allowed, do not ask again" can be added once the
  dialog exists.
- The consent dialog always states the source, version, size and license, and that game data
  is separate. No silent downloads.

## Code vs game data

The fetched library is the mod's GPL (or otherwise licensed) *code*. The engine separately
detects missing mod *paks* (the normal "game data not found" condition) and instructs the user
to install the mod's data. Team Future's Phobos assets, Raven's Quake 4 assets and the like are
never fetched. For `tfphobos` specifically, the consent dialog and the data-missing message
both say the player needs their own Doom 3: Phobos install.

## Failure handling

Every failure path leaves the user informed and installs nothing unverified:

- Registry fetch fails or is malformed -> use baked default; if that lacks the mod, report it.
- No asset for this platform -> say so, give the repo URL.
- Download fails (network, no `curl`/`wget` on Linux) -> show the asset URL and the target
  directory for a manual install.
- SHA-256 mismatch -> delete the file, report a verification failure, do not retry silently.
- User declines -> report the missing library and the manual URL, then fall back / error as
  today.

## Registry entries

Mod libraries are built and released from the DUDE Mod SDK (github.com/Inkub0/dude-sdk), which mirrors
dhewm3-sdk: one branch per mod, releases tagged `<branch>-vX.Y.Z`. Current entries (21 libraries, 16
branches, all `<branch>-v1.0.0`): every mod dhewm3 has ported plus Doom 3: Phobos, Resurrection of
Evil variants included (`bloodmod_roe`, `doom3ccXP`, `librecoopd3xp`, `perfected_roe`,
`sikkmodd3xp`, which `FS_KnownModBase` loads on top of `d3xp`). `mod-registry.cfg` and the baked
copy in `ModRegistry.cpp` must stay identical; the Linux libraries are built in DUDE's Ubuntu 22.04
sandbox (glibc 2.27+), the Windows ones with mingw-w64 (they import `libwinpthread-1.dll`, which
DUDE's Windows package ships).


`tfphobos` -> Inkub0/dude-sdk, release `tfphobos-v1.0.0`, assets `win64` and `linux-x86_64`, GPLv3,
game data from Team Future. This requires adding bare-library assets
(`tfphobos-win64.dll`, `tfphobos-linux-x86_64.so`) to the tfphobos release and recording
their SHA-256 in the registry.

## Title game libraries

The Quake 4 and Prey game libraries (built from their SDKs, under the SDK licences, in the `dude-q4` /
`dude-prey` repositories) use the same transport and checksum, but not the mod flow:

- **Registry:** `game-library-registry.cfg` (repo root, served at
  `raw.githubusercontent.com/Inkub0/dude/master/game-library-registry.cfg`, cvar
  `com_gameLibraryRegistryUrl`), merged with the engine's baked list. A file of its own because 0.9.11
  engines read `mod-registry.cfg` and reject unknown blocks. Grammar: `gameLibrary "dude-q4" { version
  "0.9.11" name ... repo ... release ... license ... licenseUrl ... asset "<platform>" { url sha256 } }`;
  one block per library and DUDE version, since a library only loads in the engine version it was built
  for. Game libraries never answer `FindMod`.
- **Asset:** the release archive itself (`.tar.gz` on Linux, `.zip` on Windows, one top folder), not a
  bare library: the SDK licence, README and Quake 4's DUDE data files must come with it.
- **Flow:** `GameTitle::GameLibraryMissing` (missing or wrong-version library) shows the licence notice
  and link, the target folder and Download / Open download page / Quit. Download (offered once per run,
  only when a pin exists for this version and platform, `com_allowModDownload` is on and the executable's
  folder is writable): `ModDownload_InstallGameLibrary` fetches `.dude-game-library.<ext>` next to the
  executable (600 s limit), checks the SHA-256, unpacks into `.dude-game-library/` (system `tar
  --strip-components=1 --no-same-owner` on POSIX, the engine's minizip on Windows, entries with `..` or
  absolute paths refused), renames each file into place and removes the staging folder and the archive.
  `LoadGameDLL` then loads the library again, no relaunch. On failure a second dialog says why and
  points at the release page, then the usual fatal error.
- **Library from another release:** each library exports `DUDE_GameLibraryVersion()` (since 0.9.12;
  `DUDE_DEFINE_GAME_LIBRARY_VERSION()` from `framework/DudeVersion.h`, in the library's `Game_local.cpp`),
  the `DUDE_VERSION` of the checkout it was built against. `LoadGameDLL` reads it right after `GetGameAPI`;
  a different number, or no symbol (a library from 0.9.11 or older, `DUDE_LAST_UNVERSIONED_LIBRARY`), calls
  `GameTitle::GameLibraryOutdated`: with a pin for this release it asks Download / Open download page /
  Keep this one, and Download unloads the library, installs (`GameTitle::InstallGameLibrary`) and loads
  again; without a pin it warns in the console and keeps the library, so a release whose dude-q4 / dude-prey
  archives are not up yet still plays. The game interface itself is unchanged (version 1), so older
  libraries keep loading.
- **Blocking:** unlike the DLSS download this runs on the main thread: the game cannot start without the
  library, and the window is hidden while the dialog is up.

## Open items / future

- macOS and other arches: add assets and platform keys as the DUDE Mod SDK branches build them.
- "Allowed, do not ask again" consent state once there is UI for it.
- Optional: verify the registry's own signature (not just HTTPS) if the trust boundary ever
  needs to be tighter than "whoever controls the DUDE repo".
- Other mods: any mod published as a GPL (or redistributable) library with per-platform release
  assets can be added as a registry entry with no engine change.
