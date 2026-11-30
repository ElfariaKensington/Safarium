// node cdp-eval.mjs <port> <expression>  — evaluate in the first page target, print JSON result
const [port, expr] = process.argv.slice(2);
const list = await (await fetch(`http://127.0.0.1:${port}/json`)).json();
const page = list.find(t => t.type === 'page' && !t.url.startsWith('devtools'));
const ws = new WebSocket(page.webSocketDebuggerUrl); await new Promise(r => ws.onopen = r);
ws.onmessage = e => { const d = JSON.parse(e.data); if (d.id === 1) { console.log(JSON.stringify(d.result?.result?.value ?? d)); process.exit(0); } };
ws.send(JSON.stringify({ id: 1, method: 'Runtime.evaluate', params: { expression: expr, returnByValue: true, awaitPromise: true } }));
setTimeout(() => { console.log('timeout'); process.exit(1); }, 10000);
