// Safarium smoke sweep driver. Started by run.sh; drives one running app instance over CDP.
// node sweep.mjs --pid <appPid> --out <dir> --sites <file> [--start N] [--port 9222] [--winhelper <bin>] [--only name,name]
// Appends one JSON line per site to <out>/results.jsonl and writes window captures to <out>/shots/.
// Exit 0 = all sites done, 3 = browser process died (resume with --start from <out>/next-index), 2 = CDP unusable.
import { spawnSync } from 'node:child_process';
import fs from 'node:fs';
import path from 'node:path';
import os from 'node:os';

const argv = process.argv.slice(2);
const arg = (k, d) => { const i = argv.indexOf('--' + k); return i >= 0 ? argv[i + 1] : d; };
const PID = +arg('pid');
const OUT = arg('out');
const PORT = +arg('port', 9222);
const START = +arg('start', 0);
const WINHELPER = arg('winhelper');
const ONLY = (arg('only', '') || '').split(',').filter(Boolean);
const HERE = path.dirname(new URL(import.meta.url).pathname);
const LOCAL = 'http://localhost:8765';
const CRASH_DIR = path.join(os.homedir(), 'Library/Logs/DiagnosticReports');
fs.mkdirSync(path.join(OUT, 'shots'), { recursive: true });

const sites = fs.readFileSync(arg('sites'), 'utf8').split('\n').map(l => l.trim())
  .filter(l => l && !l.startsWith('#')).map(l => { const [name, url] = l.split(/\s+/); return { name, url }; });

const sleep = ms => new Promise(r => setTimeout(r, ms));
const alive = () => { try { process.kill(PID, 0); return true; } catch { return false; } };
const log = (...a) => console.log(new Date().toTimeString().slice(0, 8), ...a);
const crashFiles = () => { try { return fs.readdirSync(CRASH_DIR).filter(f => /^Safarium.*\.ips$/.test(f)); } catch { return []; } };

// ---------- CDP (browser endpoint, flattened sessions) ----------
class CDP {
  constructor(ws) {
    this.ws = ws; this.id = 0; this.pending = new Map(); this.handlers = new Set(); this.closed = false;
    ws.onmessage = m => {
      const d = JSON.parse(m.data);
      if (d.id && this.pending.has(d.id)) { const p = this.pending.get(d.id); this.pending.delete(d.id); clearTimeout(p.t); d.error ? p.reject(Object.assign(new Error(d.error.message), { cdp: d.error })) : p.resolve(d.result); }
      else if (d.method) for (const h of this.handlers) { try { h(d); } catch (e) { log('handler error', e.message); } }
    };
    ws.onclose = () => { this.closed = true; for (const p of this.pending.values()) { clearTimeout(p.t); p.reject(new Error('cdp socket closed')); } this.pending.clear(); };
  }
  static async connect(port) {
    const v = await (await fetch(`http://127.0.0.1:${port}/json/version`, { signal: AbortSignal.timeout(5000) })).json();
    const ws = new WebSocket(v.webSocketDebuggerUrl);
    await new Promise((res, rej) => { ws.onopen = res; ws.onerror = () => rej(new Error('ws error')); setTimeout(() => rej(new Error('ws open timeout')), 5000); });
    const c = new CDP(ws); c.version = v; return c;
  }
  send(method, params = {}, sessionId, timeout = 15000) {
    if (this.closed) return Promise.reject(new Error('cdp socket closed'));
    const id = ++this.id;
    return new Promise((resolve, reject) => {
      const t = setTimeout(() => { this.pending.delete(id); reject(new Error(`timeout ${method}`)); }, timeout);
      this.pending.set(id, { resolve, reject, t });
      this.ws.send(JSON.stringify({ id, method, params, ...(sessionId ? { sessionId } : {}) }));
    });
  }
  on(h) { this.handlers.add(h); return () => this.handlers.delete(h); }
  waitFor(pred, timeout) {
    return new Promise(res => { const off = this.on(d => { if (pred(d)) { off(); clearTimeout(t); res(d); } }); const t = setTimeout(() => { off(); res(null); }, timeout); });
  }
}

