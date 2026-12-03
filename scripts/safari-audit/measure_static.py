#!/usr/bin/env python3
"""measure_static.py — Exhaustive AX + 2x pixel layout measurement of live Safari 27.3.
Tests Compact, Separate, Vertical modes across tab counts, window widths, focus states,
sidebar open/closed, favorites bar, find bar, status bar, back/forward history, and tab overview.
"""
import http.server, json, os, socketserver, subprocess, sys, threading, time

AX = "scripts/safari-audit/.axdump"
REC = "scripts/safari-audit/.rec120"
OUT = "/tmp/safari-audit/static"
os.makedirs(OUT, exist_ok=True)

# Tiny local HTTP server for instant, deterministic pages (light, dark, history chain)
class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a): pass
    def do_GET(self):
        dark = "dark" in self.path
        bg = "#121216" if dark else "#f7f8fa"
        fg = "#f0f0f4" if dark else "#111114"
        title = f"Test {self.path.strip('/') or 'home'}"
        body = f"""<!doctype html><html><head><title>{title}</title>
        <style>html,body{{margin:0;padding:40px;background:{bg};color:{fg};font:18px -apple-system;min-height:2000px;}}</style>
        </head><body><h1>{title}</h1><p><a id="lnk" href="/p2">Go to Page 2</a> | <a href="/p3">Page 3</a> | <a href="/dark">Dark Page</a></p>
        <p>Sample text for Find Bar search match: safari_match_one safari_match_two.</p></body></html>"""
        self.send_response(200)
        self.send_header("Content-Type", "text/html; charset=utf-8")
        self.end_headers()
        self.wfile.write(body.encode())

httpd = socketserver.TCPServer(("127.0.0.1", 0), Handler)
PORT = httpd.server_address[1]
threading.Thread(target=httpd.serve_forever, daemon=True).start()
BASE = f"http://127.0.0.1:{PORT}"

def run(cmd, check=False):
    r = subprocess.run(cmd, capture_output=True, text=True)
    if check and r.returncode != 0:
        raise RuntimeError(f"cmd failed: {cmd}\n{r.stderr}\n{r.stdout}")
    return r.stdout.strip()

def osascript(script):
    return run(["osascript", "-e", script])

def ax_tree(name):
    raw = run([AX, "tree", "Safari", "0"])
    path = os.path.join(OUT, f"{name}.json")
    open(path, "w").write(raw)
    return json.loads(raw)

def snap(name, scale=2):
    d = os.path.join(OUT, f"img_{name}")
    run([REC, "window", "Safari", "0.12", d, str(scale)])

def summarize_toolbar(data):
    """Extract clean flat summary of toolbar, traffic lights, sidebar, tab strip, favorites, find bar, status bar."""
    wf = data["winFrame"]
    res = {"win": [wf["w"], wf["h"]], "toolbar": None, "toolbar_items": [], "tabs": [], "separate_tabs": [],
           "sidebar": None, "favorites_bar": None, "find_bar": None, "status_bar": None, "web_area": None,
           "traffic": [], "other_windows": data.get("otherWindows", [])}
    def walk(n, in_toolbar=False):
        role = n.get("role", "")
        sub = n.get("subrole", "")
        ident = n.get("id", "")
        title = n.get("title", "")
        desc = n.get("desc", "")
        rel = n.get("rel")
        if role == "AXButton" and sub in ("AXCloseButton", "AXMinimizeButton", "AXFullScreenButton"):
            res["traffic"].append((sub, rel))
        if role == "AXToolbar":
            res["toolbar"] = rel
            in_toolbar = True
        elif in_toolbar and role in ("AXButton", "AXMenuButton", "AXTextField", "AXRadioButton", "AXOpaqueProviderGroup", "AXGroup"):
            if role == "AXRadioButton" and sub == "AXTabButton":
                res["tabs"].append({"id": ident, "title": title, "val": n.get("value"), "rel": rel})
            elif role in ("AXButton", "AXMenuButton", "AXTextField", "AXOpaqueProviderGroup"):
                res["toolbar_items"].append({"role": role, "id": ident, "desc": desc, "title": title,
                                             "en": n.get("enabled", True), "foc": n.get("focused", False), "rel": rel})
        if not in_toolbar:
            if sub == "AXTabButton":
                res["separate_tabs"].append({"id": ident, "title": title, "val": n.get("value"), "rel": rel})
            if "Sidebar" in ident or "Sidebar" in desc or role == "AXOutline":
                if rel and rel["w"] > 100 and rel["h"] > 200 and res["sidebar"] is None:
                    res["sidebar"] = {"role": role, "id": ident, "rel": rel}
            if "FavoritesBar" in ident or desc == "Favorites Bar" or "BookmarksBar" in ident:
                res["favorites_bar"] = {"role": role, "id": ident, "desc": desc, "rel": rel}
            if "FindBanner" in ident or "Find" in desc and role in ("AXGroup", "AXTextField") and rel and rel["h"] < 60:
                if res["find_bar"] is None:
                    res["find_bar"] = {"role": role, "id": ident, "desc": desc, "rel": rel}
            if role == "AXWebArea":
                res["web_area"] = rel
            if "StatusBar" in ident or (role == "AXGroup" and rel and rel["y"] > wf["h"] - 40 and rel["h"] <= 30):
                res["status_bar"] = {"role": role, "id": ident, "rel": rel}
        for c in n.get("children", []):
            walk(c, in_toolbar)
    walk(data["tree"])
    return res

