// macOS, Node 22+. Real-app fullscreen enter/exit, mouse-position, keyboard,
// Shadow DOM, OOPIF iframe, and player-type regression matrix using CDP.
// Usage: node scripts/fullscreen/verify_matrix.mjs [path/to/Safarium.app]
import { spawn } from 'node:child_process';
import { once } from 'node:events';
import { mkdtempSync, rmSync, writeFileSync } from 'node:fs';
import http from 'node:http';
import { tmpdir } from 'node:os';
import { resolve } from 'node:path';
import { setTimeout as sleep } from 'node:timers/promises';

const app = resolve(process.argv[2] ?? 'SafariumCPP/build/Safarium.app');
const dir = mkdtempSync(resolve(tmpdir(), 'safarium-fs-matrix-'));
const onlyFilter = process.env.FS_MATRIX_ONLY ? new RegExp(process.env.FS_MATRIX_ONLY, 'i') : null;

function startServer(host, handler) {
    return new Promise((res) => {
        const srv = http.createServer(handler);
        srv.listen(0, host, () => res({ srv, port: srv.address().port, url: `http://${host}:${srv.address().port}` }));
    });
}

const mainHtml = (crossOriginUrl) => `<!doctype html>
<html>
<head>
<meta charset="utf-8">
<title>FS Matrix</title>
<style>
  html, body { margin: 0; padding: 0; background: #141820; color: #fff; font: 14px -apple-system, sans-serif; }
  section { padding: 12px; border-bottom: 1px solid #333; }
  video { background: #103050; }
  #bare, #ctrl, #feed-vid { width: 320px; height: 180px; display: block; }
  #custom { position: relative; width: 360px; height: 202px; background: #000; }
  #custom video { width: 100%; height: 100%; display: block; }
  #custom .bar { display: none; position: fixed; left: 0; right: 0; bottom: 0; height: 48px; background: rgba(0,0,0,.75); align-items: center; justify-content: space-between; padding: 0 12px; box-sizing: border-box; }
  #custom:fullscreen .bar { display: flex; }
  #custom .exit-btn { width: 90px; height: 32px; background: #2563eb; color: #fff; border: 0; cursor: pointer; }
  #custom .scrub { flex: 1; height: 24px; margin: 0 12px; background: #444; }
  #nonvideo { width: 260px; height: 160px; background: #2a3441; padding: 12px; }
  #nonvideo:fullscreen { width: 100vw; height: 100vh; display: flex; flex-direction: column; justify-content: flex-end; }
  #tiny-bg { width: 120px; height: 68px; }
  #feed-spacer { height: 2600px; }
  #oopif { width: 360px; height: 210px; border: 2px solid #555; }
</style>
</head>
<body>
<section>
  <button id="btn-custom">Custom FS</button>
  <button id="btn-bare">Bare Video FS</button>
  <button id="btn-ctrl">Controls Video FS</button>
  <button id="btn-shadow-open">Shadow Open FS</button>
  <button id="btn-shadow-closed">Shadow Closed FS</button>
  <button id="btn-nonvideo">NonVideo FS</button>
  <button id="btn-doc">Doc FS</button>
  <button id="btn-reject">Reject FS</button>
  <button id="btn-feed">Feed FS</button>
</section>
<section>
  <div id="custom">
    <video id="custom-vid" muted autoplay playsinline></video>
    <div class="bar" id="fs-bar">
      <button class="exit-btn" id="fs-left">Left</button>
      <div class="scrub" id="fs-scrub"></div>
      <button class="exit-btn" id="fs-exit">Exit FS</button>
    </div>
  </div>
</section>
<section>
  <video id="bare" muted autoplay playsinline></video>
  <video id="ctrl" controls muted autoplay playsinline></video>
  <video id="tiny-bg" muted autoplay playsinline></video>
</section>
<section>
  <div id="shadow-open-host"></div>
  <div id="shadow-closed-host"></div>
</section>
<section>
  <div id="nonvideo">Non-video fullscreen<br><button id="nv-exit">NV Exit</button></div>
</section>
<section>
  <iframe id="oopif" src="${crossOriginUrl}/iframe" allow="fullscreen"></iframe>
</section>
<div id="feed-spacer"></div>
<section><video id="feed-vid" muted autoplay playsinline></video></section>
<div style="height:800px"></div>
<script>
const canvas = document.createElement('canvas');
canvas.width = 320; canvas.height = 180;
const ctx = canvas.getContext('2d');
let tick = 0;
setInterval(() => {
  tick++;
  ctx.fillStyle = tick % 2 ? '#144672' : '#1b5588';
  ctx.fillRect(0, 0, 320, 180);
}, 50);
const stream = canvas.captureStream(20);
for (const v of document.querySelectorAll('video')) { v.srcObject = stream; v.play().catch(() => {}); }
const openSR = document.getElementById('shadow-open-host').attachShadow({ mode: 'open' });
const openVid = document.createElement('video');
openVid.muted = true; openVid.autoplay = true; openVid.playsInline = true; openVid.controls = true;
openVid.style.cssText = 'width:260px;height:146px;display:block;';
openVid.srcObject = stream; openSR.appendChild(openVid);
const closedSR = document.getElementById('shadow-closed-host').attachShadow({ mode: 'closed' });
const closedVid = document.createElement('video');
closedVid.muted = true; closedVid.autoplay = true; closedVid.playsInline = true;
closedVid.style.cssText = 'width:260px;height:146px;display:block;';
closedVid.srcObject = stream; closedSR.appendChild(closedVid);
window.__openVid = openVid;
window.__closedVid = closedVid;
window.__openShadowHasStyle = () => !!openSR.getElementById('__sx_vp_shadow_host_style__');
window.__closedShadowHasStyle = () => !!closedSR.getElementById('__sx_vp_shadow_host_style__');
window.__events = { lastMove: null, lastDown: null, lastUp: null, clicks: [], errors: [] };
window.addEventListener('mousemove', e => { window.__events.lastMove = { x: e.clientX, y: e.clientY }; }, true);
window.addEventListener('mousedown', e => { window.__events.lastDown = { x: e.clientX, y: e.clientY, shift: e.shiftKey }; }, true);
window.addEventListener('mouseup', e => { window.__events.lastUp = { x: e.clientX, y: e.clientY }; }, true);
document.getElementById('fs-exit').onclick = () => { window.__events.clicks.push('fs-exit'); document.exitFullscreen().catch(() => {}); };
document.getElementById('nv-exit').onclick = () => { window.__events.clicks.push('nv-exit'); document.exitFullscreen().catch(() => {}); };
document.getElementById('btn-custom').onclick = () => document.getElementById('custom').requestFullscreen();
document.getElementById('btn-bare').onclick = () => document.getElementById('bare').requestFullscreen();
document.getElementById('btn-ctrl').onclick = () => document.getElementById('ctrl').requestFullscreen();
document.getElementById('btn-shadow-open').onclick = () => openVid.requestFullscreen();
document.getElementById('btn-shadow-closed').onclick = () => closedVid.requestFullscreen();
document.getElementById('btn-nonvideo').onclick = () => document.getElementById('nonvideo').requestFullscreen();
document.getElementById('btn-doc').onclick = () => document.documentElement.requestFullscreen();
document.getElementById('btn-reject').onclick = () => document.createElement('div').requestFullscreen().catch(err => window.__events.errors.push('reject:' + err.name));
document.getElementById('btn-feed').onclick = () => document.getElementById('feed-vid').requestFullscreen();
window.__reset = () => { window.__events = { lastMove: null, lastDown: null, lastUp: null, clicks: [], errors: [] }; };
</script>
</body>
</html>`;

