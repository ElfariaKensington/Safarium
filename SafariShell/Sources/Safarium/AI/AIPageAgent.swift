import Foundation

/// JavaScript the AI gate runs in an isolated world of the page (`Page.createIsolatedWorld`): page scripts cannot
/// see or tamper with it, it shares only the DOM. Elements get stable `data-sxai` refs. Values of password,
/// card and one-time-code fields are never returned.
enum AIPageAgent {
    static func expression(op: String, args: [String: Any]) -> String {
        let a = (try? JSONSerialization.data(withJSONObject: args)) .flatMap { String(data: $0, encoding: .utf8) } ?? "{}"
        let o = (try? JSONSerialization.data(withJSONObject: [op])).flatMap { String(data: $0, encoding: .utf8) } ?? "[\"\"]"
        return "(\(source))(\(o)[0], \(a))"
    }

    static let source = #"""
async function (op, a) {
  a = a || {};
  const VW = innerWidth, VH = innerHeight;
  const clean = s => String(s == null ? '' : s).replace(/\s+/g, ' ').trim();
  const cut = (s, n) => (s.length > n ? s.slice(0, n - 1) + '…' : s);
  const q = s => '"' + cut(clean(s), 80).replace(/"/g, "'") + '"';
  const sensitive = el => {
    if (!(el instanceof HTMLInputElement) && !(el instanceof HTMLTextAreaElement)) return false;
    const t = (el.type || '').toLowerCase(), ac = (el.autocomplete || '').toLowerCase();
    const id = ((el.name || '') + ' ' + (el.id || '')).toLowerCase();
    return t === 'password' || /password|cc-|one-time-code|card/.test(ac) ||
           /passw|pwd|cvv|cvc|card.?num|cardnumber|iban|ssn|otp/.test(id);
  };
  // Elements in document order, descending into open shadow roots (never into iframes).
  const all = (root) => {
    const out = [], stack = [root];
    while (stack.length) {
      const n = stack.pop();
      const kids = n.children ? Array.from(n.children) : [];
      for (let i = kids.length - 1; i >= 0; i--) stack.push(kids[i]);
      if (n.shadowRoot) stack.push(n.shadowRoot);
      if (n.nodeType === 1) out.push(n);
    }
    return out;
  };
  const deepQuery = (sel) => {
    let el = null;
    try { el = document.querySelector(sel); } catch (e) { throw new Error('bad selector: ' + sel); }
    if (el) return el;
    for (const h of all(document.documentElement)) {
      if (h.shadowRoot) { const f = h.shadowRoot.querySelector(sel); if (f) return f; }
    }
    return null;
  };
  const visible = el => {
    const r = el.getBoundingClientRect();
    if (r.width < 1 || r.height < 1) return false;
    if (el.checkVisibility && !el.checkVisibility({ opacityProperty: true, visibilityProperty: true })) return false;
    return true;
  };
  const ROLES = new Set(['button','link','checkbox','radio','tab','menuitem','menuitemcheckbox','menuitemradio','switch',
    'option','combobox','textbox','searchbox','slider','spinbutton','treeitem','listbox']);
  const roleOf = el => {
    const r = (el.getAttribute('role') || '').toLowerCase();
    if (ROLES.has(r)) return r;
    const t = el.tagName;
    if (t === 'A') return 'link';
    if (t === 'BUTTON' || t === 'SUMMARY') return 'button';
    if (t === 'SELECT') return 'select';
    if (t === 'TEXTAREA') return 'textbox';
    if (t === 'INPUT') {
      const ty = (el.type || 'text').toLowerCase();
      if (ty === 'checkbox' || ty === 'radio') return ty;
      if (['button','submit','reset','image'].includes(ty)) return 'button';
      if (ty === 'range') return 'slider';
      if (ty === 'file') return 'file';
      if (ty === 'search') return 'searchbox';
      return 'textbox';
    }
    if (el.isContentEditable) return 'textbox';
    return 'clickable';
  };
  const interactive = el => {
    const t = el.tagName;
    if (t === 'A') return el.hasAttribute('href');
    if (t === 'BUTTON' || t === 'SELECT' || t === 'TEXTAREA' || t === 'SUMMARY') return true;
    if (t === 'INPUT') return (el.type || '').toLowerCase() !== 'hidden';
    if (ROLES.has((el.getAttribute('role') || '').toLowerCase())) return true;
    if (el.isContentEditable && (!el.parentElement || !el.parentElement.isContentEditable)) return true;
    if (el.hasAttribute('onclick')) return true;
    const ti = el.getAttribute('tabindex');
    if (ti !== null && +ti >= 0 && clean(el.innerText).length > 0) return true;
    return false;
  };
  const labelText = el => {
    const lb = el.getAttribute('aria-labelledby');
    if (lb) { const s = lb.split(/\s+/).map(id => { const n = document.getElementById(id); return n ? n.innerText : ''; }).join(' '); if (clean(s)) return s; }
    return '';
  };
  const nameOf = el => {
    let s = el.getAttribute('aria-label') || labelText(el);
    if (!clean(s) && el.labels && el.labels.length) s = el.labels[0].innerText;
    if (!clean(s) && (el.tagName === 'INPUT' || el.tagName === 'TEXTAREA')) {
      const ty = (el.type || '').toLowerCase();
      s = ['button','submit','reset'].includes(ty) ? el.value : (el.placeholder || el.name || el.title || '');
    }
    if (!clean(s) && el.tagName !== 'SELECT') s = el.innerText || '';
    if (!clean(s)) { const img = el.querySelector && el.querySelector('img[alt],svg[aria-label]'); if (img) s = img.getAttribute('alt') || img.getAttribute('aria-label'); }
    if (!clean(s)) s = el.title || el.getAttribute('name') || '';
    return s;
  };
  const nextRef = () => {
    const de = document.documentElement;
    const n = (+de.getAttribute('data-sxai-n') || 0) + 1;
    de.setAttribute('data-sxai-n', String(n));
    return n;
  };
  const refOf = el => {
    let r = el.getAttribute('data-sxai');
    if (!r) { r = String(nextRef()); el.setAttribute('data-sxai', r); }
    return r;
  };
  const describe = el => {
    const role = roleOf(el);
    let line = '[' + refOf(el) + '] ' + role + ' ' + q(nameOf(el));
    if (role === 'link') {
      try {
        const u = new URL(el.href, location.href);
        line += ' → ' + cut(u.host === location.host ? (u.pathname + u.search) : (u.host + u.pathname), 60);
      } catch (_) {}
    } else if (role === 'textbox' || role === 'searchbox' || role === 'combobox') {
      if (el.tagName === 'INPUT' || el.tagName === 'TEXTAREA') {
        if (sensitive(el)) line += el.value ? ' = (hidden)' : ' (empty, private field)';
        else if (el.value) line += ' = ' + q(el.value);
      } else if (el.isContentEditable && clean(el.innerText)) {
        line += ' = ' + q(el.innerText);
      }
    } else if (role === 'select') {
      const o = el.selectedOptions && el.selectedOptions[0];
      if (o) line += ' = ' + q(o.text);
      line += ' (' + el.options.length + ' options)';
    } else if (role === 'checkbox' || role === 'radio' || role === 'switch') {
      const on = el.checked !== undefined ? el.checked : el.getAttribute('aria-checked') === 'true';
      line += on ? ' [x]' : ' [ ]';
    }
    if (el.disabled || el.getAttribute('aria-disabled') === 'true') line += ' (disabled)';
    if (el.getAttribute('aria-expanded')) line += el.getAttribute('aria-expanded') === 'true' ? ' (expanded)' : ' (collapsed)';
    return line;
  };
  const resolve = () => {
    let el = null;
    if (a.ref != null && a.ref !== '') {
      el = deepQuery('[data-sxai="' + String(a.ref).replace(/[^0-9]/g, '') + '"]');
      if (!el) throw new Error('ref ' + a.ref + ' not found (page changed?) — take a new snapshot');
    } else if (a.selector) {
      el = deepQuery(a.selector);
      if (!el) throw new Error('no element matches selector ' + a.selector);
    } else if (a.text) {
      const want = clean(a.text).toLowerCase();
      let best = null;
      for (const e of all(document.documentElement)) {
        if (!interactive(e) || !visible(e)) continue;
        const n = clean(nameOf(e)).toLowerCase();
        if (n === want) { best = e; break; }
        if (!best && n.includes(want)) best = e;
      }
      el = best;
      if (!el) throw new Error('no clickable element named ' + JSON.stringify(a.text));
    } else {
      throw new Error('give ref=, selector= or text=');
    }
    return el;
  };
  const frame = () => new Promise(r => requestAnimationFrame(() => requestAnimationFrame(r)));
  const scroller = () => {
    const se = document.scrollingElement || document.documentElement;
    if (se.scrollHeight > se.clientHeight + 4) return se;
    let e = document.elementFromPoint(VW / 2, VH / 2);
    for (; e && e !== document.documentElement; e = e.parentElement) {
      const s = getComputedStyle(e);
      if (/(auto|scroll|overlay)/.test(s.overflowY) && e.scrollHeight > e.clientHeight + 4) return e;
    }
    return se;
  };

  if (op === 'snapshot') {
    const sc = scroller();
    const top = sc === document.scrollingElement ? scrollY : sc.scrollTop;
    const lines = ['page ' + q(document.title) + ' ' + cut(location.href, 120),
                   'scroll ' + Math.round(top) + '/' + Math.round(Math.max(0, sc.scrollHeight - sc.clientHeight)) + ' viewport ' + VW + 'x' + VH];
    const max = Math.max(500, +a.max || 6000);
    let used = lines.join('\n').length, shown = 0, skipped = 0, seen = new Set();
    for (const el of all(document.documentElement)) {
      const isHead = /^H[1-3]$/.test(el.tagName);
      if (!isHead && !interactive(el)) continue;
      if (!visible(el)) continue;
      const r = el.getBoundingClientRect();
      if (!a.all && (r.bottom < -VH * 0.25 || r.top > VH * 2)) { skipped++; continue; }
      let line;
      if (isHead) { const t = clean(el.innerText); if (!t) continue; line = '#'.repeat(+el.tagName[1]) + ' ' + cut(t, 90); }
      else {
        // An interactive element inside another one (icon inside a link) adds nothing.
        let p = el.parentElement, dup = false;
        for (let i = 0; p && i < 4; p = p.parentElement, i++) if (seen.has(p) && clean(nameOf(p)) === clean(nameOf(el))) { dup = true; break; }
        if (dup) continue;
        seen.add(el);
        line = describe(el);
      }
      if (used + line.length + 1 > max) { skipped++; continue; }
      lines.push(line); used += line.length + 1; shown++;
    }
    if (skipped) lines.push('(' + skipped + ' more outside this view or over max — scroll, or all=1 / max=)');
    if (!shown) lines.push('(no interactive elements visible)');
    return lines.join('\n');
  }

  if (op === 'text') {
    let root = document.body;
    if (a.selector) { root = deepQuery(a.selector); if (!root) throw new Error('no element matches ' + a.selector); }
    else if (a.main) root = document.querySelector('main, article, [role=main]') || document.body;
    let text = (root.innerText || '').replace(/[ \t]+/g, ' ').replace(/\n\s*\n+/g, '\n').trim();
    if (a.grep) {
      const g = String(a.grep).toLowerCase();
      const hits = text.split('\n').filter(l => l.toLowerCase().includes(g));
      return hits.length ? hits.slice(0, 200).map(l => cut(l.trim(), 300)).join('\n') : '(no lines contain ' + JSON.stringify(a.grep) + ')';
    }
    const off = Math.max(0, +a.offset || 0), max = Math.max(200, +a.max || 6000);
    const part = text.slice(off, off + max);
    const more = off + max < text.length ? '\n(… ' + (text.length - off - max) + ' more chars: offset=' + (off + max) + ')' : '';
    return part + more;
  }

  if (op === 'point') {
    const el = resolve();
    el.scrollIntoView({ block: 'center', inline: 'center', behavior: 'instant' });
    await frame();
    const r = el.getBoundingClientRect();
    const x = Math.min(VW - 2, Math.max(1, r.left + Math.min(r.width / 2, Math.max(1, r.width - 2))));
    const y = Math.min(VH - 2, Math.max(1, r.top + r.height / 2));
    const hit = document.elementFromPoint(x, y);
    let covered = null;
    if (hit && !(hit === el || el.contains(hit) || hit.contains(el))) {
      covered = hit.tagName.toLowerCase() + (hit.id ? '#' + hit.id : '') + ' ' + q(nameOf(hit));
    }
    return { x, y, what: describe(el), covered, editable: el.isContentEditable || ['INPUT','TEXTAREA'].includes(el.tagName), sensitive: sensitive(el) };
  }

  if (op === 'focus') {
    const el = resolve();
    el.scrollIntoView({ block: 'center', behavior: 'instant' });
    el.focus();
    const editable = el.isContentEditable || el.tagName === 'TEXTAREA' || (el.tagName === 'INPUT' && !['checkbox','radio','button','submit','file','range','color'].includes((el.type || '').toLowerCase()));
    if (!editable) throw new Error('not a text field: ' + describe(el));
    if (a.clear) {
      if (el.select) el.select();
      else { const rg = document.createRange(); rg.selectNodeContents(el); const s = getSelection(); s.removeAllRanges(); s.addRange(rg); }
    } else if (el.setSelectionRange && typeof el.value === 'string') {
      try { el.setSelectionRange(el.value.length, el.value.length); } catch (_) {}
    }
    return { what: describe(el), sensitive: sensitive(el) };
  }

  if (op === 'select') {
    const el = resolve();
    if (el.tagName !== 'SELECT') throw new Error('not a <select>: ' + describe(el));
    const want = clean(a.value).toLowerCase();
    const opt = Array.from(el.options).find(o => o.value.toLowerCase() === want) ||
                Array.from(el.options).find(o => clean(o.text).toLowerCase() === want) ||
                Array.from(el.options).find(o => clean(o.text).toLowerCase().includes(want));
    if (!opt) throw new Error('no option ' + JSON.stringify(a.value) + '; options: ' + Array.from(el.options).slice(0, 30).map(o => clean(o.text)).join(' | '));
    el.value = opt.value;
    el.dispatchEvent(new Event('input', { bubbles: true }));
    el.dispatchEvent(new Event('change', { bubbles: true }));
    return 'selected ' + q(opt.text) + ' in ' + describe(el);
  }

  if (op === 'scroll') {
    if (a.ref != null || a.selector || a.text) {
      const el = resolve();
      el.scrollIntoView({ block: 'center', behavior: 'instant' });
      await frame();
      return 'scrolled to ' + describe(el);
    }
    const sc = scroller();
    const isDoc = sc === document.scrollingElement;
    if (a.to === 'top') isDoc ? scrollTo(0, 0) : (sc.scrollTop = 0);
    else if (a.to === 'bottom') isDoc ? scrollTo(0, sc.scrollHeight) : (sc.scrollTop = sc.scrollHeight);
    else { const dy = a.dy != null ? +a.dy : VH * 0.8 * (a.pages != null ? +a.pages : 1); isDoc ? scrollBy(0, dy) : (sc.scrollTop += dy); }
    await frame();
    const top = isDoc ? scrollY : sc.scrollTop;
    return 'scroll ' + Math.round(top) + '/' + Math.round(Math.max(0, sc.scrollHeight - sc.clientHeight));
  }

  if (op === 'probe') {
    if (a.selector) { const el = deepQuery(a.selector); return !!(el && visible(el)); }
    if (a.text) return (document.body ? document.body.innerText : '').toLowerCase().includes(String(a.text).toLowerCase());
    return document.readyState === 'complete';
  }

  if (op === 'secrets') {
    // Values the AI must never receive back from eval (password / card / one-time-code fields).
    const out = [];
    for (const el of all(document.documentElement)) {
      if (sensitive(el) && el.value && el.value.length >= 3) out.push(el.value);
    }
    return out;
  }

  if (op === 'state') return { url: location.href, title: document.title, ready: document.readyState };
  throw new Error('unknown op ' + op);
}
"""#
}
