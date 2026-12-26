"""Launch the live Notify Me test against a process-local HTTP fixture."""

from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from tempfile import TemporaryDirectory
from threading import Thread
import os
import json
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


class Handler(BaseHTTPRequestHandler):
    def log_message(self, *_args):
        pass

    def do_GET(self):
        if self.path == "/app-link":
            self.send_response(302)
            self.send_header("Location", "fixture-app://connector/oauth_callback?state=return-marker%2B1&scope=a%20b#done")
            self.end_headers()
            return
        if self.path == "/redirect":
            self.send_response(302)
            self.send_header("Location", "/attachment")
            self.end_headers()
            return
        if self.path in ("/attachment", "/second"):
            name = self.path[1:] + ".bin"
            self.send_response(200)
            self.send_header("Content-Disposition", f'attachment; filename="{name}"')
            self.send_header("Content-Type", "application/octet-stream")
            self.send_header("Content-Length", str(64 * 16384))
            self.end_headers()
            for i in range(64):
                self.wfile.write(bytes([i]) * 16384)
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
        if "read-only website notification" in instruction:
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
        self.wfile.write(payload)


def main(command):
    if not command:
        raise SystemExit("Usage: notify_loopback.py <live-test-command> [args...]")
    with TemporaryDirectory(prefix="SafariumNotify-") as profile:
        with ThreadingHTTPServer(("127.0.0.1", 0), Handler) as server:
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
                return subprocess.run(command, env=env, check=False).returncode
            finally:
                server.shutdown()
                thread.join()


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
