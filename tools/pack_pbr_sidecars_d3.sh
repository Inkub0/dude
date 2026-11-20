#!/bin/bash
# Bakes and packs the Doom 3 family PBR sidecar packs (docs/pbr-texture-maps.md), the optional
# downloads versioned on their OWN axis (v<N>): re-published when the baker or its settings change,
# not with every DUDE release. Each pack also carries its game's baked AO maps (generated/aomaps/,
# copied as they are from the published baked AO pack), so a player installs one file per game.
#
#   base  Doom 3                       -> dist/d3-pbr-sidecars/z_pbr_sidecars.pk4      into base/
#   roe   Resurrection of Evil         -> dist/d3-pbr-sidecars/z_pbr_sidecars_roe.pk4  into d3xp/
#   lm    The Lost Mission (d3le)      -> dist/d3-pbr-sidecars/z_pbr_sidecars_lm.pk4   into d3le/
#
# Each pack covers every level of its game (maps/game/**.map in its pk4s, multiplayer included) and
# every md5 model, with the game's own material decls (RoE reads base + d3xp, LM base + d3xp + d3le),
# so each one works on its own. They go in the game's own folder, not all in base/ like the baked
# AO: RoE and LM redefine some of Doom 3's materials, and a sidecar is named after its diffuse, so a
# merged pack would give one game the other's roughness / metalness. d3xp/ and d3le/ load after
# base/, so their pack wins there.
#
# Baked AO, without duplicates: a map goes into the pack of the FIRST game whose retail pk4s ship its
# model (tools/pbr_pack_ao.py). RoE and LM use Doom 3's models, so RoE needs the Doom 3 pack too and
# LM needs the Doom 3 and RoE packs. The AO-only pack stays published for players without PBR.
#
# Channel adjust: pbr/pbr_sidecar_adjust.cfg (the PBR editor's All sidecars tab, "Save for next
# bake"), read from the first game folder; every pack records it in pbr/pbr_sidecar_baked.cfg.
# Bake all three with the same settings.
#
# Usage:  tools/pack_pbr_sidecars_d3.sh v<N> [base] [roe] [lm]
#   Bakes the listed games (default: all three) with tools/bake_pbr_sidecars.sh into
#   build/pbr-sidecars/<pack>/, then collects all three packs (baked now or earlier) into
#   dist/d3-pbr-sidecars/ with a BUILDINFO.txt inside each and a .sha256 next to it.
#   Nothing is installed: copy each pack into its folder with the game closed.
#   Env: D3XP=<dir> D3LE=<dir> (default: d3xp/ and d3le/ next to base/), OUT_DIR=<dir>,
#   PACK_ONLY=1 (bake nothing: re-collect and re-stamp the packs already baked in build/),
#   AO_PACK=<pk4> (default dist/d3-baked-ao/z_baked_ao.pk4), NO_AO=1 (sidecars only, as v1)
set -euo pipefail
DUDE="$(cd "$(dirname "$0")/.." && pwd)"
TAG="${1:-}"
[[ "$TAG" =~ ^v?[0-9]+$ ]] || { sed -n '2,/^set -euo/p' "$0" | sed '$d' | sed 's/^# \{0,1\}//'; exit 2; }
TAG="v${TAG#v}"; shift
GAMES=("$@"); [ ${#GAMES[@]} -gt 0 ] || GAMES=(base roe lm)
BASE="$DUDE/base"; D3XP="${D3XP:-$DUDE/d3xp}"; D3LE="${D3LE:-$DUDE/d3le}"
OUT_DIR="${OUT_DIR:-$DUDE/dist/d3-pbr-sidecars}"
AO_PACK="${AO_PACK:-$DUDE/dist/d3-baked-ao/z_baked_ao.pk4}"
if [ "${NO_AO:-0}" != 1 ] && [ ! -f "$AO_PACK" ]; then
	echo "no baked AO pack at $AO_PACK: set AO_PACK, or NO_AO=1 for sidecar-only packs" >&2; exit 1
fi

pack_of() { case "$1" in base) echo z_pbr_sidecars ;; roe) echo z_pbr_sidecars_roe ;; lm) echo z_pbr_sidecars_lm ;; *) return 1 ;; esac; }
dirs_of() { case "$1" in base) echo "$BASE" ;; roe) echo "$BASE $D3XP" ;; lm) echo "$BASE $D3XP $D3LE" ;; esac; }
folder_of() { case "$1" in base) echo base ;; roe) echo d3xp ;; lm) echo d3le ;; esac; }
title_of() { case "$1" in base) echo "Doom 3" ;; roe) echo "Resurrection of Evil" ;; lm) echo "The Lost Mission" ;; esac; }

