#!/usr/bin/env python3
"""verify_overview.py — 120fps Tab Overview animation & thumbnail freshness harness.
Runs strictly against an isolated Safarium build (never touches user's build/Safarium.app).
Usage:
  python3 scripts/safari-audit/verify_overview.py <out_dir> [safarium_app_path]
"""
import glob
import http.server
import json
import os
import signal
import socketserver
import subprocess
import sys
import threading
import time
import numpy as np
from PIL import Image, ImageDraw

OUT_DIR = sys.argv[1] if len(sys.argv) > 1 else "/tmp/safari-audit/ov_run"
APP_PATH = sys.argv[2] if len(sys.argv) > 2 else "/tmp/safarium-audit-build/Safarium.app"
PROFILE_DIR = "/tmp/safarium-audit-profile"
AX = "scripts/safari-audit/.axdump"
REC = "scripts/safari-audit/.rec120"

os.makedirs(OUT_DIR, exist_ok=True)

state = {"yt_version": 1}


class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a):
        pass

    def do_GET(self):
        path = self.path.split("?")[0]
        if path == "/bump":
            state["yt_version"] += 1
            self.send_response(200)
            self.send_header("Content-Type", "text/plain")
            self.end_headers()
            self.wfile.write(str(state["yt_version"]).encode())
            return

        if path == "/reddit":
            html = """<!doctype html><html><head><title>Reddit - The heart of the internet</title>
            <style>
            body{margin:0;padding:70px 24px 24px;background:#f8f9fa;color:#111;font:16px -apple-system;}
            .hdr{font:700 28px -apple-system;color:#ff4500;margin-bottom:16px;}
            .card{background:#121316;color:#e6edf3;border-radius:12px;padding:24px;font:14px ui-monospace;min-height:420px;}
            </style></head><body>
            <div class="hdr">r/programming — Live Feed</div>
            <div class="card">const overview = "smooth 120Hz";\n// Active card test\nfor (let i = 0; i &lt; 10; i++) console.log(i);</div>
            </body></html>"""
        elif path == "/youtube":
            html = f"""<!doctype html><html><head><title>YouTube</title>
            <style>
            *{{box-sizing:border-box;}}
            body{{margin:0;padding:64px 12px 16px;background:#ffffff;color:#0f0f0f;font:14px -apple-system;}}
            .shell{{display:flex;gap:14px;}}
            .rail{{width:72px;flex:0 0 72px;background:#f2f2f2;border-radius:10px;padding:12px 6px;text-align:center;font:700 12px -apple-system;color:#cc0000;}}
            .main{{flex:1;min-width:0;}}
            .bar{{display:flex;justify-content:space-between;align-items:center;padding:8px 12px;background:#f2f2f2;border-radius:18px;margin-bottom:14px;font-weight:700;}}
            .grid{{display:grid;grid-template-columns:repeat(3, 1fr);gap:14px;margin-bottom:18px;}}
            @media (max-width: 1020px) {{ .grid{{grid-template-columns:repeat(2, 1fr);}} }}
            .vid{{border-radius:12px;overflow:hidden;border:1px solid #ddd;}}
            .thumb{{height:165px;display:flex;align-items:center;justify-content:center;font:900 24px -apple-system;color:#fff;text-align:center;padding:8px;}}
            .t1{{background:linear-gradient(135deg,#1b4332,#40916c);}}
            .t2{{background:linear-gradient(135deg,#240046,#7b2cbf);}}
            .t3{{background:linear-gradient(135deg,#003049,#d62828);}}
            .cap{{padding:10px;font-weight:700;background:#fff;}}
            .shorts{{display:grid;grid-template-columns:repeat(3, 1fr);gap:12px;}}
            .sh{{height:200px;border-radius:12px;display:flex;align-items:center;justify-content:center;font:800 20px -apple-system;color:#fff;}}
            .s1{{background:#1d3557;}} .s2{{background:#2b2d42;}} .s3{{background:#6c584c;}}
            </style></head><body>
            <div class="shell">
              <div class="rail">YT<br><br>HOME<br><br>SUBS<br><br><span id="vp">W</span></div>
              <div class="main">
                <div class="bar"><span id="badge">YOUTUBE V{state['yt_version']}</span><span id="wlbl"></span></div>
                <div class="grid">
                  <div class="vid"><div class="thumb t1">AMAZON<br>JUNGLE</div><div class="cap">AMAZON: Nature's Most Dangerous Paradise</div></div>
                  <div class="vid"><div class="thumb t2">RIP YOUR PC?<br>59 FPS</div><div class="cap">Can Unreal Engine 5.9 Handle 1,000 NPCs?</div></div>
                  <div class="vid"><div class="thumb t3">RUST ENGINE<br>BENCH</div><div class="cap">Writing a 120Hz Compositor From Scratch</div></div>
                </div>
                <div class="shorts">
                  <div class="sh s1">70B MODEL</div>
                  <div class="sh s2">CAT SHORT</div>
                  <div class="sh s3">PIZZA GUY</div>
                </div>
              </div>
            </div>
            <script>
            function upd(){{
              document.getElementById('wlbl').textContent = 'INNER=' + window.innerWidth + 'x' + window.innerHeight;
              document.getElementById('vp').textContent = window.innerWidth + 'px';
            }}
            window.addEventListener('resize', upd);
            upd();
            setInterval(async () => {{
              try {{
                const r = await fetch('/bump-poll');
                const v = await r.text();
                if (v && v !== document.body.dataset.v) {{
                  document.body.dataset.v = v;
                  document.getElementById('badge').textContent = 'YOUTUBE V' + v;
                  if (+v > 1) {{
                    document.querySelector('.t2').style.background = 'linear-gradient(135deg,#d90429,#ffbe0b)';
                    document.querySelector('.t2').innerHTML = 'UPDATED V' + v;
                  }}
                }}
              }} catch(e) {{}}
            }}, 400);
            </script></body></html>"""
        elif path == "/bump-poll":
            self.send_response(200)
            self.send_header("Content-Type", "text/plain")
            self.end_headers()
            self.wfile.write(str(state["yt_version"]).encode())
            return
        elif path == "/dark":
            html = """<!doctype html><html><head><title>Dark Reference</title>
            <style>body{margin:0;padding:70px 32px;background:#111216;color:#f5f5f7;font:20px -apple-system;}
            .box{margin-top:20px;padding:28px;border-radius:14px;background:#22242c;border:1px solid #3a3d4a;}</style>
            </head><body><h1>Dark Reference Tab</h1><div class="box">High-contrast dark background page for overview contrast check.</div></body></html>"""
        else:
            html = "<!doctype html><html><head><title>Home</title></head><body><h1>Home</h1></body></html>"
        self.send_response(200)
        self.send_header("Content-Type", "text/html")
        self.end_headers()
        self.wfile.write(html.encode())


