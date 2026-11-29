#!/usr/bin/env python3
"""Local FedCM relying party + identity provider (same origin) that drives Chromium all the way to
the accounts dialog (IdentityDialogController::ShowAccountsDialog), plus a target=_blank link page.

usage: python3 -I scripts/fedcm-test/server.py [port]   (default 80: the FedCM well-known file is
fetched from http://localhost/.well-known/web-identity, port-less; macOS lets users bind 80)
"""
import json
import struct
import sys
import zlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 80
ORIGIN = "http://localhost" + ("" if PORT == 80 else f":{PORT}")


def png(rgb=(26, 115, 232), size=32):
    raw = b"".join(b"\x00" + bytes(rgb) * size for _ in range(size))
    def chunk(tag, data):
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", size, size, 8, 2, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b""))


PNG = png()

RP_PAGE = """<!doctype html><meta charset=utf-8><title>FEDCM:pending</title>
<pre id=out></pre>
<a id=blank href="/target.html?n=1" target="_blank"
   style="display:block;width:300px;height:80px;position:absolute;left:20px;top:200px;background:#cde">open blank</a>
<script>
const out = document.getElementById('out');
const log = s => { out.textContent += s + '\\n'; };
const avail = typeof IdentityCredential !== 'undefined';
log('typeof IdentityCredential = ' + typeof IdentityCredential);
if (!avail) { document.title = 'FEDCM:unavailable'; }
else if (!location.search.includes('nofedcm')) {
  navigator.credentials.get({identity: {providers: [{configURL: location.origin + '/fedcm/config.json',
                                                     clientId: 'rp1', nonce: 'n1'}]}, mediation: 'optional'})
    .then(c => { document.title = 'FEDCM:resolved'; log('resolved ' + (c && c.token)); })
    .catch(e => { document.title = 'FEDCM:rejected:' + e.name; log('rejected ' + e.name + ' ' + e.message); });
}
</script>"""

TARGET_PAGE = """<!doctype html><meta charset=utf-8><title>TARGET</title><h1>target</h1>
<script>window.__vis=[document.visibilityState];
document.addEventListener('visibilitychange',()=>window.__vis.push(document.visibilityState));</script>"""


def routes():
    return {
        "/.well-known/web-identity": ("json", {"provider_urls": [ORIGIN + "/fedcm/config.json"],
                                               "accounts_endpoint": "/fedcm/accounts", "login_url": "/fedcm/login"}),
        "/fedcm/config.json": ("json", {"accounts_endpoint": "/fedcm/accounts",
                                        "client_metadata_endpoint": "/fedcm/client_metadata",
                                        "id_assertion_endpoint": "/fedcm/assertion", "login_url": "/fedcm/login",
                                        "branding": {"background_color": "#1a73e8", "color": "#ffffff",
                                                     "icons": [{"url": ORIGIN + "/fedcm/icon.png", "size": 32}]}}),
        "/fedcm/accounts": ("json", {"accounts": [{"id": "u1", "given_name": "Test", "name": "Test User",
                                                   "email": "test@example.test",
                                                   "picture": ORIGIN + "/fedcm/avatar.png", "approved_clients": []}]}),
        "/fedcm/client_metadata": ("json", {"privacy_policy_url": ORIGIN + "/pp", "terms_of_service_url": ORIGIN + "/tos"}),
        "/fedcm/avatar.png": ("png", PNG),
        "/fedcm/icon.png": ("png", PNG),
        "/fedcm/login": ("html", "<!doctype html><title>login</title>login"),
        "/": ("html", RP_PAGE),
        "/rp.html": ("html", RP_PAGE),
        "/target.html": ("html", TARGET_PAGE),
        "/opener.html": ("html", "<!doctype html><title>OPENER:waiting</title>"
                         "<button id=b style='position:absolute;left:20px;top:200px;width:300px;height:80px'"
                         " onclick=\"window.__p=window.open('/popup.html','sxp','width=480,height=560')\">open popup</button>"
                         "<script>addEventListener('message',e=>{document.title='OPENER:'+e.data});</script>"),
        "/popup.html": ("html", "<!doctype html><title>POPUP</title>popup"
                        "<script>window.opener&&window.opener.postMessage('got-opener:'+innerWidth+'x'+innerHeight,'*');"
                        "setTimeout(()=>window.close(),1500)</script>"),
        "/dark.html": ("html", "<!doctype html><title>DARK</title><body style='margin:0;background:#111;color:#eee;height:3000px'>dark page"),
    }


class Handler(BaseHTTPRequestHandler):
    def _send(self, kind, body, extra=None):
        data = {"json": lambda b: json.dumps(b).encode(), "png": lambda b: b, "html": lambda b: b.encode()}[kind](body)
        ctype = {"json": "application/json", "png": "image/png", "html": "text/html; charset=utf-8"}[kind]
        self.send_response(200)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Set-Login", "logged-in")
        self.send_header("Cache-Control", "no-store")
        for k, v in (extra or {}).items():
            self.send_header(k, v)
        self.end_headers()
        self.wfile.write(data)

    def do_GET(self):
        path = self.path.split("?", 1)[0]
        print(f"GET {self.path} dest={self.headers.get('Sec-Fetch-Dest')}", flush=True)
        r = routes().get(path)
        if not r:
            self.send_error(404)
            return
        self._send(*r)

    def do_POST(self):
        print(f"POST {self.path} dest={self.headers.get('Sec-Fetch-Dest')}", flush=True)
        origin = self.headers.get("Origin") or ORIGIN
        self._send("json", {"token": "tok"}, {"Access-Control-Allow-Origin": origin,
                                              "Access-Control-Allow-Credentials": "true"})

    def log_message(self, *a):
        pass


if __name__ == "__main__":
    print(f"serving {ORIGIN}", flush=True)
    ThreadingHTTPServer(("127.0.0.1", PORT), Handler).serve_forever()
