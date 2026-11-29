#!/bin/bash
# Toolbar motion check: records the Safarium window at 1600 px, runs <cmd> 0.4 s in, then prints per-frame toolbar
# metrics (x of the red extension badges = extension group position, luma of the right action capsule) and writes
# toolbar strips for contact sheets.   scripts/flicker/tbrec.sh <name> <seconds> -- <command...>
D=$(cd "$(dirname "$0")" && pwd); OUT=/tmp/safarium-rec/$1; secs=$2; shift 3
[[ -x $D/.wrec ]] || swiftc -O "$D/wrec.swift" -o "$D/.wrec" 2>/dev/null
rm -rf "$OUT"; mkdir -p "$OUT"
"$D/.wrec" "${WID:-Safarium}" "$secs" "$OUT" 1600 > "$OUT/wrec.log" 2>&1 &
P=$!
for i in $(seq 50); do grep -q REC_STARTED "$OUT/wrec.log" && break; sleep 0.1; done
sleep 0.4
"$@" > "$OUT/cmd.log" 2>&1
wait $P
python3 "$D/tbana.py" "$OUT"
