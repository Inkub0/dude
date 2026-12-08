#!/bin/sh
# Packages the Prey (2006) game library as its own release archive, apart from DUDE's
# (docs/prey-release-licensing.md, docs/releasing.md). Modelled on tools/quake4/package-q4.sh.
#
#   dist/release-<ver>/dude-prey-<ver>-<platform>.{tar.gz,zip}
#     prey.so | prey.dll               built from the dude-prey repository against DUDE <ver>
#     EULA.Development Kit.rtf          the Prey SDK licence, byte for byte as Human Head shipped it
#     README-PREY.txt                   what this is, its terms, where the source is
#     BUILDINFO.txt                     the exact DUDE and dude-prey commits it was built from
#     COPYING.txt                       the GPLv3, for the DUDE idlib parts inside prey.so
#     COPYING-PREY-EXCEPTION.txt        DUDE's section 7 permission to combine them with the SDK
#
# Unlike the Quake 4 archive this one carries NO DUDE data cfg: Prey's PBR table, baked AO and
# wide-loading pictures are user-local optional packs (docs/releasing.md), not shipped here.
#
# DUDE's own archives stay GPL-only and never carry the SDK files; this one carries no DUDE (GPL)
# code except inside prey.so itself, whose GPL parts are DUDE's idlib at the commit in BUILDINFO.
#
# Usage:  tools/prey/package-prey.sh <version> <linux-x86_64|win64> <path to prey.so|.dll>
# Env:    PREYGAME_DIR  the game repository (default ~/dude-prey-game)
#         PREYDIR       a retail Prey install for the no-retail-data gate (required; set
#                       PREYDIR=none to skip it, which a real release must not do)
#         ALLOW_DIRTY=1 package from an uncommitted game repository (test runs only)
#         OUT_DIR       stage somewhere else than dist/release-<version> (test runs)
set -e
DUDE="$(cd "$(dirname "$0")/../.." && pwd)"
VER="$1"; PLAT="$2"; LIB="$3"
PREYGAME_DIR="${PREYGAME_DIR:-$HOME/dude-prey-game}"
EULA="EULA.Development Kit.rtf"

die() { echo "package-prey.sh: $*" >&2; exit 1; }
[ -n "$VER" ] && [ -n "$PLAT" ] && [ -n "$LIB" ] || die "usage: package-prey.sh <version> <linux-x86_64|win64> <prey library>"
case "$PLAT" in
	linux-x86_64) LIBNAME=prey.so ;;
	win64)        LIBNAME=prey.dll ;;
	*)            die "platform must be linux-x86_64 or win64" ;;
esac
[ -f "$LIB" ] || die "no game library at $LIB"
[ "$(basename "$LIB")" = "$LIBNAME" ] || die "$PLAT wants $LIBNAME, got $(basename "$LIB")"
[ -n "$PREYDIR" ] || die "set PREYDIR to a retail Prey install (the no-retail-data gate needs it)"
[ -d "$PREYGAME_DIR/.git" ] || die "no game repository at $PREYGAME_DIR"

g() { git -C "$PREYGAME_DIR" "$@"; }

# --- the game library: it is a game library
if [ "$PLAT" = linux-x86_64 ]; then
	nm -D --defined-only "$LIB" | grep -q ' GetGameAPI$' || die "$LIB exports no GetGameAPI"
else
	x86_64-w64-mingw32-objdump -p "$LIB" | grep -qE '\] +[0-9a-f]+ +GetGameAPI$' || die "$LIB exports no GetGameAPI"
	# the C++ runtime is linked in, as in DUDE's own game DLLs: nothing the archive lacks
	if x86_64-w64-mingw32-objdump -p "$LIB" | grep -qE 'DLL Name: (libstdc\+\+|libgcc)'; then
		die "$LIB needs libstdc++/libgcc DLLs - build it with tools/prey/build-preygame.sh (static C++ runtime)"
	fi
fi

