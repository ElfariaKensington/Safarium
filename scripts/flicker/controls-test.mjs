// Browser integration checks against scripts/bughunt/controls.html in an isolated Safarium instance.
// Usage: node controls-test.mjs <CDP port> <output directory>
import assert from 'node:assert/strict';
import { mkdirSync, writeFileSync } from 'node:fs';
import { resolve } from 'node:path';
const [port, output] = process.argv.slice(2);
assert(port && output, 'Expected CDP port and output directory');
mkdirSync(output, {recursive: true});
const target = (await (await fetch(`http://127.0.0.1:${port}/json/list`)).json())
  .find(t => t.type === 'page' && t.url === 'http://127.0.0.1:8769/controls.html');
assert(target, 'Expected isolated form-control fixture');
const ws = new WebSocket(target.webSocketDebuggerUrl);
await new Promise(resolve => ws.onopen = resolve);
let nextID = 0; const pending = new Map(); const events = [];
ws.onmessage = ({data}) => {
  const response = JSON.parse(data);
  if (response.id) { pending.get(response.id)?.(response); pending.delete(response.id); }
  else events.push(response);
};
async function send(method, params = {}) {
  const id = ++nextID;
  const response = new Promise(resolve => pending.set(id, resolve));
  ws.send(JSON.stringify({id, method, params}));
  const result = await response;
  assert(!result.error, JSON.stringify(result.error));
  return result.result;
}
async function evaluate(expression) {
  const result = await send('Runtime.evaluate', {expression, returnByValue: true, awaitPromise: true, userGesture: true});
  assert(!result.exceptionDetails, JSON.stringify(result.exceptionDetails));
  return result.result.value;
}
async function screenshot(name) {
  const shot = await send('Page.captureScreenshot', {format: 'png'});
  writeFileSync(resolve(output, `${name}.png`), Buffer.from(shot.data, 'base64'));
}
await send('Page.enable');
await send('Page.reload');
for (let i = 0; i < 50; i++) {
  if (await evaluate('document.readyState === "complete" && typeof controlEvents !== "undefined"')) break;
  await new Promise(resolve => setTimeout(resolve, 100));
}
const results = [];
for (const theme of ['light', 'dark']) {
  await send('Emulation.setEmulatedMedia', {features: [{name: 'prefers-color-scheme', value: theme}]});
  const styles = await evaluate(`(()=>{
    const get = (selector, pseudo) => { const s=getComputedStyle(document.querySelector(selector), pseudo);
      return {background:s.backgroundColor, color:s.color, radius:s.borderRadius, border:s.borderTopWidth,
        width:s.width, height:s.height, opacity:s.opacity}; };
    return {file:get('#file','::file-selector-button'), date:get('#date'), color:get('#color'),
      customFile:get('.authored[type=file]','::file-selector-button'), customDate:get('.authored[type=date]'),
      customColor:get('.authored[type=color]'), disabledDate:get('input[type=date]:disabled')}; })()`);
  assert.equal(styles.file.radius, '5.5px');
  assert.equal(styles.date.radius, '5px');
  assert.equal(styles.color.radius, '999px');
  assert.equal(styles.color.width, '44px');
  assert.equal(styles.color.height, '23px');
  assert.equal(styles.customFile.background, 'rgb(132, 40, 194)');
  assert.equal(styles.customFile.radius, '0px');
  assert.equal(styles.customDate.border, '3px');
  assert.equal(styles.customDate.radius, '0px');
  assert.equal(styles.customColor.background, 'rgb(238, 224, 250)');
  assert.equal(styles.disabledDate.opacity, '0.45');
  results.push({theme, styles});
  await screenshot(`controls-${theme}`);
}
await send('Emulation.setEmulatedMedia', {features: [{name: 'prefers-color-scheme', value: 'light'}]});
assert.deepEqual(await evaluate(`(()=>{const d=document.querySelector('input[type=date][min]');
  d.value='2025-12-03'; const invalid=d.validity.rangeUnderflow;
  d.value='2026-12-03'; return [invalid,d.checkValidity(),d.valueAsNumber>0];})()`), [true,true,true]);
await send('Page.setInterceptFileChooserDialog', {enabled: true});
await evaluate(`document.querySelector('#file').click()`);
assert(events.some(event => event.method === 'Page.fileChooserOpened'), 'File button still opens the real chooser');
const fixture = resolve(output, 'selected-file.txt');
writeFileSync(fixture, 'Safarium form control selection test\n');
const {root} = await send('DOM.getDocument');
const {nodeId} = await send('DOM.querySelector', {nodeId: root.nodeId, selector: '#file'});
await send('DOM.setFileInputFiles', {nodeId, files: [fixture]});
assert.equal(await evaluate(`document.querySelector('#file').files[0].name`), 'selected-file.txt');
assert(await evaluate(`controlEvents.some(e=>e.id==='file' && e.type==='change')`));
assert.equal(await evaluate(`document.querySelector('#color').value`), '#3478f6');
assert.deepEqual(await evaluate(`['date','color','file'].map(type=>document.querySelector('input[type='+type+']:disabled').disabled)`), [true,true,true]);
await evaluate(`window.pickerCalls=0; window.pickerError=null;
  window.originalShowPicker=HTMLInputElement.prototype.showPicker;
  HTMLInputElement.prototype.showPicker=function(){ ++pickerCalls;
    try { return originalShowPicker.call(this); } catch(e) { pickerError=e.name; throw e; } };`);
const point = await evaluate(`(()=>{const r=document.querySelector('#date').getBoundingClientRect();
  // Patched Chromium dispatches CDP coordinates in the full host, including the native toolbar inset.
  return {x:r.x+r.width/2,y:r.y+r.height/2+(outerHeight-innerHeight)};})()`);
await send('Input.dispatchMouseEvent', {type: 'mousePressed', ...point, button: 'left', clickCount: 1});
await send('Input.dispatchMouseEvent', {type: 'mouseReleased', ...point, button: 'left', clickCount: 1});
await new Promise(resolve => setTimeout(resolve, 30));
assert.deepEqual(await evaluate('[pickerCalls,pickerError]'), [1,null], 'Clicking the date field opens its native picker');
await send('Input.dispatchKeyEvent', {type: 'keyDown', key: 'Escape', code: 'Escape', windowsVirtualKeyCode: 27});
await send('Input.dispatchKeyEvent', {type: 'keyUp', key: 'Escape', code: 'Escape', windowsVirtualKeyCode: 27});
await evaluate(`document.addEventListener('click', e=>e.preventDefault(), {once:true}); pickerCalls=0;`);
await send('Input.dispatchMouseEvent', {type: 'mousePressed', ...point, button: 'left', clickCount: 1});
await send('Input.dispatchMouseEvent', {type: 'mouseReleased', ...point, button: 'left', clickCount: 1});
await new Promise(resolve => setTimeout(resolve, 30));
assert.equal(await evaluate('pickerCalls'), 0, 'Author cancellation must suppress the calendar');
await evaluate('HTMLInputElement.prototype.showPicker=originalShowPicker');
writeFileSync(resolve(output, 'controls-report.json'), JSON.stringify(results, null, 2)+'\n');
console.log('PASS: light/dark styles, author overrides, date constraints and native picker activation/cancellation, native file chooser, selection and change events, disabled states');
ws.close();
