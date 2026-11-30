import { connect } from './cdp.mjs';
const port = process.argv[2];
const v = await (await fetch(`http://127.0.0.1:${port}/json/version`)).json();
const c = connect(v.webSocketDebuggerUrl); await c.ready;
const { targetInfos } = await c.send('Target.getTargets');
for (const t of targetInfos) if (t.type === 'page') console.log(t.targetId.slice(0, 8), t.browserContextId, t.url.slice(0, 80));
c.close();
