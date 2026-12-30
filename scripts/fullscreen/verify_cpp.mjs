// macOS, Node 22+. Run with the desktop unlocked and leave the test window in front.
// node scripts/fullscreen/verify_cpp.mjs [path/to/Safarium.app]
import { execFileSync, spawn } from 'node:child_process';
import { once } from 'node:events';
import { mkdtempSync, rmSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { resolve } from 'node:path';
import { setTimeout as sleep } from 'node:timers/promises';
import { fileURLToPath, pathToFileURL } from 'node:url';

const app = resolve(process.argv[2] ?? 'SafariumCPP/build/Safarium.app');
const dir = mkdtempSync(resolve(tmpdir(), 'safarium-video-'));
const page = resolve(dir, 'fullscreen.html');
const sendKey = resolve(dir, 'hidkey');
writeFileSync(page, `<!doctype html><title>Video fullscreen</title>
<style>
body{margin:0}button{width:220px;height:60px}video{display:block;width:480px}
#player:fullscreen video{width:100%;height:100%;object-fit:contain}
video.returning{position:fixed;inset:0;width:100vw;height:100vh;object-fit:cover}
</style>
<button id="go">Fullscreen</button><div id="player"><video muted autoplay playsinline></video></div>
<script>
const video = document.querySelector('video'), canvas = document.createElement('canvas');
const ctx = canvas.getContext('2d');
setInterval(() => {
    ctx.fillStyle = '#144672'; ctx.fillRect(0,0,300,150);
    ctx.fillStyle = 'white'; ctx.fillText(String(performance.now()),80,80);
}, 40);
video.srcObject = canvas.captureStream(25);
// The click case models a player that stays enlarged after the viewport
// has returned to its original width. The F case still restores immediately.
let returnWidth = 0;
function restorePlayer() {
    if (!returnWidth || document.fullscreenElement || innerWidth !== returnWidth) return;
    returnWidth = 0;
    video.classList.add('returning');
    setTimeout(() => video.classList.remove('returning'), 380);
}
document.addEventListener('fullscreenchange', restorePlayer);
addEventListener('resize', restorePlayer);
let failure = '';
function toggle(target) {
    const result = document.fullscreenElement ? document.exitFullscreen() : target.requestFullscreen();
    result.catch(error => failure = error.message);
}
document.querySelector('button').onclick = () => {
    returnWidth = innerWidth;
    toggle(video);
};
onkeydown = e => { if (e.key === 'f') toggle(document.querySelector('#player')); };
</script>`);
const url = pathToFileURL(page).href;
writeFileSync(resolve(dir, 'settings-cpp.json'), JSON.stringify({
    newWindowsOpenWith: 'Homepage', homepage: url, restoreSessionOnLaunch: false,
}));
const child = spawn(resolve(app, 'Contents/MacOS/Safarium'), ['--remote-debugging-port=0'], {
    env: { ...process.env, SAFARIUM_PROFILE_DIR: dir, SAFARIUM_FS_DEBUG: '1' },
    stdio: ['ignore', 'ignore', 'pipe'],
});
let log = '', ws;
child.stderr.on('data', data => log += data);
const closed = once(child, 'close');
async function until(label, check) {
    const deadline = Date.now() + 12000;
    while (Date.now() < deadline && child.exitCode === null) {
        const result = await check();
        if (result) return result;
        await sleep(80);
    }
    throw Error(label + ' timed out\n' + log.slice(-1200));
}

try {
    execFileSync('swiftc', [fileURLToPath(new URL('./hidkey.swift', import.meta.url)), '-o', sendKey]);
    const target = await until('Local test page', async () => {
        const port = log.match(/DevTools listening on ws:\/\/127\.0\.0\.1:(\d+)/)?.[1];
        if (!port) return;
        const pages = await (await fetch('http://127.0.0.1:' + port + '/json')).json();
        return pages.find(p => p.url === url);
    });
    ws = new WebSocket(target.webSocketDebuggerUrl);
    await once(ws, 'open', { signal: AbortSignal.timeout(5000) });
    let id = 0;
    async function call(method, params) {
        ws.send(JSON.stringify({ id: ++id, method, params }));
        const signal = AbortSignal.timeout(5000);
        for (;;) {
            const [event] = await once(ws, 'message', { signal });
            const msg = JSON.parse(event.data);
            if (msg.id !== id) continue;
            if (msg.error) throw Error(msg.error.message);
            return msg.result;
        }
    }
    async function state() {
        const { result } = await call('Runtime.evaluate', {
            expression: '({failure, fs:!!document.fullscreenElement, w:innerWidth, h:innerHeight, time:video.currentTime, player:video.offsetWidth})',
            returnByValue: true,
        });
        if (result.value?.failure) throw Error('Fullscreen request failed: ' + result.value.failure);
        return result.value;
    }
    async function key(key, code, windowsVirtualKeyCode, nativeVirtualKeyCode) {
        for (const type of ['rawKeyDown', 'keyUp'])
            await call('Input.dispatchKeyEvent', { type, key, code, windowsVirtualKeyCode, nativeVirtualKeyCode });
    }
    const initial = await until('Playback', async () => {
        const s = await state();
        return s?.time > 0.2 && s;
    });
    // CDP key events bypass AppKit. Exercise the native dispatch path separately
    // to catch window shortcut filters swallowing the delayed Space transition.
    function nativeKey(code) {
        if (child.exitCode !== null || child.signalCode) throw Error('Test app exited');
        execFileSync(sendKey, [String(code), String(child.pid)]);
    }
    for (const mode of ['click', 'F', 'native F/Escape', 'native F/F']) {
        log = '';
        if (mode === 'click') {
            for (const type of ['mousePressed', 'mouseReleased'])
                await call('Input.dispatchMouseEvent', { type, x: 100, y: 30, button: 'left', clickCount: 1 });
        } else if (mode === 'F') await key('f', 'KeyF', 70, 3);
        else nativeKey(3);
        const full = await until('Native fullscreen', async () => {
            const s = await state();
            return s.fs && log.includes('finalizeEnterIfReady') && log.includes('restored browser focus=1') && s;
        });
        const source = log.match(/launchFullScreenEnter sourceRect=(\{.*?\}\}) winFrame=.*stillCover=1/)?.[1];
        if (!source || !log.includes('enter still -> reveal live video'))
            throw Error('Fullscreen did not animate from the captured player to live video');
        if (mode === 'click') await key('Escape', 'Escape', 27, 53);
        else if (mode === 'F') await key('f', 'KeyF', 70, 3);
        else nativeKey(mode === 'native F/Escape' ? 53 : 3);
        await until('Windowed playback', async () => {
            if (!log.includes('exit placeholder fade')) return false;
            const s = await state();
            if (!log.includes('exit placeholder fade painted=1') || s.player !== initial.player)
                throw Error('Fullscreen exit revealed the page before the windowed player was ready');
            return !s.fs && s.w === initial.w && s.h === initial.h && s.time > full.time && log.includes('finalizeExitIfReady');
        });
        const landing = log.match(/pre-shrink exit from=.* to=(\{.*?\}\})/)?.[1];
        if (source !== landing) throw Error('Expected return to ' + source + ', got ' + landing);
        console.log(mode, 'PASS', initial.w, initial.h, '->', full.w, full.h, '-> windowed');
    }
} finally {
    ws?.close();
    child.kill();
    await closed;
    rmSync(dir, { recursive: true, force: true });
}
