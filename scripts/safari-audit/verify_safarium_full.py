#!/usr/bin/env python3
"""verify_safarium_full.py — Comprehensive 120fps + 2x Retina visual & geometric audit of a
fresh 1-tab window in an isolated Safarium instance (never touches user windows).
Usage: python3 scripts/safari-audit/verify_safarium_full.py <safarium_pid>
"""
import http.server, json, os, socketserver, subprocess, sys, threading, time

AX = "scripts/safari-audit/.axdump"
REC = "scripts/safari-audit/.rec120"
OUT = "/tmp/safari-audit/safarium_final"
SHEETS = "/tmp/safari-audit/safarium_final_sheets"
os.makedirs(OUT, exist_ok=True)
os.makedirs(SHEETS, exist_ok=True)
PID = sys.argv[1]


class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a):
        pass

    def do_GET(self):
        t = self.path.strip("/") or "home"
        bg = "#141416" if t == "dark" else "#ffffff"
        fg = "#f5f5f7" if t == "dark" else "#111111"
        body = f"""<!doctype html><html><head><title>Page {t}</title>
        <style>body{{margin:0;padding:56px 48px;background:{bg};color:{fg};font:18px -apple-system;min-height:1800px;}}</style>
        </head><body><h1>Page {t}</h1><p>Findable text alpha beta gamma delta.</p></body></html>"""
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


def menu(*parts):
    return run([AX, "menu", PID, *parts])


def get_main_win():
    d = json.loads(run([AX, "windows", PID]))
    wf = next((w for w in d["ax"] if w["subrole"] == "AXStandardWindow" and w.get("main")), None)
    if not wf:
        wf = next((w for w in d["ax"] if w["subrole"] == "AXStandardWindow"), None)
    wid = next(
        (
            cw["id"]
            for cw in d["cg"]
            if cw["layer"] == 0
            and cw["onscreen"]
            and abs(cw["x"] - wf["x"]) < 2
            and abs(cw["y"] - wf["y"]) < 2
            and abs(cw["w"] - wf["w"]) < 2
        ),
        None,
    )
    return wid, wf


def record(name, secs, fn, mode="window", scale=1, crop=None):
    wid, wf = get_main_win()
    d = os.path.join(OUT, name)
    subprocess.run(["rm", "-rf", d])
    os.makedirs(d, exist_ok=True)
    if mode == "window":
        cmd = [REC, "window", str(wid), str(secs), d, str(scale)]
        if crop:
            cmd.append(crop)
    else:
        x, y, w, h = int(wf["x"]), int(wf["y"]), int(wf["w"]), int(wf["h"])
        if crop:
            cx, cy, cw, ch = [int(v) for v in crop.split(",")]
            x, y, w, h = x + cx, y + cy, cw, ch
        cmd = [REC, "display", str(x), str(y), str(w), str(h), str(secs), d, str(scale)]
    p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    p.stdout.readline()
    time.sleep(0.20)
    fn()
    p.wait()
    print(f"REC {name}: {p.stdout.read().strip()}", flush=True)


def snap(name, scale=2, crop=None):
    wid, _ = get_main_win()
    d = os.path.join(OUT, f"snap_{name}")
    subprocess.run(["rm", "-rf", d])
    os.makedirs(d, exist_ok=True)
    cmd = [REC, "window", str(wid), "0.10", d, str(scale)]
    if crop:
        cmd.append(crop)
    run(cmd)


def ensure_front():
    _, wf = get_main_win()
    run([AX, "activate", PID])
    time.sleep(0.08)
    # Click an inert spot inside the content area to ensure THIS specific PID's window is key & frontmost.
    run([AX, "click", str(int(wf["x"] + 160)), str(int(wf["y"] + 200))])
    time.sleep(0.12)


def nav_url(url):
    ensure_front()
    menu("File", "Open Location…")
    time.sleep(0.18)
    run([AX, "type", url])
    time.sleep(0.12)
    run([AX, "key", "36"])
    time.sleep(0.55)


def dump_ax(name):
    raw = run([AX, "dump", PID, "0"])
    with open(os.path.join(OUT, f"ax_{name}.json"), "w") as f:
        f.write(raw)


# Activate isolated Safarium & open a brand-new FRESH 1-tab window
run([AX, "activate", PID])
time.sleep(0.30)
menu("File", "New Window")
time.sleep(0.55)
menu("View", "Tab Layout", "Compact")
time.sleep(0.25)
run([AX, "setframe", PID, "120", "70", "1200", "800"])
time.sleep(0.30)
ensure_front()

