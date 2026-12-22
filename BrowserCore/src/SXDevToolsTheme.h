// Safari Web Inspector look for the Chromium DevTools frontend.
//
// Values come from Safari's own Web Inspector stylesheet
// (/System/Library/PrivateFrameworks/WebInspectorUI.framework/Resources/Main.css, macOS light and dark):
//  - tab bar: 29px, hsl(0,0%,90%) / hsl(0,0%,8%); bordered cell tabs (hsl(0,0%,85%) / hsl(0,0%,36%)), selected tab is the
//    content background (white / hsl(0,0%,21%)), hover hsl(0,0%,84%) / hsl(0,0%,7%), label alpha 0.6 / 0.7 hover / 0.8 selected;
//  - sidebar and drawer tab strips: Safari's text-only radio buttons (accent pill with white text when selected);
//  - 11px system UI font, Menlo 11px code, WebKit syntax colours, DOM selection hsl(212,92%,54%) with white text when
//    focused and hsl(0,0%,83%) / 15% white when not;
//  - Safari's docked layout: no title row, the close and dock buttons sit at the start of the tab bar. They post
//    "__sxdt:<action>" console messages that SXDevToolsClient turns into native dock changes; native code calls
//    window.__sxDevToolsDock(mode) to say where the inspector is.
//
// Two layers: :root custom properties (DevTools derives its colours and fonts from them and they inherit into every
// shadow root), and a stylesheet added to the document and every shadow root (existing ones, and new ones through an
// attachShadow hook) for what variables cannot reach. Tab text keeps one weight: DevTools sizes tabs from their text.
#pragma once

