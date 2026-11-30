#!/usr/bin/env bash
# Live 2-cycle YouTube fullscreen enter/exit visual + cadence verifier.
# Usage: bash scripts/fullscreen/run_verify.sh <out_prefix> [youtube_url]
set -euo pipefail
cd .
OUT="${1:-/tmp/fs_verify}"
URL="${2:-https://www.youtube.com/watch?v=LXb3EKWsInQ}"
pkill -9 Safarium 2>/dev/null || true
rm -rf "${OUT}.mov" "${OUT}_out" /tmp/safarium_fs.log
open -n --env SAFARIUM_FS_DEBUG=1 --env SAFARIUM_INITIAL_URL="$URL" --stderr /tmp/safarium_fs.log build/Safarium.app
sleep 7
osascript -e 'tell application "Safarium" to activate' 2>/dev/null || true
node scripts/flicker/cdpx.mjs youtube '[["Page.bringToFront", {}, 200], ["Runtime.evaluate", {"expression":"(async()=>{const v=document.querySelector(\"video\"); if(v){v.muted=true; v.currentTime=15; await v.play().catch(()=>{});} return JSON.stringify({playing:!v?.paused,ready:v?.readyState});})()","userGesture":true,"awaitPromise":true,"returnByValue":true}, 1500]]'
(screencapture -x -v -V 9 "${OUT}.mov") &
CAP_PID=$!
sleep 0.6
node scripts/flicker/cdpx.mjs youtube '[
  ["Page.bringToFront", {}, 100],
  ["Runtime.evaluate", {"expression":"(()=>{document.querySelector(\".ytp-fullscreen-button\")?.click(); return \"e1\";})()","userGesture":true,"returnByValue":true}, 2000],
  ["Runtime.evaluate", {"expression":"JSON.stringify({c:1,fs:!!document.fullscreenElement,w:innerWidth,h:innerHeight})","returnByValue":true}, 100],
  ["Runtime.evaluate", {"expression":"(()=>{document.querySelector(\".ytp-fullscreen-button\")?.click(); return \"x1\";})()","userGesture":true,"returnByValue":true}, 2000],
  ["Runtime.evaluate", {"expression":"JSON.stringify({c:1,after:true,fs:!!document.fullscreenElement,w:innerWidth,h:innerHeight})","returnByValue":true}, 200],
  ["Runtime.evaluate", {"expression":"(()=>{document.querySelector(\".ytp-fullscreen-button\")?.click(); return \"e2\";})()","userGesture":true,"returnByValue":true}, 2000],
  ["Runtime.evaluate", {"expression":"JSON.stringify({c:2,fs:!!document.fullscreenElement,w:innerWidth,h:innerHeight})","returnByValue":true}, 100],
  ["Runtime.evaluate", {"expression":"(()=>{document.querySelector(\".ytp-fullscreen-button\")?.click(); return \"x2\";})()","userGesture":true,"returnByValue":true}, 1500]
]'
wait $CAP_PID
python3 scripts/fullscreen/analyze_fs.py "${OUT}.mov" "${OUT}_out"
echo "=== VFS LOG ==="
grep "\[vfs" /tmp/safarium_fs.log || true