# 1. Static width scaling sweep (1 tab Start Page: 900, 1200, 1440, 1600)
for w in [900, 1200, 1440, 1600]:
    x = 20 if w >= 1440 else 120
    run([AX, "setframe", PID, str(x), "70", str(w), "800"])
    time.sleep(0.30)
    snap(f"compact_1tab_w{w}", scale=2, crop=f"0,0,{w},64")
    dump_ax(f"compact_1tab_w{w}")

run([AX, "setframe", PID, "120", "70", "1200", "800"])
time.sleep(0.35)

# 2. Sidebar Open & Close on 1-tab Start Page (verify ZERO header occlusion/pop & ZERO Start Page Favorites snap!)
record("01_sb_open_start", 0.95, lambda: menu("View", "Show Sidebar"), mode="window", scale=1)
time.sleep(0.25)
record("02_sb_close_start", 0.95, lambda: menu("View", "Hide Sidebar"), mode="window", scale=1)
time.sleep(0.25)

# 3. Back `<` appear ONLY (Start Page -> /p1)
ensure_front()
record(
    "03_back_appear",
    1.0,
    lambda: (
        menu("File", "Open Location…"),
        time.sleep(0.12),
        run([AX, "type", f"{BASE}/p1"]),
        time.sleep(0.10),
        run([AX, "key", "36"]),
    ),
    mode="window",
    scale=2,
    crop="0,0,1200,64",
)
time.sleep(0.45)
snap("compact_1tab_back_only", scale=2, crop="0,0,1200,64")

# 4. Forward `>` appear with crisp center hairline (/p1 -> /p2 -> History > Back)
nav_url(f"{BASE}/p2")
record("04_fwd_appear", 0.95, lambda: menu("History", "Back"), mode="window", scale=2, crop="0,0,1200,64")
time.sleep(0.40)
snap("compact_1tab_back_fwd", scale=2, crop="0,0,1200,64")

# 5. Address bar focus (full width display capture so nothing cropped!) + 1st Esc (popover only) + 2nd Esc (unfocus)
ensure_front()
record("05_addr_focus", 0.95, lambda: menu("File", "Open Location…"), mode="display", scale=1, crop="0,0,1200,650")
time.sleep(0.25)
record("06_addr_esc1_popover", 0.70, lambda: run([AX, "key", "53"]), mode="display", scale=1, crop="0,0,1200,650")
time.sleep(0.20)
record("07_addr_esc2_unfocus", 0.80, lambda: run([AX, "key", "53"]), mode="display", scale=1, crop="0,0,1200,650")
time.sleep(0.25)

# 6. Find Banner Show & Hide on REAL webpage (/p1) — verify exact 43pt full-width Safari banner!
ensure_front()
record("08_findbar_show", 0.80, lambda: menu("Edit", "Find", "Find…"), mode="window", scale=2, crop="0,0,1200,130")
time.sleep(0.25)
snap("compact_findbar", scale=2, crop="0,0,1200,130")
record("09_findbar_hide", 0.80, lambda: run([AX, "key", "53"]), mode="window", scale=2, crop="0,0,1200,130")
time.sleep(0.25)

# 7. Favorites Bar Show & Hide on REAL webpage
record("10_favbar_show", 0.70, lambda: menu("View", "Show Favorites Bar"), mode="window", scale=2, crop="0,0,1200,105")
time.sleep(0.20)
record("11_favbar_hide", 0.70, lambda: menu("View", "Hide Favorites Bar"), mode="window", scale=2, crop="0,0,1200,105")
time.sleep(0.20)

# 8. Open tabs 1->2, 2->3, 3->4, 5 tabs (all real webpages so Page Menu `≡` is present on every close!)
record("12_open_1to2", 0.90, lambda: menu("File", "New Tab"), mode="window", scale=2, crop="0,0,1200,64")
nav_url(f"{BASE}/p2")
snap("compact_2tabs", scale=2, crop="0,0,1200,64")

record("13_open_2to3", 0.90, lambda: menu("File", "New Tab"), mode="window", scale=2, crop="0,0,1200,64")
nav_url(f"{BASE}/p3")

record("14_open_3to4", 0.90, lambda: menu("File", "New Tab"), mode="window", scale=2, crop="0,0,1200,64")
nav_url(f"{BASE}/p4")

