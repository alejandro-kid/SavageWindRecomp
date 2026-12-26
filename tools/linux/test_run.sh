#!/usr/bin/env bash
# Scripted test run from a saved point: the game loads a copy of the given save with "Continue", so a test is
# playable in ~30 s instead of starting a new game. tools/run.sh and tools/game_slot.sh are macOS only (vm_stat,
# save_backup_*). Never touches the player's saves or savagewind.ini: everything goes to build/test_run/.
#
#   tools/linux/test_run.sh <save folder> [seconds]     (from anywhere; default 90 s)
#
# <save folder>: one slot, with game_data.sav and caption.sav (as in the game's save folder: 0/, 1/...).
# Any SAVAGEWIND_* the caller sets is passed on, e.g. SAVAGEWIND_TEST_WARP=hateno SAVAGEWIND_TEST_TIME=12
# (runtime/services/test_warp.c). Game buttons after Continue: TEST_INPUT="1400:PLUS:6,1600:R:6" (the
# SAVAGEWIND_INPUT format, frames from start; playable from about frame 1100). SHOTS=<n>: a screenshot every n
# frames in build/test_run/shots/. SHOW=1 shows the window (hidden by default:
# SAVAGEWIND_HIDDEN hides it whatever its value).
#
# TEST_HANG_S=<n> (default 15): no new "[vk] t=" line for n seconds after the first one, or a "[hang-watch]" line,
# counts as hung; then every thread's stack goes to build/test_run/stacks.txt (eu-stack, else gdb) and a line to
# build/test_run/test_run.log. SAVAGEWIND_TEST_HANG=<frame>,<s> makes one.
set -euo pipefail
cd "$(dirname "$0")/../.."
save=${1:?usage: tools/linux/test_run.sh <save folder> [seconds]}
secs=${2:-90}
[ -f "$save/game_data.sav" ] || { echo "no game_data.sav in $save" >&2; exit 1; }
[ -x build/savagewind ] || { echo "build/savagewind not built" >&2; exit 1; }

d=build/test_run
rm -rf "$d" && mkdir -p "$d/save/save_0/0" "$d/shots"
cp "$save"/*.sav "$d/save/save_0/0/"
printf 'settings_version = 3\nmenu_tip_seen = 1\nprecompile_shaders = 0\n' > "$d/savagewind.ini"
# "Continue" is the first entry of the title menu (the title shows from about frame 250). With add-on content the game
# opens its downloaded content notice by itself (frames 270-300): B closes it, and B does nothing on the title menu.
input=330:B:4,380:B:4,430:B:4,500:A:4,540:A:4,580:A:4,620:A:4,660:A:4,700:A:4,740:A:4${TEST_INPUT:+,$TEST_INPUT}

vars=(SAVAGEWIND_SETTINGS="$d/savagewind.ini" SAVAGEWIND_SAVE_DIR="$PWD/$d/save" SAVAGEWIND_LAUNCHER_AUTOPLAY=1
      SAVAGEWIND_INPUT="$input" SAVAGEWIND_ALLOW_PTRACE=1)
[ -n "${SHOW:-}" ] || vars+=(SAVAGEWIND_HIDDEN=1)
[ -n "${SHOTS:-}" ] && vars+=(SAVAGEWIND_SCREENSHOT_EVERY="$SHOTS")

rm -f build/frame_*.png
hang_s=${TEST_HANG_S:-15}
env "${vars[@]}" ./build/savagewind extracted > "$d/run.log" 2>&1 &
pid=$!
trap 'kill -KILL "$pid" 2>/dev/null || true' EXIT
status=0
elapsed=0
stall=0
frames=0
last_watches=0
dumped=0
while [ "$elapsed" -lt "$secs" ] && kill -0 "$pid" 2>/dev/null; do
    sleep 1
    elapsed=$((elapsed + 1))
    new_frames=$(grep -c '^\[vk\] t=' "$d/run.log" || true)
    new_watches=$(grep -c '^\[hang-watch\]' "$d/run.log" || true)
    if [ "$new_frames" != "$frames" ]; then
        frames=$new_frames
        stall=0
        dumped=0
    elif [ "$frames" -gt 0 ]; then
        stall=$((stall + 1))
    fi
    if [ "$dumped" = 0 ] && { { [ "$frames" -gt 0 ] && [ "$stall" -ge "$hang_s" ]; } || [ "$new_watches" -gt "$last_watches" ]; }; then
        if command -v eu-stack >/dev/null 2>&1 || command -v gdb >/dev/null 2>&1; then
            echo "[test_run] hung at $elapsed s: no frame for $stall s; stacks in stacks.txt" >> "$d/test_run.log"
            echo "== $elapsed s" >> "$d/stacks.txt"
            if command -v eu-stack >/dev/null 2>&1; then
                eu-stack -p "$pid" >> "$d/stacks.txt" 2>&1 || true
            else
                gdb -p "$pid" -batch -ex 'thread apply all bt' >> "$d/stacks.txt" 2>&1 || true
            fi
        else
            echo "[test_run] hung at $elapsed s: no frame for $stall s; no eu-stack or gdb: no stacks" >> "$d/test_run.log"
        fi
        dumped=1
    fi
    last_watches=$new_watches
done
if kill -0 "$pid" 2>/dev/null; then
    kill -KILL "$pid" 2>/dev/null || true
    status=137
    wait "$pid" 2>/dev/null || true
else
    wait "$pid" 2>/dev/null || status=$?
fi
trap - EXIT
mv build/frame_*.png "$d/shots/" 2>/dev/null || true
if [ -f "$d/test_run.log" ]; then
    [ "$status" = 137 ] && echo "(stopped after ${secs}s; hung: $d/test_run.log, $d/stacks.txt)" || echo "(exited with $status; hung: $d/test_run.log, $d/stacks.txt)"
else
    [ "$status" = 137 ] && echo "(stopped after ${secs}s)" || echo "(exited with $status)"
fi
grep -E '^\[(warp|save)\]|mounted host' "$d/run.log" | sort | uniq -c | head -20 || true
echo "log: $d/run.log, $(find "$d/shots" -name '*.png' | wc -l) screenshots in $d/shots"