def set_layout(mode):
    run([AX, "menu", "Safari", "View", "Tab Layout", mode])
    time.sleep(0.45)

def new_tab(url=None):
    if url:
        osascript(f'tell application "Safari" to tell front window to set current tab to (make new tab with properties {{URL:"{url}"}})')
    else:
        run([AX, "menu", "Safari", "File", "New Tab"])
    time.sleep(0.45)

def close_tab():
    run([AX, "menu", "Safari", "File", "Close Tab"])
    time.sleep(0.45)

def nav(url):
    osascript(f'tell application "Safari" to set URL of current tab of front window to "{url}"')
    time.sleep(0.45)

def set_size(w, h):
    run([AX, "setframe", "Safari", "140", "80", str(w), str(h)])
    time.sleep(0.3)

# Ensure Safari is active & our clean front window is used
run([AX, "activate", "Safari"])
time.sleep(0.25)
set_size(1200, 800)
set_layout("Compact")

report = {}

# 1. Start Page 1 tab (default focused vs unfocused by clicking empty startpage)
report["compact_1tab_startpage_focused"] = summarize_toolbar(ax_tree("compact_1tab_startpage_focused"))
# Click empty start page to unfocus
run([AX, "click", "240", "200"])
time.sleep(0.3)
report["compact_1tab_startpage_unfocused"] = summarize_toolbar(ax_tree("compact_1tab_startpage_unfocused"))
snap("compact_1tab_startpage")

# 2. Navigate to p1 (canGoBack=true? wait: from StartPage -> p1 gives Back enabled!)
nav(f"{BASE}/p1")
time.sleep(0.4)
report["compact_1tab_p1_canBack"] = summarize_toolbar(ax_tree("compact_1tab_p1_canBack"))
snap("compact_1tab_p1_canBack")

# Navigate to p2, then go Back so BOTH Back and Forward are enabled!
nav(f"{BASE}/p2")
time.sleep(0.4)
run([AX, "key", "33", "cmd"])  # Cmd+[ = Back
time.sleep(0.4)
report["compact_1tab_p1_canBackAndFwd"] = summarize_toolbar(ax_tree("compact_1tab_p1_canBackAndFwd"))
snap("compact_1tab_p1_canBackAndFwd")

# 3. Focus address bar on 1 tab webpage (Cmd+L)
run([AX, "key", "37", "cmd"])  # L = 37
time.sleep(0.45)
report["compact_1tab_p1_focused"] = summarize_toolbar(ax_tree("compact_1tab_p1_focused"))
snap("compact_1tab_p1_focused")
run([AX, "key", "53"])  # Esc
time.sleep(0.4)

# 4. Compact multi-tab sweep at 1200x800: 2, 3, 4, 5, 6 tabs
for n in (2, 3, 4, 5, 6):
    new_tab(f"{BASE}/p{n}")
    report[f"compact_{n}tabs_1200"] = summarize_toolbar(ax_tree(f"compact_{n}tabs_1200"))
    if n in (2, 3, 5):
        snap(f"compact_{n}tabs_1200")
        # Also test focused address bar with multiple tabs!
        run([AX, "key", "37", "cmd"])
        time.sleep(0.4)
        report[f"compact_{n}tabs_1200_focused"] = summarize_toolbar(ax_tree(f"compact_{n}tabs_1200_focused"))
        snap(f"compact_{n}tabs_1200_focused")
        run([AX, "key", "53"])
        time.sleep(0.35)

# 5. Compact width sweep with 3 tabs (close down to 3 tabs first)
for _ in range(3):
    close_tab()
