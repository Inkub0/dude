#!/usr/bin/env bash
# pack_ao_prey.sh — pack the baked Prey (2006) AO maps into a standalone, versioned pk4.
#
# The AO pack is its own artifact, versioned on its OWN axis (not DUDE's release number): it only
# changes when the baker does (algorithm, parameters or output format), so one pack serves many
# DUDE releases. Run AFTER ./bake_ao_prey.sh.
#
# The deliverable is the pk4 itself with BUILDINFO.txt at its root (as pack_ao_q4.sh). Output:
# dist/prey-baked-ao/z_baked_ao.pk4. It goes into Prey's DUDE user folder,
# ~/.local/share/dude/prey/base/ (or the Prey install's base/, next to pak000.pk4); never Doom 3's
# base/. The engine reads the maps at generated/aomaps/...
#
# Usage:
#   ./pack_ao_prey.sh v1                        AO pack version (leading v optional)
#   ./pack_ao_prey.sh v1 --install              also copy it into ~/.local/share/dude/prey/base/
#                                               (refused while the game runs: it indexes every pk4)
#   AO_SRC=/path/to/generated ./pack_ao_prey.sh v1
#   OUT_DIR=/somewhere ./pack_ao_prey.sh v1
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
VER_RAW="${1:-}"
if [ -z "$VER_RAW" ]; then
	echo "usage: $0 v<N> [--install]   e.g. $0 v1   (AO-pack version, not DUDE's release number)" >&2
	exit 2
fi
INSTALL=0
[ "${2:-}" = "--install" ] && INSTALL=1
TAG="v${VER_RAW#v}"
DATA="${XDG_DATA_HOME:-$HOME/.local/share}/dude/prey"
AO_SRC="${AO_SRC:-$DATA/nullgame/generated}"
AOMAPS="$AO_SRC/aomaps"
if [ ! -d "$AOMAPS" ]; then
	echo "pack_ao_prey.sh: no baked maps at $AOMAPS" >&2
	echo "                run ./bake_ao_prey.sh first (or set AO_SRC)" >&2
	exit 1
fi
count=$(find "$AOMAPS" -type f -name '*.tga' | wc -l)
if [ "$count" -eq 0 ]; then
	echo "pack_ao_prey.sh: $AOMAPS holds no .tga maps" >&2
	exit 1
fi
OUT_DIR="${OUT_DIR:-$HERE/dist/prey-baked-ao}"
STAGE="$(mktemp -d "${TMPDIR:-/tmp}/preyao-pack.XXXXXX")"
trap 'rm -rf "$STAGE"' EXIT

# assemble the pk4 tree: generated/aomaps + BUILDINFO.txt at the root
TREE="$STAGE/tree"
mkdir -p "$TREE/generated"
cp -a "$AOMAPS" "$TREE/generated/aomaps"
dude_commit="$(git -C "$HERE" rev-parse --short HEAD 2>/dev/null || echo unknown)"
{
	echo "DUDE Prey (2006) baked ambient-occlusion pack (retail Prey assets)"
	echo "pack_version: $TAG"
	echo "packed: $(date -u '+%Y-%m-%d %H:%M UTC')"
	echo "packed_on_dude_commit: $dude_commit"
	echo "maps: $count"
	echo "format: 8-bit grayscale TGA, generated/aomaps/..."
	echo "place_in: ~/.local/share/dude/prey/base/   (DUDE's Prey user folder; or the Prey install's base/)"
	echo "licence: derivative of the Prey assets; you need your own copy of Prey, shared free of charge only."
	echo
	echo "# how the maps were baked (bake_ao_prey.sh):"
	if [ -f "$AO_SRC/aomaps-bakeinfo.txt" ]; then
		sed 's/^/  /' "$AO_SRC/aomaps-bakeinfo.txt"
	else
		echo "  (no bake-info sidecar)"
		echo "  baker: bakeAOFolder models; rays 128; size auto; GPU ray query (default)"
	fi
} > "$TREE/BUILDINFO.txt"

mkdir -p "$OUT_DIR"
PK4="$OUT_DIR/z_baked_ao.pk4"
rm -f "$PK4"
echo "pack_ao_prey.sh: packing $count maps + BUILDINFO -> $(basename "$PK4")"
( cd "$TREE" && zip -q -r -X "$PK4" generated/aomaps BUILDINFO.txt )
sha="$(sha256sum "$PK4" | cut -d' ' -f1)"
printf '%s  z_baked_ao.pk4\n' "$sha" > "$OUT_DIR/z_baked_ao.pk4.sha256"
echo "pack_ao_prey.sh: done ($TAG)"
echo "  pk4 : $PK4   ($(du -h "$PK4" | cut -f1), $count maps)"
echo "  sha : $sha"

[ "$INSTALL" = 1 ] || exit 0
if pgrep -x dude >/dev/null 2>&1; then
	echo "NOT installed: the game is running; quit it, then: cp '$PK4' '$DATA/base/'" >&2
	exit 3
fi
mkdir -p "$DATA/base"
cp "$PK4" "$DATA/base/" && echo "installed: $DATA/base/z_baked_ao.pk4"
