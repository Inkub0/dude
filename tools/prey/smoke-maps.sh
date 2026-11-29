#!/bin/bash
# Prey (2006) null-game map sweep (docs/prey-port.md P3): loads every single-player map of the
# campaign - the 22 levels of def/maps.def and the three deathwalk spirit-world maps - in the null
# game, one run per map, and keeps each run's console output. tools/quake4/smoke_summary.py (title
# independent) then reads the logs: load result, dressing, AAS, warnings and errors.
#
# Usage:  tools/prey/smoke-maps.sh [vulkan|opengl3|legacy] [map ...]
#         (default: vulkan, all 25 maps; a map is its file name under maps/game/, e.g. roadhouse)
# Env:    WAIT=frames to stay on each map before quitting (default 120)
#         TIMEOUT=seconds before a run is killed as hung (default 300)
#         SHOTS=1 takes a screenshot of each map's start view (into DUDE's save folder for Prey,
#         ~/.local/share/dude/prey/nullgame/screenshots) for the visual check
#
# Each run opens the game window. Settings come from a copy of ~/.config/dude/prey taken at the
# start, so the sweep's own +set (renderer, crash logging) never reach your dude.cfg.
# Output: logs/prey-sweep-<renderer>-<date>/<map>.log, plus summary.txt.
set -u
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
API="${1:-vulkan}"
shift || true
WAIT="${WAIT:-120}"
TIMEOUT="${TIMEOUT:-300}"
SHOTS="${SHOTS:-0}"
case "$API" in
	vulkan|opengl3|legacy) ;;
	*) echo "smoke-maps.sh: renderer must be vulkan, opengl3 or legacy, not '$API'" >&2; exit 1 ;;
esac

MAPS=( "$@" )
if [ ${#MAPS[@]} -eq 0 ]; then
	# campaign order (def/maps.def), the spirit-world maps last
	MAPS=( roadhouse feedingtowera feedingtowerb lotaa feedingtowerc feedingtowerd salvage
	       salvageboss lotab shuttlea shuttleb biolabsa biolabsb superportal harvestera
	       harvesterb spindlea spindleb girlfriendx lotad keeperfortress spherebrain
	       deathwalk1 deathwalk2 deathwalk3 )
fi

OUT="$ROOT/logs/prey-sweep-$API-$(date +%Y%m%d-%H%M%S)"
CONFIG="$OUT/config"
mkdir -p "$CONFIG"
if [ -d "$HOME/.config/dude/prey" ]; then
	cp -a "$HOME/.config/dude/prey/." "$CONFIG/"
fi

echo "smoke-maps.sh: $API, ${#MAPS[@]} maps, logs in $OUT"
for name in "${MAPS[@]}"; do
	shot=()
	if [ "$SHOTS" = "1" ]; then
		shot=( +screenshot +wait 5 )
	fi
	log="$OUT/$name.log"
	start=$(date +%s.%N)
	PREY_NULLGAME=1 timeout -k 10 "$TIMEOUT" "$ROOT/run-prey.sh" \
		+set fs_configpath "$CONFIG" \
		+set r_graphicsAPI "$API" \
		+set r_vkCrashLogging 1 \
		+map "game/$name" \
		+wait "$WAIT" "${shot[@]}" +quit \
		> "$log" 2>&1
	rc=$?
	end=$(date +%s.%N)
	printf '\n=== smoke-maps: exit %d, %s s ===\n' "$rc" "$(awk "BEGIN { printf \"%.1f\", $end - $start }")" >> "$log"
	case $rc in
		0)   state=ok ;;
		124) state=TIMEOUT ;;
		*)   state="EXIT $rc" ;;
	esac
	printf '%-18s %s\n' "$name" "$state"
done

python3 "$ROOT/tools/quake4/smoke_summary.py" "$OUT" | tee "$OUT/summary.txt"
