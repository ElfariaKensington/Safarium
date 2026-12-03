// Drives an isolated Safarium launched with FREEZE_DEBUG, SCROLL_DEBUG and a CDP port.
// Usage: node performance.mjs <port> <notification-helper> <output.json> [scroll|switch|navigation|sites]
// notification-helper posts argv[1] as a DistributedNotification name and argv[2] as its object.
import { execFileSync } from 'node:child_process';
import { writeFileSync } from 'node:fs';
const [port, helper, output, mode = 'scroll'] = process.argv.slice(2);
if (!port || !helper || !output) throw Error('Expected port, notification helper, output path');
const sleep = ms => new Promise(resolve => setTimeout(resolve, ms));
const notify = (name, object) => execFileSync(helper, [`SafariumDebug${name}`, ...(object === undefined ? [] : [object])]);
const targets = () => fetch(`http://127.0.0.1:${port}/json/list`).then(r => r.json());
notify('SelectTab', '0'); await sleep(150);
const pages = (await targets()).filter(t => t.type === 'page' && t.url.startsWith('http://127.0.0.1:8769/'));
const page = pages.find(t => !new URL(t.url).search) ?? pages[0];
if (!page) throw Error('Expected isolated test page on localhost:8769');
const socket = new WebSocket(page.webSocketDebuggerUrl);
await new Promise(resolve => socket.onopen = resolve);
let id = 0; const pending = new Map();
socket.onmessage = ({data}) => {
  const response = JSON.parse(data);
  if (response.id) { pending.get(response.id)?.(response); pending.delete(response.id); }
};
async function send(method, params) {
  const requestID = ++id;
  const response = new Promise(resolve => pending.set(requestID, resolve));
  socket.send(JSON.stringify({ id: requestID, method, params }));
  const value = await response;
  if (value.error) throw Error(JSON.stringify(value.error));
  return value.result;
}
async function evaluate(expression) {
  const value = await send('Runtime.evaluate', { expression, returnByValue: true, awaitPromise: true });
  if (value.exceptionDetails) throw Error(JSON.stringify(value.exceptionDetails));
  return value.result.value;
}
const results = [];
notify('OrderWindow', 'front');
await send('Page.navigate', {url: 'http://127.0.0.1:8769/performance.html'});
await sleep(1800);
if (mode === 'scroll') {
  for (const [name, startY, spec] of [
    ['down-middle', 2000, '-25 18 -45 0.95 .7 .7'],
    ['up-middle', 7000, '25 18 45 0.95 .7 .7'],
    ['fling-top', 1000, '40 8 60 0.955 .7 .7'],
    ['fling-bottom', 42000, '-40 8 -60 0.955 .7 .7'],
    ['nested-scroll', 0, '-12 15 -25 0.94 .5 .2'],
    ['horizontal-scroll', 0, 'swipe -18 12 -30 0.94 .5 .5'],
  ]) {
    await evaluate(`scrollTo(0, ${startY})`); await sleep(600);
    await evaluate('startFrameMeasurement()');
    notify('Fling', spec); await sleep(2200);
    const metrics = await evaluate('stopFrameMeasurement()');
    results.push({name, ...metrics}); console.log(name, metrics);
  }
} else if (mode === 'switch') {
  for (let i = 0; i < 5; i++) {
    notify('NewBackgroundTab', `http://127.0.0.1:8769/performance.html?tab=${i}`); await sleep(350);
  }
  for (let i = 0; i < 6; i++) { notify('SelectTab', String(i)); await sleep(700); }
  for (let i = 0; i < 30; i++) { notify('SelectTab', String(i % 6)); await sleep(130); }
  for (let i = 0; i < 6; i++) { notify('ToggleTabOverview'); await sleep(600); }
  notify('Pinch', '-1.2 .45'); await sleep(1300);
  notify('Pinch', '1.2 .45'); await sleep(1300);
  results.push({name: 'switch-overview-pinch', alive: (await targets()).filter(t => t.type === 'page').length});
} else if (mode === 'navigation') {
  for (let i = 0; i < 4; i++) {
    notify('Navigate', 'safarium://start'); await sleep(500);
    notify('Navigate', `http://127.0.0.1:8769/performance.html?navigation=${i}`); await sleep(1000);
  }
  const history = await send('Page.getNavigationHistory');
  const previous = history.entries[history.currentIndex - 1];
  if (previous) {
    await send('Page.navigateToHistoryEntry', {entryId: previous.id}); await sleep(800);
    await evaluate('history.forward()'); await sleep(800);
  }
  results.push({name: 'native-web-and-history', title: await evaluate('document.title')});
} else if (mode === 'sites') {
  for (const url of ['https://github.com/', 'https://en.wikipedia.org/wiki/Web_browser',
                      'https://www.apple.com/', 'https://www.reddit.com/']) {
    await send('Page.navigate', {url}); await sleep(5500);
    await evaluate(`window.__perfGaps=[]; window.__perfActive=true;
      (function tick(t){ if(!__perfActive)return; if(window.__perfLast) __perfGaps.push(t-__perfLast);
        window.__perfLast=t; requestAnimationFrame(tick); })(performance.now());`);
    notify('Fling', '-25 18 -45 .95 .7 .7'); await sleep(2200);
    const metrics = await evaluate(`(()=>{__perfActive=false; const g=__perfGaps.slice(1).sort((a,b)=>a-b);
      return {url:location.href,title:document.title,frames:g.length,median:g[Math.floor(g.length/2)],
        p95:g[Math.floor(g.length*.95)],max:g.at(-1),over25ms:g.filter(x=>x>25).length,
        scrollY,readyState:document.readyState};})()`);
    results.push(metrics); console.log(metrics);
  }
} else throw Error(`Unknown mode ${mode}`);
writeFileSync(output, JSON.stringify(results, null, 2) + '\n');
socket.close();