const iframeHtml = `<!doctype html><html><body><video id="v" muted autoplay playsinline></video></body></html>`;

const crossSrv = await startServer('localhost', (req, res) => {
    res.writeHead(200, { 'Content-Type': 'text/html; charset=utf-8' });
    res.end(iframeHtml);
});
const mainSrv = await startServer('127.0.0.1', (req, res) => {
    res.writeHead(200, { 'Content-Type': 'text/html; charset=utf-8' });
    res.end(mainHtml(crossSrv.url));
});

writeFileSync(resolve(dir, 'settings-cpp.json'), JSON.stringify({
    newWindowsOpenWith: 'Homepage', homepage: mainSrv.url, restoreSessionOnLaunch: false,
}));

const child = spawn(resolve(app, 'Contents/MacOS/Safarium'), ['--remote-debugging-port=0'], {
    env: { ...process.env, SAFARIUM_PROFILE_DIR: dir, SAFARIUM_FS_DEBUG: '1' },
    stdio: ['ignore', 'ignore', 'pipe'],
});
let log = '', ws;
child.stderr.on('data', d => log += d);
const closed = once(child, 'close');

const results = [];
function record(name, ok, detail) {
    results.push({ name, ok, detail });
    console.log(`${ok ? 'PASS' : 'FAIL'} | ${name}${detail ? ' | ' + detail : ''}`);
}

async function until(label, check, ms = 10000) {
    const deadline = Date.now() + ms;
    while (Date.now() < deadline && child.exitCode === null) {
        const val = await check();
        if (val) return val;
        await sleep(60);
    }
    throw Error(label + ' timed out');
}

