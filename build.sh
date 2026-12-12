#!/usr/bin/env bash
# DUDE build helper. Configures the build dir if needed, then builds.
#
# Usage:
#   ./build.sh                 incremental build (default)
#   ./build.sh -c | --clean    wipe the build dir and reconfigure from scratch
#   ./build.sh -v | --vulkan   configure with the Vulkan backend (-DDHEWM3_VULKAN=ON)
#   extra args are passed through to cmake --build (e.g. ./build.sh --target dude)
#
# A full build (no --target) also rebuilds the out-of-tree game libraries into the build dir
# when their repositories are there, so a clean build never leaves them behind:
#   q4base.so  from $Q4GAME_DIR   (default ~/dude-quake4-game, tools/quake4/build-q4game.sh)
#   prey.so    from $PREYGAME_DIR (default ~/dude-prey-game,   tools/prey/build-preygame.sh)
# Without prey.so, run-prey.sh falls back to the null game; without q4base.so, run-q4.sh quits.
# DUDE_SKIP_GAMES=1 skips them. A game library that fails to build is a warning, not an error:
# dude itself is built, and the previous library (if any) stays in place.

set -euo pipefail

SRC="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/neo"
BUILD="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/build"

CLEAN=0
CONFIGURE_ARGS=()
BUILD_ARGS=()
for arg in "$@"; do
	case "$arg" in
		-c|--clean)   CLEAN=1 ;;
		-v|--vulkan)  CONFIGURE_ARGS+=("-DDHEWM3_VULKAN=ON") ;;
		*)            BUILD_ARGS+=("$arg") ;;
	esac
done

if [ "$CLEAN" -eq 1 ]; then
	echo ">> clean: removing $BUILD"
	rm -rf "$BUILD"
fi

# (re)configure if the build dir or its cache is missing, or clean was requested
if [ ! -f "$BUILD/CMakeCache.txt" ] || [ ${#CONFIGURE_ARGS[@]} -gt 0 ]; then
	echo ">> configuring"
	cmake -S "$SRC" -B "$BUILD" "${CONFIGURE_ARGS[@]}"
fi

echo ">> building"
cmake --build "$BUILD" -j"$(nproc)" "${BUILD_ARGS[@]}"

# the out-of-tree game libraries, built against this build (the same idea as
# build-linux-release.sh's sandbox steps); only on a full build, never for a single --target
FULL_BUILD=1
for arg in "${BUILD_ARGS[@]}"; do
	case "$arg" in
		--target|--target=*|-t) FULL_BUILD=0 ;;
	esac
done
ROOT="$(dirname "$BUILD")"
GAME_FAILED=()
build_game() { # <name> <repo dir> <script>
	if [ ! -f "$2/CMakeLists.txt" ]; then
		echo ">> $1: no game repository at $2, skipped"
		return 0
	fi
	echo ">> building $1 from $2"
	if ! DUDE_BUILD="$(basename "$BUILD")" "$ROOT/$3"; then
		GAME_FAILED+=("$1")
	fi
}
if [ "$FULL_BUILD" -eq 1 ] && [ "${DUDE_SKIP_GAMES:-0}" != "1" ]; then
	build_game q4base.so "${Q4GAME_DIR:-$HOME/dude-quake4-game}" tools/quake4/build-q4game.sh
	build_game prey.so "${PREYGAME_DIR:-$HOME/dude-prey-game}" tools/prey/build-preygame.sh
fi

echo ">> done: $BUILD/dude"
if [ ${#GAME_FAILED[@]} -gt 0 ]; then
	echo ">> WARNING: game library build failed: ${GAME_FAILED[*]} (see above; the old copy, if any, is kept)" >&2
fi