# --- the game repository: committed, licence file pristine, no notice removed
#     (the dude-prey layout keeps the SDK under src/, not source/ as dude-q4 does)
ROOT="$(g rev-list --max-parents=0 HEAD)"
if [ -n "$(g status --porcelain -- src CMakeLists.txt README.md "$EULA")" ]; then
	[ "$ALLOW_DIRTY" = 1 ] || die "game repository has uncommitted changes (ALLOW_DIRTY=1 for a test run)"
	echo "package-prey.sh: WARNING game repository is dirty - not a release" >&2
fi
g diff --quiet "$ROOT" HEAD -- "$EULA" || die "'$EULA' differs from the SDK import ($ROOT)"
# Two SDK files were replaced wholesale by DUDE adapters that carry no SDK code: precompiled.h
# became an include shim for DUDE's headers (renamed src/idLib -> src/idlib, so the import's
# capital-L path reads as deleted) and sys/sys_public.h a one-line redirect to DUDE's. The verbatim
# SDK originals stay in the import commit ($ROOT), so a per-file notice "removed" from these is not a
# stripped SDK notice - they ship none. Exclude both path forms from the scan (the Quake 4 SDK
# shipped no per-file notices, so package-q4.sh never met this). Any other removed notice stops here.
REPLACED=( ':(exclude)src/idLib/precompiled.h' ':(exclude)src/idlib/precompiled.h' ':(exclude)src/sys/sys_public.h' )
REMOVED="$(g diff "$ROOT" HEAD -- src "${REPLACED[@]}" | grep -E '^-[^-].*(Copyright|\(c\)|id Software|Human Head)' || true)"
[ -z "$REMOVED" ] || { echo "$REMOVED" >&2; die "SDK copyright notices were removed since the import"; }

# --- what the library was built from: build-preygame.sh writes it next to the library
STAMP="$(dirname "$LIB")/prey.buildinfo"
[ -f "$STAMP" ] || die "no $STAMP - build the library with tools/prey/build-preygame.sh"
if [ "$LIB" -nt "$STAMP" ]; then
	die "$STAMP is older than $LIB - rebuild with build-preygame.sh"
fi
if grep -q 'uncommitted' "$STAMP"; then
	[ "$ALLOW_DIRTY" = 1 ] || die "the library was built from uncommitted sources ($STAMP)"
	echo "package-prey.sh: WARNING built from uncommitted sources - not a release" >&2
fi
grep -q "^DUDE commit: *$(git -C "$DUDE" rev-parse HEAD)" "$STAMP" ||
	echo "package-prey.sh: WARNING the library was built from another DUDE commit than HEAD (see $STAMP)" >&2

# --- versions: both repositories should carry the release tag (docs/releasing.md)
TAG="v$VER"
for repo in "$DUDE" "$PREYGAME_DIR"; do
	if git -C "$repo" rev-parse -q --verify "refs/tags/$TAG" >/dev/null; then
		[ "$(git -C "$repo" rev-parse "$TAG^{commit}")" = "$(git -C "$repo" rev-parse HEAD)" ] ||
			echo "package-prey.sh: WARNING $repo: tag $TAG is not HEAD" >&2
	else
		echo "package-prey.sh: WARNING $repo has no tag $TAG yet - tag both before publishing" >&2
	fi
done

# --- stage
OUT="${OUT_DIR:-$DUDE/dist/release-$VER}"
NAME="dude-prey-$VER-$PLAT"
STAGE="$OUT/$NAME"
rm -rf "$STAGE"
mkdir -p "$STAGE"
cp "$LIB" "$STAGE/$LIBNAME"
cp "$PREYGAME_DIR/$EULA" "$STAGE/$EULA"
# the GPL parts inside the library (DUDE's idlib) travel with the GPL text and DUDE's section 7
# permission for combining them with the SDK game code
cp "$DUDE/COPYING.txt" "$STAGE/COPYING.txt"
cp "$DUDE/COPYING-PREY-EXCEPTION.txt" "$STAGE/COPYING-PREY-EXCEPTION.txt"

