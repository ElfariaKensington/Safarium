"""Packaged browser smoke test. Only --background runs without posting a desktop alert."""

import json
import os
from pathlib import Path
import subprocess
import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from tempfile import TemporaryDirectory
from threading import Thread
import time
import uuid


class Page(BaseHTTPRequestHandler):
    def do_GET(self):
        if self.path in ("/rendered?active", "/rendered?secondary"):
            self.server.renders.append(self.path)
            self.send_response(204)
            self.end_headers()
            return
        if self.path.partition("?")[0] != "/status":
            self.send_error(404)
            return
        self.server.paths.append(self.path)
        # The site's touch-icon lookup can read the HTML without navigating.
        if self.headers.get("Sec-Fetch-Dest") == "document":
            self.server.documents.append(self.path)
        body = b"<!doctype html><title>Notification test</title><p>Ready</p>"
        if self.path == "/status?active":
            body += b"<script>fetch('/rendered?active')</script>"
        if self.path == "/status?secondary":
            body += b"<script>fetch('/rendered?secondary')</script>"
        if self.server.clock:
            body = b"""<!doctype html><title>Clock test</title><span id="clock"></span>
                <script>
                function tick() {
                    const now = new Date();
                    document.getElementById('clock').innerText =
                        [now.getHours(), now.getMinutes(), now.getSeconds()]
                        .map(n => String(n).padStart(2, '0')).join(':');
                }
                tick(); setInterval(tick, 200);
                </script>"""
        self.send_response(200)
        self.send_header("Cache-Control", "no-store")
        self.send_header("Content-Type", "text/html")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *args):
        pass


def stop_browser(app):
    if app.poll() is None:
        app.terminate()
        try:
            app.wait(timeout=15)
        except subprocess.TimeoutExpired:
            app.kill()
            app.wait()
            raise


def check_background(browser, profile, server, task):
    """Use a nonmatching recurring condition. No permission dialog or desktop post is needed."""
    start = time.time() - 978307200
    url = task["url"]
    active = url + "?active"
    records = [dict(task, id=str(uuid.uuid4()), url=url + "?" + query,
                    summary="Background " + query, prompt='Notify me when "Sold" appears',
                    schedule={"unit": "Minutes", "interval": 5, "hour": 0, "minute": 0},
                    scheduleStart=start - 300, nextCheck=start - 1,
                    condition={"operation": "contains", "text": "Sold"})
               for query in ("item=a", "item=a&utm_source=legacy", "item=b")]
    tasks = profile / "NotifyMe.json"
    tasks.write_text(json.dumps(records), encoding="utf-8")
    groups = profile / "tab-groups-cpp.json"
    groups.write_text(json.dumps({"activeIndex": 1, "groups": [
        {"id": "default", "name": "Default", "selectedIdx": 0, "tabs": [{"url": url + "?hidden"}]},
        {"id": "test", "name": "Saved Tabs", "selectedIdx": 0, "tabs": [{"url": active}]}
    ]}), encoding="utf-8")
    # Simulate a quit between saving a deleted group and updating the window list.
    windows = profile / "session-windows-cpp.json"
    windows.write_text(json.dumps([{"profileId": "personal", "groupId": "removed",
        "tabs": [{"url": url + "?deleted"}], "ungrouped": {"tabs": [{"url": url + "?secondary"}]}
    }]), encoding="utf-8")
    (profile / "settings-cpp.json").write_text('{"restoreSessionOnLaunch":true}', encoding="utf-8")
    env = dict(os.environ, SAFARIUM_PROFILE_DIR=str(profile), SAFARIUM_NOTIFY_DEBUG="1",
               HOME=str(profile), CFFIXED_USER_HOME=str(profile))
    service_log = profile / "Logs" / "NotifyMe.log"
    log = profile / "native-stderr.log"
    for launch in (1, 2):
        with log.open("ab") as stderr:
            app = subprocess.Popen([browser], env=env, stderr=stderr, stdout=subprocess.DEVNULL)
            try:
                deadline = time.monotonic() + 45
                while time.monotonic() < deadline and app.poll() is None:
                    saved = json.loads(tasks.read_text(encoding="utf-8"))
                    if (all(server.renders.count("/rendered?" + name) >= launch for name in ("active", "secondary"))
                            and sum(bool(t.get("previousDigest")) for t in saved) == 2):
                        break
                    time.sleep(0.2)
                else:
                    raise SystemExit(f"Launch {launch}: no live page or completed checks, reads={server.paths}")
                if launch == 2:
                    time.sleep(2)  # An incorrectly reactivated duplicate would be immediately due.
                if app.poll() is not None:
                    raise SystemExit(f"Launch {launch}: browser exited unexpectedly ({app.returncode})")
            finally:
                stop_browser(app)
        if app.returncode != 0:
            raise SystemExit(f"Launch {launch}: quit failed ({app.returncode})")
        saved = {item["id"]: item for item in json.loads(tasks.read_text(encoding="utf-8"))}
        for i, record in enumerate(records):
            row = saved.get(record["id"], {})
            if (len(saved) != 3 or row.get("active") != (i != 1) or row.get("wasMatching") is not False or
                    bool(row.get("previousDigest")) != (i != 1) or (row.get("nextCheck", 0) > start) != (i != 1)):
                raise SystemExit(f"Launch {launch}: unexpected reminder state for {record['summary']}")
        session = json.loads(groups.read_text(encoding="utf-8"))
        if (session["activeIndex"] != 1 or session["groups"][1]["tabs"][0]["url"] != active or
                session["groups"][0]["tabs"][0]["url"] != url + "?hidden"):
            raise SystemExit(f"Launch {launch}: lost saved tabs or active group")
        secondary = json.loads(windows.read_text(encoding="utf-8"))
        if (len(secondary) != 1 or "groupId" in secondary[0] or len(secondary[0]["tabs"]) != 1 or
                secondary[0]["tabs"][0]["url"] != url + "?secondary"):
            raise SystemExit(f"Launch {launch}: lost secondary window or reopened deleted group")
        output = (service_log if service_log.exists() else log).read_text(encoding="utf-8", errors="replace")
        expected = ["/status?active", "/status?secondary"] * launch + ["/status?item=a", "/status?item=b"]
        if (sorted(server.documents) != sorted(expected) or set(server.paths) != set(expected) or
                len(server.renders) != 2 * launch or "deliver:" in output or
                output.count("notify=false matching=false sent=false") != 2):
            raise SystemExit(f"Launch {launch}: unexpected reads={server.paths}, documents={server.documents} or check log")
        print(f"Launch {launch}: both windows restored, two checks total, duplicate dormant, clean quit")