[ "${PACK_ONLY:-0}" = 1 ] && GAMES=()
for g in "${GAMES[@]}"; do
	pack_of "$g" >/dev/null || { echo "unknown game '$g' (base, roe, lm)" >&2; exit 2; }
	dirs=($(dirs_of "$g")); own="${dirs[-1]}"
	[ -d "$own" ] || { echo "$g: no game folder $own" >&2; exit 1; }
	# the game's own levels: its pk4s' maps/game/**.map
	maps=()
	for m in $(for p in "$own"/*.pk4; do unzip -Z1 "$p" 'maps/game/*.map' 2>/dev/null || true; done | sort -u); do
		m="${m#maps/}"; maps+=(-m "${m%.map}")
	done
	[ ${#maps[@]} -gt 0 ] || { echo "$g: no maps/game/*.map in $own/*.pk4" >&2; exit 1; }
	search=(); for d in "${dirs[@]}"; do search+=(-s "$d"); done
	echo "== $(title_of "$g"): $(( ${#maps[@]} / 2 )) levels + md5 models"
	"$DUDE/tools/bake_pbr_sidecars.sh" "${search[@]}" "${maps[@]}" --md5 'models/md5/*' -n "$(pack_of "$g")"
done

mkdir -p "$OUT_DIR"
commit="$(git -C "$DUDE" rev-parse --short HEAD 2>/dev/null || echo unknown)"
for g in base roe lm; do
	name="$(pack_of "$g")"; src="$DUDE/build/pbr-sidecars/$name/$name.pk4"
	[ -f "$src" ] || { echo "skipped $name: not baked yet ($src)"; continue; }
	stage="$(mktemp -d)"
	cp "$src" "$stage/$name.pk4"
	ao_line="none (NO_AO=1)"; ao_needs="nothing else"
	if [ "${NO_AO:-0}" != 1 ]; then
		own="$(dirs_of "$g")"; own="${own##* }"
		ao_sum="$(python3 -I "$DUDE/tools/pbr_pack_ao.py" --ao "$AO_PACK" --dest "$stage" --chain "$BASE" "$D3XP" "$D3LE" --owner "$own")"
		echo "  $(title_of "$g") $ao_sum"
		ao_ver="$(unzip -p "$AO_PACK" BUILDINFO.txt 2>/dev/null | sed -n 's/^pack_version: //p')"
		ao_line="$(find "$stage/generated" -name '*.tga' | wc -l) maps, this game's models only, from baked AO pack ${ao_ver:-unknown} ($(basename "$AO_PACK")); with the packs of the games you own it replaces z_baked_ao.pk4 in base/ (keeping it is harmless)"
		case "$g" in
			base) ao_needs="nothing else" ;;
			roe) ao_needs="the Doom 3 pack (z_pbr_sidecars.pk4) in base/, for the baked AO of Doom 3's models" ;;
			lm) ao_needs="the Doom 3 pack in base/ and the RoE pack in d3xp/, for the baked AO of their models" ;;
		esac
	fi
	adj="$(unzip -p "$src" pbr/pbr_sidecar_baked.cfg | grep -E '^(ao|rough|metal) ' | tr '\n' ';' | sed 's/;$//; s/;/; /g')"
	cat > "$stage/BUILDINFO.txt" <<EOF
DUDE PBR sidecar pack ($(title_of "$g")): generated roughness / metalness / AO maps + parallax height (alpha), see docs/pbr-texture-maps.md
pack_version: $TAG
packed: $(date -u '+%Y-%m-%d %H:%M UTC')
packed_on_dude_commit: $commit
sidecars: $(unzip -Z1 "$src" | grep -c '_orm\.tga$')
channel_adjust: $adj
baked_ao: $ao_line
place_in: $(folder_of "$g")/   (optional; remove it to go back to the PBR table's flat values)
needs: $ao_needs
bake: see bake-info.txt
EOF
	( cd "$stage" && zip -q -X "$name.pk4" BUILDINFO.txt )
	[ -d "$stage/generated" ] && ( cd "$stage" && zip -q -X -r "$name.pk4" generated )
	mv "$stage/$name.pk4" "$OUT_DIR/$name.pk4"
	rm -rf "$stage"
	( cd "$OUT_DIR" && sha256sum "$name.pk4" > "$name.pk4.sha256" )
	echo "$OUT_DIR/$name.pk4  ($(du -h "$OUT_DIR/$name.pk4" | cut -f1)) -> $(folder_of "$g")/"
done
echo "done ($TAG). Publish as release assets on the PBR sidecars vN axis (--latest=false), see docs/releasing.md"
