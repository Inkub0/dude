#!/usr/bin/env bash
# bake_ao_prey.sh — bake the AO maps for Prey (2006), headless, via bake_ao.sh.
#
# Prey runs as its own title (com_title prey, run-prey.sh) on the null game until its game
# library exists (docs/prey-port.md P5), with its own user folder: the maps land in
# <savepath>/prey/nullgame/generated/aomaps (default ~/.local/share/dude/prey/nullgame/...), where
# DUDE reads them when it runs Prey, never in Doom 3's base/. pack_ao_prey.sh packs them into a
# z_baked_ao.pk4 for Prey's user folder (~/.local/share/dude/prey/base/), which the null game and
# the real game library both read.
#
#   ./bake_ao_prey.sh                       bake every model under models/ (1,541: map objects,
#                                           characters, monsters, weapons, vehicles, items, ...)
#   PREYDIR=/path/to/Prey ./bake_ao_prey.sh point at the install directly
#   ./bake_ao_prey.sh --list                list the models and exit (no launch)
#   DUDE_BIN=/path/to/dude ./bake_ao_prey.sh   another build (from a git worktree: the main
#                                           checkout's build/dude)
#   AO_GPU=0 ./bake_ao_prey.sh              any bake_ao.sh tunable (AO_RAYS, AO_SIZE, AO_GPU, ...)
#                                           passes through
#
# The install is found the same way as run-prey.sh: PREYDIR, /mnt/linux-data/Games/Prey, Steam
# libraries, then common GOG / manual locations.

set -uo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

LIST=0
for arg in "$@"; do
	case "$arg" in
		--list) LIST=1 ;;
		*) echo "bake_ao_prey.sh: unknown argument '$arg'" >&2
		   echo "usage: $0 [--list]   (set PREYDIR / DUDE_BIN / AO_* via the environment)" >&2
		   exit 2 ;;
	esac
done

is_prey_install() { [ -f "$1/base/pak000.pk4" ] && { [ -f "$1/prey.exe" ] || [ -f "$1/base/pak101.pk4" ] || [ -f "$1/prey.x86" ]; }; }

find_prey() {
	if [ -n "${PREYDIR:-}" ]; then
		if is_prey_install "$PREYDIR"; then echo "$PREYDIR"; return 0; fi
		echo "bake_ao_prey.sh: PREYDIR='$PREYDIR' is not a Prey (2006) install" >&2
		return 1
	fi
	if is_prey_install "/mnt/linux-data/Games/Prey"; then echo "/mnt/linux-data/Games/Prey"; return 0; fi
	for vdf in "$HOME/.local/share/Steam/steamapps/libraryfolders.vdf" \
	           "$HOME/.steam/steam/steamapps/libraryfolders.vdf"; do
		[ -f "$vdf" ] || continue
		for lib in $(sed -n 's/^[[:space:]]*"path"[[:space:]]*"\(.*\)"[[:space:]]*$/\1/p' "$vdf" | tr ' ' '\001'); do
			lib=$(printf '%s' "$lib" | tr '\001' ' ')
			if is_prey_install "$lib/steamapps/common/Prey"; then
				echo "$lib/steamapps/common/Prey"; return 0
			fi
		done
	done
	for guess in "$HOME/GOG Games/Prey" "$HOME/Games/Prey" "$HOME/Games/prey" \
	             "/usr/local/games/prey" "/opt/prey"; do
		if is_prey_install "$guess"; then echo "$guess"; return 0; fi
	done
	echo "bake_ao_prey.sh: couldn't find a Prey (2006) install (a folder containing base/pak000.pk4)." >&2
	echo "                Set PREYDIR=/path/to/Prey and try again." >&2
	return 1
}

PREY="$(find_prey)" || exit 1
echo "bake_ao_prey.sh: Prey data from: $PREY"

if [ "$LIST" -eq 1 ]; then
	python3 -I - "$PREY/base" <<'PY'