let cdp, session, targetId;
const targets = new Map();       // targetId -> TargetInfo
const crashedTargets = new Set(); // Target.targetCrashed / Inspector.targetCrashed
// every URL a page target of this instance ever showed: run.sh uses it to recognise the session this instance writes
// into the shared defaults when it quits (and only revert that write)
const SEEN_FILE = path.join(OUT, 'seen-urls.json');
const seenUrls = new Set(fs.existsSync(SEEN_FILE) ? JSON.parse(fs.readFileSync(SEEN_FILE, 'utf8')) : []);
const saveSeen = () => fs.writeFileSync(SEEN_FILE, JSON.stringify([...seenUrls]));
let cur = null;                   // record of the site in progress (event sink)

function wireBrowserEvents() {
  cdp.on(d => {
    const p = d.params || {};
    if (d.method === 'Target.targetCreated' || d.method === 'Target.targetInfoChanged') { targets.set(p.targetInfo.targetId, p.targetInfo); if (p.targetInfo.type === 'page' && p.targetInfo.url) seenUrls.add(p.targetInfo.url); }
    else if (d.method === 'Target.targetDestroyed') { targets.delete(p.targetId); if (cur && p.targetId === targetId) cur.renderer.targetGone = true; }
    else if (d.method === 'Target.targetCrashed') { crashedTargets.add(p.targetId); if (cur && p.targetId === targetId) cur.renderer.crashed = `Target.targetCrashed status=${p.status} code=${p.errorCode}`; }
    if (!cur || d.sessionId !== session) return;
    if (d.method === 'Inspector.targetCrashed') cur.renderer.crashed = cur.renderer.crashed || 'Inspector.targetCrashed';
    else if (d.method === 'Inspector.targetReloadedAfterCrash') cur.renderer.reloadedAfterCrash = true;
    else if (d.method === 'Runtime.consoleAPICalled' && (p.type === 'error' || p.type === 'assert')) {
      const msg = (p.args || []).map(a => a.value ?? a.description ?? a.unserializableValue ?? a.type).join(' ');
      pushMsg(cur.console.errors, msg);
    } else if (d.method === 'Runtime.exceptionThrown') {
      const e = p.exceptionDetails || {};
      pushMsg(cur.console.exceptions, (e.exception?.description || e.text || '').split('\n')[0] + (e.url ? `  @ ${e.url.slice(0, 120)}:${e.lineNumber}` : ''));
    } else if (d.method === 'Log.entryAdded' && p.entry?.level === 'error') {
      pushMsg(cur.console.logErrors, `[${p.entry.source}] ${p.entry.text}` + (p.entry.url ? `  ${p.entry.url.slice(0, 120)}` : ''));
    }
  });
}
function pushMsg(bucket, msg) {
  msg = String(msg).replace(/\s+/g, ' ').trim().slice(0, 300);
  bucket.count = (bucket.count || 0) + 1;
  const hit = bucket.find(x => x.msg === msg);
  if (hit) hit.n++; else if (bucket.length < 25) bucket.push({ msg, n: 1 });
}

const pageTargets = () => [...targets.values()].filter(t => t.type === 'page' && !t.url.startsWith('devtools://'));

async function attach(tid) {
  const { sessionId } = await cdp.send('Target.attachToTarget', { targetId: tid, flatten: true });
  for (const m of ['Page.enable', 'Runtime.enable', 'Log.enable', 'Inspector.enable']) await cdp.send(m, {}, sessionId).catch(() => {});
  await cdp.send('Page.setLifecycleEventsEnabled', { enabled: true }, sessionId).catch(() => {});
  session = sessionId; targetId = tid;
}

async function ensureSession() {
  if (session && targets.has(targetId) && !cdp.closed) return true;
  let pages = pageTargets();
  if (!pages.length) {
    try { await cdp.send('Target.createTarget', { url: 'about:blank' }); await sleep(1500); } catch (e) { log('createTarget failed', e.message); }
    pages = pageTargets();
  }
  if (!pages.length) return false;
  await attach(pages[0].targetId);
  return true;
}

