#!/bin/bash
# Safarium smoke sweep: launches build/Safarium.app with CDP, loads/scrolls every site in sites.txt, checks crashes,
# renderer deaths, console errors, toolbar inset + sticky/fixed headers, window captures; writes out/report.md.
#
#   scripts/sweep/run.sh                       # full sweep
#   scripts/sweep/run.sh --only github,apple   # subset (names from sites.txt)
#   scripts/sweep/run.sh --write-baseline      # also record console-error signatures as the new baseline
#   scripts/sweep/run.sh --fresh-profile       # empty Chromium profile instead of an APFS clone of the user's
#
# Env: SWEEP_APP (app bundle), SWEEP_PORT (CDP port, default 9222), SWEEP_SITES (site list file).
# Safety: the user's defaults (open-tab session lives there) are exported before launch and imported back afterwards,
# even on Ctrl-C; the Chromium profile is a throwaway clone; an already-running Safarium is never quit — the sweep
# instance runs alongside it and is quit by pid only.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
REPO=$(cd "$HERE/../.." && pwd)
MAIN=$(git -C "$REPO" worktree list --porcelain 2>/dev/null | awk '/^worktree /{print substr($0,10); exit}')
BID=com.safarium.browser
PORT=${SWEEP_PORT:-9222}
SITES=${SWEEP_SITES:-$HERE/sites.txt}
OUT=$HERE/out
BIN=$HERE/.bin
ONLY=""; WRITE_BASELINE=""; PROFILE_MODE=clone
while [[ $# -gt 0 ]]; do case $1 in
  --only) ONLY=$2; shift 2;;
  --write-baseline) WRITE_BASELINE=--write-baseline; shift;;
  --fresh-profile) PROFILE_MODE=fresh; shift;;
  --sites) SITES=$2; shift 2;;
  -h|--help) sed -n 2,13p "$0"; exit 0;;
  *) echo "unknown arg $1" >&2; exit 64;;
esac; done

say() { printf '%s sweep: %s\n' "$(date +%H:%M:%S)" "$*"; }
die() { say "ERROR: $*"; exit 1; }

APP=${SWEEP_APP:-}
for c in "$REPO/build/Safarium.app" "$MAIN/build/Safarium.app"; do [[ -z $APP && -x $c/Contents/MacOS/Safarium ]] && APP=$c; done
[[ -n $APP && -x $APP/Contents/MacOS/Safarium ]] || die "no packaged app (build/Safarium.app); set SWEEP_APP"
FEDCM=""
for c in "$REPO/scripts/fedcm-test/server.py" "$MAIN/scripts/fedcm-test/server.py"; do [[ -z $FEDCM && -f $c ]] && FEDCM=$c; done
command -v node >/dev/null || die "node not found"
port_busy() { lsof -nP -iTCP:"$1" -sTCP:LISTEN >/dev/null 2>&1; }
if port_busy "$PORT"; then  # another session's test instance often holds 9222: take the next free port
  for p in $(seq $((PORT + 1)) $((PORT + 30))); do port_busy "$p" || { say "port $PORT busy, using $p"; PORT=$p; break; }; done
  port_busy "$PORT" && die "no free CDP port near $PORT"
fi

# helper binary (window ids, pid-targeted quit)
mkdir -p "$BIN"
if [[ ! -x $BIN/winhelper || $HERE/winhelper.swift -nt $BIN/winhelper ]]; then
  say "compiling winhelper"; swiftc -O -o "$BIN/winhelper" "$HERE/winhelper.swift" 2>&1 | tail -5 || true
fi
[[ -x $BIN/winhelper ]] || die "winhelper failed to compile"
WH=$BIN/winhelper

rm -rf "$OUT"; mkdir -p "$OUT/shots"
STARTED_MS=$(($(date +%s) * 1000))
pids_of_app() { "$WH" running "$BID" | python3 -I -c 'import json,sys; print(" ".join(map(str, json.load(sys.stdin).get("pids", []))))'; }
OTHER_PIDS=$(pids_of_app)
[[ -n $OTHER_PIDS ]] && say "Safarium already running (pid $OTHER_PIDS): sweep runs alongside it with its own profile and will not quit it"