try {
    const target = await until('CDP target', async () => {
        const port = log.match(/DevTools listening on ws:\/\/127\.0\.0\.1:(\d+)/)?.[1];
        if (!port) return;
        const pages = await (await fetch('http://127.0.0.1:' + port + '/json')).json();
        return pages.find(p => p.url.startsWith(mainSrv.url));
    }, 15000);

    ws = new WebSocket(target.webSocketDebuggerUrl);
    await once(ws, 'open', { signal: AbortSignal.timeout(5000) });
    let nextId = 0;
    async function cdp(method, params) {
        const id = ++nextId;
        ws.send(JSON.stringify({ id, method, params }));
        const signal = AbortSignal.timeout(8000);
        for (;;) {
            const [ev] = await once(ws, 'message', { signal });
            const msg = JSON.parse(ev.data);
            if (msg.id !== id) continue;
            if (msg.error) throw Error(msg.error.message);
            return msg.result;
        }
    }
    async function evalJS(expression, userGesture = false) {
        const { result, exceptionDetails } = await cdp('Runtime.evaluate', { expression, returnByValue: true, awaitPromise: true, userGesture });
        if (exceptionDetails) throw Error(exceptionDetails.text);
        return result.value;
    }
    async function clickDom(selector) {
        await evalJS(`document.querySelector(${JSON.stringify(selector)}).click()`, true);
    }
    async function sendKey(key, code, vk, nkc) {
        for (const type of ['rawKeyDown', 'keyUp'])
            await cdp('Input.dispatchKeyEvent', { type, key, code, windowsVirtualKeyCode: vk, nativeVirtualKeyCode: nkc });
    }
    async function waitFs(expected, ms = 8000) {
        return until(`fs=${expected}`, async () => {
            const s = await evalJS(`({ fs: !!(document.fullscreenElement || document.webkitFullscreenElement), w: innerWidth, h: innerHeight })`);
            if (s.fs !== expected) return false;
            if (expected && !log.includes('finalizeEnterIfReady')) return false;
            if (!expected && !log.includes('finalizeExitIfReady')) return false;
            return s;
        }, ms);
    }
    async function runCase(name, fn) {
        if (onlyFilter && !onlyFilter.test(name)) return;
        try {
            await fn();
        } catch (err) {
            record(name, false, err.message);
            log = '';
            await evalJS(`document.fullscreenElement && document.exitFullscreen().catch(()=>{})`).catch(() => {});
            await sleep(600);
        }
    }

    await until('Video ready', async () => await evalJS(`(() => { const v = document.getElementById('custom-vid'); return !!(v && v.readyState >= 2); })()`), 10000);
    await sleep(400);

    await runCase('custom-player-mouse-and-exit-button', async () => {
        log = '';
        await evalJS('window.__reset()');
        await clickDom('#btn-custom');
        const fs = await waitFs(true);
        await sleep(250);
        const probes = [
            [120, 80],
            [Math.round(fs.w / 2), Math.round(fs.h / 2)],
            [Math.round(fs.w / 2), Math.round(fs.h - 24)],
            [Math.round(fs.w / 2), Math.round(fs.h - 6)],
        ];
        const errs = [];
        for (const [x, y] of probes) {
            await evalJS('window.__reset()');
            await cdp('Input.dispatchMouseEvent', { type: 'mouseMoved', x, y });
            await sleep(40);
            const mv = await evalJS('window.__events.lastMove');
            if (!mv || Math.abs(mv.x - x) > 2 || Math.abs(mv.y - y) > 2) {
                errs.push(`move exp=${x},${y} got=${mv ? `${mv.x},${mv.y}` : 'null'}`);
            }
        }
        const ex = await evalJS(`(() => { const r = document.getElementById('fs-exit').getBoundingClientRect(); return { x: r.left + r.width/2, y: r.top + r.height/2 }; })()`);
        log = '';
        await cdp('Input.dispatchMouseEvent', { type: 'mousePressed', x: ex.x, y: ex.y, button: 'left', clickCount: 1 });
        await cdp('Input.dispatchMouseEvent', { type: 'mouseReleased', x: ex.x, y: ex.y, button: 'left', clickCount: 1 });
        await waitFs(false);
        const clicked = await evalJS(`window.__events.clicks.includes('fs-exit')`);
        if (!clicked) errs.push('exit-button-missed');
        record('custom-player-mouse-and-exit-button', errs.length === 0, errs.join('; ') || `${fs.w}x${fs.h} exact`);
    });

    await runCase('bare-video-enter-exit', async () => {
        log = '';
        await clickDom('#btn-bare');
        await waitFs(true);
        log = '';
        await sendKey('Escape', 'Escape', 27, 53);
        await waitFs(false);
        record('bare-video-enter-exit', true, 'ok');
    });

    await runCase('controls-video-hud', async () => {
        log = '';
        await clickDom('#btn-ctrl');
        await waitFs(true);
        const hasHost = await evalJS(`!!(document.fullscreenElement && document.fullscreenElement.hasAttribute('data-sx-vp-host'))`);
        log = '';
        await sendKey('Escape', 'Escape', 27, 53);
        await waitFs(false);
        record('controls-video-hud', hasHost, `host=${hasHost}`);
    });

    await runCase('shadow-open-and-closed-video', async () => {
        for (const id of ['#btn-shadow-open', '#btn-shadow-closed']) {
            log = '';
            await clickDom(id);
            await waitFs(true);
            log = '';
            await sendKey('Escape', 'Escape', 27, 53);
            await waitFs(false);
        }
        const okOpen = await evalJS('window.__openShadowHasStyle()');
        const okClosed = await evalJS('window.__closedShadowHasStyle()');
        record('shadow-open-and-closed-video', okOpen && okClosed, `openStyle=${okOpen} closedStyle=${okClosed}`);
    });

    await runCase('nonvideo-element-fs', async () => {
        log = '';
        await clickDom('#btn-nonvideo');
        await waitFs(true);
        const ex = await evalJS(`(() => { const r = document.getElementById('nv-exit').getBoundingClientRect(); return { x: r.left + r.width/2, y: r.top + r.height/2 }; })()`);
        log = '';
        await cdp('Input.dispatchMouseEvent', { type: 'mousePressed', x: ex.x, y: ex.y, button: 'left', clickCount: 1 });
        await cdp('Input.dispatchMouseEvent', { type: 'mouseReleased', x: ex.x, y: ex.y, button: 'left', clickCount: 1 });
        await waitFs(false);
        const clicked = await evalJS(`window.__events.clicks.includes('nv-exit')`);
        record('nonvideo-element-fs', clicked, `clicked=${clicked}`);
    });

    await runCase('document-element-fs', async () => {
        log = '';
        await clickDom('#btn-doc');
        await waitFs(true);
        log = '';
        await sendKey('Escape', 'Escape', 27, 53);
        await waitFs(false);
        record('document-element-fs', true, 'ok');
    });

    await runCase('scrolled-feed-preserve-scroll', async () => {
        await evalJS(`document.getElementById('feed-vid').scrollIntoView({ behavior: 'instant', block: 'center' })`);
        await sleep(150);
        const preY = await evalJS('window.scrollY');
        log = '';
        await evalJS(`document.getElementById('feed-vid').requestFullscreen()`, true);
        await waitFs(true);
        log = '';
        await sendKey('Escape', 'Escape', 27, 53);
        await waitFs(false);
        await sleep(300);
        const postY = await evalJS('window.scrollY');
        record('scrolled-feed-preserve-scroll', Math.abs(postY - preY) <= 10, `pre=${Math.round(preY)} post=${Math.round(postY)}`);
        await evalJS('window.scrollTo({ top: 0, behavior: "instant" })');
    });

    await runCase('rejected-request-no-freeze', async () => {
        log = '';
        await evalJS('window.__reset()');
        await clickDom('#btn-reject');
        await sleep(200);
        const errs = await evalJS('window.__events.errors');
        record('rejected-request-no-freeze', errs.some(e => e.startsWith('reject:')), JSON.stringify(errs));
    });

    await runCase('rapid-exit-reenter', async () => {
        log = '';
        await clickDom('#btn-custom');
        await waitFs(true);
        await sendKey('Escape', 'Escape', 27, 53);
        await sleep(150);
        await evalJS(`document.getElementById('custom').requestFullscreen().catch(()=>{})`, true);
        await sleep(900);
        await evalJS(`document.fullscreenElement && document.exitFullscreen().catch(()=>{})`);
        await sleep(600);
        const finalFs = await evalJS('!!document.fullscreenElement');
        record('rapid-exit-reenter', !finalFs, `finalFs=${finalFs}`);
    });

    const failed = results.filter(r => !r.ok);
    console.log(`\nSummary: ${results.length - failed.length}/${results.length} passed`);
    if (failed.length) process.exitCode = 1;
} finally {
    ws?.close();
    child.kill();
    await closed;
    crossSrv.srv.close();
    mainSrv.srv.close();
    rmSync(dir, { recursive: true, force: true });
}
