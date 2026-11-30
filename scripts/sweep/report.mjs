// node report.mjs --out <dir> [--baseline <file>] [--write-baseline]
// Renders <out>/report.md from <out>/results.jsonl + <out>/meta.json and the Safarium*.ips crash reports written during the run.
import fs from 'node:fs';
import path from 'node:path';
import os from 'node:os';

const argv = process.argv.slice(2);
const arg = (k, d) => { const i = argv.indexOf('--' + k); return i >= 0 ? argv[i + 1] : d; };
const OUT = arg('out');
const BASELINE = arg('baseline', path.join(path.dirname(new URL(import.meta.url).pathname), 'baseline.json'));
const CRASH_DIR = path.join(os.homedir(), 'Library/Logs/DiagnosticReports');
const meta = fs.existsSync(path.join(OUT, 'meta.json')) ? JSON.parse(fs.readFileSync(path.join(OUT, 'meta.json'), 'utf8')) : {};
const recs = fs.existsSync(path.join(OUT, 'results.jsonl')) ? fs.readFileSync(path.join(OUT, 'results.jsonl'), 'utf8').trim().split('\n').filter(Boolean).map(l => JSON.parse(l)) : [];
const since = meta.startedAt || Math.min(...recs.map(r => r.t0));

// ---------- crash reports ----------
function parseIps(file) {
  const txt = fs.readFileSync(file, 'utf8');
  const nl = txt.indexOf('\n');
  const head = JSON.parse(txt.slice(0, nl));
  let body = {}; try { body = JSON.parse(txt.slice(nl + 1)); } catch {}
  const ts = Date.parse((head.timestamp || '').replace(/^(\S+) (\S+) ([+-]\d\d)(\d\d)$/, '$1T$2$3:$4')) || fs.statSync(file).mtimeMs;
  const th = (body.threads || [])[body.faultingThread] || {};
  const frames = (th.frames || []).slice(0, 8).map(f => `${(body.usedImages || [])[f.imageIndex]?.name || '?'}!${f.symbol || '0x' + (f.imageOffset || 0).toString(16)}${f.symbolLocation ? '+' + f.symbolLocation : ''}`);
  const ex = body.exception || {};
  return { file: path.basename(file), ts, proc: body.procName || head.app_name || head.name, bug: head.bug_type,
    exception: [ex.type, ex.signal, ex.subtype].filter(Boolean).join(' '), reason: body.termination?.indicator || '', frames };
}
const crashNames = new Set(recs.flatMap(r => r.newCrashFiles || []));
try { for (const f of fs.readdirSync(CRASH_DIR)) if (/^Safarium.*\.ips$/.test(f) && fs.statSync(path.join(CRASH_DIR, f)).mtimeMs >= since - 1000) crashNames.add(f); } catch {}
const crashes = [...crashNames].map(f => { try { return parseIps(path.join(CRASH_DIR, f)); } catch (e) { return { file: f, ts: 0, proc: '?', exception: 'unparsed: ' + e.message, frames: [] }; } });
for (const c of crashes) { // attribute by time window (ReportCrash may finish after the site moved on)
  const r = recs.find(r => c.ts >= r.t0 - 500 && c.ts <= r.t1 + 500) || [...recs].reverse().find(r => r.t0 <= c.ts);
  c.site = r ? r.name : '(before first site)';
}

// ---------- baseline for console messages ----------
const sig = m => m.replace(/https?:\/\/\S+/g, '<url>').replace(/\b[0-9a-f]{8,}\b/gi, '<hex>').replace(/\d+/g, 'N').slice(0, 160);
const baseline = fs.existsSync(BASELINE) ? JSON.parse(fs.readFileSync(BASELINE, 'utf8')) : null;
const consoleSigs = r => [...new Set([...r.console.exceptions, ...r.console.errors].map(x => sig(x.msg)))];

