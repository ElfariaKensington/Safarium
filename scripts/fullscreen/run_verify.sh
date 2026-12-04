#!/usr/bin/env bash
# Live 2-cycle YouTube fullscreen enter/exit visual + cadence verifier on an ISOLATED test instance.
# Usage: bash scripts/fullscreen/run_verify.sh <out_prefix> [youtube_url]
# Env: EXTRA_ENV ("K=V K2=V2" passed to the app, e.g. SAFARIUM_FS_DEBUG_NO_HOLD=1), APP (default build/Safarium.app; package a scratch copy with SAFARIUM_BUILD_DIR=<dir> SAFARIUM_NO_LAUNCH=1
#      scripts/run.sh so a running Safarium is untouched), PORT (CDP, default 9233), PROFILE (default: APFS clone
#      of the real profile next to OUT), TARGET (CDP page URL substring, default youtube), SETUP_JS / ENTER_JS (override
#      the pre-roll and the fullscreen-enter expressions for non-YouTube pages).
# Only instances launched from $APP are quit (never `pkill Safarium`: that kills the user's own browser).
set -euo pipefail
cd "$(dirname "$0")/../.."
OUT="${1:-/tmp/fs_verify}"
URL="${2:-https://www.youtube.com/watch?v=LXb3EKWsInQ}"
APP="$(cd "$(dirname "${APP:-build/Safarium.app}")" && pwd)/$(basename "${APP:-build/Safarium.app}")"
PORT="${PORT:-9233}"; export CDP_PORT=$PORT
PROFILE="${PROFILE:-${OUT}_profile}"
LOG="${OUT}_fs.log"
for p in $(pgrep -f "$APP/Contents/MacOS/Safarium" || true); do kill "$p"; done; sleep 2
if [[ ! -d $PROFILE ]]; then
  mkdir -p "$PROFILE"; cp -cR "$HOME/Library/Application Support/Safarium/Profile/." "$PROFILE/" 2>/dev/null || true; rm -f "$PROFILE"/Singleton*
fi
rm -rf "${OUT}.mov" "${OUT}_out" "$LOG"
EXTRA=(); for e in ${EXTRA_ENV:-}; do EXTRA+=(--env "$e"); done
open -n "${EXTRA[@]+"${EXTRA[@]}"}" --env SAFARIUM_FS_DEBUG=1 --env SAFARIUM_REMOTE_DEBUGGING_PORT="$PORT" --env SAFARIUM_USER_DATA_DIR="$PROFILE" \
     --env SAFARIUM_INITIAL_URL="$URL" --stderr "$LOG" "$APP"
sleep 9
PID=$(pgrep -f "$APP/Contents/MacOS/Safarium" | head -1)
# YT_QUALITY (e.g. hd2160): force the stream quality; the default muted autoplay often runs 360p, far lighter
# than what a user watches (4K HDR decode, bigger stills, slower repaint).
if [[ -n ${YT_QUALITY:-} ]]; then
  CDP_PORT=$PORT node scripts/flicker/cdpx.mjs youtube "[[\"Runtime.evaluate\", {\"expression\":\"(()=>{const p=document.getElementById('movie_player'); p?.setPlaybackQualityRange?.('$YT_QUALITY','$YT_QUALITY'); p?.setPlaybackQuality?.('$YT_QUALITY'); return 1})()\",\"returnByValue\":true}, 8000]]" >/dev/null
fi
# Fullscreen is only granted to the frontmost window.
osascript -e "tell application \"System Events\" to set frontmost of (first process whose unix id is $PID) to true" >/dev/null
# Blur: CDP clicks leave focus where it was; YouTube keeps its masthead over fullscreen while it has :focus-within.
TARGET="${TARGET:-youtube}"
DEFAULT_SETUP_JS="(async()=>{const v=document.querySelector('video'); if(v){v.muted=true; v.currentTime=15; await v.play().catch(()=>{});} document.activeElement?.blur(); return JSON.stringify({playing:!v?.paused,ready:v?.readyState});})()"
SETUP_JS="${SETUP_JS:-$DEFAULT_SETUP_JS}"
ENTER_JS="${ENTER_JS:-document.querySelector('.ytp-fullscreen-button')?.click()}"
jq_str() { python3 -c 'import json,sys; print(json.dumps(sys.argv[1]))' "$1"; }
node scripts/flicker/cdpx.mjs "$TARGET" "[[\"Runtime.evaluate\", {\"expression\":$(jq_str "$SETUP_JS"),\"userGesture\":true,\"awaitPromise\":true,\"returnByValue\":true}, 4000]]"
CL="[\"Runtime.evaluate\", {\"expression\":$(jq_str "$ENTER_JS"),\"userGesture\":true,\"returnByValue\":true}, 2500]"
ST='["Runtime.evaluate", {"expression":"JSON.stringify({fs:!!document.fullscreenElement,w:innerWidth,h:innerHeight})","returnByValue":true}, 100]'
(screencapture -x -v -V 12 "${OUT}.mov") &
CAP_PID=$!
sleep 0.8
# EXIT_KEY=esc|f: exit with a real HID keypress (what users do) instead of YouTube's button via CDP.
if [[ -n ${EXIT_KEY:-} ]]; then
  KC=53; [[ $EXIT_KEY == f ]] && KC=3
  [[ -x scripts/fullscreen/.hidkey ]] || swiftc -O scripts/fullscreen/hidkey.swift -o scripts/fullscreen/.hidkey
  for c in 1 2; do
    node scripts/flicker/cdpx.mjs "$TARGET" "[$CL,$ST]"
    osascript -e "tell application \"System Events\" to set frontmost of (first process whose unix id is $PID) to true" >/dev/null
    scripts/fullscreen/.hidkey $KC; sleep 2.5
    node scripts/flicker/cdpx.mjs "$TARGET" "[$ST]"
  done
else
  node scripts/flicker/cdpx.mjs "$TARGET" "[$CL,$ST,$CL,$ST,$CL,$ST,$CL,$ST]"
fi
wait $CAP_PID
python3 scripts/fullscreen/analyze_fs.py "${OUT}.mov" "${OUT}_out"
echo "=== VFS LOG ==="
grep "\[vfs" "$LOG" || true
echo "Review EVERY frame: ffmpeg -i ${OUT}.mov -vf \"select='between(n\\,A\\,B)',scale=256:-1,setpts=N/TB,tile=8x6\" -fps_mode passthrough -frames:v 1 sheet.png"