for w in (800, 900, 1000, 1200, 1440, 1600):
    set_size(w, 800)
    report[f"compact_3tabs_w{w}"] = summarize_toolbar(ax_tree(f"compact_3tabs_w{w}"))

# Also check min window width/height!
set_size(300, 200)
d_min = ax_tree("compact_min_size")
report["compact_min_size"] = d_min["winFrame"]
set_size(1200, 800)

# Close down to 1 tab and check 1-tab width sweep!
for _ in range(2):
    close_tab()
for w in (800, 900, 1000, 1200, 1440, 1600):
    set_size(w, 800)
    report[f"compact_1tab_w{w}"] = summarize_toolbar(ax_tree(f"compact_1tab_w{w}"))
set_size(1200, 800)

# 6. Compact + Sidebar open (1 tab & 3 tabs)
run([AX, "menu", "Safari", "View", "Show Sidebar"])
time.sleep(0.5)
report["compact_1tab_sidebar_1200"] = summarize_toolbar(ax_tree("compact_1tab_sidebar_1200"))
snap("compact_1tab_sidebar_1200")
new_tab(f"{BASE}/s2")
new_tab(f"{BASE}/s3")
report["compact_3tabs_sidebar_1200"] = summarize_toolbar(ax_tree("compact_3tabs_sidebar_1200"))
snap("compact_3tabs_sidebar_1200")
run([AX, "menu", "Safari", "View", "Hide Sidebar"])
time.sleep(0.45)

# 7. Separate Tab Bar mode (3 tabs, then 2, then 1)
set_layout("Separate")
report["separate_3tabs_1200"] = summarize_toolbar(ax_tree("separate_3tabs_1200"))
snap("separate_3tabs_1200")
run([AX, "key", "37", "cmd"])
time.sleep(0.4)
report["separate_3tabs_1200_focused"] = summarize_toolbar(ax_tree("separate_3tabs_1200_focused"))
run([AX, "key", "53"])
time.sleep(0.35)
close_tab()
report["separate_2tabs_1200"] = summarize_toolbar(ax_tree("separate_2tabs_1200"))
close_tab()
report["separate_1tab_1200"] = summarize_toolbar(ax_tree("separate_1tab_1200"))
snap("separate_1tab_1200")
# Separate 1 tab width sweep
for w in (800, 1000, 1200, 1440):
    set_size(w, 800)
    report[f"separate_1tab_w{w}"] = summarize_toolbar(ax_tree(f"separate_1tab_w{w}"))
set_size(1200, 800)

# 8. Vertical Tab Bar mode (1 tab, 3 tabs, sidebar toggle)
set_layout("Vertical")
report["vertical_1tab_1200"] = summarize_toolbar(ax_tree("vertical_1tab_1200"))
snap("vertical_1tab_1200")
new_tab(f"{BASE}/v2")
new_tab(f"{BASE}/v3")
report["vertical_3tabs_1200"] = summarize_toolbar(ax_tree("vertical_3tabs_1200"))
snap("vertical_3tabs_1200")

# Back to Compact 3 tabs for bars & overlays
set_layout("Compact")
# 9. Favorites Bar
run([AX, "menu", "Safari", "View", "Show Favorites Bar"])
time.sleep(0.45)
report["compact_3tabs_favbar"] = summarize_toolbar(ax_tree("compact_3tabs_favbar"))
snap("compact_3tabs_favbar")
# 10. Find Bar (with Favorites Bar, then without)
run([AX, "key", "3", "cmd"])  # Cmd+F (F=3)
time.sleep(0.4)
report["compact_3tabs_favbar_findbar"] = summarize_toolbar(ax_tree("compact_3tabs_favbar_findbar"))
snap("compact_3tabs_favbar_findbar")
run([AX, "menu", "Safari", "View", "Hide Favorites Bar"])
time.sleep(0.4)
report["compact_3tabs_findbar"] = summarize_toolbar(ax_tree("compact_3tabs_findbar"))
snap("compact_3tabs_findbar")
run([AX, "key", "53"])  # Esc closes Find
time.sleep(0.35)

# 11. Tab Overview (3 tabs)
run([AX, "menu", "Safari", "View", "Show Tab Overview"])
time.sleep(0.6)
report["compact_3tabs_overview"] = summarize_toolbar(ax_tree("compact_3tabs_overview"))
snap("compact_3tabs_overview")
run([AX, "key", "53"])  # Esc closes Tab Overview
time.sleep(0.5)

open(os.path.join(OUT, "report.json"), "w").write(json.dumps(report, indent=2))
print("DONE! Wrote", os.path.join(OUT, "report.json"), "entries:", len(report))
httpd.shutdown()