// ---------- per-site evaluation ----------
const P = 'pass', F = 'FAIL', W = 'warn', S = 'skip';
const icon = { pass: '✅', FAIL: '❌', warn: '⚠️', skip: '·' };
function evaluate(r) {
  const c = {}, why = [];
  const isLocal = r.url.startsWith('local:');
  c.load = r.load.ok ? (r.load.loadEvent === false && !isLocal ? W : P) : F;
  if (!r.load.ok) why.push(`load failed: ${r.load.error || r.error || r.page?.href || 'unknown'}`);
  else if (r.load.loadEvent === false && !isLocal) why.push('no load event within 30 s (page still usable)');
  c.browser = r.browserAlive ? P : F;
  if (!r.browserAlive) why.push('BROWSER PROCESS DIED');
  const mine = crashes.filter(x => x.site === r.name);
  c.crash = mine.length ? F : P;
  for (const x of mine) why.push(`crash report ${x.file} (${x.proc}, ${x.exception})`);
  const rd = r.renderer || {};
  c.renderer = rd.crashed || rd.targetGone || rd.unresponsive ? F : P;
  if (rd.crashed) why.push(`renderer crashed: ${rd.crashed}${rd.reloadedAfterCrash ? ' (reloaded after crash)' : ''}`);
  if (rd.targetGone) why.push('tab target disappeared');
  if (rd.unresponsive) why.push(`renderer unresponsive: ${rd.unresponsive}`);
  if (r.error && r.load.ok) why.push(`driver error: ${r.error}`);
  const n = k => r.console.counts?.[k] ?? r.console[k].reduce((a, x) => a + x.n, 0);
  const ex = n('exceptions'), er = n('errors'), le = n('logErrors');
  const newSigs = baseline && baseline[r.name] ? consoleSigs(r).filter(s => !baseline[r.name].includes(s)) : [];
  c.console = newSigs.length ? W : P;
  c.consoleText = `${ex} exc / ${er} err / ${le} log` + (newSigs.length ? ` (${newSigs.length} new)` : '');
  if (newSigs.length) why.push(`new console signatures vs baseline: ${newSigs.slice(0, 3).join(' | ')}`);
  if (isLocal) {
    c.inset = c.sticky = c.scroll = S;
    c.local = r.local?.ok ? P : F;
    if (!r.local?.ok) why.push(`local check failed — expected: ${r.local?.expect}; got ${JSON.stringify(r.local)}`);
  } else {
    c.local = S;
    c.inset = !r.inset ? S : r.inset.ok ? P : F;
    if (r.inset && !r.inset.ok) why.push(`toolbar inset missing: html border-top-width = ${r.inset.value}px`);
    const badSteps = (r.steps || []).filter(s => (s.y > 40 || s.inner > 40) && s.header.headers.some(h => (!h.opaque && h.textUnder >= 3) || h.textOver >= 3 || h.bleed >= 3));
    const unshifted = new Map(); for (const s of r.steps || []) for (const u of s.header.unshifted) unshifted.set(u.sel, u);
    c.sticky = !r.steps?.length ? S : badSteps.length ? F : unshifted.size ? W : P;
    for (const s of badSteps.slice(0, 2)) for (const h of s.header.headers.filter(h => (!h.opaque && h.textUnder >= 3) || h.textOver >= 3 || h.bleed >= 3))
      why.push(`step ${s.step} (y=${s.y || s.inner}): ${h.textOver >= 3 ? `page text paints OVER ${h.pos || 'fixed'} bar` : h.bleed >= 3 && !(!h.opaque && h.textUnder >= 3) ? `page text shows through the lower part of ${h.pos} bar (its background stops short)` : `transparent ${h.pos} bar (bg ${h.bg}) shows page text through it`} \`${h.sel}\` at ${h.textUnder || h.textOver || h.bleed}/48 points: "${h.samples.join('" / "')}"`);
    for (const u of [...unshifted.values()].slice(0, 2)) why.push(`fixed bar starts under the toolbar (not shifted by inset): \`${u.sel}\` top=${u.top} bottom=${u.bottom} style top=${u.styleTop}`);
    if (!r.steps?.length) c.scroll = S;
    else {
      const tall = r.page && r.page.scrollH > r.page.vh * 1.3;
      c.scroll = r.scroll?.moved ? (r.scroll.backAtTop ? P : W) : (tall && !r.scroll?.locked ? W : P);
      if (!r.scroll?.moved && tall && !r.scroll?.locked) why.push(`wheel did not scroll (scrollHeight ${r.page.scrollH}, vh ${r.page.vh})`);
      if (r.scroll?.moved && !r.scroll.backAtTop) why.push(`did not return to top after scrolling back (y=${r.scroll.backPos?.y}, inner=${r.scroll.backPos?.inner})`);
    }
  }
  const st = r.shots?.top?.stats;
  if (!r.shots?.top || r.shots.top.error || !st || st.error) { c.render = W; why.push(`window capture failed: ${r.shots?.top?.error || st?.error || 'none'}`); }
  else {
    const lum = s => { const m = (s || '').match(/\d+(\.\d+)?/g); return m ? 0.2126 * m[0] + 0.7152 * m[1] + 0.0722 * m[2] : 255; };
    const pageDark = r.page && lum(r.page.bg) < 60 && lum(r.page.htmlBg) < 60;
    const blank = st.dominantShare > 0.985 && st.distinct <= 4 && (r.page?.textLen || 0) > 200;
    const black = st.darkShare > 0.97 && !pageDark;
    c.render = blank || black ? F : r.page?.vis === 'hidden' ? W : P;
    if (r.page?.vis === 'hidden') why.push('driven tab was hidden at capture (another tab active or window occluded): captures may not show it');
    if (black) why.push(`window content is black (darkShare ${st.darkShare}) while page background is ${r.page?.bg}`);
    else if (blank) why.push(`window content is a single flat colour ${st.dominant} (${st.dominantShare}) though the page has ${r.page?.textLen} chars of text`);
  }
  const hard = ['load', 'browser', 'crash', 'renderer', 'inset', 'sticky', 'local', 'render'].some(k => c[k] === F);
  return { c, why, hard, newSigs };
}

