#!/bin/bash
# Records a YouTube HTML-fullscreen enter + exit of a running Safarium test instance (screen recording, all Spaces).
#   scripts/fullscreen/fsrec.sh <pid> <out.mov> [clickX clickY]
# The instance should run with SAFARIUM_FS_DEBUG=1 (open --stderr <file>) on a YouTube watch page.
# Fronts the instance, clicks a neutral page spot (focus), records 7 s, presses HID 'f' at 1.2 s and 4.2 s.
# CDP key events / requestFullscreen don't get fullscreen permission; real HID input does.
# Review EVERY frame: ffmpeg -ss <t> -t <d> -i out.mov -fps_mode passthrough -vf "scale=300:-1,tile=9x7" sheet.png
D=$(cd "$(dirname "$0")" && pwd)
for t in hidkey hidclick; do [[ -x $D/.$t ]] || swiftc -O "$D/$t.swift" -o "$D/.$t" 2>/dev/null; done
P=$1; OUT=$2
osascript -e "tell application \"System Events\" to set frontmost of (first process whose unix id is $P) to true" >/dev/null
sleep 0.5; "$D/.hidclick" "${3:-728}" "${4:-1006}"; sleep 0.8
rm -f "$OUT"; screencapture -x -v -V 7 "$OUT" &
sleep 1.2; "$D/.hidkey" 3
sleep 3; "$D/.hidkey" 3
wait