class ThreadedServer(socketserver.ThreadingMixIn, socketserver.TCPServer):
    allow_reuse_address = True
    daemon_threads = True


httpd = ThreadedServer(("127.0.0.1", 0), Handler)
PORT = httpd.server_address[1]
threading.Thread(target=httpd.serve_forever, daemon=True).start()
BASE = f"http://127.0.0.1:{PORT}"


POSTNOTE = "scripts/safari-audit/.postnote"


def post_note(name, obj=None):
    cmd = [POSTNOTE, name] if obj is None else [POSTNOTE, name, str(obj)]
    subprocess.run(cmd, check=True)


def run_cmd(cmd):
    return subprocess.run(cmd, capture_output=True, text=True).stdout.strip()


def get_win(pid):
    raw = run_cmd([AX, "windows", str(pid)])
    if not raw:
        return None, None
    try:
        d = json.loads(raw)
    except Exception:
        return None, None
    wf = next((w for w in d.get("ax", []) if w.get("subrole") == "AXStandardWindow"), None)
    if not wf:
        return None, None
    wid = next(
        (
            cw["id"]
            for cw in d.get("cg", [])
            if cw.get("layer") == 0
            and abs(cw["x"] - wf["x"]) < 3
            and abs(cw["y"] - wf["y"]) < 3
            and abs(cw["w"] - wf["w"]) < 3
        ),
        None,
    )
    return wid, wf


