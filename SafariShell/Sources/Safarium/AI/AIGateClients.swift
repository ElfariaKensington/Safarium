import Foundation

/// Client helpers the gate writes next to its socket so any AI can find and use them.
enum AIGateClients {
    /// `safarium-ai <command> key=value …` — connects on first use (the user approves once), keeps the token.
    static let cli = #"""
#!/bin/bash
# safarium-ai: shell client for the Safarium AI gate.  safarium-ai help
set -uo pipefail
DIR="${SAFARIUM_AI_DIR:-$HOME/Library/Application Support/Safarium/AI}"
SOCK="${SAFARIUM_AI_SOCKET:-$DIR/gate.sock}"
NAME="${SAFARIUM_AI_NAME:-AI assistant}"
TOKDIR="$DIR/tokens"; mkdir -p "$TOKDIR"; chmod 700 "$TOKDIR"
TOKFILE="$TOKDIR/$(printf '%s' "$NAME" | tr -c 'A-Za-z0-9._-' '_')"
cmd="${1:-help}"; [ $# -gt 0 ] && shift
[ -S "$SOCK" ] || { echo "Safarium is not running or AI access is off (Settings > AI)." >&2; exit 2; }
req() { # path, args… → body; sets CODE
  local path=$1; shift
  local a=(); for kv in "$@"; do a+=(--data-urlencode "$kv"); done
  local tok=""; [ -s "$TOKFILE" ] && tok=$(cat "$TOKFILE")
  local out
  out=$(curl -sS --max-time 150 --unix-socket "$SOCK" -G "http://safarium/$path" -H "X-Safarium-AI: 1" \
        ${tok:+-H "Authorization: Bearer $tok"} -w $'\n%{http_code}' ${a[@]+"${a[@]}"}) || { echo "connection failed" >&2; exit 2; }
  CODE=${out##*$'\n'}; BODY=${out%$'\n'*}
}
if [ "$cmd" = help ]; then req ""; printf '%s\n' "$BODY"; exit 0; fi
req "v1/$cmd" "$@"
if [ "$CODE" = 401 ]; then
  echo "asking the user to allow \"$NAME\" in Safarium…" >&2
  req "v1/connect" "name=$NAME"
  [ "$CODE" = 200 ] || { printf '%s\n' "$BODY" >&2; exit 1; }
  printf '%s' "$BODY" | sed -n 's/^token //p' | head -1 > "$TOKFILE"; chmod 600 "$TOKFILE"
  req "v1/$cmd" "$@"
fi
printf '%s\n' "$BODY"
[ "$CODE" = 200 ]
"""#

    /// Minimal MCP (stdio) server: one tool, `safarium`, that runs any gate command through the CLI.
    static let mcp = #"""
#!/usr/bin/env python3
"""Safarium AI gate as an MCP server (stdio). Register: command "python3", args [this file]."""
import json, os, subprocess, sys
CLI = os.path.join(os.path.dirname(os.path.abspath(__file__)), "safarium-ai")
DESC = ("Control the user's Safarium browser. command: tabs | open | navigate | back | forward | reload | close | "
        "activate | snapshot | text | click | type | key | select | hover | scroll | wait | eval | screenshot | zoom | "
        "newwindow | closewindow | whoami. args: e.g. {\"url\": \"https://…\"}, {\"ref\": 12}, {\"ref\": 4, \"text\": \"hi\", "
        "\"submit\": 1}, {\"grep\": \"price\"}. Start with snapshot, act on [ref]s. Run command=help for the manual.")
TOOL = {"name": "safarium", "description": DESC, "inputSchema": {"type": "object", "properties": {
    "command": {"type": "string"}, "args": {"type": "object"}}, "required": ["command"]}}

def call(command, args):
    argv = [CLI, command] + ["%s=%s" % (k, v if not isinstance(v, bool) else int(v)) for k, v in (args or {}).items()]
    env = dict(os.environ, SAFARIUM_AI_NAME=os.environ.get("SAFARIUM_AI_NAME", "MCP client"))
    p = subprocess.run(argv, capture_output=True, text=True, env=env, timeout=180)
    return (p.stdout + p.stderr).strip(), p.returncode != 0

def send(msg):
    sys.stdout.write(json.dumps(msg) + "\n"); sys.stdout.flush()

for line in sys.stdin:
    try:
        m = json.loads(line)
    except ValueError:
        continue
    mid, method = m.get("id"), m.get("method")
    if method == "initialize":
        send({"jsonrpc": "2.0", "id": mid, "result": {"protocolVersion": m.get("params", {}).get("protocolVersion", "2024-11-05"),
              "capabilities": {"tools": {}}, "serverInfo": {"name": "safarium", "version": "1"}}})
    elif method == "tools/list":
        send({"jsonrpc": "2.0", "id": mid, "result": {"tools": [TOOL]}})
    elif method == "tools/call":
        a = m.get("params", {}).get("arguments", {})
        try:
            text, err = call(a.get("command", "help"), a.get("args"))
        except Exception as e:
            text, err = str(e), True
        send({"jsonrpc": "2.0", "id": mid, "result": {"content": [{"type": "text", "text": text}], "isError": err}})
    elif mid is not None:
        send({"jsonrpc": "2.0", "id": mid, "result": {}})
"""#
}
