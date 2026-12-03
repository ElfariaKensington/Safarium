#!/usr/bin/env python3
"""record_safari_anims.py — Records EVERY Safari 27.3 transition animation at 120fps
with synchronized high-rate AX geometry polling and exact frame-level analysis.
"""
import http.server, json, os, socketserver, subprocess, sys, threading, time

AX = "scripts/safari-audit/.axdump"
REC = "scripts/safari-audit/.rec120"
OUT = "/tmp/safari-audit/anims"
os.makedirs(OUT, exist_ok=True)

class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a): pass
    def do_GET(self):
        t = self.path.strip("/") or "home"
        dark = "dark" in t
        bg = "#141418" if dark else "#f6f7f9"
        fg = "#eee" if dark else "#111"
        body = f"""<!doctype html><html><head><title>Tab {t}</title>
        <style>body{{margin:0;padding:48px;background:{bg};color:{fg};font:18px -apple-system;min-height:1800px;}}</style>
        </head><body><h1>Tab {t}</h1><p><a href="/p2">Link to Page 2</a></p><p>Findable text alpha beta gamma.</p></body></html>"""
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
    d = json.loads(run([AX, "windows", "Safari"]))
    wf = None
    for w in d["ax"]:
        if w["subrole"] == "AXStandardWindow" and w.get("main"):
            wf = w; break
    if wf is None:
        for w in d["ax"]:
            if w["subrole"] == "AXStandardWindow":
                wf = w; break
    wid = None
    for cw in d["cg"]:
        if cw["layer"] == 0 and cw["onscreen"] and abs(cw["x"] - wf["x"]) < 2 and abs(cw["y"] - wf["y"]) < 2 and abs(cw["w"] - wf["w"]) < 2:
            wid = cw["id"]; break
    return wid, wf

def record_action(name, secs, action_fn, mode="window", scale=1, crop=None, poll_ax=False):
    wid, wf = get_std_win()
    d = os.path.join(OUT, name)
    if os.path.exists(d):
        subprocess.run(["rm", "-rf", d])
    os.makedirs(d, exist_ok=True)
    if mode == "window":
        cmd = [REC, "window", str(wid), str(secs), d, str(scale)]
        if crop: cmd.append(crop)
    else:
        # display crop around our window (captures popovers, hover previews, sheets!)
        x, y, w, h = int(wf["x"]), int(wf["y"]), int(wf["w"]), int(wf["h"])
        if crop:
            cx, cy, cw, ch = [int(v) for v in crop.split(",")]
            x, y, w, h = x + cx, y + cy, cw, ch
        cmd = [REC, "display", str(x), str(y), str(w), str(h), str(secs), d, str(scale)]

    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    # Wait for REC_STARTED
    line = proc.stdout.readline()
    ax_proc = None
    if poll_ax:
        ax_f = open(os.path.join(d, "ax_poll.json"), "w")
        ax_proc = subprocess.Popen([AX, "poll", "Safari", str(secs), "8"], stdout=ax_f, stderr=subprocess.DEVNULL)
    time.sleep(0.25)
    t_trig = time.time()
    action_fn()
    proc.wait()
    if ax_proc:
        ax_proc.wait()
        ax_f.close()
    print(f"Recorded {name} ({mode}, scale={scale}): {proc.stdout.read().strip()}", flush=True)

def ensure_tabs(n, prefix="a"):
    cur = int(osascript('tell application "Safari" to count of tabs of front window') or "1")
    while cur > n:
        run([AX, "menu", "Safari", "File", "Close Tab"])
        time.sleep(0.25)
        cur -= 1
    while cur < n:
        osascript(f'tell application "Safari" to tell front window to set current tab to (make new tab with properties {{URL:"{BASE}/{prefix}{cur+1}"}})')
        time.sleep(0.3)
        cur += 1

def get_tab_rects():
    d = json.loads(run([AX, "windows", "Safari"]))
    idx = 0
    for w in d["ax"]:
        if w["subrole"] == "AXStandardWindow" and w.get("main"):
            idx = w["index"]; break
    tree = json.loads(run([AX, "tree", "Safari", str(idx)]))
    tabs = []
    def walk(n):
        if n.get("subrole") == "AXTabButton":
            tabs.append({"active": bool(n.get("value")), "rel": n.get("rel"), "abs": n.get("abs"), "title": n.get("title","")})
        for c in n.get("children", []): walk(c)
    walk(tree["tree"])
    return tabs, tree["winFrame"]

# Which group to run (allows splitting into fast batches via CLI arg)
groups = set(sys.argv[1:]) if len(sys.argv) > 1 else {"1", "2", "3"}