const rows = recs.map(r => ({ r, ...evaluate(r) }));
const cols = [['load', 'Load'], ['browser', 'Browser'], ['crash', 'Crash rpt'], ['renderer', 'Renderer'], ['inset', 'Inset'], ['sticky', 'Sticky hdr'], ['scroll', 'Scroll'], ['render', 'Render'], ['local', 'Local'], ['console', 'Console']];
const lines = [];
const failed = rows.filter(x => x.hard), warned = rows.filter(x => !x.hard && Object.values(x.c).includes(W));
lines.push(`# Safarium smoke sweep — ${new Date(since).toLocaleString('sv-SE')}`, '');
lines.push(`**${rows.length} sites · ${failed.length} with failures · ${warned.length} with warnings · ${crashes.length} crash report(s)**`, '');
lines.push(`- App: \`${meta.app || '?'}\` (built ${meta.appBuilt || '?'}), ${meta.browserVersion || ''}`);
lines.push(`- Repo HEAD: ${meta.gitHead || '?'} · profile: ${meta.profileMode || '?'} · relaunches: ${meta.relaunches ?? 0}${meta.otherInstances ? ` · ran alongside other Safarium pid(s) ${meta.otherInstances}` : ''}`);
lines.push(`- Defaults: ${meta.defaultsRestore || 'not recorded'}${meta.filesRestore ? ' · ' + meta.filesRestore : ''}`);
lines.push(`- Console column is informational (sites log errors in every browser); it only warns for signatures missing from \`baseline.json\`${baseline ? '' : ' (no baseline yet: `run.sh --write-baseline` records one)'}.`, '');
lines.push('| # | Site | ' + cols.map(c => c[1]).join(' | ') + ' | Shots |');
lines.push('|---|---|' + cols.map(() => '---').join('|') + '|---|');
for (const { r, c } of rows) {
  const shots = ['top', 'scrolled', 'stickyFlag'].filter(k => r.shots?.[k]?.file).map(k => `[${k === 'stickyFlag' ? 'flag' : k}](${r.shots[k].file})`).join(' ');
  lines.push(`| ${r.idx} | [${r.name}](${r.url.startsWith('local:') ? '#' : r.url}) | ` + cols.map(([k]) => k === 'console' ? `${icon[c.console]} ${c.consoleText}` : icon[c[k]]).join(' | ') + ` | ${shots} |`);
}
lines.push('', '## Problems', '');
const withWhy = rows.filter(x => x.why.length);
if (!withWhy.length) lines.push('None.');
for (const { r, why, hard } of withWhy) {
  lines.push(`### ${hard ? '❌' : '⚠️'} ${r.name} — ${r.url}`);
  for (const w of why) lines.push(`- ${w}`);
  if (r.shots?.stickyFlag?.file) lines.push(`- capture at flagged step: ![](${r.shots.stickyFlag.file})`);
  lines.push('');
}
if (crashes.length) {
  lines.push('## Crash reports', '');
  for (const x of crashes) { lines.push(`### ${x.file} — ${x.proc} during **${x.site}**`, `${x.exception} ${x.reason}`.trim(), '```', ...x.frames, '```', ''); }
}
lines.push('## Console detail (top messages per site)', '');
for (const { r, newSigs } of rows) {
  const all = [...r.console.exceptions.map(x => ['exc', x]), ...r.console.errors.map(x => ['err', x]), ...r.console.logErrors.map(x => ['log', x])];
  if (!all.length) continue;
  lines.push(`<details><summary>${r.name}: ${all.length} distinct</summary>`, '', '```');
  for (const [k, x] of all.slice(0, 12)) lines.push(`${newSigs.includes(sig(x.msg)) ? 'NEW ' : ''}${k} ×${x.n} ${x.msg}`);
  lines.push('```', '</details>', '');
}
fs.writeFileSync(path.join(OUT, 'report.md'), lines.join('\n') + '\n');
fs.writeFileSync(path.join(OUT, 'summary.json'), JSON.stringify({ sites: rows.length, failed: failed.map(x => x.r.name), warned: warned.map(x => x.r.name), crashes: crashes.map(c => ({ file: c.file, proc: c.proc, site: c.site })) }, null, 1));
if (argv.includes('--write-baseline')) {
  const b = {}; for (const { r } of rows) b[r.name] = consoleSigs(r);
  fs.writeFileSync(BASELINE, JSON.stringify(b, null, 1)); console.log('baseline written:', BASELINE);
}
console.log(`report: ${path.join(OUT, 'report.md')} — ${rows.length} sites, ${failed.length} failing (${failed.map(x => x.r.name).join(', ') || 'none'}), ${warned.length} warnings, ${crashes.length} crash reports`);
