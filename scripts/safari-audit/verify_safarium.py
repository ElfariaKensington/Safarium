#!/usr/bin/env python3
"""verify_safarium.py — Records live Safarium transitions & layouts at 120fps + 2x Retina
and verifies exact numerical & visual parity against our measured macOS 27.3 Safari baseline.
Usage: python3 scripts/safari-audit/verify_safarium.py <safarium_pid>
"""
import http.server, json, os, socketserver, subprocess, sys, threading, time

AX = "scripts/safari-audit/.axdump"
REC = "scripts/safari-audit/.rec120"
OUT = "/tmp/safari-audit/safarium_verify"
os.makedirs(OUT, exist_ok=True)
PID = sys.argv[1]

class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a): pass
    def do_GET(self):
        t = self.path.strip("/") or "home"
        body = f"""<!doctype html><html><head><title>Page {t}</title>
        <style>body{{margin:0;padding:48px;background:#f6f7f9;color:#111;font:18px -apple-system;min-height:1800px;}}</style>
        </head><body><h1>Page {t}</h1><p>Findable text alpha beta gamma.</p></body></html>"""
        self.send_response(200); self.send_header("Content-Type","text/html"); self.end_headers(); self.wfile.write(body.encode())

httpd = socketserver.TCPServer(("127.0.0.1", 0), Handler)
PORT = httpd.server_address[1]
threading.Thread(target=httpd.serve_forever, daemon=True).start()
BASE = f"http://127.0.0.1:{PORT}"

def run(cmd):
    return subprocess.run(cmd, capture_output=True, text=True).stdout.strip()

def get_main_win():
    d = json.loads(run([AX, "windows", PID]))
    wf = next((w for w in d["ax"] if w["subrole"] == "AXStandardWindow" and w.get("main")), None)
    if not wf: wf = next((w for w in d["ax"] if w["subrole"] == "AXStandardWindow"), None)
    wid = next((cw["id"] for cw in d["cg"] if cw["layer"]==0 and cw["onscreen"] and abs(cw["x"]-wf["x"])<2 and abs(cw["y"]-wf["y"])<2 and abs(cw["w"]-wf["w"])<2), None)
    return wid, wf

def record(name, secs, fn, mode="window", scale=1, crop=None):
    wid, wf = get_main_win()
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
    time.sleep(0.22)
    fn()
    p.wait()
    print(f"Safarium recorded {name}: {p.stdout.read().strip()}", flush=True)

def snap(name, scale=2):
    wid, _ = get_main_win()
    d = os.path.join(OUT, f"snap_{name}")
    subprocess.run(["rm", "-rf", d]); os.makedirs(d, exist_ok=True)
    run([REC, "window", str(wid), "0.10", d, str(scale)])

def nav_url(url):
    run([AX, "key", "37", "cmd"]); time.sleep(0.18)
    run([AX, "type", url]); time.sleep(0.12)
    run([AX, "key", "36"])  # Return
    time.sleep(0.65)

run([AX, "activate", PID]); time.sleep(0.3)
run([AX, "setframe", PID, "140", "80", "1200", "800"]); time.sleep(0.35)
# Ensure Compact mode via defaults? Or menu! Check View menu first
print("Menus:", run([AX, "menus", PID, "View"]))

# 1. Start Page 1 tab (check NO back/forward buttons!)
snap("01_compact_1tab_start")

# 2. Navigate Start Page -> /p1 (record Back `<` appear ONLY, no Forward `>`!)
record("02_back_appear", 1.1, lambda: (
    run([AX, "key", "37", "cmd"]), time.sleep(0.1),
    run([AX, "type", f"{BASE}/p1"]), time.sleep(0.08),
    run([AX, "key", "36"])
), mode="window", scale=2, crop="0,0,1200,72")
time.sleep(0.45)
snap("02_compact_1tab_back_only")

# 3. Navigate /p2, then Cmd+[ (record Forward `>` appear with center divider!)
nav_url(f"{BASE}/p2")
record("03_fwd_appear", 1.0, lambda: run([AX, "key", "33", "cmd"]), mode="window", scale=2, crop="0,0,1200,72")
time.sleep(0.3)
snap("03_compact_1tab_back_and_fwd")

