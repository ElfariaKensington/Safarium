#!/bin/bash
# Launch a throwaway Safarium instance with CDP for extension testing, alongside the user's own instance.
#   scripts/exttest/up.sh            # APFS clone of the real profile (real extensions, real uBOL state)
#   scripts/exttest/up.sh --fresh    # empty profile
# Writes state to scripts/exttest/.state (pid, port, profile, defaults backup). Tear down with down.sh.
# Env: EXT_APP (app bundle, default build/Safarium.app), EXT_PORT (default 9333), EXT_INITIAL_URL (first tab, default about:blank).
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd); REPO=$(cd "$HERE/../.." && pwd)
SWEEP=$REPO/scripts/sweep; BID=com.safarium.browser
APP=${EXT_APP:-$REPO/build/Safarium.app}; PORT=${EXT_PORT:-9333}
STATE=$HERE/.state; ASUP="$HOME/Library/Application Support/Safarium"
[[ -f $STATE ]] && { echo "already up ($STATE); run down.sh first"; exit 1; }
port_busy() { lsof -nP -iTCP:"$1" -sTCP:LISTEN >/dev/null 2>&1; }
while port_busy "$PORT"; do PORT=$((PORT + 1)); done
mkdir -p "$SWEEP/.bin"
[[ -x $SWEEP/.bin/winhelper ]] || swiftc -O -o "$SWEEP/.bin/winhelper" "$SWEEP/winhelper.swift"
WH=$SWEEP/.bin/winhelper
pids() { "$WH" running "$BID" | python3 -I -c 'import json,sys; print(" ".join(map(str, json.load(sys.stdin).get("pids", []))))'; }

mkdir -p "$HERE/backups"; STAMP=$(date +%Y%m%d-%H%M%S)
DBK=$HERE/backups/defaults-$STAMP.plist
defaults export "$BID" "$DBK"; plutil -lint -s "$DBK"
ls -1t "$HERE/backups" | tail -n +11 | while read -r o; do rm -f "$HERE/backups/$o"; done

PROFILE=$(mktemp -d "${TMPDIR:-/tmp}/safarium-exttest.XXXXXX")
if [[ ${1:-} != --fresh ]]; then cp -cR "$ASUP/Profile/." "$PROFILE/"; rm -f "$PROFILE"/Singleton*; fi
# Rewrite registry paths so the clone loads its own copy of the extensions, never the user's directories.
if [[ -f $PROFILE/SafariumExtensions/registry.json ]]; then
  python3 -I - "$PROFILE" "$ASUP/Profile" <<'PY'
import json, sys
p, real = sys.argv[1], sys.argv[2]
f = p + "/SafariumExtensions/registry.json"
r = json.load(open(f))
for e in r: e["path"] = e["path"].replace(real, p)
json.dump(r, open(f, "w"), indent=1)
PY
fi

before=" $(pids) "
open -g -n --stderr "$HERE/app-stderr.log" --env SAFARIUM_REMOTE_DEBUGGING_PORT="$PORT" --env SAFARIUM_USER_DATA_DIR="$PROFILE" \
     --env SAFARIUM_INITIAL_URL="${EXT_INITIAL_URL:-about:blank}" --env SAFARIUM_AI_DIR="$PROFILE/AI" "$APP"
PID=""
for _ in $(seq 60); do for p in $(pids); do [[ $before != *" $p "* ]] && PID=$p; done; [[ -n $PID ]] && break; sleep 0.25; done
printf 'PID=%s\nPORT=%s\nPROFILE=%s\nDBK=%s\nOTHER="%s"\nSTART=%s\n' "$PID" "$PORT" "$PROFILE" "$DBK" "$before" "$(date +%s)" > "$STATE"
: > "$HERE/.visited"
for _ in $(seq 120); do curl -s --max-time 1 "http://127.0.0.1:$PORT/json/version" >/dev/null 2>&1 && break; sleep 0.25; done
curl -s --max-time 2 "http://127.0.0.1:$PORT/json/version" >/dev/null || { echo "no CDP on :$PORT (pid $PID)"; exit 1; }
echo "up pid=$PID port=$PORT profile=$PROFILE"