APP_PID=""; SERVER_PID=""; PROFILE=""; DEFAULTS_BK=""; FILES_BK=""; DEFAULTS_RESTORE="not restored"; FILES_RESTORE=""; CLEANED=""; LAUNCHED=""
quit_app() {
  [[ -z $APP_PID ]] && return
  # the app writes its open tabs into defaults when it quits; remember ours so the restore can recognise that write
  curl -s --max-time 3 "http://127.0.0.1:$PORT/json/list" | python3 -I -c 'import json,sys; print(json.dumps([t["url"] for t in json.load(sys.stdin) if t.get("type") == "page"]))' > "$OUT/final-tabs.json" 2>/dev/null
  kill -0 "$APP_PID" 2>/dev/null && say "quitting sweep instance pid $APP_PID: $("$WH" quit "$APP_PID" 20)"
  APP_PID=""
}
cleanup() {
  [[ -n $CLEANED ]] && return; CLEANED=1
  quit_app
  [[ -n $SERVER_PID ]] && kill "$SERVER_PID" 2>/dev/null
  [[ -n $PROFILE ]] && rm -rf "$PROFILE"
  [[ -n $LAUNCHED && -n $DEFAULTS_BK && -s $DEFAULTS_BK ]] || return 0  # nothing to undo before the first launch
  local mode=clean; [[ -n $OTHER_PIDS || -n $(pids_of_app) ]] && mode=concurrent
  local res; res=$(python3 -I "$HERE/defaults_restore.py" "$BID" "$DEFAULTS_BK" "$OUT" "$mode" "$OUT/final-tabs.json" "$OUT/seen-urls.json" 2>&1 | tail -1)
  echo "$res" > "$OUT/defaults-restore.json"
  DEFAULTS_RESTORE=$(python3 -I -c 'import json,sys
try: r = json.loads(sys.argv[1])
except Exception: print("RESTORE FAILED (" + sys.argv[1][:200] + ") — run: defaults import " + sys.argv[2] + " " + sys.argv[3]); sys.exit()
s = ("%s mode: reverted %d key(s) %s" % (r["mode"], len(r["reverted"]), ", ".join(r["reverted"])[:300])) if r["reverted"] else r["mode"] + " mode: sweep changed nothing"
s += "; verified" if r["verified"] else "; RE-READ MISMATCH"
s += "; domain identical to backup" if r["identicalToBackup"] else ""
s += ("; kept %s (written by another instance)" % ", ".join(r["kept"])) if r["kept"] else ""
print(s + " — backup " + sys.argv[3])' "$res" "$BID" "$DEFAULTS_BK")
  say "defaults: $DEFAULTS_RESTORE"
  if [[ -z $(pids_of_app) ]]; then
    for f in "$FILES_BK"/*; do [[ -f $f ]] && cp -p "$f" "$ASUP/"; done; FILES_RESTORE="history/suggestion files restored"
  else FILES_RESTORE="history/suggestion files left alone (another Safarium instance owns them)"; fi
}
trap 'say "interrupted"; exit 130' INT TERM
trap cleanup EXIT

# ---- backups (kept in backups/, newest 10) ----
BK=$HERE/backups; mkdir -p "$BK"; STAMP=$(date +%Y%m%d-%H%M%S)
DEFAULTS_BK=$BK/defaults-$STAMP.plist
defaults export "$BID" "$DEFAULTS_BK" || die "defaults export failed — refusing to launch"
plutil -lint -s "$DEFAULTS_BK" || die "defaults backup unreadable — refusing to launch"
ASUP="$HOME/Library/Application Support/Safarium"
FILES_BK=$BK/files-$STAMP; mkdir -p "$FILES_BK"
for f in browsing-history.json suggestion-usage.json; do [[ -f $ASUP/$f ]] && cp -p "$ASUP/$f" "$FILES_BK/"; done
ls -1t "$BK" | tail -n +21 | while read -r old; do rm -rf "${BK:?}/$old"; done
say "defaults backed up to $DEFAULTS_BK"

PROFILE=$(mktemp -d "${TMPDIR:-/tmp}/safarium-sweep-profile.XXXXXX")
if [[ $PROFILE_MODE == clone && -d $ASUP/Profile ]]; then
  if cp -cR "$ASUP/Profile/." "$PROFILE/" 2>/dev/null; then rm -f "$PROFILE"/Singleton*; else rm -rf "${PROFILE:?}"/*; PROFILE_MODE=fresh; fi
else PROFILE_MODE=fresh; fi
say "profile: $PROFILE_MODE ($PROFILE)"

if [[ -n $FEDCM ]]; then
  if lsof -nP -iTCP:8765 -sTCP:LISTEN >/dev/null 2>&1; then say "port 8765 busy: reusing whatever serves it for local:* pages"
  else python3 -I "$FEDCM" 8765 > "$OUT/fedcm-server.log" 2>&1 & SERVER_PID=$!; fi
fi


launch() {
  local before; before=" $(pids_of_app) "
  LAUNCHED=1
  open -g -n --env SAFARIUM_REMOTE_DEBUGGING_PORT="$PORT" --env SAFARIUM_USER_DATA_DIR="$PROFILE" \
       --env SAFARIUM_INITIAL_URL=about:blank "$APP" || return 1
  APP_PID=""
  for _ in $(seq 60); do
    for p in $(pids_of_app); do [[ $before != *" $p "* ]] && APP_PID=$p; done
    [[ -n $APP_PID ]] && break; sleep 0.25
  done
  [[ -n $APP_PID ]] || return 1
  for _ in $(seq 120); do curl -s --max-time 1 "http://127.0.0.1:$PORT/json/version" >/dev/null 2>&1 && break; sleep 0.25; done
  curl -s --max-time 2 "http://127.0.0.1:$PORT/json/version" >/dev/null || return 1
  sleep 2
  say "launched pid $APP_PID, CDP on :$PORT"
}

NEXT=0; RELAUNCHES=0; RC=0
while :; do
  launch || die "app did not come up with CDP on :$PORT"
  node "$HERE/sweep.mjs" --pid "$APP_PID" --out "$OUT" --sites "$SITES" --start "$NEXT" --port "$PORT" \
       --winhelper "$WH" ${ONLY:+--only "$ONLY"} 2>&1 | tee -a "$OUT/sweep.log"
  RC=${PIPESTATUS[0]}
  [[ $RC -ne 3 ]] && break
  RELAUNCHES=$((RELAUNCHES + 1)); NEXT=$(cat "$OUT/next-index")
  quit_app; sleep 2
  [[ $RELAUNCHES -gt 3 ]] && { say "too many relaunches, stopping"; break; }
  say "relaunching after browser death, resuming at site $NEXT"
done
[[ $RC -eq 2 ]] && say "CDP was unusable"
cleanup

python3 -I - "$OUT/meta.json" <<EOF
import json, sys, os, subprocess
app = "$APP"
v = {}
try: v = json.load(open("$OUT/browser-version.json"))
except Exception: pass
head = subprocess.run(["git", "-C", "$REPO", "log", "-1", "--format=%h %s"], capture_output=True, text=True).stdout.strip()
import datetime
built = datetime.datetime.fromtimestamp(os.path.getmtime(app + "/Contents/MacOS/Safarium")).strftime("%Y-%m-%d %H:%M")
json.dump({"app": app, "appBuilt": built, "browserVersion": v.get("Browser", ""), "gitHead": head, "profileMode": "$PROFILE_MODE",
           "otherInstances": "$OTHER_PIDS", "relaunches": $RELAUNCHES, "startedAt": $STARTED_MS, "driverExit": $RC,
           "defaultsRestore": """$DEFAULTS_RESTORE""", "filesRestore": "$FILES_RESTORE"}, open(sys.argv[1], "w"), indent=1)
EOF
node "$HERE/report.mjs" --out "$OUT" $WRITE_BASELINE
exit $RC
