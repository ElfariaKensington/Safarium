// The model supplies data only. These bundled scripts implement the available actions.
enum DescribedExtensionRuntime {
    static let page = #"""
    (() => {
      const sheet = new CSSStyleSheet();
      document.adoptedStyleSheets = [...document.adoptedStyleSheets, sheet];
      const words = [];
      for (const rule of describedPageRules) {
        const selector = rule.selector;
        let css;
        switch (rule.effect) {
          case 'hide': css = selector + ' { display: none !important; }'; break;
          case 'fullWidth': css = selector + ' { width: 100% !important; max-width: none !important; }'; break;
          case 'minimumFontSize': {
            const elements = document.querySelectorAll(selector);
            for (const element of Array.from(elements).slice(0, 5000)) {
              if (element.style && parseFloat(getComputedStyle(element).fontSize) < rule.value) {
                element.style.setProperty('font-size', rule.value + 'px', 'important');
              }
            }
            break;
          }
          case 'grayscale': css = 'html { filter: grayscale(1) !important; }'; break;
          case 'darkBackground':
            css = 'html, body { background-color: #17181b !important; color: #e8e9ed !important; }'; break;
          case 'highlightWord': words.push(rule.text.toLowerCase()); break;
        }
        if (css) {
          try { sheet.insertRule(css, sheet.cssRules.length); } catch {}
        }
      }

      if (!words.length || !globalThis.Highlight || !CSS.highlights || !document.body) return;
      const highlightName = 'safarium-described-' + chrome.runtime.id;
      sheet.insertRule('::highlight(' + highlightName + ') { background-color: #ffdf61; color: #202020; }');
      const matches = new Highlight();
      const walker = document.createTreeWalker(document.body, NodeFilter.SHOW_TEXT);
      for (let index = 0; index < 15000 && matches.size < 2000; index++) {
        const node = walker.nextNode();
        if (!node) break;
        if (node.parentElement?.closest('script, style, textarea, input, [contenteditable]')) continue;
        for (const word of words) {
          const text = node.data.toLowerCase();
          if (text.length !== node.length) continue;
          for (let offset = 0; matches.size < 2000;) {
            const position = text.indexOf(word, offset);
            if (position === -1) break;
            offset = position + word.length;
            const range = new Range();
            range.setStart(node, position);
            range.setEnd(node, offset);
            matches.add(range);
          }
        }
      }
      CSS.highlights.set(highlightName, matches);
    })();
    """#

    static let popupHTML = #"""
    <!doctype html>
    <html><head><meta charset="utf-8"><title>Described Extension</title>
    <style>
      :root { color-scheme: light dark; font: 13px system-ui; }
      body { min-width: 270px; margin: 0; padding: 16px; }
      h1 { font-size: 17px; margin: 0 0 6px; } h2 { font-size: 13px; margin: 0 0 6px; }
      p { margin: 0 0 8px; overflow-wrap: anywhere; }
      section { border-top: 1px solid GrayText; margin-top: 12px; padding-top: 12px; }
      button { font: inherit; padding: 4px 8px; }
      #content { max-height: 350px; overflow: auto; }
    </style></head>
    <body><h1 id="title"></h1><p id="summary"></p><p id="status" role="status"></p>
    <div id="content"></div><script src="popup-data.js"></script><script src="popup.js"></script></body></html>
    """#

    static let popup = #"""
    const status = document.getElementById('status');
    const content = document.getElementById('content');
    const { name, summary, hosts, rules } = describedPopup;
    document.getElementById('title').textContent = name;
    document.getElementById('summary').textContent = summary;

    function section(title) {
      const block = document.createElement('section');
      const heading = document.createElement('h2');
      heading.textContent = title;
      block.append(heading);
      content.append(block);
      return block;
    }
    function paragraph(block, text) {
      const row = document.createElement('p');
      row.textContent = text;
      block.append(row);
      return row;
    }

    function pageData() {
      return new Promise(resolve => {
        const response = event => { clearTimeout(timeout); resolve(event.detail); };
        const timeout = setTimeout(() => {
          window.removeEventListener('safarium-described-page', response);
          resolve(null);
        }, 7000);
        window.addEventListener('safarium-described-page', response, { once: true });
      });
    }

    async function run() {
      if (!hosts.length) {
        status.textContent = 'Website access is off. Change access in Edit Extension.';
        return;
      }
      if (!rules.length) {
        status.textContent = 'Page changes apply on ' + hosts.join(', ') + '. Refresh an open page to see the changes.';
        return;
      }
      status.textContent = 'Reading the active page…';
      const result = await pageData();
      status.textContent = '';
      if (!result) {
        status.textContent = 'Could not read this page. Open a website listed in Edit Extension and try again.';
        return;
      }
      for (const rule of rules) {
        switch (rule.effect) {
          case 'openGraph': {
            const block = section('Open Graph metadata');
            for (const [key, value] of result.openGraph) paragraph(block, key + ': ' + value);
            if (!result.openGraph.length) paragraph(block, 'This page has no Open Graph metadata.');
            break;
          }
          case 'readingTime': {
            const block = section('Reading time');
            paragraph(block, result.minutes ? 'About ' + result.minutes + ' min' : 'No readable text found.');
            break;
          }
          case 'pageCitation': {
            const block = section('Page citation');
            const citation = (result.title || 'Untitled page') + '. ' + result.url;
            paragraph(block, citation);
            const copy = document.createElement('button');
            copy.textContent = 'Copy citation';
            copy.onclick = async () => {
              try { await navigator.clipboard.writeText(citation); copy.textContent = 'Copied'; }
              catch { copy.textContent = 'Could not copy'; }
            };
            block.append(copy);
            break;
          }
          case 'focusTimer': {
            const block = section('Focus timer');
            const clock = paragraph(block, rule.value + ' min');
            const button = document.createElement('button');
            button.textContent = 'Start';
            button.onclick = () => {
              button.disabled = true;
              const end = Date.now() + rule.value * 60000;
              const interval = setInterval(() => {
                const seconds = Math.max(0, Math.ceil((end - Date.now()) / 1000));
                clock.textContent = seconds ? Math.floor(seconds / 60) + ':' + String(seconds % 60).padStart(2, '0') : 'Time’s up!';
                if (!seconds) { clearInterval(interval); button.disabled = false; }
              }, 250);
            };
            block.append(button);
            break;
          }
        }
      }
    }
    run().catch(() => {
      status.textContent = 'This page is unavailable. Open a website listed in Edit Extension and try again.';
    });
    """#
}
