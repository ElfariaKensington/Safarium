#!/usr/bin/env python3
"""Exercise the packaged Windows browser with an isolated loopback page."""

import contextlib
import ctypes
from ctypes import wintypes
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
SCROLL_TITLE = "Safarium scroll ready"
FULLSCREEN_TITLE = "Safarium video fullscreen"
FULLSCREEN_EXIT_TITLE = "Safarium video fullscreen exited"


class SmokePage(http.server.BaseHTTPRequestHandler):
    def do_GET(self) -> None:
        body = b'''<!doctype html><title>Pending</title>
        <body tabindex="-1" style="min-height:2400px">Renderer smoke test
        <video id="video" muted playsinline style="width:64px;height:36px;position:fixed;bottom:0;left:0"></video>
        <script>
        let fullscreenSeen = false;
        let fractionalWheelSeen = false;
        function reportScroll() {
            if (scrollY > 0 && fractionalWheelSeen && !fullscreenSeen) document.title = "Safarium scroll ready";
        }
        addEventListener("wheel", event => {
            if (event.deltaMode === 0 && Math.abs(event.deltaY - Math.round(event.deltaY)) > 0.01)
                fractionalWheelSeen = true;
            reportScroll();
        }, {passive: true});
        addEventListener("scroll", reportScroll);
        document.body.focus({preventScroll: true});
        document.addEventListener("keydown", event => {
            if (event.key.toLowerCase() === "f") {
                document.getElementById("video").requestFullscreen().catch(error => {
                    document.title = "Safarium fullscreen failed: " + error.name;
                });
            }
        });
        document.addEventListener("fullscreenchange", () => {
            fullscreenSeen = true;
            document.title = document.fullscreenElement ? "Safarium video fullscreen" : "Safarium video fullscreen exited";
        });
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


def wait_for_renderer(profile: pathlib.Path, url: str, process: subprocess.Popen, title: str = READY_TITLE) -> None:
    deadline = time.monotonic() + 90
    port_file = profile / "ProfileCPP/DevToolsActivePort"
    observed_title = ""
    while time.monotonic() < deadline:
        if process.poll() is not None:
            raise RuntimeError(f"Browser exited with code {process.returncode}")
        try:
            port = int(port_file.read_text().splitlines()[0])
            with urllib.request.urlopen(f"http://127.0.0.1:{port}/json/list", timeout=2) as response:
                pages = json.load(response)
            for page in pages:
                if page.get("url") == url:
                    observed_title = page.get("title", "")
                    if observed_title == title:
                        return
                    if observed_title.startswith("Safarium fullscreen failed:"):
                        raise RuntimeError(observed_title)
        except (OSError, ValueError, IndexError, urllib.error.URLError):
            pass
        time.sleep(1)
    raise RuntimeError(f"The browser did not reach {title} within 90 seconds (last title: {observed_title})")


def find_native_window(process: subprocess.Popen):
    user32 = ctypes.WinDLL("user32", use_last_error=True)
    callback_type = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)
    windows = []

    @callback_type
    def find_window(hwnd, _):
        owner = wintypes.DWORD()
        user32.GetWindowThreadProcessId(hwnd, ctypes.byref(owner))
        if owner.value == process.pid and user32.IsWindowVisible(hwnd):
            windows.append(hwnd)
        return True

    user32.EnumWindows.argtypes = [callback_type, wintypes.LPARAM]
    user32.GetWindowThreadProcessId.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.DWORD)]
    user32.IsWindowVisible.argtypes = [wintypes.HWND]
    user32.GetClientRect.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.RECT)]
    user32.GetWindowRect.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.RECT)]
    user32.ClientToScreen.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.POINT)]
    user32.PostMessageW.argtypes = [wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM]
    deadline = time.monotonic() + 10
    while not windows and time.monotonic() < deadline:
        user32.EnumWindows(find_window, 0)
        if not windows:
            time.sleep(.2)
    if not windows:
        raise RuntimeError("The browser window did not become available for the scroll test")
    return user32, windows[0]


def test_wheel(user32, window) -> None:
    rect = wintypes.RECT()
    user32.GetClientRect(window, ctypes.byref(rect))
    center = wintypes.POINT(rect.right // 2, rect.bottom // 2)
    user32.ClientToScreen(window, ctypes.byref(center))
    position = (center.x & 0xffff) | ((center.y & 0xffff) << 16)
    for _ in range(8):
        # Win32 converts -13/120 of a wheel step into -4 1/3 logical pixels.
        if not user32.PostMessageW(window, 0x020a, (-13 & 0xffff) << 16, position):
            raise RuntimeError("Failed to send a fractional wheel event")
        time.sleep(.025)


def test_fullscreen(user32, window, profile: pathlib.Path, url: str, process: subprocess.Popen) -> None:
    original = wintypes.RECT()
    if not user32.GetWindowRect(window, ctypes.byref(original)):
        raise RuntimeError("Failed to read the initial browser window geometry")
    # The windowless renderer receives keyboard input without requiring the
    # CI window to claim foreground mouse capture.
    if not user32.PostMessageW(window, 0x0100, 0x46, 0x00210001):
        raise RuntimeError("Failed to send F to the video fullscreen test page")
    user32.PostMessageW(window, 0x0101, 0x46, 0xc0210001)
    wait_for_renderer(profile, url, process, FULLSCREEN_TITLE)
    if not user32.PostMessageW(window, 0x0100, 0x1b, 1):
        raise RuntimeError("Failed to send Escape to the fullscreen window")
    user32.PostMessageW(window, 0x0101, 0x1b, 0xc0000001)
    wait_for_renderer(profile, url, process, FULLSCREEN_EXIT_TITLE)
    deadline = time.monotonic() + 10
    restored = wintypes.RECT()
    while time.monotonic() < deadline:
        if user32.GetWindowRect(window, ctypes.byref(restored)):
            if all(abs(getattr(restored, edge) - getattr(original, edge)) <= 2
                   for edge in ("left", "top", "right", "bottom")):
                return
        time.sleep(0.1)
    raise RuntimeError("The browser document exited fullscreen but the native window did not restore")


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
                user32, window = find_native_window(process)
                test_wheel(user32, window)
                wait_for_renderer(profile, url, process, SCROLL_TITLE)
                print("The native window preserved subpixel wheel deltas and scrolled web content.")
                test_fullscreen(user32, window, profile, url, process)
                print("The native window entered video fullscreen and restored the document on Escape.")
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
