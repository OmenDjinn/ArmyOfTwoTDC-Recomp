#!/usr/bin/env bash
# Automated test run: launch the game, press START at the title and spam A through the menus into
# the campaign (pad input injected by the emulator's ao2dc_auto_press, no window focus needed),
# collect frames, then stop everything by PID and keep the frames, the log, per-thread CPU
# snapshots and contact sheets.
#
#   tools/autotest.sh NAME [SECONDS] [-- extra game args]
#
# MODE=capture (default): windowed 1280x720 on DP-1, kept below other windows by a temporary KWin
#   rule, and the emulator saves its own output every CAPTURE_MS (default 1000) ms
#   (ao2dc_capture_interval_ms) - nothing is recorded from the screen, so the run stays out of the
#   way. Rendering resolution is the same as fullscreen (it doesn't depend on the window size).
# MODE=headless: like capture, but inside a headless gamescope with the audio muted: nothing shows
#   on the desktop (no window, no focus change, no KWin rule, no leftover "deleted" window), so it
#   can run while the desktop is in use.
# MODE=record: fullscreen as in settings/hardware.toml; gpu-screen-recorder records OUTPUT (DP-2).
# Env: PRESS (input schedule), CPU_AT ("100 200 280": snapshot times in seconds), AUTOTEST_DIR,
#      AUDIO=1 (record mode), GS_REFRESH (headless gamescope refresh rate, default 60),
#      TEST_PROFILE (tar of user/ to start from; default tools/test-profile-empty.tar; none = current). Extra game args after -- (e.g. --resolution_scale=1).
#      Game env (e.g. AO2DC_PROFILE_MS=5) passes through; logs/profile/ and logs/camera_trace.csv
#      (--ao2dc_camera_trace=true) are moved into the run folder.
set -u
NAME=${1:?name}; shift
SECONDS_TO_RUN=${1:-300}; [ $# -gt 0 ] && shift
[ "${1:-}" = "--" ] && shift
R=$(cd "$(dirname "$0")/.." && pwd)
MODE=${MODE:-capture}
OUTPUT=${OUTPUT:-DP-2}
PRESS=${PRESS:-"12-26/2:START,28-75/1.5:A"}
OUT=${AUTOTEST_DIR:-"/mnt/alpha/Storage/Videos/Army of Two TDC/autotest"}
TS=$(date +%Y-%m-%d_%H-%M-%S)
D="$OUT/${TS}_$NAME"
B=$R/out/build/xwin-release
LOG=$B/logs/ui2.log
CLASS=steam_app_ao2dc
RULE=~/.claude/scripts/kwin-test-rule
mkdir -p "$D"

if pgrep -f '[X]360 Recomp\.ex[e]' >/dev/null; then echo "a game instance is already running; abort"; exit 1; fi

game_args=(--ao2dc_auto_press="$PRESS")
rule_added=0
# Temporary KWin rule: DP-1, below other windows. (Adding acceptfocus=false / focus stealing
# prevention to it made KWin keep every closed test window as a "deleted" window - don't.)
add_rule() {
  "$RULE" add "$CLASS" >/dev/null
}
# The game's profile and saves (user/) are shared with normal play. A run ends by killing the
# game, and a kill during a save once left a damaged profile ("Existing player profile data
# appears to be damaged"): snapshot user/ before the run and put it back afterwards, so test runs
# never change it.
profile_saved=0
restore_profile() {
  [ $profile_saved = 1 ] || return 0
  local tmp
  tmp=$(mktemp -d "$D/user-restore.XXXXXX")
  if tar -C "$tmp" -xf "$D/user-before.tar" && [ -d "$tmp/user" ]; then
    rsync -a --delete "$tmp/user/" "$R/user/"
  else
    echo "WARNING: could not restore user/ from $D/user-before.tar"
  fi
  rm -rf "$tmp"
  profile_saved=0
}
cleanup() {
  [ $rule_added = 1 ] && "$RULE" remove "$CLASS" >/dev/null 2>&1
  if [ $profile_saved = 1 ] && ! pgrep -f '[X]360 Recomp\.ex[e]' >/dev/null; then restore_profile; fi
}
trap cleanup EXIT
mkdir -p "$R/user"
tar -C "$R" -cf "$D/user-before.tar" user && profile_saved=1
# Tests start from a fixed profile (TEST_PROFILE, a tar of user/; default the empty profile in
# tools/test-profile-empty.tar; "none" = the current one), so a profile made by normal play - with
# it the game takes another path through its menus into a heavier scene - does not change what is
# measured. The real profile is put back afterwards (restore_profile).
TEST_PROFILE=${TEST_PROFILE:-$R/tools/test-profile-empty.tar}
if [ $profile_saved = 1 ] && [ "$TEST_PROFILE" != none ] && [ -f "$TEST_PROFILE" ]; then
  tmp_profile=$(mktemp -d "$D/user-test.XXXXXX")
  if tar -C "$tmp_profile" -xf "$TEST_PROFILE" && [ -d "$tmp_profile/user" ]; then
    rsync -a --delete "$tmp_profile/user/" "$R/user/"
  fi
  rm -rf "$tmp_profile"
fi
if [ "$MODE" = capture ] || [ "$MODE" = headless ]; then
  [ "$MODE" = capture ] && add_rule && rule_added=1   # DP-1, below other windows
  rm -rf "$B/logs/capture"
  game_args+=(--fullscreen=false --window_width=1280 --window_height=720
              --ao2dc_capture_interval_ms="${CAPTURE_MS:-1000}")
  [ "$MODE" = headless ] && game_args+=(--audio_mute=true)
fi
game_args+=("$@")
printf '%s\n' "${game_args[@]}" > "$D/args.txt"

RUN_START=$(date '+%Y-%m-%d %H:%M:%S')
rm -rf "$B/logs/dump" "$B/logs/profile" "$B/logs/camera_trace.csv"
if [ "$MODE" = record ]; then
  audio=(); [ "${AUDIO:-0}" = 1 ] && audio=(-a default_output)
  setsid -f bash -c "echo \$\$ > '$D/recorder.pid'; exec gpu-screen-recorder -w $OUTPUT -f 60 -k hevc -q high ${audio[*]} -o '$D/video.mp4' > '$D/recorder.log' 2>&1 < /dev/null"
  sleep 1
fi
launch="cd '$R'; exec tools/run-proton.sh $(printf '%q ' "${game_args[@]}") > '$D/umu.log' 2>&1 < /dev/null"
if [ "$MODE" = headless ]; then
  # game.pid = gamescope; umu.pid = umu-run inside it (stopped first, as in the other modes).
  inner="echo \\\$\\\$ > '$D/umu.pid'; $launch"
  setsid -f bash -c "echo \$\$ > '$D/game.pid'; exec gamescope --backend headless -w 1280 -h 720 -W 1280 -H 720 -r ${GS_REFRESH:-60} -- bash -c \"$inner\" > '$D/gamescope.log' 2>&1 < /dev/null"
else
  setsid -f bash -c "echo \$\$ > '$D/game.pid'; $launch"
fi
echo "$MODE run for ${SECONDS_TO_RUN}s -> $D"
t0=$(date +%s)

stop_game() {
  if [ -s "$D/umu.pid" ]; then
    kill -TERM "$(cat "$D/umu.pid")" 2>/dev/null
    for i in $(seq 1 20); do pgrep -f '[X]360 Recomp\.ex[e]' >/dev/null || break; sleep 1; done
  fi
  kill -TERM "$(cat "$D/game.pid")" 2>/dev/null
  for i in $(seq 1 20); do pgrep -f '[X]360 Recomp\.ex[e]' >/dev/null || break; sleep 1; done
  pgrep -f '[X]360 Recomp\.ex[e]' >/dev/null && echo "WARNING: game still running"
}

if [ "$MODE" = capture ]; then
  # The window must land on DP-1 below everything; if it doesn't, stop before it gets in the way.
  placed=0
  for i in $(seq 1 90); do
    chk=$("$RULE" check "$CLASS" 2>/dev/null)
    # "no open window with class ..." until the window exists; then one line per window.
    if grep -q "output=" <<< "$chk"; then
      if ! grep -q "output=DP-1" <<< "$chk"; then
        # Sometimes the window maps before KWin applies the rule; re-adding it moves open windows.
        echo "window opened on the wrong output ($chk); moving it" >> "$D/kwin-check.txt"
        add_rule
        sleep 1
        chk=$("$RULE" check "$CLASS" 2>/dev/null)
      fi
      echo "$chk" >> "$D/kwin-check.txt"
      if grep -q "output=DP-1" <<< "$chk" && grep -q "keepBelow=true" <<< "$chk"; then placed=1; fi
      break
    fi
    pgrep -f '[X]360 Recomp\.ex[e]' >/dev/null || [ $i -lt 20 ] || break
    sleep 1
  done
  if [ $placed = 0 ]; then
    echo "window not placed on DP-1 below (${chk:-no window}); stopping"
    stop_game
    exit 1
  fi
fi

# Per-thread CPU snapshots (3 s each) at these run times: CPU_AT="100 200 280" (seconds).
read -r -a cpu_at <<< "${CPU_AT:-100 200 280}"
cpu_next=0
while [ $(( $(date +%s) - t0 )) -lt "$SECONDS_TO_RUN" ]; do
  sleep 5
  pgrep -f '[X]360 Recomp\.ex[e]' >/dev/null || { echo "game exited after $(( $(date +%s) - t0 ))s"; break; }
  if [ $cpu_next -lt ${#cpu_at[@]} ] && [ $(( $(date +%s) - t0 )) -ge "${cpu_at[$cpu_next]}" ]; then
    at=${cpu_at[$cpu_next]}; cpu_next=$((cpu_next + 1))
    gp=$(pgrep -f 'xwin-release\\ArmyOfTwoTDC X360 Recomp\.ex[e]' | head -1)
    top -H -b -n 2 -d 3 -p "$gp" | awk '/^top/{n++} n==2' > "$D/top_$at.txt"
    # Process total = sum over all its threads in the same snapshot.
    { echo "at ${at}s, process: $(awk 'NR > 7 {s += $9} END {printf "%.0f%%", s}' "$D/top_$at.txt")"
      sed -n 8,22p "$D/top_$at.txt" | awk '{printf "%7s %s %s\n", $9, $12, $13}'
    } >> "$D/cpu.txt"
  fi
done

stop_game
if [ "$MODE" = record ]; then
  kill -INT "$(cat "$D/recorder.pid")" 2>/dev/null
  for i in $(seq 1 20); do kill -0 "$(cat "$D/recorder.pid")" 2>/dev/null || break; sleep 0.5; done
fi
cleanup; rule_added=0
pgrep -f '[X]360 Recomp\.ex[e]' >/dev/null || restore_profile

# The log rotates at 5 MB (ui2.log -> ui2.1.log -> ui2.2.log): stitch the run back together.
for f in "$B/logs/ui2.2.log" "$B/logs/ui2.1.log" "$LOG"; do [ -e "$f" ] && cat "$f"; done |
  awk -v s="[$RUN_START" 'f || $0 >= s {f = 1; print}' > "$D/ui2.log"
[ -d "$B/logs/dump" ] && mv "$B/logs/dump" "$D/dump"
[ -d "$B/logs/profile" ] && mv "$B/logs/profile" "$D/profile"
[ -f "$B/logs/camera_trace.csv" ] && mv "$B/logs/camera_trace.csv" "$D/"
grep -E "\[error\]|\[critical\]|fatal|Unresolved" "$D/ui2.log" | grep -vE "UPDATE:|ordinal out of bounds" | head -20 > "$D/errors.txt"
grep "Perf:" "$D/ui2.log" | sed -E 's/^\[[0-9-]+ ([0-9:]+)\.[0-9]+\].*Perf: ([0-9.]+) fps.*flush stalls \(([^)]*)\).*worst frame ([0-9.]+ ms).*/\1 \2 fps, worst \4, stalls \3/' > "$D/perf.txt"

mkdir -p "$D/frames"
if [ "$MODE" = record ]; then
  ffmpeg -hide_banner -loglevel error -i "$D/video.mp4" \
    -vf "fps=1,scale=480:-1,drawtext=text='%{pts\:hms}':x=6:y=6:fontsize=20:fontcolor=yellow:box=1:boxcolor=black@0.6" \
    "$D/frames/f%04d.png"
else
  mkdir -p "$D/capture"
  mv "$B/logs/capture/"*.ppm "$D/capture/" 2>/dev/null
  for f in "$D/capture/"*.ppm; do
    [ -e "$f" ] || continue
    t=$(basename "$f" .ppm)
    case $t in *.0) ;; *) continue ;; esac  # sheets at 1 s steps; all captures stay in capture/
    magick "$f" -resize 480x -fill yellow -undercolor '#000000A0' -pointsize 20 -annotate +6+22 "${t#t}s" "$D/frames/$t.png"
  done
fi
n=$(ls "$D/frames" | wc -l)
for s in $(seq 0 48 $((n - 1))); do
  mapfile -t files < <(ls "$D/frames"/*.png | sed -n "$((s + 1)),$((s + 48))p")
  magick montage "${files[@]}" -tile 8x6 -geometry +2+2 -background gray20 "$D/sheet_$(printf %02d $((s / 48))).png"
done
echo "$D"
