#!/bin/bash
# Quit the exttest instance by pid, delete its profile clone, revert only the defaults keys it wrote.
set -uo pipefail
HERE=$(cd "$(dirname "$0")" && pwd); REPO=$(cd "$HERE/../.." && pwd)
SWEEP=$REPO/scripts/sweep; BID=com.safarium.browser; STATE=$HERE/.state
[[ -f $STATE ]] || { echo "not up"; exit 0; }
source "$STATE"
WH=$SWEEP/.bin/winhelper
OUT=$(mktemp -d); echo '[]' > "$OUT/seen.json"
curl -s --max-time 3 "http://127.0.0.1:$PORT/json/list" | python3 -I -c 'import json,sys; print(json.dumps([t["url"] for t in json.load(sys.stdin) if t.get("type") == "page"]))' > "$OUT/final.json" 2>/dev/null || echo '[]' > "$OUT/final.json"
kill -0 "$PID" 2>/dev/null && echo "quit: $("$WH" quit "$PID" 20)"
rm -rf "${PROFILE:?}"
mode=clean; others=$("$WH" running "$BID" | python3 -I -c 'import json,sys; print(" ".join(map(str, json.load(sys.stdin).get("pids", []))))')
[[ -n $others ]] && mode=concurrent
python3 -I "$SWEEP/defaults_restore.py" "$BID" "$DBK" "$OUT" "$mode" "$OUT/final.json" "$OUT/seen.json" | tail -1
# The app keeps browsing-history.json in Application Support (not the profile), shared with the user's instance:
# drop entries this test created (visited URL, first seen after START); entries that existed before are left alone.
python3 -I - "$HOME/Library/Application Support/Safarium/browsing-history.json" "$HERE/.visited" "$START" <<'PY'
import json, os, sys
f, visited, start = sys.argv[1], sys.argv[2], float(sys.argv[3]) - 978307200
try: urls = {u.strip() for u in open(visited) if u.strip()}
except OSError: urls = set()
if not urls or not os.path.exists(f): sys.exit()
norm = lambda u: u.rstrip('/')
want = {norm(u) for u in urls}
m0 = os.stat(f).st_mtime_ns; h = json.load(open(f))
new = [e for e in h if not (norm(e.get('url', '')) in want and e.get('lastVisited', 0) >= start and e.get('visitCount', 1) <= 1)]
if len(new) != len(h) and os.stat(f).st_mtime_ns == m0:
    json.dump(new, open(f + '.tmp', 'w')); os.replace(f + '.tmp', f)
print('history: removed %d test entr%s' % (len(h) - len(new), 'y' if len(h) - len(new) == 1 else 'ies'))
PY
rm -f "$STATE" "$HERE/.visited"
