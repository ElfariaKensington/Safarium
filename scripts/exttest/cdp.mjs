// Tiny CDP helper for extension debugging.
//   node cdp.mjs <port> list
//   node cdp.mjs <port> eval <targetUrlSubstring|targetId> '<expression>'   (awaits promises, prints JSON)
//   node cdp.mjs <port> open <url>                                          (new page target, prints id)
export async function targets(port) {
  return (await fetch(`http://127.0.0.1:${port}/json/list`)).json();
}
export function connect(wsUrl) {
  const ws = new WebSocket(wsUrl);
  let id = 0; const pending = new Map(); const listeners = [];
  ws.onmessage = (m) => {
    const d = JSON.parse(m.data);
    if (d.id && pending.has(d.id)) { const { res, rej } = pending.get(d.id); pending.delete(d.id); d.error ? rej(new Error(JSON.stringify(d.error))) : res(d.result); }
    else for (const l of listeners) l(d);
  };
  const ready = new Promise((r, j) => { ws.onopen = r; ws.onerror = j; });
  return {
    ready, ws,
    send: (method, params = {}, sessionId) => new Promise((res, rej) => { const i = ++id; pending.set(i, { res, rej }); ws.send(JSON.stringify({ id: i, method, params, sessionId })); }),
    on: (fn) => listeners.push(fn),
    close: () => ws.close(),
  };
}
export async function evalIn(port, match, expr, timeout = 15000) {
  const t = (await targets(port)).find((x) => x.id.startsWith(match) || x.url.includes(match));
  if (!t) throw new Error('no target ' + match);
  const c = connect(t.webSocketDebuggerUrl); await c.ready;
  const r = await Promise.race([
    c.send('Runtime.evaluate', { expression: expr, awaitPromise: true, returnByValue: true }),
    new Promise((_, j) => setTimeout(() => j(new Error('timeout')), timeout)),
  ]);
  c.close();
  if (r.exceptionDetails) throw new Error(JSON.stringify(r.exceptionDetails).slice(0, 800));
  return r.result.value;
}
if (import.meta.url === `file://${process.argv[1]}`) {
  const [port, cmd, a, b] = process.argv.slice(2);
  if (cmd === 'list') for (const t of await targets(port)) console.log(t.type.padEnd(16), t.id.slice(0, 8), t.url.slice(0, 140));
  else if (cmd === 'eval') console.log(JSON.stringify(await evalIn(port, a, b), null, 1));
  else if (cmd === 'open') { const r = await (await fetch(`http://127.0.0.1:${port}/json/new?${encodeURIComponent(a)}`, { method: 'PUT' })).json(); console.log(r.id); }
}