run([AX, "activate", "Safari"])
time.sleep(0.2)
run([AX, "setframe", "Safari", "140", "80", "1200", "800"])
time.sleep(0.25)

if "1" in groups:
    # === GROUP 1: COMPACT TAB OPEN, CLOSE, SWITCH, ADDRESS FOCUS, HOVER ===
    run([AX, "menu", "Safari", "View", "Tab Layout", "Compact"])
    time.sleep(0.35)
    ensure_tabs(1, "g1")
    osascript(f'tell application "Safari" to set URL of current tab of front window to "{BASE}/p1"')
    time.sleep(0.4)
    # Unfocus by clicking content
    run([AX, "click", "300", "300"])
    time.sleep(0.25)

    # 01: 1->2 tab open (Cmd+T) - capture toolbar at 2x!
    record_action("01_compact_open_1to2", 1.1, lambda: run([AX, "key", "17", "cmd"]),
                  mode="window", scale=2, crop="0,0,1200,72", poll_ax=True)
    # Close popover with Esc & navigate to p2
    run([AX, "key", "53"]); time.sleep(0.2)
    osascript(f'tell application "Safari" to set URL of current tab of front window to "{BASE}/p2"')
    time.sleep(0.35)

    # 02: 2->3 tab open (Cmd+T)
    record_action("02_compact_open_2to3", 1.1, lambda: run([AX, "key", "17", "cmd"]),
                  mode="window", scale=2, crop="0,0,1200,72", poll_ax=True)
    run([AX, "key", "53"]); time.sleep(0.2)
    osascript(f'tell application "Safari" to set URL of current tab of front window to "{BASE}/p3"')
    time.sleep(0.35)

    # 03: 3->4 tab open (Cmd+T)
    record_action("03_compact_open_3to4", 1.1, lambda: run([AX, "key", "17", "cmd"]),
                  mode="window", scale=2, crop="0,0,1200,72", poll_ax=True)
    run([AX, "key", "53"]); time.sleep(0.2)
    osascript(f'tell application "Safari" to set URL of current tab of front window to "{BASE}/p4"')
    time.sleep(0.35)

    # 04: 4->3 tab close (Cmd+W)
    record_action("04_compact_close_4to3", 1.0, lambda: run([AX, "key", "13", "cmd"]),
                  mode="window", scale=2, crop="0,0,1200,72", poll_ax=True)
    time.sleep(0.2)

    # 05: Tab switch click (tab 0 while tab 2 active)
    tabs, wf = get_tab_rects()
    t0 = tabs[0]["abs"]
    record_action("05_compact_tab_switch", 0.9, lambda: run([AX, "click", str(int(t0["x"]+t0["w"]/2)), str(int(t0["y"]+t0["h"]/2))]),
                  mode="window", scale=2, crop="0,0,1200,72", poll_ax=True)
    time.sleep(0.2)

    # 06: Close inactive tab via its X button (hover tab 1, then click left X)
    tabs, wf = get_tab_rects()
    t1 = tabs[1]["abs"]
    run([AX, "move", str(int(t1["x"]+t1["w"]/2)), str(int(t1["y"]+t1["h"]/2))])
    time.sleep(0.25)
    record_action("06_compact_close_inactive_3to2", 1.0, lambda: run([AX, "click", str(int(t1["x"]+14)), str(int(t1["y"]+t1["h"]/2))]),
                  mode="window", scale=2, crop="0,0,1200,72", poll_ax=True)
    run([AX, "move", "300", "350"]); time.sleep(0.25)

    # 07: 2->1 tab close (Cmd+W)
    record_action("07_compact_close_2to1", 1.0, lambda: run([AX, "key", "13", "cmd"]),
                  mode="window", scale=2, crop="0,0,1200,72", poll_ax=True)
    time.sleep(0.2)

    # 08 & 09: Address bar focus & unfocus (1 tab) - DISPLAY mode to capture popover + focus ring!
    record_action("08_addr_focus_1tab", 1.1, lambda: run([AX, "key", "37", "cmd"]),
                  mode="display", scale=1, crop="220,0,760,640", poll_ax=True)
    time.sleep(0.2)
    record_action("09_addr_unfocus_1tab", 0.9, lambda: run([AX, "key", "53"]),
                  mode="display", scale=1, crop="220,0,760,640", poll_ax=True)
    time.sleep(0.2)

    # 10 & 11: Address bar focus & unfocus (3 tabs) - full toolbar + popover!
    ensure_tabs(3, "f")
    run([AX, "click", "300", "350"]); time.sleep(0.25)
    record_action("10_addr_focus_3tabs", 1.1, lambda: run([AX, "key", "37", "cmd"]),
                  mode="display", scale=1, crop="200,0,1000,640", poll_ax=True)
    time.sleep(0.2)
    record_action("11_addr_unfocus_3tabs", 0.9, lambda: run([AX, "key", "53"]),
                  mode="display", scale=1, crop="200,0,1000,640", poll_ax=True)
    time.sleep(0.2)

    # 12: Hover active tab & hover inactive tab + Tab Hover Preview glide & dismiss!
    tabs, wf = get_tab_rects()
    ta = [t for t in tabs if t["active"]][0]["abs"]
    inacts = [t["abs"] for t in tabs if not t["active"]]
    def hover_active_seq():
        run([AX, "move", str(int(ta["x"]+ta["w"]/2)), str(int(ta["y"]+ta["h"]/2))])
        time.sleep(0.45)
        run([AX, "move", "300", "350"])
    record_action("12_hover_active_tab", 1.2, hover_active_seq, mode="window", scale=2, crop="0,0,1200,72")

    def hover_preview_seq():
        run([AX, "move", str(int(inacts[0]["x"]+inacts[0]["w"]/2)), str(int(inacts[0]["y"]+inacts[0]["h"]/2))])
        time.sleep(1.1)
        run([AX, "move", str(int(inacts[1]["x"]+inacts[1]["w"]/2)), str(int(inacts[1]["y"]+inacts[1]["h"]/2))])
        time.sleep(0.6)
        run([AX, "move", "300", "400"])
    record_action("13_hover_inactive_preview", 2.5, hover_preview_seq, mode="display", scale=1, crop="200,0,900,340")

