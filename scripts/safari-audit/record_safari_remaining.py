#!/usr/bin/env python3
"""record_safari_remaining.py — Captures the remaining Safari 27.3 behaviors without leftover pinned tabs:
- True Separate 1->2 (tab bar appears) & 2->1 (tab bar disappears)
- True Vertical 1->2 (vertical rail appears) & 2->1 (vertical rail disappears)
- Click-outside Address Bar unfocus (both popover + focus ring + text glide)
- Hover Inactive Tab Preview (appear, glide to adjacent tab, dismiss)
- Page Menu popover open & close
- Customize Toolbar Sheet open & close (1.5s)
- Compact Tab Drag Reorder (drag tab 1 over tab 2)
"""
import http.server, json, os, socketserver, subprocess, threading, time

AX = "scripts/safari-audit/.axdump"
REC = "scripts/safari-audit/.rec120"
OUT = "/tmp/safari-audit/anims2"
os.makedirs(OUT, exist_ok=True)

class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a): pass
    def do_GET(self):
        t = self.path.strip("/") or "home"
        body = f"<!doctype html><html><head><title>Site {t}</title><style>body{{margin:0;padding:48px;background:#f5f6f8;font:18px -apple-system;}}</style></head><body><h1>Site {t}</h1></body></html>"
        self.send_response(200); self.send_header("Content-Type","text/html"); self.end_headers(); self.wfile.write(body.encode())

httpd = socketserver.TCPServer(("127.0.0.1", 0), Handler)
PORT = httpd.server_address[1]
threading.Thread(target=httpd.serve_forever, daemon=True).start()
BASE = f"http://127.0.0.1:{PORT}"

def run(cmd):
    return subprocess.run(cmd, capture_output=True, text=True).stdout.strip()
def osascript(s):
    return run(["osascript", "-e", s])

def get_std_win():
    d = json.loads(run([AX, "windows", "Safari"]))
    wf = next((w for w in d["ax"] if w["subrole"] == "AXStandardWindow" and w.get("main")), None)
    if not wf: wf = next((w for w in d["ax"] if w["subrole"] == "AXStandardWindow"), None)
    wid = next((cw["id"] for cw in d["cg"] if cw["layer"]==0 and cw["onscreen"] and abs(cw["x"]-wf["x"])<2 and abs(cw["y"]-wf["y"])<2 and abs(cw["w"]-wf["w"])<2), None)
    return wid, wf

def record(name, secs, fn, mode="window", scale=1, crop=None, poll_ax=False):
    wid, wf = get_std_win()
    d = os.path.join(OUT, name)
    subprocess.run(["rm", "-rf", d]); os.makedirs(d, exist_ok=True)
    if mode == "window":
        cmd = [REC, "window", str(wid), str(secs), d, str(scale)]
        if crop: cmd.append(crop)
    else:
        x, y, w, h = int(wf["x"]), int(wf["y"]), int(wf["w"]), int(wf["h"])
        if crop:
            cx, cy, cw, ch = [int(v) for v in crop.split(",")]
            x, y, w, h = x + cx, y + cy, cw, ch
        cmd = [REC, "display", str(x), str(y), str(w), str(h), str(secs), d, str(scale)]
    p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    p.stdout.readline()
    axp = None
    if poll_ax:
        axf = open(os.path.join(d, "ax_poll.json"), "w")
        axp = subprocess.Popen([AX, "poll", "Safari", str(secs), "8"], stdout=axf, stderr=subprocess.DEVNULL)
    time.sleep(0.25)
    fn()
    p.wait()
    if axp: axp.wait(); axf.close()
    print(f"Recorded {name}: {p.stdout.read().strip()}", flush=True)

# Clean fresh window (no pinned tabs!) — close our old test window & open a clean new one
run([AX, "activate", "Safari"]); time.sleep(0.2)
run([AX, "menu", "Safari", "File", "Close Window"]); time.sleep(0.35)
run([AX, "menu", "Safari", "File", "New Window"]); time.sleep(0.6)
run([AX, "setframe", "Safari", "140", "80", "1200", "800"]); time.sleep(0.3)
osascript(f'tell application "Safari" to set URL of current tab of front window to "{BASE}/one"')
time.sleep(0.45)

