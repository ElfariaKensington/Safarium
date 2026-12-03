#!/usr/bin/env python3
"""measure_deep_formulas.py — Nails exact Safari 27.3 sizing/scaling formulas:
- Focused address bar width (1, 2, 3, 5 tabs in Compact & Separate) reading the AXStandardWindow explicitly
- Active vs inactive tab widths at 4, 5, 6, 8 tabs across widths (800, 1000, 1200, 1440, 1600)
- Pinned tab widths (active pinned vs inactive pinned)
- Hovering active tab & inactive tab AX elements (what appears/hides)
- Exact 2x screenshots of OUR specific test window ID (not background windows)
"""
import http.server, json, os, socketserver, subprocess, threading, time

AX = "scripts/safari-audit/.axdump"
REC = "scripts/safari-audit/.rec120"
OUT = "/tmp/safari-audit/deep"
os.makedirs(OUT, exist_ok=True)

class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a): pass
    def do_GET(self):
        t = self.path.strip("/") or "home"
        body = f"<!doctype html><html><head><title>Page {t}</title><style>body{{margin:0;padding:40px;background:#f5f6f8;font:18px -apple-system;}}</style></head><body><h1>Page {t}</h1></body></html>"
        self.send_response(200)
        self.send_header("Content-Type", "text/html")
        self.end_headers()
        self.wfile.write(body.encode())

httpd = socketserver.TCPServer(("127.0.0.1", 0), Handler)
PORT = httpd.server_address[1]
threading.Thread(target=httpd.serve_forever, daemon=True).start()
BASE = f"http://127.0.0.1:{PORT}"

def run(cmd):
    return subprocess.run(cmd, capture_output=True, text=True).stdout.strip()

def osascript(s):
    return run(["osascript", "-e", s])

def get_std_win():
    """Find our frontmost AXStandardWindow index and CGWindowID."""
    d = json.loads(run([AX, "windows", "Safari"]))
    ax_idx = 0
    wf = None
    for w in d["ax"]:
        if w["subrole"] == "AXStandardWindow" and w.get("main"):
            ax_idx = w["index"]; wf = w; break
    if wf is None:
        for w in d["ax"]:
            if w["subrole"] == "AXStandardWindow":
                ax_idx = w["index"]; wf = w; break
    # Match CG window by frame and title
    wid = None
    for cw in d["cg"]:
        if cw["layer"] == 0 and cw["onscreen"] and abs(cw["x"] - wf["x"]) < 2 and abs(cw["y"] - wf["y"]) < 2 and abs(cw["w"] - wf["w"]) < 2:
            wid = cw["id"]; break
    return ax_idx, wid, wf

def dump_std(name):
    idx, wid, wf = get_std_win()
    raw = run([AX, "tree", "Safari", str(idx)])
    open(os.path.join(OUT, f"{name}.json"), "w").write(raw)
    return json.loads(raw), wid

def snap_wid(wid, name, scale=2):
    run([REC, "window", str(wid), "0.10", os.path.join(OUT, f"img_{name}"), str(scale)])

def extract_tabs_and_addr(data):
    tabs = []
    addr = []
    tbar_slot = None
    def walk(n, in_tb=False):
        nonlocal tbar_slot
        r, sr, i = n.get("role",""), n.get("subrole",""), n.get("id","")
        if r == "AXToolbar": in_tb = True
        if in_tb:
            if "TabBar?isSeparate" in i:
                tbar_slot = n.get("rel")
            if sr == "AXTabButton":
                kids = []
                for c in n.get("children", []):
                    kids.append({"r": c.get("role"), "id": c.get("id",""), "desc": c.get("desc",""), "title": c.get("title",""),
                                 "foc": c.get("focused", False), "rel": c.get("rel")})
                tabs.append({"active": bool(n.get("value")), "id": i, "title": n.get("title",""), "rel": n.get("rel"), "kids": kids})
            elif "ADDRESS" in i or r == "AXTextField":
                addr.append({"id": i, "foc": n.get("focused", False), "rel": n.get("rel")})
        for c in n.get("children", []): walk(c, in_tb)
    walk(data["tree"])
    return {"win": data["winFrame"], "slot": tbar_slot, "tabs": tabs, "addr": addr, "other": data.get("otherWindows", [])}

