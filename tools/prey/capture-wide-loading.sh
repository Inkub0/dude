#!/bin/bash
# Prey (2006): DUDE's 21:9 recaptures of retail's loading pictures, shown with com_preyWideLoading 1
# (docs/prey-port.md 3.9, after the P4 gate).
#
# For each set of tools/prey/loading-cameras.txt (the retail cameras openPR06 recovered from the retail
# art), one run of the null game: Vulkan, the Nightmare preset with Path Tracing (dude_preset 5,
# dude_rtx 2) but rendered at native resolution (r_renderScale 1: the preset's FSR2 upscaling from 75% is
# for frame rate, not for a still), a 21:9 window; the camera is held at the retail camera with retail's
# vertical field of view (90 degrees at 4:3, widened to 21:9), the temporal passes are left to settle,
# then a screenshot is written and the run quits. The pictures are then packed into
# ~/.local/share/dude/prey/base/z_prey_wide_loading.pk4 (guis/assets/loading/wide/<set>.tga), which
# Prey reads under the null game and its own game library alike.
#
# The window is the picture: a screenshot reads the frame at the window's own size, after FSR2. On a
# Wayland desktop with display scaling, a native Wayland window is sized in scaled units and the
# compositor stretches its pixels (a 2560-pixel display at 1.15 holds at most 2227 of them across), so
# the runs use XWayland (SDL_VIDEODRIVER=x11), whose windows are sized in the display's own pixels.
#
# Usage:  tools/prey/capture-wide-loading.sh [set ...]     (default: all 32 sets)
# Env:    SIZE=WxH the window and picture (default 2520x1080, exactly 21:9 at 1080 lines; it must fit on
#         the display, or the window comes out smaller: the summary flags it)
#         FSRSCALE=the render scale (default 1 = native; 0.75 is the preset's own)
#         VIDEODRIVER=SDL's video driver for the runs (default x11, see above)
#         DELAY=ms of game time at the camera before the shot (default 3000: Path Tracing's
#         accumulation and denoising have settled by then)
#         TIMEOUT=seconds before a run is killed as hung (default 300)
#         INSTALL=0 leaves the pk4 alone (the pictures stay in the run folder)
#
# Each run opens the game window; do not touch the mouse or keyboard while it runs (the camera
# ignores input while it waits, but focus changes can still disturb the window). Settings come from
# a copy of ~/.config/dude/prey taken at the start, so the runs' own +set never reach your dude.cfg.
# Output: logs/prey-wide-loading-<date>/<set>.log, pictures/, summary.txt.
set -u
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
SIZE="${SIZE:-2520x1080}"
FSRSCALE="${FSRSCALE:-1}"
VIDEODRIVER="${VIDEODRIVER:-x11}"
DELAY="${DELAY:-3000}"
TIMEOUT="${TIMEOUT:-300}"
INSTALL="${INSTALL:-1}"
W="${SIZE%x*}"
H="${SIZE#*x}"
CAMERAS="$ROOT/tools/prey/loading-cameras.txt"
SAVE="$HOME/.local/share/dude/prey"
PK4="$SAVE/base/z_prey_wide_loading.pk4"

