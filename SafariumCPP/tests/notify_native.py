"""Opt-in smoke test. Runs the packaged browser and posts one real desktop alert."""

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
        if self.path != "/status":
            self.send_error(404)
            return
        self.server.reads += 1
        body = b"<!doctype html><title>Notification test</title><p>Ready</p>"
        self.send_response(200)
        self.send_header("Content-Type", "text/html")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *args):
        pass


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
    tasks.write_text(json.dumps([task]), encoding="utf-8")
    (profile / "settings-cpp.json").write_text('{"restoreSessionOnLaunch":false}', encoding="utf-8")
    env = dict(os.environ, SAFARIUM_PROFILE_DIR=str(profile), SAFARIUM_NOTIFY_DEBUG="1")
    log = profile / "native-stderr.log"
    with log.open("wb") as stderr:
        app = subprocess.Popen([browser], env=env, stderr=stderr, stdout=subprocess.DEVNULL)
        try:
            output = ""
            deadline = time.monotonic() + 40
            while time.monotonic() < deadline and app.poll() is None:
                time.sleep(0.25)
                service_log = profile / "Logs" / "NotifyMe.log"
                source = service_log if service_log.exists() else log
                output = source.read_text(encoding="utf-8", errors="replace")
                if "[once]:" in output:
                    time.sleep(4)
                    break
            print("HTTP reads", server.reads)
            for line in output.splitlines():
                if "deliver" in line or "[once]:" in line:
                    print(line)
            if (not server.reads or output.count("deliver: notification posted") != 1 or
                    "notify=true matching=true sent=true" not in output or
                    json.loads(tasks.read_text(encoding="utf-8")) != []):
                raise SystemExit("No confirmed native post and one-off removal")
        finally:
            if app.poll() is None:
                app.terminate()
                app.wait(timeout=10)


if __name__ == "__main__":
    if len(sys.argv) != 2:
        raise SystemExit("Usage: notify_native.py <path to packaged browser executable>")
    with TemporaryDirectory(prefix="SafariumNative-") as folder:
        with ThreadingHTTPServer(("127.0.0.1", 0), Page) as server:
            server.reads = 0
            worker = Thread(target=server.serve_forever, daemon=True)
            worker.start()
            try:
                check(Path(sys.argv[1]).resolve(strict=True), Path(folder), server)
            finally:
                server.shutdown()
                worker.join()