menu("File", "New Tab"); time.sleep(0.25); nav_url(f"{BASE}/p5")
snap("compact_5tabs", scale=2, crop="0,0,1200,64")

# 9. Sidebar Open & Close on 5 tabs (verify ZERO header occlusion/pop & ZERO right-capsule overlap!)
record("15_sb_open_5t", 0.95, lambda: menu("View", "Show Sidebar"), mode="window", scale=1)
time.sleep(0.20)
snap("compact_5tabs_sidebar", scale=2, crop="0,0,1200,64")
record("16_sb_close_5t", 0.95, lambda: menu("View", "Hide Sidebar"), mode="window", scale=1)
time.sleep(0.20)

# 10. Tab Overview Enter & Exit (5 tabs)
record("17_overview_enter", 1.0, lambda: menu("View", "Show Tab Overview"), mode="window", scale=1)
time.sleep(0.25)
snap("overview_5tabs", scale=1)
ensure_front()
record("18_overview_exit", 0.90, lambda: menu("View", "Hide Tab Overview"), mode="window", scale=1)
time.sleep(0.25)

# 11. Close tabs 5->4->3->2->1 on REAL WEBPAGES (verify ZERO `≡` Page Menu detachment & smooth 30->36 growth!)
record("19_close_5to4", 0.85, lambda: menu("File", "Close Tab"), mode="window", scale=2, crop="0,0,1200,64")
time.sleep(0.25)
menu("File", "Close Tab"); time.sleep(0.35)
menu("File", "Close Tab"); time.sleep(0.35)
# Now 2 tabs left (/p1 and /p2) — record active hover exit (120ms favicon fade-back) then 2->1 close!
_, wf = get_main_win()
run([AX, "move", str(int(wf["x"] + 740)), str(int(wf["y"] + 26)), "40"])
time.sleep(0.30)
record(
    "20_hover_active_exit",
    0.70,
    lambda: run([AX, "move", str(int(wf["x"] + 740)), str(int(wf["y"] + 240)), "30"]),
    mode="window",
    scale=2,
    crop="0,0,1200,64",
)
time.sleep(0.20)
record("21_close_2to1", 0.85, lambda: menu("File", "Close Tab"), mode="window", scale=2, crop="0,0,1200,64")
time.sleep(0.25)

# 12. SEPARATE MODE: true 1-tab white page -> 1->2 strip slide-in -> 2->1 strip slide-out!
menu("View", "Tab Layout", "Separate")
time.sleep(0.35)
snap("sep_1tab_white", scale=2, crop="0,0,1200,100")
record("22_sep_true_1to2", 0.90, lambda: menu("File", "New Tab"), mode="window", scale=2, crop="0,0,1200,105")
time.sleep(0.30)
snap("sep_2tabs", scale=2, crop="0,0,1200,105")
record("23_sep_true_2to1", 0.90, lambda: menu("File", "Close Tab"), mode="window", scale=2, crop="0,0,1200,105")
time.sleep(0.25)

# 13. VERTICAL MODE: true 1-tab -> 1->2 52pt rail slide-in -> Sidebar Open/Close beside Rail -> 2->1 slide-out!
menu("View", "Tab Layout", "Vertical")
time.sleep(0.35)
snap("vert_1tab", scale=2, crop="0,0,420,260")
record("24_vert_true_1to2", 0.90, lambda: menu("File", "New Tab"), mode="window", scale=1, crop="0,0,420,260")
time.sleep(0.30)
snap("vert_2tabs", scale=2, crop="0,0,420,260")
record("25_vert_sb_open", 0.95, lambda: menu("View", "Show Sidebar"), mode="window", scale=1, crop="0,0,500,340")
time.sleep(0.25)
record("26_vert_sb_close", 0.95, lambda: menu("View", "Hide Sidebar"), mode="window", scale=1, crop="0,0,500,340")
time.sleep(0.25)
record("27_vert_true_2to1", 0.90, lambda: menu("File", "Close Tab"), mode="window", scale=1, crop="0,0,420,260")
time.sleep(0.25)

# Restore Compact layout and close ONLY our temporary fresh window
menu("View", "Tab Layout", "Compact")
time.sleep(0.25)
menu("File", "Close Window")
time.sleep(0.25)
httpd.shutdown()
print("FULL SAFARIUM AUDIT COMPLETE!")
