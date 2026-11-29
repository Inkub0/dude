#!/bin/bash
# Bakes the Prey (2006) PBR sidecar pack (docs/pbr-texture-maps.md): tools/bake_pbr_sidecars.sh with
# Prey's sources and defaults.
#
#   sources (later wins): the retail Prey base/ (found like run-prey.sh: PREYDIR, then the usual
#     places), then the null game's folder in Prey's DUDE user folder
#     (~/.local/share/dude/prey/nullgame): its generated/aomaps (bake_ao_prey.sh) become the AO of
#     md5 models, as the Doom 3 and Quake 4 packs do. Bake AO first for characters to get theirs.
#   edits: the PBR editor's "Save for next bake" steps in Prey's user folder
#     (~/.local/share/dude/prey/base/pbr/edits/*.cfg), copied alone into a source folder of their own
#   table: prey/base/pbr/pbr_materials.cfg (tools/pbr_classify_prey.py), whose classes anchor the
#     roughness and metalness and zero the metalness of non-metal classes
#   --default-metal 0: a material the table does not list (paper, posters, decals) is not metal
#     (the extractor's own default, 0.2, suits Doom 3's mostly-metal base)
#   normal maps: Doom 3's green convention, as the extractor's default (checked on Prey: 176 of
#     216 normal + height map pairs integrate that way)
#
# Usage:  tools/bake_pbr_sidecars_prey.sh [-m MAP ...] [-n NAME] [--install] [-- extractor options]
#   -m MAP     a level (e.g. game/roadhouse); repeatable. Default: the 25 campaign maps (maps.def's
#              single-player game/ levels and deathwalk1-3) plus every md5 model under models/
#   -n NAME    pack name. Default: z_pbr_sidecars_prey (or z_pbr_<map> for one -m): never Doom 3's z_pbr_sidecars,
#              whose work folder build/pbr-sidecars/z_pbr_sidecars the bake would wipe
#   --install  copy the pack and the table into ~/.local/share/dude/prey/base/ (Prey's user folder,
#              never Doom 3's base/); the pack is refused while the game runs
# The pack lands in build/pbr-sidecars/<NAME>/ (bake.log, _maps/ with editable greyscale maps).
set -euo pipefail
DUDE="$(cd "$(dirname "$0")/.." && pwd)"
DATA="${XDG_DATA_HOME:-$HOME/.local/share}/dude/prey"

is_prey_install() { [ -f "$1/base/pak000.pk4" ] && { [ -f "$1/prey.exe" ] || [ -f "$1/prey.x86" ] || [ -f "$1/base/pak101.pk4" ]; }; }
PREY=""
for c in "${PREYDIR:-}" /mnt/linux-data/Games/Prey "$HOME/GOG Games/Prey" "$HOME/Games/Prey" "$HOME/Games/prey"; do
	if [ -n "$c" ] && is_prey_install "$c"; then PREY="$c"; break; fi
done
[ -n "$PREY" ] || { echo "no Prey (2006) install found: set PREYDIR=/path/to/Prey" >&2; exit 1; }

MAPS=() NAME="" INSTALL=0
while [ $# -gt 0 ]; do
	case "$1" in
		-m) MAPS+=("$2"); shift 2 ;;
		-n) NAME="$2"; shift 2 ;;
		--install) INSTALL=1; shift ;;
		-h|--help) sed -n '2,/^set -euo/p' "$0" | sed '$d' | sed 's/^# \{0,1\}//'; exit 0 ;;
		--) shift; break ;;
		*) echo "unknown option: $1 (-h for help)" >&2; exit 2 ;;
	esac
done
EXTRA=("$@")

ARGS=(-s "$PREY/base")
[ -d "$DATA/nullgame" ] && ARGS+=(-s "$DATA/nullgame")
# the PBR editor's "Save for next bake" steps: Prey's user folder ($DATA/base/pbr/edits/*.cfg). That
# folder also holds the installed pack, which the bake must not read back as a source, so only the
# edit files are copied into a folder of their own and searched last (later wins)
EDITS_SRC="$DUDE/build/pbr-sidecars/prey-edits-source"
rm -rf "$EDITS_SRC"
if compgen -G "$DATA/base/pbr/edits/*.cfg" >/dev/null; then
	mkdir -p "$EDITS_SRC/pbr/edits"
	cp "$DATA/base/pbr/edits/"*.cfg "$EDITS_SRC/pbr/edits/"
	ARGS+=(-s "$EDITS_SRC")
	echo "per-texture edits from: $DATA/base/pbr/edits/ ($(ls "$EDITS_SRC/pbr/edits" | tr '\n' ' '))"
fi
if [ ${#MAPS[@]} -eq 0 ]; then
	for m in feedingtowera roadhouse feedingtowerb lotaa feedingtowerc feedingtowerd salvage salvageboss \
	         lotab shuttlea shuttleb biolabsa biolabsb superportal harvestera harvesterb spindlea spindleb \
	         girlfriendx lotad keeperfortress spherebrain deathwalk1 deathwalk2 deathwalk3; do
		ARGS+=(-m "game/$m")
	done
	ARGS+=(--md5 'models/*')
	[ -n "$NAME" ] || NAME="z_pbr_sidecars_prey"
else
	for m in "${MAPS[@]}"; do ARGS+=(-m "$m"); done
	if [ -z "$NAME" ]; then
		if [ ${#MAPS[@]} -eq 1 ]; then NAME="z_pbr_$(basename "${MAPS[0]}")"; else NAME="z_pbr_sidecars_prey"; fi
	fi
fi
ARGS+=(-n "$NAME")
TABLE="$DUDE/prey/base/pbr/pbr_materials.cfg"
[ -f "$TABLE" ] || { echo "no Prey PBR table at $TABLE: run tools/pbr_classify_prey.py" >&2; exit 1; }

echo "Prey data from: $PREY"
"$DUDE/tools/bake_pbr_sidecars.sh" "${ARGS[@]}" -- --pbr-table "$TABLE" --default-metal 0 "${EXTRA[@]}"

[ "$INSTALL" = 1 ] || exit 0
PK4="$DUDE/build/pbr-sidecars/$NAME/$NAME.pk4"
mkdir -p "$DATA/base/pbr"
cp "$TABLE" "$DATA/base/pbr/pbr_materials.cfg" && echo "installed: $DATA/base/pbr/pbr_materials.cfg"
if pgrep -x dude >/dev/null 2>&1; then
	echo "pack NOT installed: the game is running (it indexes every .pk4; one replaced under it crashes its" >&2
	echo "next read). Quit it, then: cp '$PK4' '$DATA/base/'" >&2
	exit 3
fi
cp "$PK4" "$DATA/base/" && echo "installed: $DATA/base/$NAME.pk4"
