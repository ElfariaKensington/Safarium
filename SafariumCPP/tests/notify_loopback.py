"""Launch the live Notify Me test against a process-local HTTP fixture."""

from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from tempfile import TemporaryDirectory
from threading import Thread
import os
import json
import struct
import zlib
import subprocess
import sys
import time


PAGE = b'''<!doctype html>
<html lang="en">
<head><title>Local test</title></head>
<body><main><h1>Store</h1><p id="price">Price: $79.00</p><span id="clock">10:16:53</span></main>
<script>
if (location.search.startsWith("?lang=")) {
    document.documentElement.lang = new URLSearchParams(location.search).get("lang");
    document.title = "Language " + document.documentElement.lang;
}
if (location.search === "?clock=live") {
    const tick = () => document.getElementById("clock").textContent =
        "10:17:" + String(new Date().getSeconds()).padStart(2, "0");
    tick();
    setInterval(tick, 100);
}
</script></body>
</html>'''


READER_PAGE = b"""<!doctype html><html style="overflow-y:auto!important">
<title>Local article</title>
<style>
body {background:#214088}
article p, article h1 {color:blue!important;font-size:11px!important}
button {display:none!important}
</style>
<nav>Outside the story</nav><article>
<h1>Exploring a tide pool</h1>
<p>At low tide the water draws back, leaving pools in the rocks. A careful
observer can see small fish sheltering under the seaweed. On the next tide
these pools will be connected to the ocean once again.</p>
<h2>Where to look</h2>
<p>We watched the water move over the rocks. As the waves came in, the
reflections changed and it became easier to see below the surface.</p>
<ol><li><span>1</span><strong>Look closely</strong></li><li>Leave the shells in place</li></ol>
<div class="promo-redeem"><a href="/promo">Extra action</a></div>
<details open><summary><strong>Field notes</strong><span><script>(() => {
  window.SML && SML.load(["widget"], "en-US", "auto");
})();</script><span hidden>Hidden content</span></span></summary>
<p>A crab hid beneath the rocks.</p><pre><code>const count = 2;</code><script>void "widget"</script></pre></details>
<p>Our last stop was a sheltered pool by the sand. We returned along the
beach just as the first waves reached the edge of the trail.</p>
<p hidden>Hidden content</p>
</article></html>"""


def favicon_png(color):
    def chunk(tag, data):
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data))

    rows = bytearray()
    for y in range(32):
        rows.append(0)
        for x in range(32):
            rows.extend(bytes((*color, 255)) if 6 <= x < 26 and 6 <= y < 26 else bytes(4))
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", 32, 32, 8, 6, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b""))