if [ "$PLAT" = win64 ]; then EXE=dude.exe; else EXE=./dude; fi
cat > "$STAGE/README-PREY.txt" <<EOF
DUDE $VER - Prey (2006) game library  [EARLY BUILD]
===================================================

This archive adds Prey (2006) to DUDE $VER.

** EARLY BUILD. ** Prey support is a work in progress. The opening level (the roadhouse) plays
from start to finish, and saving/loading, deathwalk, spirit vision, the game portals, sound and
subtitles all work; the rest of the campaign is not yet tested level by level and some later
material may be rough or missing. It is published now to gather bug reports from early adopters -
please report what you find at https://github.com/Inkub0/dude/issues . Thank you for testing.

You need your own copy of Prey (2006). No Prey game data is included, and DUDE never copies any:
it reads your installed copy where it is.

Setup: copy the contents of DUDE $VER's archive and of this one into your Prey folder (the one
that contains base/). Each archive holds one folder (dude-$VER-..., dude-prey-$VER-...): copy what
is inside it, so that the DUDE executable and $LIBNAME sit right next to Prey's own executable, not
in subfolders. Start DUDE there. From another folder, start DUDE with

    $EXE +set fs_basepath "/path/to/Prey"

Prey shares Doom 3's base/ folder name. If DUDE does not pick Prey on its own, or the folder also
holds Doom 3's game data, add +set com_title prey.

Licence - please read
---------------------
$LIBNAME is built from Human Head Studios' Prey SDK game code. It is NOT under the GPL: it is
under the Prey SDK licence, "$EULA", included here and binding on anyone who uses or passes on
this file. In short: non-commercial use only; you may give copies away free of charge, never sell
them or use them for any commercial purpose, and the licence file must go with every copy; it
works only with Prey.

DUDE itself (the engine, in DUDE's own archive) is GPLv3. The two are separate programs that meet
only through the game library interface (GetGameAPI); nothing of the SDK is in DUDE. $LIBNAME also
contains parts of DUDE's idlib (GPLv3), built from the DUDE commit in BUILDINFO.txt; DUDE's source
for it is at https://github.com/Inkub0/dude (tag $TAG). Those parts are GPLv3 (COPYING.txt); the
DUDE author's code among them comes with an additional permission under GPLv3 section 7 to be
combined with the Prey SDK game code (COPYING-PREY-EXCEPTION.txt). id Software's, Human Head's and
other contributors' code is not covered by that permission.

Source of this library: https://github.com/Inkub0/dude-prey (tag $TAG).

Prey is a trademark of its owners. DUDE is an independent, non-commercial project and is not
affiliated with, endorsed or sponsored by Human Head Studios, 3D Realms, 2K Games, id Software,
ZeniMax Media or Microsoft.
EOF

{
	echo "dude-prey $VER ($PLAT)  EARLY BUILD"
	echo "SDK import:      $ROOT"
	echo "packaged:        $(date -u '+%Y-%m-%d %H:%M UTC')"
	cat "$STAMP"
} > "$STAGE/BUILDINFO.txt"

# --- archive
cd "$OUT"
if [ "$PLAT" = win64 ]; then
	rm -f "$NAME.zip"
	zip -qr "$NAME.zip" "$NAME"
	ARCHIVE="$OUT/$NAME.zip"
else
	tar -czf "$NAME.tar.gz" "$NAME"
	ARCHIVE="$OUT/$NAME.tar.gz"
fi

# --- gate: nothing from the retail game in it (the Quake 4 checker is title-agnostic - it indexes
#     any install and flags matches by content or by game path, and base/ is already a game dir)
if [ "$PREYDIR" = none ]; then
	echo "package-prey.sh: WARNING retail-data gate skipped (PREYDIR=none) - not a release" >&2
else
	python3 -I "$DUDE/tools/quake4/check_no_retail_data.py" --retail "$PREYDIR" "$ARCHIVE" ||
		die "retail Prey data in $ARCHIVE"
fi
echo "package-prey.sh: $ARCHIVE"
