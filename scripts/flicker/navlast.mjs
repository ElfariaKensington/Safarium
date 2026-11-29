// node navlast.mjs <urlSubstring> <newUrl> — navigates the LAST page target whose url matches (newest tab).
const [,, match, url] = process.argv;
const list = (await (await fetch('http://localhost:9222/json')).json()).filter(t => t.type === 'page' && t.url.includes(match));
const t = list[list.length - 1];
if (!t) { console.error('no target'); process.exit(1); }
const ws = new WebSocket(t.webSocketDebuggerUrl); await new Promise(r => ws.onopen = r);
ws.onmessage = m => { const d = JSON.parse(m.data); if (d.id === 1) { console.log(JSON.stringify(d.result)); process.exit(0); } };
ws.send(JSON.stringify({ id: 1, method: 'Page.navigate', params: { url } }));