class Handler(BaseHTTPRequestHandler):
    def log_message(self, *_args):
        pass

    def do_GET(self):
        if self.path.startswith("/icon-"):
            colors = {"red": (244, 26, 28), "blue": (19, 40, 246), "ink": (25, 26, 27)}
            key = self.path[6:].split(".")[0]
            if key not in colors:
                self.send_error(404)
                return
            png = self.path.endswith(".png")
            body = favicon_png(colors[key]) if png else (
                f'<title>{key}</title><link rel="apple-touch-icon" href="/icon-ink.png">'
                f'<link rel="icon" sizes="32x32" href="/icon-{key}.png"><p>Local test</p>').encode()
            self.send_response(200)
            self.send_header("Content-Type", "image/png" if png else "text/html")
            self.end_headers()
            self.wfile.write(body)
            return
        if self.path in ("/reader", "/reader-error"):
            self.send_response(200 if self.path == "/reader" else 404)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Content-Length", str(len(READER_PAGE)))
            self.send_header("Content-Security-Policy", "default-src 'none'; style-src 'unsafe-inline'; font-src data:")
            self.end_headers()
            self.wfile.write(READER_PAGE)
            return
        if self.path == "/crowded-clock":
            rows = "".join(f"<p>Time result {i} discusses time zones and world time information in detail.</p>"
                           for i in range(95))
            body = (f"<!doctype html><title>Time Search</title><main>{rows}"
                    f"<section><div>16:07:50</div><span>Wednesday, 30 December 2026</span></section></main>").encode()
            self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        if self.path == "/app-link":
            self.send_response(302)
            self.send_header("Location", "fixture-app://connector/oauth_callback?state=return-marker%2B1&scope=a%20b#done")
            self.end_headers()
            return
        if self.path in ("/redirect", "/via-redirect", "/blocked-redirect"):
            self.send_response(302)
            if self.path == "/blocked-redirect":
                self.server.blocked_redirect = True
                location = f"http://localhost:{self.server.server_port}/preflight"
            else:
                location = "/redirect" if self.path == "/via-redirect" else "/attachment"
            self.send_header("Location", location)
            self.end_headers()
            return
        if self.path == "/preflight":
            self.server.unapproved_request = True
        if self.path in ("/attachment", "/second", "/preflight", "/named", "/blank", "/direct"):
            self.send_response(200)
            if self.path == "/named":
                self.server.named_requests += 1
                self.send_header("Content-Type", "text/plain")
                self.send_header("Cache-Control", "no-store")
            else:
                name = self.path[1:] + ".bin"
                self.send_header("Content-Disposition", f'attachment; filename="{name}"')
                self.send_header("Content-Type", "application/octet-stream")
            self.send_header("Content-Length", str(64 * 16384))
            self.end_headers()
            for i in range(64):
                try:
                    self.wfile.write(bytes([i]) * 16384)
                except (BrokenPipeError, ConnectionResetError):
                    # The consent check can decline the attachment at its headers.
                    if self.path == "/attachment":
                        self.server.canceled_bytes.append(i * 16384)
                    elif self.path == "/blank":
                        self.server.blank_bytes.append(i * 16384)
                    return
                # Exercise a paused and resumed transfer with a quiet server.
                time.sleep(4 if i == 15 and self.path == "/second" else 0.035)
            return
        if self.path.partition("?")[0] != "/index.html":
            self.send_error(404)
            return
        self.send_response(200)
        self.send_header("Content-Type", "text/html; charset=utf-8")
        self.send_header("Content-Length", str(len(PAGE)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(PAGE)

    def do_POST(self):
        if self.path != "/v1/chat/completions":
            self.send_error(404)
            return
        length = int(self.headers.get("Content-Length", "0"))
        if length <= 0 or length > 60000:
            self.send_error(400)
            return
        request = json.loads(self.rfile.read(length))
        messages = request.get("messages", [])
        instruction = messages[0]["content"]
        data = json.loads(messages[-1]["content"])
        if "article" in data:
            article = data["article"]
            if (set(data) != {"article", "title"} or data["title"] != "Exploring a tide pool"
                    or "low tide" not in article or "Outside the story" in article or "widget" in article
                    or "Hidden content" in article or "Extra action" in article or "<strong>" in article):
                self.server.reader_failed = True
                self.send_error(400)
                return
            self.server.reader_requests += 1
            number = self.server.reader_requests
            if number == 1:
                self.send_error(400)
                return
            if number in (2, 4):
                time.sleep(1.5)
            result = {"summary": "The tide receded. <b>Text only</b>" if number == 3 else "Old result"}
        elif "read-only website notification" in instruction:
            elements = data["elements"]
            if data["request"] == "Automatic fixture":
                price = next(x for x in elements if "Price" in x["text"])
                result = {"mode": "automatic", "elementID": price["id"],
                          "summary": "Alert when price goes below 50.",
                          "condition": {"operation": "below", "number": 50}}
            elif data["request"] == "Missing fixture":
                result = {"mode": "missing"}
            else:
                evidence = -1 if data["request"] == "Unknown element fixture" else elements[0]["id"]
                result = {"mode": "review", "evidenceIDs": [evidence],
                          "summary": "Notify when the local store listing is appealing."}
        elif "Verify the user's alert" in instruction:
            elements = data["elements"]
            if data["request"] == "time showing 16:06 or above":
                clock = next((x for x in elements if "16:07:50" in x["text"]), None)
                result = ({"status": "met", "evidence": [{"id": clock["id"], "quote": "16:07:50"}]}
                          if clock else {"status": "unknown"})
            else:
                item = next(x for x in elements if "Price" in x["text"])
                quote = "Invented quote" if data["request"] == "Bad quote fixture" else "Price"
                status = "unmet" if data["request"] == "Unmet fixture" else "met"
                result = {"status": status, "evidence": [{"id": item["id"], "quote": quote}]}
        elif data.get("description") == "Malformed fixture":
            result = {"unsupported": "Fixture unavailable"}
        else:
            result = {"name": "Reviewed fixture", "summary": "A local stylesheet.",
                      "sites": ["example.test"],
                      "files": {"manifest.json": json.dumps({"manifest_version": 3, "name": "Reviewed fixture",
                          "version": "1.0", "action": {"default_popup": "popup.html"}}),
                          "popup.html": "<!doctype html><title>Fixture</title><p>Fixture</p>"}}
        payload = json.dumps({"choices": [{"finish_reason": "stop", "message": {"content": json.dumps(result)}}]}).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(payload)))
        self.end_headers()
        try:
            self.wfile.write(payload)
        except (BrokenPipeError, ConnectionResetError):
            pass  # Reader canceled an in-flight completion.


