// node drive.mjs <appPid> <winidBin> <case> [case...]  — fires each gauntlet case in the test instance (CDP :9222)
// with a real user gesture and reports: result, app alive, new crash reports, renderer health, app windows.
import { execFileSync } from 'node:child_process';
import { readdirSync } from 'node:fs';
import { homedir } from 'node:os';
const [,, pid, winidBin, ...names] = process.argv;
const ORIGIN = 'http://localhost:8770';
const crashDir = homedir() + '/Library/Logs/DiagnosticReports';
const crashes = () => readdirSync(crashDir).filter(f => f.startsWith('Safarium')).length;
const alive = () => { try { process.kill(+pid, 0); return true; } catch { return false; } };
const windows = () => { try { return execFileSync(winidBin, [pid]).toString().trim().split('\n').filter(Boolean); } catch { return ['?']; } };
const sleep = ms => new Promise(r => setTimeout(r, ms));
async function target() {
  const list = await (await fetch('http://localhost:9222/json')).json();
  return list.find(t => t.type === 'page' && t.url.includes('/gauntlet.html')) || list.find(t => t.type === 'page');
}
function session(t) {
  const ws = new WebSocket(t.webSocketDebuggerUrl); let id = 0; const pend = {};
  ws.onmessage = m => { const d = JSON.parse(m.data); if (d.id && pend[d.id]) { pend[d.id](d); delete pend[d.id]; } };
  const send = (method, params = {}, ms = 9000) => new Promise(r => { const i = ++id; pend[i] = r; ws.send(JSON.stringify({ id: i, method, params })); setTimeout(() => { if (pend[i]) { delete pend[i]; r({ timeout: true }); } }, ms); });
  return new Promise(r => ws.onopen = () => r({ send, close: () => ws.close() }));
}
for (const name of names) {
  const before = crashes();
  const out = { case: name };
  try {
    let s = await session(await target());
    await s.send('Page.navigate', { url: `${ORIGIN}/gauntlet.html?c=${name}` });
    for (let i = 0; i < 40; i++) { await sleep(150); const r = await s.send('Runtime.evaluate', { expression: 'document.title', returnByValue: true }, 2000); if (r.result?.result?.value === 'GAUNTLET:ready') break; }
    const r = await s.send('Runtime.evaluate', { expression: `run(${JSON.stringify(name)})`, awaitPromise: true, returnByValue: true, userGesture: true }, 7000);
    out.result = r.timeout ? 'NO-REPLY(renderer blocked?)' : (r.result?.result?.value ?? r.result?.exceptionDetails?.text ?? JSON.stringify(r.error || r.result).slice(0, 120));
    await sleep(1200);
    const h = await s.send('Runtime.evaluate', { expression: '1+1', returnByValue: true }, 3000);
    out.renderer = h.timeout ? 'BLOCKED' : (h.result?.result?.value === 2 ? 'ok' : 'gone');
    s.close();
  } catch (e) { out.error = String(e).slice(0, 120); }
  out.appAlive = alive();
  out.newCrash = crashes() - before;
  out.windows = windows();
  console.log(JSON.stringify(out));
  if (!out.appAlive) break;
}
process.exit(0);