if "2" in groups:
    # === GROUP 2: BACK/FORWARD, SIDEBAR, TAB OVERVIEW, FAVORITES BAR, FIND BAR ===
    run([AX, "menu", "Safari", "View", "Tab Layout", "Compact"])
    time.sleep(0.3)
    # 14: Back/Forward show & hide: fresh tab (Start Page) -> navigate p1 (Back appears!) -> navigate p2 -> Cmd+[ (Forward appears!)
    ensure_tabs(1, "bf")
    # Open fresh Start Page tab so history is empty, close old tab
    run([AX, "menu", "Safari", "File", "New Tab"]); time.sleep(0.3)
    run([AX, "key", "53"]); time.sleep(0.2)
    run([AX, "menu", "Safari", "Window", "Show Previous Tab"]); time.sleep(0.2)
    run([AX, "menu", "Safari", "File", "Close Tab"]); time.sleep(0.3)
    # Now 1 tab on Start Page (no Back/Fwd)!
    record_action("14_back_appear", 1.2, lambda: osascript(f'tell application "Safari" to set URL of current tab of front window to "{BASE}/bf1"'),
                  mode="window", scale=2, crop="0,0,1200,72", poll_ax=True)
    osascript(f'tell application "Safari" to set URL of current tab of front window to "{BASE}/bf2"')
    time.sleep(0.45)
    record_action("15_forward_appear", 1.0, lambda: run([AX, "key", "33", "cmd"]),  # Cmd+[
                  mode="window", scale=2, crop="0,0,1200,72", poll_ax=True)
    time.sleep(0.2)

    # 16 & 17: Sidebar Open & Close (1 tab AND 3 tabs!)
    record_action("16_sidebar_open_1tab", 1.1, lambda: run([AX, "menu", "Safari", "View", "Show Sidebar"]),
                  mode="window", scale=1, poll_ax=True)
    time.sleep(0.25)
    record_action("17_sidebar_close_1tab", 1.1, lambda: run([AX, "menu", "Safari", "View", "Hide Sidebar"]),
                  mode="window", scale=1, poll_ax=True)
    time.sleep(0.25)

    ensure_tabs(3, "sb")
    record_action("18_sidebar_open_3tabs", 1.1, lambda: run([AX, "menu", "Safari", "View", "Show Sidebar"]),
                  mode="window", scale=1, poll_ax=True)
    time.sleep(0.25)
    record_action("19_sidebar_close_3tabs", 1.1, lambda: run([AX, "menu", "Safari", "View", "Hide Sidebar"]),
                  mode="window", scale=1, poll_ax=True)
    time.sleep(0.25)

    # 20 & 21: Tab Overview Enter & Exit (4 tabs)
    ensure_tabs(4, "ov")
    record_action("20_overview_enter", 1.2, lambda: run([AX, "menu", "Safari", "View", "Show Tab Overview"]),
                  mode="window", scale=1, poll_ax=True)
    time.sleep(0.3)
    record_action("21_overview_exit", 1.2, lambda: run([AX, "key", "53"]),
                  mode="window", scale=1, poll_ax=True)
    time.sleep(0.3)

    # 22 & 23: Favorites Bar Show & Hide
    record_action("22_favbar_show", 1.0, lambda: run([AX, "menu", "Safari", "View", "Show Favorites Bar"]),
                  mode="window", scale=2, crop="0,0,1200,150", poll_ax=True)
    time.sleep(0.2)
    record_action("23_favbar_hide", 1.0, lambda: run([AX, "menu", "Safari", "View", "Hide Favorites Bar"]),
                  mode="window", scale=2, crop="0,0,1200,150", poll_ax=True)
    time.sleep(0.2)

    # 24 & 25: Find Bar Show & Hide
    record_action("24_findbar_show", 1.0, lambda: run([AX, "key", "3", "cmd"]),
                  mode="window", scale=2, crop="0,0,1200,160", poll_ax=True)
    time.sleep(0.2)
    record_action("25_findbar_hide", 1.0, lambda: run([AX, "key", "53"]),
                  mode="window", scale=2, crop="0,0,1200,160", poll_ax=True)
    time.sleep(0.2)

