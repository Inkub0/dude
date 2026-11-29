#!/bin/bash
# Prey (2006) GUI smoke run (docs/prey-port.md P4 gate): starts Prey to its main menu under the null
# game, then shows each in-game GUI in turn with testGui (the HUD, the vehicle and weapon overlays,
# help, scoreboard, chat...) and quits - one run per renderer. Each GUI's console output is kept
# apart, and a screenshot is taken of the menu and of each GUI for the visual check.
#
# Usage:  tools/prey/smoke-guis.sh [vulkan|opengl3|legacy] [gui ...]
#         (default: vulkan, the 15 GUIs below; a gui is its path, e.g. guis/hud.gui)
# Env:    WAIT=steps each GUI stays up before its screenshot (default 600, about a second; the menu
#         gets twice that). The console's `wait` counts command-buffer passes, which the engine makes
#         once per input event as well as several times a frame (~500 a second at 60 fps), not frames
#         TIMEOUT=seconds before the run is killed as hung (default 300)
#         SHOTS=0 skips the screenshots (they go to DUDE's save folder for Prey,
#         ~/.local/share/dude/prey/nullgame/screenshots; the summary names each one's GUI)
#
# The run opens the game window. Settings come from a copy of ~/.config/dude/prey taken at the start,
# so the run's own +set (renderer, crash logging) never reach your dude.cfg. The GUI sequence is a
# config file in that copy (nullgame/smoke-guis.cfg), run with one +exec: the engine keeps at most 32
# "+" commands from a command line.
# Output: logs/prey-guis-<renderer>-<date>/run.log, plus summary.txt.
set -u
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
API="${1:-vulkan}"
shift || true
WAIT="${WAIT:-600}"
TIMEOUT="${TIMEOUT:-300}"
SHOTS="${SHOTS:-1}"
case "$API" in
	vulkan|opengl3|legacy) ;;
	*) echo "smoke-guis.sh: renderer must be vulkan, opengl3 or legacy, not '$API'" >&2; exit 1 ;;
esac

GUIS=( "$@" )
if [ ${#GUIS[@]} -eq 0 ]; then
	GUIS=( guis/hud.gui guis/mphud.gui guis/vehicles/shuttlehud.gui guis/vehicles/railhud.gui
	       guis/vehicles/shuttle1.gui guis/weapons/auto_cannon.gui guis/weapons/hider.gui
	       guis/weapons/sniperoverlay.gui guis/weapons/soulstripper.gui guis/wallwalk.gui guis/help.gui
	       guis/scoreboard.gui guis/chat.gui guis/spectate.gui guis/map/loading.gui )
fi

OUT="$ROOT/logs/prey-guis-$API-$(date +%Y%m%d-%H%M%S)"
CONFIG="$OUT/config"
mkdir -p "$CONFIG"
if [ -d "$HOME/.config/dude/prey" ]; then
	cp -a "$HOME/.config/dude/prey/." "$CONFIG/"
fi
MARKER="$OUT/.start"
touch "$MARKER"

shot=""
if [ "$SHOTS" = "1" ]; then
	shot=$'screenshot\nwait 5\n'
fi
# the menu first, then each GUI between echoed markers the summary splits the log on
mkdir -p "$CONFIG/nullgame"
{
	printf 'wait %s\necho "=== smoke-guis: main menu"\n%s' "$(( WAIT * 2 ))" "$shot"
	for gui in "${GUIS[@]}"; do
		printf 'echo "=== smoke-guis: %s"\ntestGui %s\nwait %s\n%s' "$gui" "$gui" "$WAIT" "$shot"
	done
	printf 'testGui\necho "=== smoke-guis: end"\nquit\n'
} > "$CONFIG/nullgame/smoke-guis.cfg"

echo "smoke-guis.sh: $API, ${#GUIS[@]} GUIs, log in $OUT"
log="$OUT/run.log"
start=$(date +%s.%N)
PREY_NULLGAME=1 timeout -k 10 "$TIMEOUT" "$ROOT/run-prey.sh" \
	+set fs_configpath "$CONFIG" \
	+set r_graphicsAPI "$API" \
	+set r_vkCrashLogging 1 \
	+exec smoke-guis.cfg \
	> "$log" 2>&1
rc=$?
end=$(date +%s.%N)
printf '\n=== smoke-guis: exit %d, %s s ===\n' "$rc" "$(awk "BEGIN { printf \"%.1f\", $end - $start }")" >> "$log"

python3 - "$log" "$MARKER" "$HOME/.local/share/dude/prey" "$rc" <<'PY' | tee "$OUT/summary.txt"
import os, re, sys
log, marker, saveRoot, rc = sys.argv[1], sys.argv[2], sys.argv[3], int(sys.argv[4])
since = os.path.getmtime(marker)
# this run's screenshots, in the order taken (the menu, then each GUI)
shots = []
for top, dirs, files in os.walk(saveRoot):
    if os.path.basename(top) == "screenshots":
        for f in files:
            p = os.path.join(top, f)
            if os.path.getmtime(p) >= since:
                shots.append(p)
shots.sort(key=os.path.getmtime)
# what the engine prints before the menu (its GUI's settings it does not know) is "startup"
sections, name = [["startup", []]], "startup"
for line in open(log, encoding="latin-1"):
    line = line.rstrip("\n")
    m = re.match(r"=== smoke-guis: (.*)$", line)
    if m:
        name = m.group(1).strip()		# echo prints a space after each argument
        sections.append([name, []])
        continue
    if name and re.search(r"\b(WARNING|ERROR)\b", line) and line not in sections[-1][1]:
        sections[-1][1].append(line)
print("exit %d (%s)" % (rc, {0: "ok", 124: "TIMEOUT"}.get(rc, "failed")))
reached = [s[0] for s in sections]
print("reached the end: %s" % ("yes" if "end" in reached else "NO - last section: %s" % (reached[-1] if reached else "none")))
shotIndex = 0
for name, lines in sections:
    if name.startswith("exit") or name == "end":
        continue
    shotName = ""
    if name != "startup" and shotIndex < len(shots):
        shotName = os.path.basename(shots[shotIndex])
        shotIndex += 1
    print("%-34s %2d warnings  %s" % (name, len(lines), shotName))
    for l in lines:
        print("    " + l)
print("screenshots: %d in %s" % (len(shots), os.path.dirname(shots[0]) if shots else "-"))
PY