import glob, sys, zipfile
root = sys.argv[1]
exts = (".lwo", ".ase", ".md5mesh")
found = set()
for pak in sorted(glob.glob(root + "/*.pk4")):
	try: z = zipfile.ZipFile(pak)
	except zipfile.BadZipFile: continue
	for n in z.namelist():
		l = n.lower()
		if l.startswith("models/") and l.endswith(exts):
			found.add(l)
for m in sorted(found):
	print(m)
print(f"{len(found)} models under models/", file=sys.stderr)
PY
	exit 0
fi

DUDE="${DUDE_BIN:-$HERE/build/dude}"
if [ ! -x "$DUDE" ]; then
	echo "bake_ao_prey.sh: no dude binary at $DUDE: build first, or set DUDE_BIN" >&2
	exit 1
fi
if [ ! -e "$(dirname "$DUDE")/nullgame.so" ] && [ ! -e "$(dirname "$DUDE")/nullgame.dll" ]; then
	echo "bake_ao_prey.sh: no null game library next to $DUDE (Prey runs on it until P5)" >&2
	exit 1
fi

# effective bake tunables (bake_ao.sh reads the same env; mirror its defaults so the provenance
# sidecar records what actually ran)
RAYS="${AO_RAYS:-128}"
SIZE="${AO_SIZE:-0}"
GPU="${AO_GPU:-1}"
SIZE_DESC=$([ "$SIZE" = "0" ] && echo "auto (per-surface texture size)" || echo "$SIZE")
GPU_DESC=$([ "$GPU" = "0" ] && echo "CPU tracer" || echo "GPU ray query (CPU fallback)")

# where the maps (and the sidecar) land: Prey's user folder, the null game's directory
SAVEDIR="${AO_SAVEDIR:-${XDG_DATA_HOME:-$HOME/.local/share}/dude/prey/nullgame/generated}"

# One recursive folder bake: the GPU tracer's headless device is created once and held for the
# whole tree (see BakeAOFolder_f). com_title prey + fs_basepath + fs_game nullgame select Prey the
# same way run-prey.sh does; bake_ao.sh adds the throwaway config path and the +quit.
echo "bake_ao_prey.sh: baking models/ (this launches DUDE headless under xvfb)"
LOG="$(mktemp "${TMPDIR:-/tmp}/bake_ao_prey-log.XXXXXX")"
trap 'rm -f "$LOG"' EXIT
DUDE_BIN="$DUDE" "$HERE/bake_ao.sh" \
	+set com_title prey \
	+set fs_basepath "$PREY" \
	+set fs_game nullgame \
	+bakeAOFolder models 2>&1 | tee "$LOG"
rc=${PIPESTATUS[0]}

# record how this set was baked, next to the maps, for pack_ao_prey.sh's BUILDINFO
if [ "$rc" -eq 0 ] && [ -d "$SAVEDIR/aomaps" ]; then
	commit="$(git -C "$HERE" rev-parse --short HEAD 2>/dev/null || echo unknown)"
	[ -n "$(git -C "$HERE" status --porcelain 2>/dev/null)" ] && commit="$commit (modified tree)"
	gpu_name="$(sed -n 's/^bakeAO: GPU tracer on \(.*\)$/\1/p' "$LOG" | head -1)"
	[ -z "$gpu_name" ] && gpu_name="(CPU tracer or not reported)"
	baked_line="$(grep -E '^bakeAOFolder: baked ' "$LOG" | tail -1)"
	maps="$(find "$SAVEDIR/aomaps" -type f -name '*.tga' | wc -l)"
	{
		echo "title: Prey (2006), retail, null game"
		echo "baked: $(date -u '+%Y-%m-%d %H:%M UTC')"
		echo "dude_commit: $commit"
		echo "dude_binary: $DUDE"
		echo "baker: bakeAOFolder models  ($baked_line)"
		echo "rays: $RAYS"
		echo "size: $SIZE_DESC"
		echo "tracer: $GPU_DESC"
		echo "tracer_device: $gpu_name"
		echo "maps: $maps"
	} > "$SAVEDIR/aomaps-bakeinfo.txt"
	echo "bake_ao_prey.sh: wrote provenance -> $SAVEDIR/aomaps-bakeinfo.txt"
fi
exit "$rc"
