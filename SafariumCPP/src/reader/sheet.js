// Runs in the main frame's isolated Reader world. The document never gets
// the action queue, the article nodes or a callable provider binding.
function element(tag, id) {
  const node = document.createElement(tag);
  if (id) node.id = id;
  return node;
}

// The page may have replaced the article while the old sheet was closing.
const candidate = findReaderCandidate();
if (!candidate.available || !candidate.root) return false;
const extracted = extractArticle(candidate.root);
if (!extracted.body.textContent.trim()) return false;
const existing = window.__safariumReader;
if (existing?.overlay.isConnected) {
  existing.show(prefs, extracted, getComputedStyle(candidate.root).direction);
  return true;
}
const article = extracted.article;
let {heading, body} = extracted;

const surround = {white: '#e6e6e6', sepia: '#ece1cb', gray: '#3a3a3d', black: '#08080a'};
const fonts = {
  athelas: 'Athelas, Georgia, serif',
  charter: 'Charter, "New York", SafariumReader, Georgia, serif',
  georgia: 'Georgia, serif',
  iowan: '"Iowan Old Style", Georgia, serif',
  newyork: '"New York", ui-serif, Georgia, serif',
  palatino: 'Palatino, "Palatino Linotype", serif',
  sf: '-apple-system, BlinkMacSystemFont, system-ui, "Helvetica Neue", sans-serif',
  seravek: 'Seravek, -apple-system, sans-serif',
  times: '"Times New Roman", Times, serif'
};

const overlay = element('div', 'safarium-reader-overlay');
const backdrop = element('div', 'safarium-reader-backdrop');
const scroller = element('div', 'safarium-reader-scroll');
for (const node of [overlay, backdrop, scroller]) {
  node.style.cssText = 'all:initial!important;display:block!important;position:fixed!important;' +
    'inset:0!important;overflow:hidden!important;box-sizing:border-box!important;';
}
function set(node, name, value) { node.style.setProperty(name, value, 'important'); }
set(overlay, 'z-index', '2147483647');
set(backdrop, 'pointer-events', 'none');
set(scroller, 'overflow-y', 'auto');
scroller.tabIndex = -1;
overlay.append(backdrop, scroller);

// Keep the scroll container visible to the browser's native scroll routing.
// A closed shadow tree isolates the actual article from site CSS and scripts.
const shadow = scroller.attachShadow({mode: 'closed'});
const style = new CSSStyleSheet();
style.replaceSync(sheetCSS);
shadow.adoptedStyleSheets = [style];
const sheet = element('main', 'safarium-reader-sheet');
sheet.dir = getComputedStyle(candidate.root).direction;
sheet.append(article);
shadow.append(sheet);

const summary = element('section', 'safarium-reader-summary');
const button = element('button');
button.type = 'button';
button.setAttribute('aria-controls', 'safarium-reader-result');
const icon = document.createElementNS('http://www.w3.org/2000/svg', 'svg');
icon.setAttribute('viewBox', '0 0 16 16');
icon.setAttribute('aria-hidden', 'true');
const path = document.createElementNS(icon.namespaceURI, 'path');
path.setAttribute('d', 'M11.5 2H4A2.5 2.5 0 0 0 1.5 4.5v6A2.5 2.5 0 0 0 4 13h10m-2-2 2 2-2 2M5 5.5h7M5 8.5h4');
path.setAttribute('fill', 'none');
path.setAttribute('stroke', 'currentColor');
path.setAttribute('stroke-width', '1.15');
path.setAttribute('stroke-linecap', 'round');
path.setAttribute('stroke-linejoin', 'round');
icon.append(path);
const label = element('span');
button.append(icon, label);
const result = element('div', 'safarium-reader-result');
result.setAttribute('role', 'status');
result.setAttribute('aria-live', 'polite');
summary.append(button, result);
article.insertBefore(summary, body);

let waiting, pending, serial = 0, phase;
function send(action) {
  if (!waiting) { pending = action; return; }
  const reply = waiting;
  waiting = null;
  reply(action);
}
function nextAction() {
  if (pending) {
    const action = pending;
    pending = null;
    return Promise.resolve(action);
  }
  if (!overlay.isConnected || overlay.classList.contains('sr-exiting')) return Promise.resolve(null);
  return new Promise(resolve => { waiting = resolve; });
}
function renderSummary(state, text = '') {
  phase = state;
  label.textContent = state === 'working' ? 'Summarizing… Cancel' :
    state === 'done' ? 'Summary' : state === 'error' ? 'Try Again' : 'Summarize';
  result.textContent = text;
  result.hidden = !text;
  button.setAttribute('aria-expanded', String(!!text));
  button.title = state === 'working' ? 'Cancel' : state === 'done' ? 'Show or hide summary' :
    'Summarize this article with the AI provider in Settings';
}
function finishSummary(id, text, failed) {
  if (id === serial && phase === 'working') renderSummary(failed ? 'error' : 'done', text);
}
renderSummary('ready');
button.addEventListener('click', event => {
  if (!event.isTrusted || !overlay.isConnected || overlay.classList.contains('sr-exiting')) return;
  if (phase === 'done') {
    result.hidden = !result.hidden;
    button.setAttribute('aria-expanded', String(!result.hidden));
    return;
  }
  if (phase === 'working') {
    renderSummary('ready');
    send({action: 'cancel', id: ++serial});
    return;
  }
  // Send only rendered article text. No URL, surrounding page or markup.
  const text = body.innerText.trim();
  if (!text) return;
  renderSummary('working');
  send({action: 'summarize', id: ++serial, title: heading.innerText.slice(0, 512).toWellFormed(),
        text: text.slice(0, 20000).toWellFormed()});
});

