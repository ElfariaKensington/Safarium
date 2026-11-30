// node nav.mjs <port> <url> [waitMs] : navigate the first page target, log blocked/failed requests, then print probe
import { targets, connect } from './cdp.mjs';
import { appendFileSync } from 'node:fs';
// down.sh removes these from the user's shared browsing-history.json (the app writes history outside the profile)
appendFileSync(new URL('./.visited', import.meta.url), process.argv[3] + '\n');
const [port, url, wait = '8000'] = process.argv.slice(2);
const tid = process.env.TID; const t = (await targets(port)).find((x) => x.type === 'page' && !x.url.startsWith('devtools') && (!tid || x.id.startsWith(tid)));
const c = connect(t.webSocketDebuggerUrl); await c.ready;
const reqs = new Map(); const ctxs = []; const blocked = []; let total = 0;
c.on((d) => {
  if (d.method === 'Network.requestWillBeSent') { total++; reqs.set(d.params.requestId, d.params.request.url); }
  if (d.method === 'Network.loadingFailed') blocked.push((d.params.blockedReason || d.params.errorText) + ' ' + (reqs.get(d.params.requestId) || '').slice(0, 100));
  if (d.method === 'Runtime.consoleAPICalled' && d.params.type === 'error') console.log('console.error', JSON.stringify(d.params.args.map(a => a.value ?? a.description)).slice(0, 200));
  if (d.method === 'Runtime.executionContextCreated') ctxs.push(d.params.context.auxData?.type + ':' + d.params.context.name + ':' + (d.params.context.auxData?.frameId||'').slice(0,6));
  if (d.method === 'Runtime.exceptionThrown') console.log('exception', d.params.exceptionDetails.exception?.description?.slice(0, 200));
});
await c.send('Network.enable'); await c.send('Runtime.enable'); await c.send('Page.enable');
await c.send('Page.navigate', { url });
await new Promise((r) => setTimeout(r, +wait));
const probe = await c.send('Runtime.evaluate', { returnByValue: true, expression: `({url:location.href, title:document.title, bodyLen:(document.body&&document.body.innerText||'').length, htmlChildren:document.documentElement.children.length, bodyDisplay:document.body&&getComputedStyle(document.body).display, htmlDisplay:getComputedStyle(document.documentElement).display, bodyVis:document.body&&getComputedStyle(document.body).visibility, adsbygoogle:document.querySelectorAll('ins.adsbygoogle, iframe[id^=google_ads], [id^=div-gpt-ad]').length, adsVisible:[...document.querySelectorAll('ins.adsbygoogle, iframe[id^=google_ads], [id^=div-gpt-ad]')].filter(e=>e.offsetHeight>0).length, sheets:document.adoptedStyleSheets.length, styles:document.querySelectorAll('style').length})` });
console.log(JSON.stringify(probe.result.value));
console.log('requests', total, 'failed', blocked.length);
for (const b of blocked.slice(0, 40)) console.log('  ', b);
console.log('contexts', ctxs.filter(x=>!x.startsWith('default')).join('  '));
c.close();