run([AX, "activate", "Safari"])
time.sleep(0.2)
run([AX, "menu", "Safari", "View", "Tab Layout", "Compact"])
time.sleep(0.3)
run([AX, "setframe", "Safari", "140", "80", "1200", "800"])
time.sleep(0.3)

# Normalize to 1 tab on /p1
cnt = int(osascript('tell application "Safari" to count of tabs of front window') or "1")
while cnt > 1:
    run([AX, "menu", "Safari", "File", "Close Tab"])
    time.sleep(0.25)
    cnt -= 1
osascript(f'tell application "Safari" to set URL of current tab of front window to "{BASE}/p1"')
time.sleep(0.4)

results = {}

# 1. Compact 1-tab unfocused vs focused vs hovered
d, wid = dump_std("c1_unfoc")
results["c1_unfoc"] = extract_tabs_and_addr(d)
snap_wid(wid, "c1_unfoc")

# Hover active tab (x = 140 + 600, y = 80 + 26)
run([AX, "move", "740", "106"])
time.sleep(0.35)
d, wid = dump_std("c1_hover")
results["c1_hover"] = extract_tabs_and_addr(d)
snap_wid(wid, "c1_hover")
run([AX, "move", "200", "400"])
time.sleep(0.25)

# Focus 1-tab (Cmd+L)
run([AX, "key", "37", "cmd"])
time.sleep(0.4)
d, wid = dump_std("c1_foc")
results["c1_foc"] = extract_tabs_and_addr(d)
snap_wid(wid, "c1_foc")
run([AX, "key", "53"])
time.sleep(0.3)

# 2. Add tabs up to 5 and test focused & hover on 2, 3, 5 tabs at 1200
for n in (2, 3, 4, 5):
    osascript(f'tell application "Safari" to tell front window to set current tab to (make new tab with properties {{URL:"{BASE}/p{n}"}})')
    time.sleep(0.35)
    if n in (2, 3, 5):
        d, wid = dump_std(f"c{n}_unfoc")
        results[f"c{n}_unfoc"] = extract_tabs_and_addr(d)
        snap_wid(wid, f"c{n}_unfoc")
        # Focus Cmd+L
        run([AX, "key", "37", "cmd"])
        time.sleep(0.4)
        d, wid = dump_std(f"c{n}_foc")
        results[f"c{n}_foc"] = extract_tabs_and_addr(d)
        snap_wid(wid, f"c{n}_foc")
        run([AX, "key", "53"])
        time.sleep(0.3)

# Hover inactive tab 0 and active tab (tab 4) on 5 tabs!
t0 = results["c5_unfoc"]["tabs"][0]["rel"]
ta = results["c5_unfoc"]["tabs"][-1]["rel"]
run([AX, "move", str(int(140 + t0["x"] + t0["w"]/2)), str(int(80 + 26))])
time.sleep(0.35)
d, wid = dump_std("c5_hover_inact")
results["c5_hover_inact"] = extract_tabs_and_addr(d)
snap_wid(wid, "c5_hover_inact")

run([AX, "move", str(int(140 + ta["x"] + ta["w"]/2)), str(int(80 + 26))])
time.sleep(0.35)
d, wid = dump_std("c5_hover_act")
results["c5_hover_act"] = extract_tabs_and_addr(d)
snap_wid(wid, "c5_hover_act")
run([AX, "move", "200", "400"])
time.sleep(0.25)