def check(browser, profile, server):
    now = time.time()
    cf_now = now - 978307200
    task = {
        "id": str(uuid.uuid4()), "summary": "Safarium Notify Me test — Ready",
        "url": f"http://127.0.0.1:{server.server_port}/status",
        "prompt": 'Notify me when "Ready" appears', "active": True, "createdAt": now - 120,
        "schedule": {"unit": "Minutes", "interval": 5, "hour": 0, "minute": 0,
                     "onceAt": cf_now + 3},
        "scheduleStart": cf_now - 120, "nextCheck": cf_now + 3,
        "previousDigest": "", "wasMatching": False,
        "target": {"selector": ":root", "tag": "html", "context": ""},
        "condition": {"operation": "contains", "text": "Ready"},
    }
    tasks = profile / "NotifyMe.json"
    if server.background:
        return check_background(browser, profile, server, task)
    alerts = [task]
    if server.clock:
        # Reopen two old alerts, one saved at :53, whose next checks used
        # to queue behind a nonmatching clock until the minute had passed.
        minute = (int(now) // 60 + 1) * 60
        alerts = []
        for seconds, offset in [(17, 3600), (53, 0)]:
            target = time.strftime("%H:%M", time.localtime(minute + offset))
            start = minute - 60 + seconds
            # Give each clock its own page. Reopening two reminders on the
            # same page would only schedule the first active one.
            alerts.append(dict(task, id=str(uuid.uuid4()), createdAt=start,
                url=f"{task['url']}?clock={seconds}",
                summary=f"Safarium clock test — {target}", prompt=f"time in page hitting {target}",
                schedule={"unit": "Minutes", "interval": 1, "hour": 0, "minute": 0},
                scheduleStart=start - 978307200, nextCheck=start - 978307200 + 60,
                target={"selector": "#clock", "tag": "span", "context": ""},
                condition={"operation": "contains", "text": target + ":"}))
    tasks.write_text(json.dumps(alerts), encoding="utf-8")
    (profile / "settings-cpp.json").write_text('{"restoreSessionOnLaunch":false}', encoding="utf-8")
    env = dict(os.environ, SAFARIUM_PROFILE_DIR=str(profile), SAFARIUM_NOTIFY_DEBUG="1")
    log = profile / "native-stderr.log"
    with log.open("wb") as stderr:
        app = subprocess.Popen([browser], env=env, stderr=stderr, stdout=subprocess.DEVNULL)
        try:
            output = ""
            deadline = time.monotonic() + (minute - now + 45 if server.clock else 40)
            marker = "[repeating]:" if server.clock else "[once]:"
            while time.monotonic() < deadline and app.poll() is None:
                time.sleep(0.25)
                service_log = profile / "Logs" / "NotifyMe.log"
                source = service_log if service_log.exists() else log
                output = source.read_text(encoding="utf-8", errors="replace")
                if output.count(marker) >= len(alerts):
                    time.sleep(4)
                    break
            print("HTTP reads", len(server.paths))
            for line in output.splitlines():
                if "deliver" in line or marker in line:
                    print(line)
            saved = json.loads(tasks.read_text(encoding="utf-8"))
            if server.clock:
                if (len(server.paths) < 2 or len(saved) != 2 or saved[0]["wasMatching"] or
                        not saved[1]["wasMatching"] or output.count("deliver: notification posted") != 1 or
                        alerts[1]["summary"] + " [repeating]: notify=true matching=true sent=true" not in output):
                    raise SystemExit("No confirmed clock notification during the target minute")
                return
            if (not server.paths or output.count("deliver: notification posted") != 1 or
                    "notify=true matching=true sent=true" not in output or
                    saved != []):
                raise SystemExit("No confirmed native post and one-off removal")
        finally:
            stop_browser(app)


if __name__ == "__main__":
    if len(sys.argv) < 2 or sys.argv[2:] not in ([], ["--clock"], ["--background"]):
        raise SystemExit("Usage: notify_native.py <path to packaged browser executable> [--clock | --background]")
    with TemporaryDirectory(prefix="SafariumNative-") as folder:
        with ThreadingHTTPServer(("127.0.0.1", 0), Page) as server:
            server.clock = "--clock" in sys.argv[2:]
            server.background = "--background" in sys.argv[2:]
            server.paths = []
            server.documents = []
            server.renders = []
            worker = Thread(target=server.serve_forever, daemon=True)
            worker.start()
            try:
                check(Path(sys.argv[1]).resolve(strict=True), Path(folder), server)
            finally:
                server.shutdown()
                worker.join()