# 1. True Separate 1->2 (tab bar appears!) and 2->1 (tab bar disappears!)
run([AX, "menu", "Safari", "View", "Tab Layout", "Separate"]); time.sleep(0.4)
run([AX, "click", "300", "350"]); time.sleep(0.2)
record("sep_true_1to2", 1.1, lambda: run([AX, "key", "17", "cmd"]), mode="window", scale=2, crop="0,0,1200,140", poll_ax=True)
run([AX, "key", "53"]); time.sleep(0.25)
record("sep_true_2to1", 1.1, lambda: run([AX, "key", "13", "cmd"]), mode="window", scale=2, crop="0,0,1200,140", poll_ax=True)
time.sleep(0.25)

# 2. True Vertical 1->2 (rail appears!) and 2->1 (rail disappears!)
run([AX, "menu", "Safari", "View", "Tab Layout", "Vertical"]); time.sleep(0.4)
record("vert_true_1to2", 1.1, lambda: run([AX, "key", "17", "cmd"]), mode="window", scale=1, crop="0,0,300,400", poll_ax=True)
run([AX, "key", "53"]); time.sleep(0.25)
record("vert_true_2to1", 1.1, lambda: run([AX, "key", "13", "cmd"]), mode="window", scale=1, crop="0,0,300,400", poll_ax=True)
time.sleep(0.25)

# 3. Compact: Click-outside unfocus (1-step dismiss of popover + focus ring + text glide!)
run([AX, "menu", "Safari", "View", "Tab Layout", "Compact"]); time.sleep(0.4)
run([AX, "key", "37", "cmd"]); time.sleep(0.55)  # Focus + popover open
record("addr_unfocus_click_out", 1.0, lambda: run([AX, "click", "220", "450"]), mode="display", scale=1, crop="220,0,760,640", poll_ax=True)
time.sleep(0.25)

# 4. Page Menu popover open & close (1 tab: AssistantButton is at x=140+727, y=80+26)
record("pagemenu_open", 1.0, lambda: run([AX, "click", "867", "106"]), mode="display", scale=1, crop="560,0,420,420")
time.sleep(0.25)
record("pagemenu_close", 0.9, lambda: run([AX, "key", "53"]), mode="display", scale=1, crop="560,0,420,420")
time.sleep(0.25)

# 5. Hover Inactive Tab Preview (3 tabs, wait 0.9s for preview, glide to next tab, leave!)
osascript(f'tell application "Safari" to tell front window to set current tab to (make new tab with properties {{URL:"{BASE}/two"}})')
time.sleep(0.35)
osascript(f'tell application "Safari" to tell front window to set current tab to (make new tab with properties {{URL:"{BASE}/three"}})')
time.sleep(0.4)
run([AX, "click", "300", "450"]); time.sleep(0.25)
def hover_seq():
    # Tab 0 center ~(140+412, 80+26), Tab 1 center ~(140+678, 80+26)
    run([AX, "move", "550", "106", "60"])
    time.sleep(1.1)
    run([AX, "move", "815", "106", "80"])
    time.sleep(0.7)
    run([AX, "move", "300", "450", "40"])
record("hover_preview_full", 2.6, hover_seq, mode="display", scale=1, crop="200,0,900,320")

# 6. Customize Toolbar Sheet open & close (1.5s display)
record("customize_open", 1.5, lambda: run([AX, "menu", "Safari", "View", "Customize Toolbar…"]), mode="display", scale=1, crop="0,0,1200,740")
time.sleep(0.3)
record("customize_close", 1.2, lambda: run([AX, "key", "53"]), mode="display", scale=1, crop="0,0,1200,740")
time.sleep(0.3)

print("REMAINING RECORDINGS DONE!")
httpd.shutdown()