function applyPrefs() {
  const theme = Object.hasOwn(surround, prefs.theme) ? prefs.theme : 'white';
  scroller.dataset.srTheme = overlay.dataset.srTheme = theme;
  overlay.dataset.srFont = prefs.font;
  set(backdrop, 'background-color', surround[theme]);
  set(scroller, 'color-scheme', ['gray', 'black'].includes(theme) ? 'dark' : 'light');
  article.style.fontFamily = Object.hasOwn(fonts, prefs.font) ? fonts[prefs.font] : fonts.sf;
}
window.__safariumReaderSetTheme = id => {
  if (!Object.hasOwn(surround, id)) return;
  prefs.theme = id;
  prefs.customTheme = true;
  applyPrefs();
};
window.__safariumReaderSetFont = id => {
  if (!Object.hasOwn(fonts, id)) return;
  prefs.font = id;
  applyPrefs();
};
window.__safariumReaderSetDark = dark => {
  if (prefs.customTheme) return;
  prefs.theme = dark ? 'black' : 'white';
  applyPrefs();
};

const html = document.documentElement;
const previousFocus = document.activeElement;
const overflow = ['overflow-x', 'overflow-y'].map(name =>
  [name, html.style.getPropertyValue(name), html.style.getPropertyPriority(name)]);
const offscreen = 'translate3d(0,calc(100vh + 48px),0)';
const reduced = () => prefs.reduced || matchMedia('(prefers-reduced-motion: reduce)').matches;
let timer, animation, locked = false;
function stopTransition() {
  clearTimeout(timer);
  cancelAnimationFrame(animation);
  scroller.removeEventListener('transitionend', complete);
}
function complete(event) {
  if (event && (event.target !== scroller || !['transform', 'opacity'].includes(event.propertyName))) return;
  if (overlay.classList.contains('sr-exiting')) destroy();
  else overlay.dataset.srState = 'open';
}
function show(options, next, direction) {
  stopTransition();
  // Reuse the transitioning sheet, but never carry a summary over to a
  // replacement article in the same document.
  if (next) {
    if (!heading.isEqualNode(next.heading) || !body.isEqualNode(next.body)) {
      ++serial;
      renderSummary('ready');
      scroller.scrollTop = 0;
    }
    heading = next.heading;
    body = next.body;
    article.replaceChildren(...next.article.childNodes);
    article.insertBefore(summary, body);
    sheet.dir = direction;
  }
  prefs = options;
  applyPrefs();
  const fade = reduced();
  overlay.classList.remove('sr-exiting');
  overlay.dataset.srState = 'entering';
  set(html, 'overflow', 'hidden');
  locked = true;
  set(overlay, 'pointer-events', 'auto');
  set(scroller, 'pointer-events', 'auto');
  set(backdrop, 'transition', fade ? 'opacity 150ms ease' :
    'opacity 280ms cubic-bezier(0.22,1,0.36,1),background-color 200ms ease');
  set(scroller, 'transition', fade ? 'opacity 160ms ease' : 'transform 340ms cubic-bezier(0.22,1,0.36,1)');
  set(scroller, 'overflow-y', 'auto');
  if (!overlay.isConnected) {
    set(scroller, 'transform', fade ? 'none' : offscreen);
    set(scroller, 'opacity', fade ? '0' : '1');
    set(backdrop, 'opacity', '0');
    html.append(overlay);
  }
  void overlay.offsetHeight;
  scroller.addEventListener('transitionend', complete);
  animation = requestAnimationFrame(() => {
    overlay.classList.add('sr-open');
    set(backdrop, 'opacity', '1');
    set(scroller, 'transform', fade ? 'none' : 'translate3d(0,0,0)');
    set(scroller, 'opacity', '1');
    scroller.focus({preventScroll: true});
    timer = setTimeout(complete, fade ? 220 : 420);
  });
}
function release() {
  stopTransition();
  pending = null;
  send(null);
  if (phase === 'working') { ++serial; renderSummary('ready'); }
  if (locked) {
    for (const args of overflow) html.style.setProperty(...args);
    locked = false;
  }
}
function hide(reduce) {
  release();
  prefs.reduced = reduce;
  const fade = reduced();
  set(overlay, 'pointer-events', 'none');
  set(scroller, 'pointer-events', 'none');
  set(scroller, 'overflow-y', 'hidden');
  overlay.classList.remove('sr-open');
  overlay.classList.add('sr-exiting');
  overlay.dataset.srState = 'exiting';
  set(backdrop, 'transition', 'opacity 180ms ease-out');
  set(backdrop, 'opacity', '0');
  scroller.addEventListener('transitionend', complete);
  set(scroller, 'transition', fade ? 'opacity 140ms ease' : 'transform 280ms cubic-bezier(0.38,0,0.25,1)');
  set(scroller, fade ? 'opacity' : 'transform', fade ? '0' : offscreen);
  timer = setTimeout(destroy, fade ? 200 : 360);
}
function destroy() {
  if (window.__safariumReader?.overlay !== overlay) return;
  release();
  observer.disconnect();
  window.removeEventListener('pagehide', destroy);
  const restoreFocus = document.activeElement === scroller;
  overlay.remove();
  if (restoreFocus && previousFocus?.isConnected) previousFocus.focus({preventScroll: true});
  delete window.__safariumReader;
  delete window.__safariumReaderSetTheme;
  delete window.__safariumReaderSetDark;
  delete window.__safariumReaderSetFont;
}
const observer = new MutationObserver(() => { if (!overlay.isConnected) destroy(); });
window.__safariumReader = {show, hide, nextAction, finishSummary, overlay, article, scroller};
show(prefs);
observer.observe(html, {childList: true});
window.addEventListener('pagehide', destroy);
return true;