static const char kSXDevToolsThemeJS[] = R"SXJS(
(() => {
  if (window.__sxSafariTheme) return;
  window.__sxSafariTheme = true;

  const ROOT_CSS = `
:root {
  --default-font-family: -apple-system, system-ui, sans-serif !important;
  --monospace-font-family: Menlo, monospace !important;
  --source-code-font-family: Menlo, monospace !important;
  --monospace-font-size: 11px !important;
  --source-code-font-size: 11px !important;

  --sx-fg-l: 0%;
  --sx-tab-bar-bg: hsl(0,0%,90%);
  --sx-tab-border: hsl(0,0%,85%);
  --sx-tab-border-hover: hsl(0,0%,75%);
  --sx-tab-selected-bg: white;
  --sx-tab-hover-bg: hsl(0,0%,84%);
  --sx-glyph: hsl(0,0%,30%);
  --sx-glyph-pressed: hsl(0,0%,15%);
  --sx-glyph-active: hsl(212,92%,54%);
  --sx-sel: hsl(212,92%,54%);
  --sx-sel-unfocused: hsl(0,0%,83%);
  --sx-border: hsl(0,0%,70%);
  --sx-panel: hsl(0,0%,96%);
  --sx-content: white;
  --sx-text: black;
  --sx-text-secondary: hsl(0,0%,50%);

  --sys-color-cdt-base: var(--sx-panel) !important;
  --sys-color-cdt-base-container: var(--sx-content) !important;
  --sys-color-base: var(--sx-content) !important;
  --sys-color-base-container: var(--sx-panel) !important;
  --sys-color-header-container: var(--sx-panel) !important;
  --sys-color-surface: var(--sx-content) !important;
  --sys-color-surface1: hsl(0,0%,97%) !important;
  --sys-color-surface2: var(--sx-panel) !important;
  --sys-color-surface3: hsl(0,0%,95%) !important;
  --sys-color-surface4: hsl(0,0%,94%) !important;
  --sys-color-surface5: hsl(0,0%,93%) !important;
  --sys-color-divider: hsl(0,0%,85%) !important;
  --sys-color-divider-prominent: var(--sx-border) !important;
  --sys-color-on-base-divider: hsl(0,0%,85%) !important;
  --sys-color-neutral-outline: var(--sx-border) !important;
  --sys-color-on-surface: var(--sx-text) !important;
  --sys-color-on-surface-subtle: var(--sx-text-secondary) !important;
  --sys-color-token-subtle: var(--sx-text-secondary) !important;
  --sys-color-primary: var(--sx-glyph-active) !important;
  --sys-color-neutral-container: var(--sx-sel-unfocused) !important;

  --sys-color-token-tag: hsl(309,85%,35%) !important;
  --sys-color-token-keyword: hsl(309,85%,35%) !important;
  --sys-color-token-atom: hsl(309,85%,35%) !important;
  --sys-color-token-builtin: hsl(309,85%,35%) !important;
  --sys-color-token-attribute: hsl(44,53%,33%) !important;
  --sys-color-token-attribute-value: hsl(1,79%,42%) !important;
  --sys-color-token-string: hsl(1,79%,42%) !important;
  --sys-color-token-string-special: hsl(20,100%,44%) !important;
  --sys-color-token-number: hsl(248,100%,40%) !important;
  --sys-color-token-comment: hsl(119,100%,22%) !important;
  --sys-color-token-meta: hsl(0,0%,75%) !important;
  --sys-color-token-property: var(--sx-text) !important;
  --sys-color-token-property-special: var(--sx-text) !important;
  --sys-color-token-variable: var(--sx-text) !important;
  --sys-color-token-definition: var(--sx-text) !important;
}
:root.theme-with-dark-background {
  --sx-fg-l: 100%;
  --sx-tab-bar-bg: hsl(0,0%,8%);
  --sx-tab-border: hsl(0,0%,36%);
  --sx-tab-border-hover: hsl(0,0%,36%);
  --sx-tab-selected-bg: hsl(0,0%,21%);
  --sx-tab-hover-bg: hsl(0,0%,7%);
  --sx-glyph: hsl(0,0%,80%);
  --sx-glyph-pressed: hsl(0,0%,90%);
  --sx-glyph-active: hsl(212,100%,71%);
  --sx-sel: hsl(219,80%,43%);
  --sx-sel-unfocused: hsla(0,0%,100%,0.15);
  --sx-border: hsl(0,0%,33%);
  --sx-panel: hsl(0,0%,24%);
  --sx-content: hsl(0,0%,21%);
  --sx-text: hsl(0,0%,88%);
  --sx-text-secondary: hsl(0,0%,65%);

  --sys-color-surface1: hsl(0,0%,23%) !important;
  --sys-color-surface3: hsl(0,0%,25%) !important;
  --sys-color-surface4: hsl(0,0%,26%) !important;
  --sys-color-surface5: hsl(0,0%,27%) !important;
  --sys-color-divider: var(--sx-border) !important;
  --sys-color-on-base-divider: var(--sx-border) !important;

  --sys-color-token-tag: hsl(299,71%,80%) !important;
  --sys-color-token-keyword: hsl(299,71%,80%) !important;
  --sys-color-token-atom: hsl(299,71%,80%) !important;
  --sys-color-token-builtin: hsl(218,64%,76%) !important;
  --sys-color-token-attribute: hsl(27,100%,80%) !important;
  --sys-color-token-attribute-value: hsl(28,84%,63%) !important;
  --sys-color-token-string: hsl(28,84%,63%) !important;
  --sys-color-token-string-special: hsl(20,100%,64%) !important;
  --sys-color-token-number: hsl(276,100%,85%) !important;
  --sys-color-token-comment: hsl(119,40%,72%) !important;
  --sys-color-token-meta: hsl(0,0%,60%) !important;
}
body { font-size: 11px; }`;

  const PART_CSS = `
.tabbed-pane-tab-slider { display: none !important; }

/* Main tab bar: Safari's bordered cell tabs. */
:host(.main-tabbed-pane) .tabbed-pane-header {
  height: 29px !important;
  min-height: 29px !important;
  background: var(--sx-tab-bar-bg) !important;
  border-bottom: 1px solid var(--sx-tab-border) !important;
  box-shadow: none !important;
}
/* Safari's tabs share the bar's width. DevTools measures tabs by adding .measuring copies to the same tablist and
   then gives each its measured width, so only stretch outside a measuring pass. The overflow chevron stays last. */
:host(.main-tabbed-pane) .tabbed-pane-header-contents { display: flex !important; height: 28px !important; }
:host(.main-tabbed-pane) .tabbed-pane-header-tabs { display: flex !important; flex: 1 1 auto; min-width: 0; height: 100% !important; overflow: hidden; }
:host(.main-tabbed-pane) .tabbed-pane-header-tabs-drop-down-container { float: none !important; flex: none; }
:host(.main-tabbed-pane) .tabbed-pane-header-tabs:not(:has(> .measuring)) > .tabbed-pane-header-tab { flex-grow: 1; }
:host(.main-tabbed-pane) .tabbed-pane-header-tab {
  flex-shrink: 0;
  justify-content: center;
  height: 28px !important;
  margin: 0 !important;
  padding: 0 8px !important;
  border: none !important;
  border-inline-start: 1px solid var(--sx-tab-border) !important;
  border-radius: 0 !important;
  background: var(--sx-tab-bar-bg) !important;
  color: hsla(0,0%,var(--sx-fg-l),0.6) !important;
  font-size: 11px !important;
  font-weight: 400 !important;
  line-height: 15px !important;
}
:host(.main-tabbed-pane) .tabbed-pane-header-tab:last-child { border-inline-end: 1px solid var(--sx-tab-border) !important; }
:host(.main-tabbed-pane) .tabbed-pane-header-tab:not(.selected):hover {
  background: var(--sx-tab-hover-bg) !important;
  border-inline-start-color: var(--sx-tab-border-hover) !important;
  color: hsla(0,0%,var(--sx-fg-l),0.7) !important;
}
:host(.main-tabbed-pane) .tabbed-pane-header-tab:not(.selected):hover + .tabbed-pane-header-tab {
  border-inline-start-color: var(--sx-tab-border-hover) !important;
}
:host(.main-tabbed-pane) .tabbed-pane-header-tab.selected {
  background: var(--sx-tab-selected-bg) !important;
  color: hsla(0,0%,var(--sx-fg-l),0.8) !important;
}
:host(.main-tabbed-pane) .tabbed-pane-header-tab .tabbed-pane-header-tab-title { color: inherit !important; }
:host(.main-tabbed-pane) .tabbed-pane-header-tab::before,
:host(.main-tabbed-pane) .tabbed-pane-header-tab::after { display: none !important; }

/* Sidebar and drawer tabs share a vertical center with their overflow menu. */
:host(:not(.main-tabbed-pane)) .tabbed-pane-header-contents {
  display: flex !important;
  align-items: center !important;
  height: 100% !important;
}
:host(:not(.main-tabbed-pane)) .tabbed-pane-header-tabs {
  display: flex !important;
  align-items: center !important;
  height: 100% !important;
  min-width: 0;
}
:host(:not(.main-tabbed-pane)) .tabbed-pane-header-tabs-drop-down-container {
  float: none !important;
  display: flex !important;
  align-items: center !important;
  align-self: center !important;
  flex: none;
}
:host(:not(.main-tabbed-pane)) .tabbed-pane-header-tab {
  display: flex !important;
  align-items: center !important;
  align-self: center;
  flex-shrink: 0;
  box-sizing: border-box !important;
  height: 17px !important;
  margin: 0 2px !important;
  padding: 0 6px !important;
  border: none !important;
  border-radius: 3px !important;
  background: transparent !important;
  color: var(--sx-text) !important;
  font-size: 11px !important;
  font-weight: 400 !important;
  line-height: normal !important;
}
:host(:not(.main-tabbed-pane)) .tabbed-pane-header-tab .tabbed-pane-header-tab-title { color: inherit !important; }
:host(:not(.main-tabbed-pane)) .tabbed-pane-header-tab.selected { background: var(--sx-glyph-active) !important; color: white !important; }
:host(:not(.main-tabbed-pane)) .tabbed-pane-header-tab:not(.selected):hover {
  background: color-mix(in srgb, var(--sx-glyph-active) 50%, transparent) !important;
  color: white !important;
}
:host(:not(.main-tabbed-pane)) .tabbed-pane-header-tab::before,
:host(:not(.main-tabbed-pane)) .tabbed-pane-header-tab::after { display: none !important; }

/* DOM tree selection. */
.elements-tree-outline li.selected > .selection { background-color: var(--sx-sel-unfocused) !important; }
.elements-tree-outline:focus-within li.selected > .selection { background-color: var(--sx-sel) !important; }
.elements-tree-outline:focus-within li.selected > .tree-element-title,
.elements-tree-outline:focus-within li.selected > .tree-element-title * { color: white !important; }

/* Close and dock buttons at the start of the main tab bar. */
.sx-dock { display: flex; flex: none; align-items: center; height: 100%; padding-inline-start: 4px; }
.sx-dock > button {
  all: unset;
  display: flex; align-items: center; justify-content: center;
  width: 26px; height: 100%; margin: 0 2px;
  color: var(--sx-glyph);
}
.sx-dock > button:active { color: var(--sx-glyph-pressed); }
.sx-dock > button:focus-visible { outline: auto -webkit-focus-ring-color; }
.sx-dock > button > svg { width: 16px; height: 16px; }
.sx-dock > .sx-divider { width: 1px; height: 16px; margin: 1px 4px 0; background: var(--sx-tab-border); }`;

  const addStyle = (root, css, id) => {
    if (!root || (root.querySelector && root.querySelector('style[data-sx-theme="' + id + '"]'))) return;
    const s = document.createElement('style');
    s.dataset.sxTheme = id;
    s.textContent = css;
    (root === document ? document.head || document.documentElement : root).appendChild(s);
  };
  const styleTree = (root) => {
    addStyle(root, PART_CSS, 'part');
    for (const el of root.querySelectorAll('*')) {
      if (el.shadowRoot) styleTree(el.shadowRoot);
    }
  };

  // Glyphs: 16pt outline drawings in the style of Safari's.
  const svg = (body) => '<svg viewBox="0 0 16 16" fill="none" stroke="currentColor" stroke-width="1">' + body + '</svg>';
  const WINDOW = '<rect x="1.5" y="2.5" width="13" height="11" rx="1"/>';
  const BUTTONS = {
    close: { title: 'Close', glyph: svg('<path d="M4.5 4.5l7 7M11.5 4.5l-7 7"/>') },
    left: { title: 'Dock to Left of Window', glyph: svg(WINDOW + '<path d="M6.5 3v10"/>') },
    bottom: { title: 'Dock to Bottom of Window', glyph: svg(WINDOW + '<path d="M2 9.5h12"/>') },
    right: { title: 'Dock to Right of Window', glyph: svg(WINDOW + '<path d="M9.5 3v10"/>') },
    separate: { title: 'Detach into Separate Window', glyph: svg('<rect x="1.5" y="5.5" width="9" height="8" rx="1"/><path d="M5.5 5.5v-2a1 1 0 0 1 1-1h7a1 1 0 0 1 1 1v6a1 1 0 0 1-1 1h-3"/>') },
  };
  let dockMode = null;
  const mainHeader = () => {
    const host = document.querySelector('.main-tabbed-pane');
    return host && host.shadowRoot ? host.shadowRoot.querySelector('.tabbed-pane-header') : null;
  };
  const renderDock = () => {
    const header = mainHeader();
    if (!header || !dockMode) return;
    let group = header.querySelector(':scope > .sx-dock');
    if (group && group.dataset.mode === dockMode) return;
    if (!group) {
      addStyle(header.getRootNode(), PART_CSS, 'part');
      group = document.createElement('div');
      group.className = 'sx-dock';
      header.insertBefore(group, header.firstChild);
    }
    group.dataset.mode = dockMode;
    group.textContent = '';
    const actions = (dockMode === 'separate' && !window.__sxDevToolsFrameless ? [] : ['close'])
        .concat(['left', 'bottom', 'right', 'separate'].filter(m => m !== dockMode));
    for (const action of actions) {
      const b = document.createElement('button');
      b.title = BUTTONS[action].title;
      b.setAttribute('aria-label', BUTTONS[action].title);
      b.innerHTML = BUTTONS[action].glyph;
      b.addEventListener('click', (e) => { e.stopPropagation(); console.debug('__sxdt:' + action); });
      group.appendChild(b);
    }
    const divider = document.createElement('div');
    divider.className = 'sx-divider';
    group.appendChild(divider);
  };
  window.__sxDevToolsDock = (mode) => { dockMode = mode; renderDock(); };

  const origAttach = Element.prototype.attachShadow;
  Element.prototype.attachShadow = function (init) {
    const root = origAttach.call(this, init);
    // DevTools fills a new shadow root right after creating it; add ours after its own styles.
    queueMicrotask(() => addStyle(root, PART_CSS, 'part'));
    return root;
  };

  addStyle(document, ROOT_CSS, 'root');
  styleTree(document);
  // Shadow roots created before this script ran inside subtrees that render later, and the main tab bar, which
  // DevTools builds after load.
  let passes = 0;
  const timer = setInterval(() => {
    styleTree(document);
    renderDock();
    if (++passes >= 6) clearInterval(timer);
  }, 500);
  // DevTools can rebuild the tab bar (e.g. on a frontend reload of the panel); put the buttons back.
  setInterval(renderDock, 1000);
})();
)SXJS";