def main(command):
    if not command:
        raise SystemExit("Usage: notify_loopback.py <live-test-command> [args...]")
    with TemporaryDirectory(prefix="SafariumNotify-") as profile:
        # CEF canonicalizes its cache root. Use the same spelling for child
        # profiles when the system temporary directory is a symlink.
        profile = os.path.realpath(profile)
        with ThreadingHTTPServer(("127.0.0.1", 0), Handler) as server:
            server.unapproved_request = False
            server.blocked_redirect = False
            server.named_requests = 0
            server.canceled_bytes = []
            server.blank_bytes = []
            server.reader_requests = 0
            server.reader_failed = False
            thread = Thread(target=server.serve_forever, daemon=True)
            thread.start()
            try:
                env = dict(os.environ, SAFARIUM_PROFILE_DIR=profile,
                           SAFARIUM_FIXTURE_URL=f"http://127.0.0.1:{server.server_port}/index.html")
                if env.get("SAFARIUM_TEST_EXTENSIONS_ONLY"):
                    env["SAFARIUM_EXTENSION_FIXTURE"] = env.pop("SAFARIUM_FIXTURE_URL")
                if env.get("SAFARIUM_TEST_PROFILE_DATA"):
                    # Keep the origin and disposable profile stable across real CEF shutdowns.
                    env["SAFARIUM_TEST_PROFILE_DATA"] = profile
                    for phase in ("seed", "clear", "verify", "reopen"):
                        env["SAFARIUM_TEST_PROFILE_PHASE"] = phase
                        result = subprocess.run(command, env=env, check=False)
                        if result.returncode:
                            return result.returncode
                    return 0
                result = subprocess.run(command, env=env, check=False).returncode
                if not result and env.get("SAFARIUM_TEST_READER_ONLY"):
                    if server.reader_failed or server.reader_requests != 4:
                        raise SystemExit(f"Unexpected Reader payload or request count: {server.reader_requests}")
                if not result and env.get("SAFARIUM_TEST_DOWNLOAD_SAVE_AS"):
                    if not server.blocked_redirect or server.unapproved_request:
                        raise SystemExit("Failed to exercise a redirect to a blocked download destination")
                elif not result and env.get("SAFARIUM_TEST_DOWNLOAD_NAME"):
                    if server.unapproved_request or server.named_requests != 2:
                        raise SystemExit("Unexpected network request count for renderer downloads")
                elif not result and env.get("SAFARIUM_TEST_DOWNLOADS_ONLY"):
                    print("Bytes sent before attachment rejection:", server.canceled_bytes)
                    if server.unapproved_request:
                        raise SystemExit("Renderer download reached the server without permission")
                    if not server.blank_bytes or max(server.blank_bytes) >= 32 * 16384:
                        raise SystemExit("Blank-page attachment was not rejected at its headers")
                    if len(server.canceled_bytes) < 2 or max(server.canceled_bytes) >= 32 * 16384:
                        raise SystemExit("Pending permission allowed a transfer")
                return result
            finally:
                server.shutdown()
                thread.join()


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