def record_clip(pid, name, secs, trigger_fn, scale=1):
    wid, _ = get_win(pid)
    d = os.path.join(OUT_DIR, name)
    subprocess.run(["rm", "-rf", d])
    os.makedirs(d, exist_ok=True)
    p = subprocess.Popen(
        [REC, "window", str(wid), str(secs), d, str(scale)],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    p.stdout.readline()
    time.sleep(0.18)
    trigger_fn()
    p.wait()
    return d


def snap_window(pid, name, scale=2):
    wid, _ = get_win(pid)
    d = os.path.join(OUT_DIR, f"snap_{name}")
    subprocess.run(["rm", "-rf", d])
    os.makedirs(d, exist_ok=True)
    run_cmd([REC, "window", str(wid), "0.10", d, str(scale)])
    fs = sorted(glob.glob(f"{d}/f_*.png"))
    out_png = os.path.join(OUT_DIR, f"{name}.png")
    if fs:
        Image.open(fs[-1]).save(out_png)
    return out_png


def analyze_and_sheet(clip_dir, sheet_name):
    files = sorted(glob.glob(f"{clip_dir}/f_*.png"))
    times = []
    tpath = os.path.join(clip_dir, "times.txt")
    if os.path.exists(tpath):
        with open(tpath) as f:
            for line in f:
                parts = line.strip().split()
                if len(parts) >= 2:
                    times.append(float(parts[1]))
    if len(files) < 2:
        print(f"CLIP {sheet_name}: too few frames ({len(files)})")
        return {}
    imgs = [np.asarray(Image.open(f).convert("RGB"), dtype=np.float32) for f in files]
    # Focus on content below toolbar + favorites bar (y >= 86) so chrome tint fades don't count as card motion
    diffs = [0.0]
    for i in range(1, len(imgs)):
        diffs.append(float(np.mean(np.abs(imgs[i][86:] - imgs[i - 1][86:]))))

    active = [i for i, d in enumerate(diffs) if d > 0.35]
    if not active:
        print(f"CLIP {sheet_name}: NO MOTION DETECTED (max diff={max(diffs):.2f})")
        return {"frames": len(files), "active_count": 0}

    i0, i1 = active[0], active[-1]
    t0 = times[i0] if i0 < len(times) else i0 / 120.0
    t1 = times[i1] if i1 < len(times) else i1 / 120.0
    dur_ms = (t1 - t0) * 1000.0
    # Compute distance to final settled frame
    final_img = imgs[-1][86:]
    start_img = imgs[max(0, i0 - 1)][86:]
    total_l1 = max(1e-3, float(np.mean(np.abs(final_img - start_img))))
    de_list = [float(np.mean(np.abs(imgs[i][86:] - final_img))) for i in range(i0, i1 + 1)]
    # Tail crawl: how many active frames sit below 8% remaining distance before the final frame?
    tail_crawl = sum(1 for d in de_list[:-1] if d / total_l1 < 0.08)
    # Final snap: diff on the very last active frame vs previous active frame
    last_jump = diffs[i1]
    max_diff = max(diffs[i0 : i1 + 1])

    # Build 12-panel (6x2) contact sheet evenly spanning [i0-1 .. i1+1]
    lo = max(0, i0 - 1)
    hi = min(len(files) - 1, i1 + 1)
    idxs = [int(round(lo + (hi - lo) * k / 11.0)) for k in range(12)]
    pw = 240
    h0, w0, _ = imgs[0].shape
    ph = int(round(pw * h0 / w0))
    sheet = Image.new("RGB", (pw * 6, ph * 2), (20, 20, 20))
    draw = ImageDraw.Draw(sheet)
    for k, fi in enumerate(idxs):
        tile = Image.fromarray(imgs[fi].astype(np.uint8)).resize((pw, ph), Image.Resampling.LANCZOS)
        r, c = divmod(k, 6)
        sheet.paste(tile, (c * pw, r * ph))
        rel_ms = ((times[fi] if fi < len(times) else fi / 120.0) - t0) * 1000.0
        lbl = f"#{fi} {rel_ms:+.0f}ms d={diffs[fi]:.1f}"
        draw.rectangle([c * pw, r * ph, c * pw + 150, r * ph + 15], fill=(0, 0, 0))
        draw.text((c * pw + 3, r * ph + 2), lbl, fill=(255, 255, 255))
    sheet_path = os.path.join(OUT_DIR, f"sheet_{sheet_name}.png")
    sheet.save(sheet_path)
    res = {
        "span_frames": i1 - i0 + 1,
        "dur_ms": round(dur_ms, 1),
        "tail_crawl_frames": tail_crawl,
        "last_frame_jump": round(last_jump, 2),
        "max_diff": round(max_diff, 2),
        "sheet": sheet_path,
    }
    print(f"CLIP {sheet_name}: {json.dumps(res)}", flush=True)
    return res


def launch_isolated():
    subprocess.run(["rm", "-rf", PROFILE_DIR])
    os.makedirs(PROFILE_DIR, exist_ok=True)
    env = os.environ.copy()
    env["SAFARIUM_USER_DATA_DIR"] = PROFILE_DIR
    env["SAFARIUM_FREEZE_DEBUG"] = "1"
    env["SAFARIUM_SCROLL_DEBUG"] = "1"
    env["SAFARIUM_DEBUG_OVERVIEW"] = "1"
    log_f = open(os.path.join(OUT_DIR, "safarium.log"), "w")
    proc = subprocess.Popen(
        [os.path.join(APP_PATH, "Contents/MacOS/Safarium")],
        env=env,
        stdout=log_f,
        stderr=log_f,
    )
    for _ in range(60):
        time.sleep(0.25)
        wid, wf = get_win(proc.pid)
        if wid:
            return proc, log_f
    raise RuntimeError("Isolated Safarium window did not appear")


def dump_tabs():
    try:
        os.remove("/tmp/safarium-debug-state.json")
    except FileNotFoundError:
        pass
    post_note("SafariumDebugDumpState")
    for _ in range(30):
        time.sleep(0.05)
        if os.path.exists("/tmp/safarium-debug-state.json"):
            try:
                with open("/tmp/safarium-debug-state.json") as f:
                    return json.load(f).get("tabs", [])
            except Exception:
                pass
    return []


def main():
    proc, log_f = launch_isolated()
    pid = proc.pid
    try:
        print(f"Launched isolated Safarium PID={pid}, HTTP={BASE}", flush=True)
        # Wait until main window + initial tabs are fully ready
        for _ in range(30):
            if dump_tabs():
                break
            time.sleep(0.15)
        post_note("SafariumDebugOrderWindow", "front")
        time.sleep(0.3)
        run_cmd([AX, "setframe", str(pid), "120", "100", "1200", "800"])
        time.sleep(0.35)

        # Create 3 fresh tabs for this run (matched strictly by BASE port so any restored tabs are ignored cleanly)
        time.sleep(0.8)
        post_note("SafariumDebugNewTab")
        time.sleep(0.45)
        post_note("SafariumDebugNavigate", f"{BASE}/reddit")
        time.sleep(1.0)
        post_note("SafariumDebugNewTab")
        time.sleep(0.45)
        post_note("SafariumDebugNavigate", f"{BASE}/youtube")
        time.sleep(1.2)
        post_note("SafariumDebugNewTab")
        time.sleep(0.45)
        post_note("SafariumDebugNavigate", f"{BASE}/dark")
        time.sleep(1.0)

        tabs = dump_tabs()
        idx_reddit = next((i for i, t in enumerate(tabs) if f"{BASE}/reddit" in (t.get("url") or "")), 0)
        idx_yt = next((i for i, t in enumerate(tabs) if f"{BASE}/youtube" in (t.get("url") or "")), 1)
        idx_dark = next((i for i, t in enumerate(tabs) if f"{BASE}/dark" in (t.get("url") or "")), 2)
        print(f"Tabs: count={len(tabs)} reddit={idx_reddit} yt={idx_yt} dark={idx_dark} urls={[t.get('url') for t in tabs]}", flush=True)

        # Switch back to Reddit so YouTube & Dark are INACTIVE background tabs
        post_note("SafariumDebugSelectTab", str(idx_reddit))
        time.sleep(0.8)

        # 1. Normal 1200x800 enter & exit (active tab)
        d1 = record_clip(pid, "01_open_1200", 0.7, lambda: post_note("SafariumDebugToggleTabOverview"))
        analyze_and_sheet(d1, "01_open_1200")
        time.sleep(0.25)
        snap_window(pid, "settled_1200")
        d2 = record_clip(pid, "02_close_active_1200", 0.7, lambda: post_note("SafariumDebugToggleTabOverview"))
        analyze_and_sheet(d2, "02_close_active_1200")
        time.sleep(0.4)

        # 2. User's EXACT repro: resize window from 1200x800 -> 820x900 while YouTube is background!
        run_cmd([AX, "setframe", str(pid), "120", "80", "820", "900"])
        time.sleep(0.4)
        d3 = record_clip(pid, "03_open_resized_820", 0.7, lambda: post_note("SafariumDebugToggleTabOverview"))
        analyze_and_sheet(d3, "03_open_resized_820")
        # Wait only 250 ms (proving live CALayerHost mirror updates IMMEDIATELY, not late!)
        time.sleep(0.25)
        snap_window(pid, "settled_resized_820")

        # Click/select YouTube card (INACTIVE resized responsive tab!) from overview
        d4 = record_clip(pid, "04_exit_inactive_820", 0.8, lambda: post_note("SafariumDebugOverviewSelectTab", str(idx_yt)))
        analyze_and_sheet(d4, "04_exit_inactive_820")
        time.sleep(0.4)
        snap_window(pid, "landed_yt_820")

        # 3. Window resize WHILE Tab Overview is open (820x900 -> 1240x780) + LIVE DOM update WHILE open!
        post_note("SafariumDebugSelectTab", str(idx_reddit))
        time.sleep(0.5)
        post_note("SafariumDebugToggleTabOverview")
        time.sleep(0.35)
        run_cmd([AX, "setframe", str(pid), "120", "100", "1240", "780"])
        time.sleep(0.30)  # only 300ms — live CALayerHost should already be 3-column 1240px!
        snap_window(pid, "settled_live_resize_1240")

        # Live DOM update WHILE Tab Overview is STILL OPEN (YouTube V1 -> UPDATED V2 red/yellow)!
        import urllib.request
        urllib.request.urlopen(f"{BASE}/bump").read()
        time.sleep(0.65)  # page polls every 400ms -> should appear LIVE on card immediately!
        snap_window(pid, "settled_live_dom_v2")

        d5 = record_clip(pid, "05_exit_after_live_resize", 0.8, lambda: post_note("SafariumDebugOverviewSelectTab", str(idx_yt)))
        analyze_and_sheet(d5, "05_exit_after_live_resize")
        time.sleep(0.4)

        # 4. Exit into Dark tab (light->dark inactive switch)
        post_note("SafariumDebugSelectTab", str(idx_reddit))
        time.sleep(0.4)
        post_note("SafariumDebugToggleTabOverview")
        time.sleep(0.35)
        d6 = record_clip(pid, "06_exit_to_dark", 0.8, lambda: post_note("SafariumDebugOverviewSelectTab", str(idx_dark)))
        analyze_and_sheet(d6, "06_exit_to_dark")
        time.sleep(0.4)

        # 5. Trackpad pinch open & close test
        d7 = record_clip(pid, "07_pinch_open", 0.9, lambda: post_note("SafariumDebugPinch", "-0.65 0.25"))
        analyze_and_sheet(d7, "07_pinch_open")
        time.sleep(0.4)
        d8 = record_clip(pid, "08_pinch_close", 0.9, lambda: post_note("SafariumDebugPinch", "0.65 0.25"))
        analyze_and_sheet(d8, "08_pinch_close")
        time.sleep(0.3)

        post_note("SafariumDebugOrderWindow", "back")
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
        log_f.close()
        httpd.shutdown()


if __name__ == "__main__":
    main()