# 3. Active vs inactive width formula across window widths with 5 tabs!
for w in (800, 1000, 1200, 1440, 1600):
    run([AX, "setframe", "Safari", "60", "80", str(w), "800"])
    time.sleep(0.3)
    d, _ = dump_std(f"c5_w{w}")
    results[f"c5_w{w}"] = extract_tabs_and_addr(d)

# Also 8 tabs at 1200 and 1440 to check min inactive width / scrolling!
run([AX, "setframe", "Safari", "140", "80", "1200", "800"])
time.sleep(0.25)
for n in (6, 7, 8, 9, 10):
    osascript(f'tell application "Safari" to tell front window to set current tab to (make new tab with properties {{URL:"{BASE}/p{n}"}})')
    time.sleep(0.25)
d, wid = dump_std("c10_1200")
results["c10_1200"] = extract_tabs_and_addr(d)
snap_wid(wid, "c10_1200")

# Close down to 3 tabs, pin tab 1 to measure pinned tab width (active & inactive)!
for _ in range(7):
    run([AX, "menu", "Safari", "File", "Close Tab"])
    time.sleep(0.2)
run([AX, "menu", "Safari", "Window", "Pin Tab"])
time.sleep(0.35)
d, wid = dump_std("c3_pinned_active")
results["c3_pinned_active"] = extract_tabs_and_addr(d)
snap_wid(wid, "c3_pinned_active")
# Switch to next tab so pinned tab is inactive
run([AX, "menu", "Safari", "Window", "Show Next Tab"])
time.sleep(0.35)
d, wid = dump_std("c3_pinned_inactive")
results["c3_pinned_inactive"] = extract_tabs_and_addr(d)
snap_wid(wid, "c3_pinned_inactive")
# Unpin tab 1
run([AX, "menu", "Safari", "Window", "Show Previous Tab"])
time.sleep(0.25)
run([AX, "menu", "Safari", "Window", "Unpin Tab"])
time.sleep(0.25)

# Also capture clean 2x snapshots of OUR window 47878 for Sidebar, Favorites, Find, Separate, Vertical, Tab Overview!
run([AX, "menu", "Safari", "View", "Show Sidebar"])
time.sleep(0.45)
_, wid = dump_std("c3_sidebar")
snap_wid(wid, "c3_sidebar")
run([AX, "menu", "Safari", "View", "Hide Sidebar"])
time.sleep(0.4)

run([AX, "menu", "Safari", "View", "Show Favorites Bar"])
time.sleep(0.35)
run([AX, "key", "3", "cmd"])  # Find bar
time.sleep(0.35)
_, wid = dump_std("c3_fav_find")
snap_wid(wid, "c3_fav_find")
run([AX, "key", "53"])  # Esc
time.sleep(0.25)
run([AX, "menu", "Safari", "View", "Hide Favorites Bar"])
time.sleep(0.3)

run([AX, "menu", "Safari", "View", "Tab Layout", "Separate"])
time.sleep(0.45)
d, wid = dump_std("sep3_unfoc")
results["sep3_unfoc"] = extract_tabs_and_addr(d)
snap_wid(wid, "sep3_unfoc")
run([AX, "key", "37", "cmd"])
time.sleep(0.4)
d, wid = dump_std("sep3_foc")
results["sep3_foc"] = extract_tabs_and_addr(d)
run([AX, "key", "53"])
time.sleep(0.3)

run([AX, "menu", "Safari", "View", "Tab Layout", "Vertical"])
time.sleep(0.45)
_, wid = dump_std("vert3")
snap_wid(wid, "vert3")

run([AX, "menu", "Safari", "View", "Tab Layout", "Compact"])
time.sleep(0.4)
run([AX, "menu", "Safari", "View", "Show Tab Overview"])
time.sleep(0.55)
_, wid = dump_std("overview3")
snap_wid(wid, "overview3")
run([AX, "key", "53"])
time.sleep(0.4)

open(os.path.join(OUT, "deep_results.json"), "w").write(json.dumps(results, indent=2))
print("DONE deep_results:", len(results))
httpd.shutdown()