const evalIn = async (expr, sid = session, timeout = 10000) => {
  const r = await cdp.send('Runtime.evaluate', { expression: expr, returnByValue: true, awaitPromise: true }, sid, timeout);
  if (r.exceptionDetails) throw new Error('page eval: ' + (r.exceptionDetails.exception?.description || r.exceptionDetails.text));
  return r.result.value;
};

// ---------- in-page probes ----------
const PROBE = `(() => {
  const de = document.documentElement, b = document.body;
  const se = document.scrollingElement || de;
  return { href: location.href, title: document.title, ready: document.readyState, vis: document.visibilityState,
    inset: parseFloat(getComputedStyle(de).borderTopWidth) || 0, vw: innerWidth, vh: innerHeight, dpr: devicePixelRatio,
    scrollY: Math.round(scrollY), scrollH: se.scrollHeight, textLen: (b && b.innerText || '').length,
    bg: getComputedStyle(b || de).backgroundColor, htmlBg: getComputedStyle(de).backgroundColor,
    // a page modal (sign-in wall, consent) that locks scrolling the same way in every browser
    scrollLocked: [de, b].some(e => e && /hidden|clip/.test(getComputedStyle(e).overflowY)) };
})()`;

// Sticky/fixed header check along two rows just below the toolbar inset, plus a row inside the inset band.
const HEADER_CHECK = `(() => {
  const de = document.documentElement;
  const H = parseFloat(getComputedStyle(de).borderTopWidth) || 0;
  const W = innerWidth, VH = innerHeight;
  const alpha = c => { if (!c || c === 'transparent') return 0; let m = c.match(/\\/\\s*([\\d.]+%?)\\s*\\)$/); if (m) return m[1].endsWith('%') ? parseFloat(m[1]) / 100 : parseFloat(m[1]);
    m = c.match(/^rgba\\(([^)]+)\\)$/); if (m) { const p = m[1].split(',').map(s => s.trim()); return p.length === 4 ? parseFloat(p[3]) : 1; } return 1; };
  const parentOf = e => e.parentElement || (e.parentNode && e.parentNode.host) || null;
  const opacityChain = e => { let o = 1; for (let x = e; x && x.nodeType === 1; x = parentOf(x)) o *= parseFloat(getComputedStyle(x).opacity); return o; };
  const desc = e => { if (!e) return ''; let s = e.tagName.toLowerCase(); if (e.id) s += '#' + e.id; const c = (typeof e.className === 'string' ? e.className : '').trim().split(/\\s+/).filter(Boolean).slice(0, 2); if (c.length) s += '.' + c.join('.'); return s.slice(0, 80); };
  // nearest fixed / stuck-sticky, header-like (not a full-viewport layer) ancestor-or-self
  const headerRoot = (el, rowY) => {
    for (let e = el; e && e.nodeType === 1 && e !== de && e !== document.body; e = parentOf(e)) {
      const s = getComputedStyle(e);
      if (s.position !== 'fixed' && s.position !== 'sticky') continue;
      // click-through overlay (pointer-events:none, e.g. cloudflare.com's floating logo/CTA layer): see-through by
      // design, identical in stock Chrome — not a header that should hide the page
      if (s.pointerEvents === 'none' && alpha(s.backgroundColor) < 0.5) return null;
      const r = e.getBoundingClientRect();
      if (s.position === 'sticky' && !(s.top !== 'auto' && Math.abs(r.top - parseFloat(s.top)) < 2)) continue;
      if (r.height > VH * 0.45 || r.top > rowY || r.bottom < rowY) return null; // full-height layer or not on this row
      return e;
    }
    return null;
  };
  const paintsOpaque = e => { const s = getComputedStyle(e); return alpha(s.backgroundColor) >= 0.5 || s.backgroundImage !== 'none' || (s.backdropFilter && s.backdropFilter !== 'none') || (s.webkitBackdropFilter && s.webkitBackdropFilter !== 'none'); };
  // header backgrounds drawn as a fixed ::before/::after of some wrapper (e.g. `#header::before`): hit-testing reports
  // the host, so test whether one of its fixed pseudos paints an opaque box at y (top + translate, as rendered)
  const pseudoOpaqueAt = (e, y) => ['::before', '::after'].some(w => { const s = getComputedStyle(e, w);
    if (s.content === 'none' || s.content === 'normal' || s.position !== 'fixed' || s.display === 'none') return false;
    if (alpha(s.backgroundColor) < 0.5 && s.backgroundImage === 'none') return false;
    const ty = s.translate && s.translate !== 'none' ? parseFloat(s.translate.split(' ')[1] || '0') || 0 : 0;
    const t = (parseFloat(s.top) || 0) + ty, h = parseFloat(s.height) || 0; return y >= t && y <= t + h; });
  const textAt = (e, x, y) => {
    const s = getComputedStyle(e);
    if (alpha(s.color) < 0.3 || s.visibility !== 'visible') return null;
    for (const n of e.childNodes) {
      if (n.nodeType !== 3 || !n.data.trim()) continue;
      const rg = document.createRange(); rg.selectNodeContents(n);
      for (const r of rg.getClientRects()) if (x >= r.left && x <= r.right && y >= r.top && y <= r.bottom) return n.data.trim().slice(0, 60);
    }
    return null;
  };
  const headers = new Map(), unshifted = new Map(), headerEls = new Map();
  const xs = []; for (let i = 0; i < 24; i++) xs.push(Math.round(8 + (W - 16) * i / 23));
  for (const rowY of [H + 4, H + 16]) for (const x of xs) {
    const stack = document.elementsFromPoint(x, rowY).filter(e => e !== de && e !== document.body);
    if (!stack.length) continue;
    const top = headerRoot(stack[0], rowY);
    if (!top || opacityChain(top) < 0.1) {
      // page text painted above a header-like fixed bar (z-order: content scrolls over the header)
      const hi = stack.findIndex(e => headerRoot(e, rowY));
      if (hi > 0) { const t = stack.slice(0, hi).map(e => textAt(e, x, rowY)).find(Boolean);
        if (t) { const h = headerRoot(stack[hi], rowY); const k = desc(h); const o = headers.get(k) || { sel: k, opaque: true, points: 0, textUnder: 0, textOver: 0, samples: [] }; o.textOver++; if (o.samples.length < 3) o.samples.push(t); headers.set(k, o); } }
      continue;
    }
    const k = desc(top); headerEls.set(k, top);
    const o = headers.get(k) || { sel: k, opaque: false, points: 0, textUnder: 0, textOver: 0, samples: [], bg: getComputedStyle(top).backgroundColor, top: Math.round(top.getBoundingClientRect().top), pos: getComputedStyle(top).position };
    o.points++;
    let opaqueHere = false, i = 0;
    for (; i < stack.length && (stack[i] === top || top.contains(stack[i]) || (top.shadowRoot && top.shadowRoot.contains(stack[i])) || headerRoot(stack[i], rowY) === top); i++) if (paintsOpaque(stack[i]) || pseudoOpaqueAt(stack[i], rowY)) opaqueHere = true;
    if (paintsOpaque(top)) opaqueHere = true;
    if (opaqueHere) o.opaque = true;
    else for (; i < stack.length; i++) { // first page element under the header: text visible through it?
      const e = stack[i]; if (headerRoot(e, rowY)) continue;
      if (pseudoOpaqueAt(e, rowY)) break;
      const t = textAt(e, x, rowY); if (t) { o.textUnder++; if (o.samples.length < 3 && !o.samples.includes(t)) o.samples.push(t); break; }
      if (paintsOpaque(e)) break;
    }
    headers.set(k, o);
  }
  // Rows just above each header's bottom edge: a bar whose background covers only its top part (background box
  // shorter than the bar, or left under the toolbar while the bar moved below it) shows page text there.
  for (const [k, el] of headerEls) {
    const o = headers.get(k); const r = el.getBoundingClientRect(); const y = Math.round(r.bottom - 3);
    if (y <= H + 18 || r.height > VH * 0.45) continue;
    o.bleed = 0;
    for (const x of xs) {
      if (x < r.left || x > r.right) continue;
      const stack = document.elementsFromPoint(x, y).filter(e => e !== de && e !== document.body);
      let covered = false;
      for (const e of stack) {
        if (paintsOpaque(e) || pseudoOpaqueAt(e, y)) { covered = true; break; }
        if (e === el || el.contains(e) || headerRoot(e, y) === el) continue;
        const t = textAt(e, x, y); if (t) { o.bleed++; if (o.samples.length < 3 && !o.samples.includes(t)) o.samples.push(t); break; }
      }
      if (covered) continue;
    }
  }
  // fixed/sticky bar that starts inside the toolbar band (not shifted by the inset)
  if (H > 0) for (const x of xs) {
    for (const e of document.elementsFromPoint(x, Math.max(1, H / 2)).slice(0, 4)) {
      const h = headerRoot(e, H / 2); if (!h) continue;
      const r = h.getBoundingClientRect();
      const hs = getComputedStyle(h), st = parseFloat(hs.top);
      // shifted bars carry top >= H; slide-away bars park under the toolbar with a transform or negative top, by design
      if (r.top < H - 2 && r.bottom > 4 && r.width > W * 0.5 && opacityChain(h) > 0.1 && hs.transform === 'none' && st >= 0 && st < H - 2) { const k = desc(h); unshifted.set(k, { sel: k, top: Math.round(r.top), bottom: Math.round(r.bottom), styleTop: hs.top }); }
      break;
    }
  }
  return { H, scrollY: Math.round(scrollY), headers: [...headers.values()], unshifted: [...unshifted.values()] };
})()`;

// Scroll position of the document or of the scroller under the viewport centre (sites that scroll a div).
const SCROLL_POS = `(() => { let y = Math.round(scrollY), inner = 0, sel = '';
  for (let e = document.elementFromPoint(innerWidth / 2, innerHeight / 2); e && e !== document.documentElement; e = e.parentElement) {
    const s = getComputedStyle(e); if (/(auto|scroll)/.test(s.overflowY) && e.scrollHeight > e.clientHeight + 20) { inner = Math.round(e.scrollTop); sel = e.tagName.toLowerCase() + (e.id ? '#' + e.id : ''); break; } }
  return { y, inner, sel }; })()`;

// ---------- capture ----------
function winhelper(...a) {
  const r = spawnSync(WINHELPER, a.map(String), { encoding: 'utf8', timeout: 30000 });
  try { return JSON.parse(r.stdout.trim().split('\n').pop()); } catch { return { error: (r.stderr || r.stdout || 'no output').trim().slice(0, 200) }; }
}
function capture(name, insetPt) {
  const w = winhelper('main', PID);
  if (!w.id) return { error: 'no window: ' + (w.error || '') };
  const file = path.join(OUT, 'shots', name + '.png');
  const r = spawnSync('screencapture', ['-x', '-o', '-l', String(w.id), file], { encoding: 'utf8', timeout: 20000 });
  if (r.status !== 0 || !fs.existsSync(file)) return { error: 'screencapture failed: ' + (r.stderr || '').trim().slice(0, 160) };
  const scaleGuess = 2; // retina; imgstats reports real width so we fix crop below
  let st = spawnSync('python3', ['-I', path.join(HERE, 'imgstats.py'), file, '0'], { encoding: 'utf8', timeout: 20000 });
  let stats; try { stats = JSON.parse(st.stdout); } catch { stats = { error: (st.stderr || '').slice(0, 160) }; }
  if (stats.w && w.w) { // crop the toolbar band (inset in points * backing scale) and measure the web content only
    const scale = stats.w / w.w || scaleGuess;
    st = spawnSync('python3', ['-I', path.join(HERE, 'imgstats.py'), file, String(Math.round((insetPt || 48) * scale))], { encoding: 'utf8', timeout: 20000 });
    try { stats = { ...JSON.parse(st.stdout), scale }; } catch {}
  }
  return { file: path.relative(OUT, file), windowId: w.id, stats };
}

// ---------- per-site run ----------
async function wheel(dy, vw, vh) {
  await cdp.send('Input.dispatchMouseEvent', { type: 'mouseWheel', x: Math.round(vw / 2), y: Math.round(vh / 2), deltaX: 0, deltaY: dy }, session);
}

async function navigate(rec, url) {
  const loaded = cdp.waitFor(d => d.sessionId === session && d.method === 'Page.loadEventFired', 30000);
  const t0 = Date.now();
  const nav = await cdp.send('Page.navigate', { url }, session, 30000);
  if (nav.errorText) rec.load.error = nav.errorText;
  const ev = await loaded;
  rec.load.ms = Date.now() - t0; rec.load.loadEvent = !!ev;
  // let late content / consent layers settle: network almost idle (max 6 s) then 1.5 s
  await cdp.waitFor(d => d.sessionId === session && d.method === 'Page.lifecycleEvent' && d.params.name === 'networkAlmostIdle', 6000);
  await sleep(1500);
}

// a scrolled step where a transparent fixed/sticky header shows page text through it (or text paints over it)
const stickyBad = s => (s.y > 40 || s.inner > 40) && s.header.headers.some(h => (!h.opaque && h.textUnder >= 3) || h.textOver >= 3 || h.bleed >= 3);

async function runStandard(rec, url) {
  await navigate(rec, url);
  if (rec.aborted) return;
  let p = await evalIn(PROBE);
  // client-side challenge/redirect pages fire load, then navigate again: give the real document up to 10 s
  for (let i = 0; i < 20 && p.ready === 'loading' && !rec.aborted; i++) { await sleep(500); p = await evalIn(PROBE); }
  rec.page = p;
  rec.load.ok = !rec.load.error && p.ready !== 'loading' && !p.href.startsWith('chrome-error://');
  rec.inset = { value: p.inset, ok: p.inset >= 40 };
  rec.shots.top = capture(`${rec.idx}-${rec.name}-top`, p.inset);
  rec.steps.push({ step: 0, ...(await evalIn(SCROLL_POS)), header: await evalIn(HEADER_CHECK) });
  const stepPx = Math.round(p.vh * 0.5);
  for (let i = 1; i <= 6; i++) {
    if (rec.aborted) return;
    await wheel(stepPx, p.vw, p.vh); await sleep(700);
    const pos = await evalIn(SCROLL_POS);
    const st = { step: i, ...pos, header: await evalIn(HEADER_CHECK) };
    rec.steps.push(st);
    if (i === 3) rec.shots.scrolled = capture(`${rec.idx}-${rec.name}-scrolled`, p.inset);
    else if (!rec.shots.stickyFlag && stickyBad(st)) rec.shots.stickyFlag = capture(`${rec.idx}-${rec.name}-sticky-step${i}`, p.inset);
  }
  const last = rec.steps[rec.steps.length - 1];
  rec.scroll = { locked: (await evalIn(PROBE)).scrollLocked, moved: last.y > 0 || last.inner > 0, maxY: Math.max(...rec.steps.map(s => s.y)), maxInner: Math.max(...rec.steps.map(s => s.inner)) };
  for (let i = 1; i <= 6; i++) { if (rec.aborted) return; await wheel(-stepPx, p.vw, p.vh); await sleep(350); }
  await sleep(600);
  let back = await evalIn(SCROLL_POS);
  rec.scroll.backAtTop = back.y <= 2 && back.inner <= 2; rec.scroll.backPos = back;
  if (!rec.scroll.backAtTop) { await evalIn('scrollTo(0,0)'); }
}

async function clickEl(sel, sid = session) {
  const r = await evalIn(`(() => { const e = document.querySelector(${JSON.stringify(sel)}); if (!e) return null; const b = e.getBoundingClientRect(); return { x: b.left + b.width / 2, y: b.top + b.height / 2 }; })()`, sid);
  if (!r) throw new Error('no element ' + sel);
  const base = { x: r.x, y: r.y, button: 'left', clickCount: 1 };
  await cdp.send('Input.dispatchMouseEvent', { type: 'mouseMoved', x: r.x, y: r.y }, sid);
  await cdp.send('Input.dispatchMouseEvent', { type: 'mousePressed', ...base }, sid);
  await cdp.send('Input.dispatchMouseEvent', { type: 'mouseReleased', ...base }, sid);
}
const waitNewPage = async (before, match, ms) => { const end = Date.now() + ms; while (Date.now() < end) { const t = pageTargets().find(t => !before.has(t.targetId) && t.url.includes(match)); if (t) return t; await sleep(200); } return null; };
const appWindows = () => (winhelper('windows', PID).windows || []).filter(w => w.onscreen && w.w >= 200 && w.h >= 150);
const visOf = async tid => { const { sessionId } = await cdp.send('Target.attachToTarget', { targetId: tid, flatten: true }); try { return await evalIn('document.visibilityState', sessionId, 5000); } finally { cdp.send('Target.detachFromTarget', { sessionId }).catch(() => {}); } };

async function runLocal(rec, kind) {
  const ck = rec.local = {};
  if (kind === 'fedcm') {
    await navigate(rec, LOCAL + '/rp.html'); await sleep(3000);
    ck.title = await evalIn('document.title');
    ck.ok = ck.title === 'FEDCM:unavailable';
    ck.expect = 'title FEDCM:unavailable (FedCM disabled, no account dialog crash)';
  } else if (kind === 'blank') {
    await navigate(rec, LOCAL + '/rp.html');
    const before = new Set(pageTargets().map(t => t.targetId));
    await clickEl('#blank');
    const nt = await waitNewPage(before, '/target.html', 6000);
    ck.newTab = !!nt;
    if (nt) {
      await sleep(1200);
      ck.newTabVisibility = await visOf(nt.targetId).catch(e => 'err ' + e.message);
      ck.openerVisibility = await evalIn('document.visibilityState').catch(e => 'err ' + e.message);
      // close it the way a page does (OAuth / "done" tabs): window.close() from the tab itself
      const { sessionId: ns } = await cdp.send('Target.attachToTarget', { targetId: nt.targetId, flatten: true });
      await cdp.send('Runtime.evaluate', { expression: 'window.close()' }, ns, 5000).catch(() => {});
      let closed = false; for (let i = 0; i < 20 && !closed; i++) { await sleep(200); closed = !targets.has(nt.targetId); }
      ck.windowCloseClosedTab = closed;
      if (!closed) { ck.closedBy = 'Target.closeTarget'; await cdp.send('Target.closeTarget', { targetId: nt.targetId }).catch(e => { ck.closeError = e.message; }); }
      await sleep(1500);
      ck.openerVisibilityAfterClose = await evalIn('document.visibilityState').catch(e => 'err ' + e.message);
    }
    ck.ok = ck.newTab && ck.newTabVisibility === 'visible' && ck.openerVisibility === 'hidden' && ck.openerVisibilityAfterClose === 'visible';
    ck.expect = 'target=_blank click opens /target.html in a new FRONT tab; window.close() in it removes the tab and shows the opener again';
  } else if (kind === 'popup') {
    await navigate(rec, LOCAL + '/opener.html');
    const winsBefore = appWindows().length;
    const before = new Set(pageTargets().map(t => t.targetId));
    await clickEl('#b');
    const pt = await waitNewPage(before, '/popup.html', 6000);
    ck.popupTarget = !!pt;
    await sleep(700);
    ck.windowsBefore = winsBefore; ck.windowsDuring = appWindows().length;
    let title = ''; for (let i = 0; i < 15 && !title.startsWith('OPENER:got'); i++) { title = await evalIn('document.title'); await sleep(200); }
    ck.openerTitle = title;
    const gone = pt ? await (async () => { for (let i = 0; i < 30; i++) { if (!targets.has(pt.targetId)) return true; await sleep(200); } return false; })() : false;
    ck.popupClosedItself = gone; await sleep(800); ck.windowsAfter = appWindows().length;
    ck.ok = ck.popupTarget && ck.windowsDuring === winsBefore + 1 && title.startsWith('OPENER:got-opener:') && gone && ck.windowsAfter === winsBefore;
    ck.expect = 'window.open(features) opens a real popup window with opener; popup posts to opener and window.close() removes the window';
  }
  rec.load.ok = !rec.load.error;
  rec.page = await evalIn(PROBE).catch(() => null);
  rec.shots.top = capture(`${rec.idx}-${rec.name}`, rec.page?.inset ?? 48);
}

async function runSite(site, idx) {
  const rec = cur = { idx, name: site.name, url: site.url, t0: Date.now(), load: {}, renderer: {}, console: { errors: [], exceptions: [], logErrors: [] }, steps: [], shots: {}, notes: [] };
  const crashBefore = new Set(crashFiles());
  log(`[${idx}] ${site.name} ${site.url}`);
  try {
    if (!(await ensureSession())) throw new Error('no page target to drive');
    rec.targetId = targetId;
    await cdp.send('Target.activateTarget', { targetId }, undefined, 3000).catch(() => {}); // bring our tab to the front if a test left another one active
    const work = site.url.startsWith('local:') ? runLocal(rec, site.url.slice(6)) : runStandard(rec, site.url);
    const timeout = sleep(90000).then(() => { rec.aborted = true; throw new Error('site timeout (90 s)'); });
    await Promise.race([work, timeout]);
  } catch (e) { rec.error = e.message; log('  error:', e.message); }
  // renderer responsiveness after the run
  if (session && targets.has(targetId) && !cdp.closed) {
    const t = Date.now();
    try { await evalIn('1+1', session, 8000); rec.renderer.responsiveMs = Date.now() - t; } catch (e) { rec.renderer.unresponsive = e.message; }
  }
  if (crashedTargets.has(targetId)) rec.renderer.crashed = rec.renderer.crashed || 'Target.targetCrashed';
  if (rec.renderer.targetGone) { session = null; }
  await sleep(1000); // ReportCrash writes .ips a moment after the fault
  rec.newCrashFiles = crashFiles().filter(f => !crashBefore.has(f));
  rec.browserAlive = alive();
  rec.t1 = Date.now();
  cur = null;
  rec.console.counts = Object.fromEntries(['errors', 'exceptions', 'logErrors'].map(k => [k, rec.console[k].count || 0])); // array props don't survive JSON
  fs.appendFileSync(path.join(OUT, 'results.jsonl'), JSON.stringify(rec) + '\n');
  saveSeen();
  const flags = [!rec.load.ok && 'load', rec.renderer.crashed && 'renderer-crash', !rec.browserAlive && 'BROWSER-DEAD', rec.newCrashFiles.length && 'crash-report', rec.error && 'error'].filter(Boolean);
  log(`  done in ${((rec.t1 - rec.t0) / 1000).toFixed(1)}s ${flags.join(' ')}`);
  return rec;
}

// ---------- main ----------
try { cdp = await CDP.connect(PORT); } catch (e) { console.error('CDP connect failed:', e.message); process.exit(2); }
log('connected', cdp.version.Browser, cdp.version['User-Agent']?.slice(0, 60));
fs.writeFileSync(path.join(OUT, 'browser-version.json'), JSON.stringify(cdp.version, null, 1));
wireBrowserEvents();
await cdp.send('Target.setDiscoverTargets', { discover: true });
await sleep(500);
for (const t of (await cdp.send('Target.getTargets')).targetInfos) targets.set(t.targetId, t);

for (let i = START; i < sites.length; i++) {
  if (ONLY.length && !ONLY.includes(sites[i].name)) continue;
  const rec = await runSite(sites[i], i);
  if (!rec.browserAlive) { fs.writeFileSync(path.join(OUT, 'next-index'), String(i + 1)); log('browser process died; asking run.sh to relaunch'); saveSeen(); process.exit(3); }
  if (rec.renderer.unresponsive || /timeout (Page\.navigate|Input\.dispatchMouseEvent|Runtime\.evaluate)/.test(rec.error || '')) { // hung tab: later sites would all time out
    fs.writeFileSync(path.join(OUT, 'next-index'), String(i + 1)); log('driven tab hung; asking run.sh to relaunch'); saveSeen(); process.exit(3); }
  if (cdp.closed) { fs.writeFileSync(path.join(OUT, 'next-index'), String(i + 1)); log('CDP socket closed; relaunch'); saveSeen(); process.exit(3); }
}
saveSeen();
process.exit(0);