if "3" in groups:
    # === GROUP 3: SEPARATE, VERTICAL, LAYOUT SWITCH, POPOVERS, CUSTOMIZE SHEET ===
    ensure_tabs(1, "sp")
    run([AX, "menu", "Safari", "View", "Tab Layout", "Separate"])
    time.sleep(0.4)
    # 26 & 27: Separate 1->2 (tab bar appears!) and 2->1 (tab bar disappears!)
    record_action("26_separate_1to2", 1.1, lambda: run([AX, "key", "17", "cmd"]),
                  mode="window", scale=2, crop="0,0,1200,140", poll_ax=True)
    run([AX, "key", "53"]); time.sleep(0.2)
    record_action("27_separate_2to1", 1.0, lambda: run([AX, "key", "13", "cmd"]),
                  mode="window", scale=2, crop="0,0,1200,140", poll_ax=True)
    time.sleep(0.25)

    # 28 & 29: Vertical 1->2 (vertical rail appears!) and 2->1 (disappears!) + Sidebar in Vertical
    run([AX, "menu", "Safari", "View", "Tab Layout", "Vertical"])
    time.sleep(0.4)
    record_action("28_vertical_1to2", 1.1, lambda: run([AX, "key", "17", "cmd"]),
                  mode="window", scale=1, crop="0,0,400,600", poll_ax=True)
    run([AX, "key", "53"]); time.sleep(0.2)
    record_action("29_vertical_sidebar_open", 1.1, lambda: run([AX, "menu", "Safari", "View", "Show Sidebar"]),
                  mode="window", scale=1, crop="0,0,400,600", poll_ax=True)
    time.sleep(0.25)
    record_action("30_vertical_sidebar_close", 1.1, lambda: run([AX, "menu", "Safari", "View", "Hide Sidebar"]),
                  mode="window", scale=1, crop="0,0,400,600", poll_ax=True)
    time.sleep(0.25)
    record_action("31_vertical_2to1", 1.0, lambda: run([AX, "key", "13", "cmd"]),
                  mode="window", scale=1, crop="0,0,400,600", poll_ax=True)
    time.sleep(0.25)

    # 32: Layout switches: Compact -> Separate -> Vertical -> Compact (with 3 tabs)
    ensure_tabs(3, "ls")
    run([AX, "menu", "Safari", "View", "Tab Layout", "Compact"])
    time.sleep(0.4)
    record_action("32_layout_compact_to_separate", 1.1, lambda: run([AX, "menu", "Safari", "View", "Tab Layout", "Separate"]),
                  mode="window", scale=1, crop="0,0,1200,160", poll_ax=True)
    time.sleep(0.25)
    record_action("33_layout_separate_to_vertical", 1.1, lambda: run([AX, "menu", "Safari", "View", "Tab Layout", "Vertical"]),
                  mode="window", scale=1, crop="0,0,1200,300", poll_ax=True)
    time.sleep(0.25)
    record_action("34_layout_vertical_to_compact", 1.1, lambda: run([AX, "menu", "Safari", "View", "Tab Layout", "Compact"]),
                  mode="window", scale=1, crop="0,0,1200,300", poll_ax=True)
    time.sleep(0.25)

    # 35 & 36: Customize Toolbar Sheet open & close (display mode!)
    record_action("35_customize_sheet_open", 1.1, lambda: run([AX, "menu", "Safari", "View", "Customize Toolbar…"]),
                  mode="display", scale=1, crop="0,0,1200,720")
    time.sleep(0.3)
    record_action("36_customize_sheet_close", 1.0, lambda: run([AX, "key", "53"]),
                  mode="display", scale=1, crop="0,0,1200,720")
    time.sleep(0.3)

print("ALL REQUESTED RECORDING GROUPS COMPLETE!")
httpd.shutdown()