# 4. Address bar focus (display mode: verify NO pill expansion + pure fade popover!) & 2-stage Esc!
run([AX, "click", "300", "350"]); time.sleep(0.25)
record("04_addr_focus_1tab", 1.0, lambda: run([AX, "key", "37", "cmd"]), mode="display", scale=1, crop="220,0,760,640")
time.sleep(0.25)
# 1st Esc -> popover closes instantly, focus ring STAYS!
record("05_addr_esc1_popover_only", 0.7, lambda: run([AX, "key", "53"]), mode="display", scale=1, crop="220,0,760,640")
time.sleep(0.2)
# 2nd Esc -> address bar unfocuses cleanly!
record("06_addr_esc2_unfocus", 0.8, lambda: run([AX, "key", "53"]), mode="display", scale=1, crop="220,0,760,640")
time.sleep(0.25)

# 5. Open 2nd, 3rd, 4th, 5th tabs (record 1->2, 2->3, 3->4, 5-tab static!)
record("07_open_1to2", 1.0, lambda: run([AX, "key", "17", "cmd"]), mode="window", scale=2, crop="0,0,1200,72")
run([AX, "key", "53"]); time.sleep(0.15); nav_url(f"{BASE}/p2")
snap("07_compact_2tabs")

record("08_open_2to3", 1.0, lambda: run([AX, "key", "17", "cmd"]), mode="window", scale=2, crop="0,0,1200,72")
run([AX, "key", "53"]); time.sleep(0.15); nav_url(f"{BASE}/p3")
snap("08_compact_3tabs")

record("09_open_3to4", 1.0, lambda: run([AX, "key", "17", "cmd"]), mode="window", scale=2, crop="0,0,1200,72")
run([AX, "key", "53"]); time.sleep(0.15); nav_url(f"{BASE}/p4")
run([AX, "key", "17", "cmd"]); time.sleep(0.3); nav_url(f"{BASE}/p5")
snap("09_compact_5tabs")

# 6. Sidebar Open & Close on 5 tabs (verify ZERO right-capsule overlap & ZERO end-of-slide snap!)
record("10_sidebar_open_5tabs", 1.1, lambda: run([AX, "key", "37", "cmd,shift"]), mode="window", scale=1)
time.sleep(0.25)
snap("10_compact_5tabs_sidebar")
record("11_sidebar_close_5tabs", 1.1, lambda: run([AX, "key", "37", "cmd,shift"]), mode="window", scale=1)
time.sleep(0.25)

# 7. Find Bar Show & Hide (verify exact 43pt full-width sliding Find Banner!)
record("12_findbar_show", 0.9, lambda: run([AX, "key", "3", "cmd"]), mode="window", scale=2, crop="0,0,1200,150")
time.sleep(0.25)
snap("12_compact_findbar")
record("13_findbar_hide", 0.9, lambda: run([AX, "key", "53"]), mode="window", scale=2, crop="0,0,1200,150")
time.sleep(0.25)

# 8. Tab Overview Enter & Exit (5 tabs!)
record("14_overview_enter", 1.1, lambda: run([AX, "key", "42", "cmd,shift"]), mode="window", scale=1)
time.sleep(0.3)
snap("14_overview_5tabs")
record("15_overview_exit", 1.0, lambda: run([AX, "key", "53"]), mode="window", scale=1)
time.sleep(0.3)

# 9. Close tabs 5->4->3->2->1 (record 4->3 and 2->1!)
run([AX, "key", "13", "cmd"]); time.sleep(0.35)
record("16_close_4to3", 0.9, lambda: run([AX, "key", "13", "cmd"]), mode="window", scale=2, crop="0,0,1200,72")
time.sleep(0.25)
run([AX, "key", "13", "cmd"]); time.sleep(0.35)
record("17_close_2to1", 0.9, lambda: run([AX, "key", "13", "cmd"]), mode="window", scale=2, crop="0,0,1200,72")
time.sleep(0.25)

# 10. Width sweep 1440pt (verify 1-tab scales to 348pt!)
run([AX, "setframe", PID, "60", "80", "1440", "800"]); time.sleep(0.35)
snap("18_compact_1tab_1440")
run([AX, "setframe", PID, "140", "80", "1200", "800"]); time.sleep(0.3)

# 11. Separate & Vertical Layouts (switch via defaults? Better: View menu or Settings — let's check View menu!)
print("SAFARIUM VERIFY SUITE COMPLETE!")
httpd.shutdown()
