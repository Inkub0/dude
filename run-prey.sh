#!/bin/sh
# DUDE launcher for Prey (2006) (docs/prey-port.md).
#
# Runs the same build/dude binary as run.sh with the Prey game title selected and
# fs_basepath pointed at a retail Prey install (the folder that contains base/ with
# Prey's pak000.pk4 ... pak101.pk4). Saves and config stay in DUDE's per-user folders,
# in their own prey/ subfolder (~/.local/share/dude/prey/ and ~/.config/dude/prey/), never
# in the Prey install and never mixed with Doom 3's base/.
#
# The install is found, in order:
#   1. PREYDIR=/path/to/Prey ./run-prey.sh
#   2. /mnt/linux-data/Games/Prey
#   3. every Steam library listed in libraryfolders.vdf (steamapps/common/Prey; Prey (2017)
#      installs there too and is skipped: it has no base/pak000.pk4)
#   4. a few common GOG / manual install locations
# Extra args are forwarded, e.g.:  ./run-prey.sh +set r_graphicsAPI opengl3
#
# The game is Prey's game library, prey.so (prey.dll) next to the binary, built from the dude-prey
# repository (tools/prey/build-preygame.sh, docs/prey-port.md P5). Without it DUDE says where to get it
# and offers to download it (it never silently starts the null game: that looked like a broken Prey).
# PREY_NULLGAME=1 starts the null game on purpose: a free-flying spectator with no gameplay, for
# engine-side work (the capture and smoke scripts ask for it). +set fs_game <other> overrides both.
set -e
DIR="$(cd "$(dirname "$0")" && pwd)"

BIN="${DUDE_BIN:-$DIR/build/dude}"
if [ ! -x "$BIN" ]; then
	echo "run-prey.sh: no dude binary at build/dude — run ./build.sh first," >&2
	echo "             or set DUDE_BIN=/path/to/dude" >&2
	exit 1
fi

# Doom 3 ships base/pak000.pk4 too: one of the files only Prey ships must be there as well
# (the same probe as the engine's, neo/framework/GameTitle.cpp)
is_prey_install() {
	[ -f "$1/base/pak000.pk4" ] || return 1
	[ -f "$1/prey.exe" ] || [ -f "$1/prey.x86" ] || [ -f "$1/base/pak101.pk4" ]
}

find_prey() {
	if [ -n "$PREYDIR" ]; then
		if is_prey_install "$PREYDIR"; then
			echo "$PREYDIR"
			return 0
		fi
		echo "run-prey.sh: PREYDIR='$PREYDIR' is not a Prey (2006) install (no base/pak000.pk4 with prey.exe, prey.x86 or base/pak101.pk4)" >&2
		return 1
	fi

	if is_prey_install "/mnt/linux-data/Games/Prey"; then
		echo "/mnt/linux-data/Games/Prey"
		return 0
	fi

	for vdf in "$HOME/.local/share/Steam/steamapps/libraryfolders.vdf" \
	           "$HOME/.steam/steam/steamapps/libraryfolders.vdf"; do
		[ -f "$vdf" ] || continue
		# lines look like:   "path"		"/mnt/linux-data/SteamLibrary"
		for lib in $(sed -n 's/^[[:space:]]*"path"[[:space:]]*"\(.*\)"[[:space:]]*$/\1/p' "$vdf" | tr ' ' '\001'); do
			lib=$(printf '%s' "$lib" | tr '\001' ' ')
			if is_prey_install "$lib/steamapps/common/Prey"; then
				echo "$lib/steamapps/common/Prey"
				return 0
			fi
		done
	done

	for guess in "$HOME/GOG Games/Prey" "$HOME/Games/Prey" "$HOME/Games/prey" \
	             "/usr/local/games/prey" "/opt/prey"; do
		if is_prey_install "$guess"; then
			echo "$guess"
			return 0
		fi
	done

	echo "run-prey.sh: couldn't find a Prey (2006) install (a folder containing base/pak000.pk4)." >&2
	echo "             Set PREYDIR=/path/to/Prey and try again." >&2
	return 1
}

PREY="$(find_prey)"
echo "run-prey.sh: Prey data from: $PREY"

# Same driver environment as run.sh (NVIDIA frame pacing + VRR permission).
export __GL_SYNC_DISPLAY_DEVICE="${__GL_SYNC_DISPLAY_DEVICE:-DP-0}"
export __GL_SYNC_TO_VBLANK="${__GL_SYNC_TO_VBLANK:-1}"
export __GL_GSYNC_ALLOWED="${__GL_GSYNC_ALLOWED:-1}"
export __GL_VRR_ALLOWED="${__GL_VRR_ALLOWED:-1}"

if [ "${PREY_NULLGAME:-0}" = "1" ]; then
	set -- +set fs_game nullgame "$@"
	echo "run-prey.sh: the null game (no gameplay)"
fi

exec "$BIN" \
	+set com_title prey \
	+set fs_basepath "$PREY" \
	"$@"
