#!/usr/bin/env python3
"""Exercise the packaged Windows browser with an isolated loopback page."""

import contextlib
import http.server
import json
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request
import uuid


READY_TITLE = "Safarium renderer ready"


class SmokePage(http.server.BaseHTTPRequestHandler):
    def do_GET(self) -> None:
        body = b'''<!doctype html><title>Pending</title>
        <body>Renderer smoke test<script>
        requestAnimationFrame(() => requestAnimationFrame(() => {
            document.title = 'Safarium renderer ready';
        }));
        </script></body>'''
        self.send_response(200)
        self.send_header("Content-Type", "text/html; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *_args: object) -> None:
        pass


def wait_for_renderer(profile: pathlib.Path, url: str, process: subprocess.Popen) -> None:
    deadline = time.monotonic() + 90
    port_file = profile / "ProfileCPP/DevToolsActivePort"
    while time.monotonic() < deadline:
        if process.poll() is not None:
            raise RuntimeError(f"Browser exited with code {process.returncode}")
        try:
            port = int(port_file.read_text().splitlines()[0])
            with urllib.request.urlopen(f"http://127.0.0.1:{port}/json/list", timeout=2) as response:
                pages = json.load(response)
            if any(page.get("url") == url and page.get("title") == READY_TITLE for page in pages):
                return
        except (OSError, ValueError, IndexError, urllib.error.URLError):
            pass
        time.sleep(1)
    raise RuntimeError("The browser did not render the loopback page within 90 seconds")


@contextlib.contextmanager
def application_directory():
    # Inherit the ordinary Program Files ACL, including sandboxed app access.
    installation = pathlib.Path(os.environ["ProgramFiles"]) / f"SafariumSmoke-{uuid.uuid4().hex}"
    installation.mkdir()
    try:
        yield installation
    finally:
        shutil.rmtree(installation)


def main() -> None:
    source = pathlib.Path(sys.argv[1]).resolve()
    with application_directory() as installation, tempfile.TemporaryDirectory(prefix="SafariumSmokeProfile-") as temporary:
        target = installation / "Safarium"
        profile = pathlib.Path(temporary)
        shutil.copytree(source, target, ignore=shutil.ignore_patterns("*.pdb", "*.lib", "*.exp", "*Tests.exe"))
        with http.server.ThreadingHTTPServer(("127.0.0.1", 0), SmokePage) as server:
            thread = threading.Thread(target=server.serve_forever, daemon=True)
            thread.start()
            url = f"http://127.0.0.1:{server.server_port}/"
            (profile / "settings-cpp.json").write_text(json.dumps({
                "newWindowsOpenWith": "Homepage",
                "homepage": url,
                "restoreSessionOnLaunch": False,
            }), encoding="utf-8")
            env = dict(os.environ, SAFARIUM_PROFILE_DIR=str(profile))
            log = profile / "cef.log"
            command = [str(target / "Safarium.exe"), "--remote-debugging-port=0",
                       "--remote-debugging-address=127.0.0.1"]
            if os.environ.get("SAFARIUM_SMOKE_STDERR") == "1":
                command.append("--enable-logging=stderr")
                with log.open("wb") as output:
                    process = subprocess.Popen(command, cwd=target, env=env,
                                               stdout=output, stderr=output)
            else:
                command.extend(["--enable-logging", f"--log-file={log}"])
                process = subprocess.Popen(command, cwd=target, env=env)
            try:
                wait_for_renderer(profile, url, process)
                print("The native browser loaded the loopback page and executed JavaScript.")
            except RuntimeError:
                with contextlib.suppress(OSError):
                    for line in log.read_text(errors="replace").splitlines():
                        if "Safarium renderer terminated" in line or "Sandbox cannot access executable" in line or "FATAL:" in line:
                            print(line)
                raise
            finally:
                if process.poll() is None:
                    subprocess.run(["taskkill", "/PID", str(process.pid), "/T", "/F"],
                                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=False)
                    process.wait(timeout=20)
                server.shutdown()
                thread.join(timeout=5)


if __name__ == "__main__":
    main()