SETS=( "$@" )
if [ ${#SETS[@]} -eq 0 ]; then
	mapfile -t SETS < <(grep -v '^#' "$CAMERAS" | awk 'NF { print $1 }')
fi

OUT="$ROOT/logs/prey-wide-loading-$(date +%Y%m%d-%H%M%S)"
CONFIG="$OUT/config"
mkdir -p "$CONFIG" "$OUT/pictures/guis/assets/loading/wide"
if [ -d "$HOME/.config/dude/prey" ]; then
	cp -a "$HOME/.config/dude/prey/." "$CONFIG/"
fi

echo "capture-wide-loading.sh: ${#SETS[@]} sets at ${W}x${H}, render scale ${FSRSCALE}, SDL ${VIDEODRIVER}, ${DELAY} ms each, logs in $OUT"
for set in "${SETS[@]}"; do
	row=$(grep -v '^#' "$CAMERAS" | awk -v s="$set" '$1 == s')
	if [ -z "$row" ]; then
		printf '%-18s no camera in %s\n' "$set" "$(basename "$CAMERAS")"
		continue
	fi
	read -r _ map x y z pitch yaw roll <<< "$row"
	file="guis/assets/loading/wide/$set.tga"
	rm -f "$SAVE/nullgame/$file"
	log="$OUT/$set.log"
	start=$(date +%s.%N)
	PREY_NULLGAME=1 SDL_VIDEODRIVER="$VIDEODRIVER" timeout -k 10 "$TIMEOUT" "$ROOT/run-prey.sh" \
		+set fs_configpath "$CONFIG" \
		+set r_graphicsAPI vulkan \
		+set r_fullscreen 0 +set r_mode -1 +set r_customWidth "$W" +set r_customHeight "$H" \
		+set r_screenshotFormat 0 \
		+set con_noPrint 1 +set com_showFPS 0 \
		+set r_vkCrashLogging 1 \
		+set dude_rtx 2 +dudePreset 5 +dude_preset +dude_rtx \
		+set r_renderScale "$FSRSCALE" +r_renderScale \
		+map "$map" \
		+viewShot "$DELAY" "$file" "$x" "$y" "$z" "$pitch" "$yaw" "$roll" quit \
		> "$log" 2>&1
	rc=$?
	end=$(date +%s.%N)
	printf '\n=== capture-wide-loading: exit %d, %s s ===\n' "$rc" "$(awk "BEGIN { printf \"%.1f\", $end - $start }")" >> "$log"
	if [ -f "$SAVE/nullgame/$file" ]; then
		mv "$SAVE/nullgame/$file" "$OUT/pictures/$file"
		state=ok
	else
		state="NO PICTURE (exit $rc)"
	fi
	printf '%-18s %s\n' "$set" "$state"
done

python3 - "$OUT" "$PK4" "$INSTALL" "$W" "$H" "$FSRSCALE" "$VIDEODRIVER" <<'PY' | tee "$OUT/summary.txt"
import os, re, sys, zipfile
out, pk4, install, w, h = sys.argv[1], sys.argv[2], sys.argv[3] == "1", int(sys.argv[4]), int(sys.argv[5])
fsr_want, driver_want = float(sys.argv[6]), sys.argv[7]
pics = os.path.join(out, "pictures", "guis", "assets", "loading", "wide")
made = sorted(f for f in os.listdir(pics) if f.endswith(".tga"))
for log in sorted(f for f in os.listdir(out) if f.endswith(".log")):
    name = log[:-4]
    text = open(os.path.join(out, log), encoding="latin-1").read()
    rtx = re.search(r'"dude_rtx" is:"(\d+)"', text)
    preset = re.search(r'"dude_preset" is:"(-?\d+)"', text)
    fsr = re.search(r'"r_renderScale" is:"([0-9.]+)"', text)
    driver = re.search(r"SDL video driver: (\S+)", text)
    rq = "ray query available" in text
    warnings = sorted(set(l for l in text.splitlines() if re.search(r"\b(WARNING|ERROR)\b", l) and "undefined cvar" not in l))
    pic = name + ".tga"
    size = ""
    if pic in made:
        with open(os.path.join(pics, pic), "rb") as f:
            hdr = f.read(18)
        size = "%dx%d" % (hdr[12] | hdr[13] << 8, hdr[14] | hdr[15] << 8)
    flags = []
    if not rq or not rtx or rtx.group(1) != "2":
        flags.append("NOT PATH TRACED (ray query %s, dude_rtx %s)" % ("yes" if rq else "no", rtx.group(1) if rtx else "?"))
    if not preset or preset.group(1) != "5":
        flags.append("preset %s, not 5" % (preset.group(1) if preset else "?"))
    if not fsr or abs(float(fsr.group(1)) - fsr_want) > 1e-3:
        flags.append("render scale %s, not %g" % (fsr.group(1) if fsr else "?", fsr_want))
    if not driver or driver.group(1) != driver_want:
        flags.append("SDL %s, not %s" % (driver.group(1) if driver else "?", driver_want))
    if size and size != "%dx%d" % (w, h):
        flags.append("picture %s, not %dx%d" % (size, w, h))
    print("%-18s %-10s %2d warnings %s" % (name, size or "NO PICTURE", len(warnings), "  ".join(flags)))
    for l in warnings[:5]:
        print("    " + l)
print("%d pictures in %s" % (len(made), pics))
if install and made:
    # update the pack: this run's pictures replace their earlier copies, the others stay
    keep = {}
    if os.path.exists(pk4):
        with zipfile.ZipFile(pk4) as z:
            for n in z.namelist():
                if os.path.basename(n) not in made:
                    keep[n] = z.read(n)
    os.makedirs(os.path.dirname(pk4), exist_ok=True)
    tmp = pk4 + ".tmp"
    with zipfile.ZipFile(tmp, "w", zipfile.ZIP_DEFLATED) as z:
        for n, data in sorted(keep.items()):
            z.writestr(n, data)
        for f in made:
            z.write(os.path.join(pics, f), "guis/assets/loading/wide/" + f)
    os.replace(tmp, pk4)
    print("installed: %s (%d pictures)" % (pk4, len(keep) + len(made)))
PY
