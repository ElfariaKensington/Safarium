import Foundation

/// Persists per-domain CSS selectors hidden via Safari's "Hide Distracting Items" (Distraction Control)
/// and generates the page-side picker, Thanos-snap dust disintegration effect, and persistent hide CSS.
final class DistractionControlStore {
    static let shared = DistractionControlStore()

    private let lock = NSLock()
    private var rulesByHost: [String: [String]] = [:]
    private var loaded = false
    private let customStoreURL: URL?

    init(storeURL: URL? = nil) {
        self.customStoreURL = storeURL
    }

    private var storeURL: URL {
        if let customStoreURL { return customStoreURL }
        let base = FileManager.default.urls(for: .applicationSupportDirectory, in: .userDomainMask).first
            ?? URL(fileURLWithPath: NSTemporaryDirectory())
        let dir = base.appendingPathComponent("Safarium", isDirectory: true)
        try? FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        return dir.appendingPathComponent("distraction-control.json")
    }

    static func normalizedHost(for host: String) -> String {
        let trimmed = host.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        if trimmed.hasPrefix("www.") && trimmed.count > 4 {
            return String(trimmed.dropFirst(4))
        }
        return trimmed
    }

    static func normalizedHost(for url: URL?) -> String {
        guard let url, let scheme = url.scheme?.lowercased(),
              scheme == "http" || scheme == "https",
              let host = url.host, !host.isEmpty else {
            return ""
        }
        return normalizedHost(for: host)
    }

    private func ensureLoadedLocked() {
        guard !loaded else { return }
        loaded = true
        guard let data = try? Data(contentsOf: storeURL),
              let decoded = try? JSONDecoder().decode([String: [String]].self, from: data) else {
            return
        }
        rulesByHost = decoded
    }

    private func persistLocked() {
        guard let data = try? JSONEncoder().encode(rulesByHost) else { return }
        try? data.write(to: storeURL, options: .atomic)
    }

    func selectors(forHost host: String) -> [String] {
        let key = Self.normalizedHost(for: host)
        guard !key.isEmpty else { return [] }
        lock.lock()
        defer { lock.unlock() }
        ensureLoadedLocked()
        return rulesByHost[key] ?? []
    }

    func hiddenCount(forHost host: String) -> Int {
        selectors(forHost: host).count
    }

    func addSelectors(_ selectors: [String], forHost host: String) {
        let key = Self.normalizedHost(for: host)
        guard !key.isEmpty else { return }
        let cleaned = selectors
            .map { $0.trimmingCharacters(in: .whitespacesAndNewlines) }
            .filter { !$0.isEmpty }
        guard !cleaned.isEmpty else { return }

        lock.lock()
        ensureLoadedLocked()
        var list = rulesByHost[key] ?? []
        var existing = Set(list)
        for sel in cleaned where !existing.contains(sel) {
            existing.insert(sel)
            list.append(sel)
        }
        rulesByHost[key] = list
        persistLocked()
        lock.unlock()
    }

    func clearSelectors(forHost host: String) {
        let key = Self.normalizedHost(for: host)
        guard !key.isEmpty else { return }
        lock.lock()
        ensureLoadedLocked()
        rulesByHost.removeValue(forKey: key)
        persistLocked()
        lock.unlock()
    }

    func resetAll() {
        lock.lock()
        loaded = true
        rulesByHost.removeAll()
        persistLocked()
        lock.unlock()
    }

    // MARK: - Page JavaScript Generators

    private static func jsonString(_ value: Any) -> String {
        guard let data = try? JSONSerialization.data(withJSONObject: value, options: []),
              let str = String(data: data, encoding: .utf8) else {
            return "[]"
        }
        return str
    }

    /// Injects or updates the persistent `<style id="__sx-distraction-style">` rule for a host.
    static func applyRulesScript(selectors: [String]) -> String {
        let encoded = jsonString(selectors)
        return """
        (function(){
          const selectors = \(encoded);
          let st = document.getElementById('__sx-distraction-style');
          if (!selectors.length) {
            if (st) st.remove();
            return;
          }
          if (!st) {
            st = document.createElement('style');
            st.id = '__sx-distraction-style';
            (document.head || document.documentElement).appendChild(st);
          }
          const css = selectors.map(s => s + ' { display: none !important; visibility: hidden !important; }').join('\\n');
          if (st.textContent !== css) st.textContent = css;
        })();
        """
    }

    /// Enters interactive Safari-style Hide Distracting Items mode with blue hover highlight
    /// and sparkling dust disintegration animation on click.
    static func enterPickerScript(existingSelectors: [String]) -> String {
        let existingJSON = jsonString(existingSelectors)
        return """
        (function(){
          if (window.__sxDistractionController && window.__sxDistractionController.active) {
            return;
          }
          const existing = \(existingJSON);
          const sessionSelectors = [];
          const sessionHiddenNodes = [];
          let hoveredEl = null;
          let lastClickPos = null;

          const overlay = document.createElement('div');
          overlay.id = '__sx-distraction-overlay';
          Object.assign(overlay.style, {
            position: 'fixed',
            pointerEvents: 'none',
            zIndex: '2147483646',
            border: '3px solid #2885FF',
            backgroundColor: 'rgba(255, 255, 255, 0.01)',
            backdropFilter: 'blur(2.5px)',
            webkitBackdropFilter: 'blur(2.5px)',
            overflow: 'hidden',
            borderRadius: '10px',
            boxSizing: 'border-box',
            transition: 'left 220ms cubic-bezier(0.22, 1, 0.36, 1), top 220ms cubic-bezier(0.22, 1, 0.36, 1), width 220ms cubic-bezier(0.22, 1, 0.36, 1), height 220ms cubic-bezier(0.22, 1, 0.36, 1), border-radius 220ms cubic-bezier(0.22, 1, 0.36, 1), opacity 140ms ease-out',
            opacity: '0',
            left: '0px',
            top: '0px',
            width: '0px',
            height: '0px'
          });
          overlay.style.setProperty('-webkit-backdrop-filter', 'blur(2.5px)');
          document.documentElement.appendChild(overlay);

          function emit(payload) {
            try { console.log('__SX_DISTRACT__:' + JSON.stringify(payload)); } catch (_) {}
          }

          const SVG_CHILD_TAGS = new Set([
            'path', 'circle', 'rect', 'g', 'polygon', 'line', 'polyline',
            'ellipse', 'use', 'tspan', 'text', 'defs', 'clippath', 'mask',
            'symbol', 'stop', 'lineargradient', 'radialgradient', 'filter'
          ]);
          const INLINE_LEAF_TAGS = new Set([
            'span', 'b', 'i', 'em', 'strong', 'small', 'font', 'u', 's', 'sub', 'sup', 'abbr'
          ]);

          function isIgnored(el) {
            if (!el || el.nodeType !== 1) return true;
            if (el === document.documentElement || el === document.body) return true;
            if (el.id === '__sx-distraction-overlay' || el.classList.contains('__sx-distraction-canvas')) return true;
            const r = el.getBoundingClientRect();
            if (r.width < 6 || r.height < 6) return true;
            if (r.width >= window.innerWidth * 0.96 && r.height >= window.innerHeight * 0.88) return true;
            return false;
          }

          function resolveTarget(rawEl) {
            if (!rawEl || rawEl.nodeType !== 1) return null;
            let el = rawEl;
            // Lift SVG sub-shapes up to the enclosing <svg> (or its button/link if icon-sized)
            while (el && el.nodeType === 1 && SVG_CHILD_TAGS.has(el.tagName.toLowerCase())) {
              el = el.parentElement;
            }
            if (el && el.tagName && el.tagName.toLowerCase() === 'svg') {
              const sr = el.getBoundingClientRect();
              const parent = el.parentElement;
              if (parent && (parent.tagName === 'BUTTON' || parent.tagName === 'A') && sr.width <= 48 && sr.height <= 48) {
                el = parent;
              }
            }
            // Lift tiny inline formatting spans to their enclosing link/button
            if (el && el.tagName && INLINE_LEAF_TAGS.has(el.tagName.toLowerCase())) {
              const parent = el.parentElement;
              if (parent && (parent.tagName === 'A' || parent.tagName === 'BUTTON' || parent.tagName === 'LI')) {
                el = parent;
              }
            }
            // Lift identical-rect wrapper parents (so hiding a header collapses its outer container cleanly like Safari)
            let liftGuard = 0;
            while (el && el.parentElement && liftGuard < 4) {
              const p = el.parentElement;
              if (isIgnored(p)) break;
              const er = el.getBoundingClientRect();
              const pr = p.getBoundingClientRect();
              if (Math.abs(er.left - pr.left) <= 4 && Math.abs(er.top - pr.top) <= 4 &&
                  Math.abs(er.right - pr.right) <= 4 && Math.abs(er.bottom - pr.bottom) <= 4) {
                el = p;
                liftGuard++;
              } else {
                break;
              }
            }
            return el;
          }

          function cssEscape(str) {
            if (window.CSS && typeof window.CSS.escape === 'function') return window.CSS.escape(str);
            return String(str).replace(/([^a-zA-Z0-9_-])/g, '\\\\$1');
          }

          function buildSelector(el) {
            if (el.id && /^[A-Za-z][A-Za-z0-9_:-]*$/.test(el.id)) {
              const idSel = '#' + cssEscape(el.id);
              try { if (document.querySelectorAll(idSel).length === 1) return idSel; } catch (_) {}
            }
            const parts = [];
            let cur = el;
            let depth = 0;
            while (cur && cur.nodeType === 1 && cur !== document.documentElement && cur !== document.body && depth < 6) {
              const tag = cur.tagName.toLowerCase();
              let seg = tag;
              if (cur.id && /^[A-Za-z][A-Za-z0-9_:-]*$/.test(cur.id)) {
                seg = '#' + cssEscape(cur.id);
                parts.unshift(seg);
                break;
              }
              const classes = Array.from(cur.classList || []).filter(c => c.length > 1 && c.length < 48 && !/^__sx-/.test(c));
              if (classes.length > 0) {
                seg += '.' + classes.slice(0, 2).map(cssEscape).join('.');
              }
              const role = cur.getAttribute('role');
              if (role && classes.length === 0) {
                seg += '[role="' + cssEscape(role) + '"]';
              }
              const parent = cur.parentElement;
              if (parent) {
                const same = Array.from(parent.children).filter(ch => ch.tagName === cur.tagName);
                if (same.length > 1) {
                  const idx = same.indexOf(cur) + 1;
                  seg += ':nth-of-type(' + idx + ')';
                }
              }
              parts.unshift(seg);
              const candidate = parts.join(' > ');
              try {
                if (document.querySelectorAll(candidate).length === 1) return candidate;
              } catch (_) {}
              cur = parent;
              depth++;
            }
            return parts.join(' > ');
          }

          function isVisibleBackdrop(el) {
            if (!el || el.nodeType !== 1) return false;
            if (el === document.documentElement || el === document.body) return false;
            if (el.id === '__sx-distraction-overlay' || el.classList.contains('__sx-distraction-canvas')) return false;
            const cs = window.getComputedStyle(el);
            if (cs.position !== 'fixed' && cs.position !== 'sticky') return false;
            const bg = cs.backgroundColor || '';
            const hasBg = bg && bg !== 'transparent' && bg !== 'rgba(0, 0, 0, 0)';
            const bf = cs.backdropFilter || cs.webkitBackdropFilter || 'none';
            const hasBlur = bf && bf !== 'none';
            return hasBg || hasBlur;
          }

          function pickTargetAt(x, y) {
            const stack = (typeof document.elementsFromPoint === 'function')
              ? document.elementsFromPoint(x, y)
              : [document.elementFromPoint(x, y)];
            let backdropFallback = null;
            for (const raw of stack) {
              if (!raw || raw.nodeType !== 1) continue;
              if (raw === document.documentElement || raw === document.body) continue;
              if (raw.id === '__sx-distraction-overlay' || raw.classList.contains('__sx-distraction-canvas')) continue;
              const resolved = resolveTarget(raw);
              if (!isIgnored(resolved)) return resolved;
              if (!backdropFallback && isVisibleBackdrop(raw)) backdropFallback = raw;
            }
            return backdropFallback;
          }

          function updateHighlight(el) {
            if (!el || (isIgnored(el) && !isVisibleBackdrop(el))) {
              hoveredEl = null;
              overlay.style.opacity = '0';
              return;
            }
            const resolved = el;
            const wasHidden = (overlay.style.opacity === '0' || !hoveredEl);
            hoveredEl = resolved;
            const r = resolved.getBoundingClientRect();
            const cs = window.getComputedStyle(resolved);
            const fallbackRadius = (r.height >= 40 && r.width >= 120) ? '10px' : '6px';
            if (wasHidden) {
              // Snap into place before fading in on first hover, then glide smoothly between elements
              const prevTrans = overlay.style.transition;
              overlay.style.transition = 'opacity 140ms ease-out';
              overlay.style.left = r.left + 'px';
              overlay.style.top = r.top + 'px';
              overlay.style.width = r.width + 'px';
              overlay.style.height = r.height + 'px';
              overlay.style.borderRadius = cs.borderRadius && cs.borderRadius !== '0px' ? cs.borderRadius : fallbackRadius;
              void overlay.offsetWidth;
              overlay.style.transition = prevTrans;
              overlay.style.opacity = '1';
            } else {
              overlay.style.left = r.left + 'px';
              overlay.style.top = r.top + 'px';
              overlay.style.width = r.width + 'px';
              overlay.style.height = r.height + 'px';
              overlay.style.borderRadius = cs.borderRadius && cs.borderRadius !== '0px' ? cs.borderRadius : fallbackRadius;
              overlay.style.opacity = '1';
            }
          }

          function onMouseMove(e) {
            if (lastClickPos) {
              const dx = e.clientX - lastClickPos.x;
              const dy = e.clientY - lastClickPos.y;
              if ((dx * dx + dy * dy) < 64) return;
              lastClickPos = null;
            }
            const el = pickTargetAt(e.clientX, e.clientY);
            if (el !== hoveredEl) updateHighlight(el);
          }

          function onScrollOrResize() {
            if (hoveredEl && document.contains(hoveredEl)) {
              updateHighlight(hoveredEl);
            } else {
              overlay.style.opacity = '0';
            }
          }

          function onClick(e) {
            e.preventDefault();
            e.stopPropagation();
            e.stopImmediatePropagation();
            const target = hoveredEl || pickTargetAt(e.clientX, e.clientY);
            if (!target || (isIgnored(target) && !isVisibleBackdrop(target))) return;
            const rect = target.getBoundingClientRect();
            const sel = buildSelector(target);
            if (!sel) return;
            lastClickPos = { x: e.clientX, y: e.clientY };
            overlay.style.opacity = '0';
            hoveredEl = null;
            sessionSelectors.push(sel);
            sessionHiddenNodes.push({ el: target, prevDisplay: target.style.display, prevVis: target.style.visibility });
            target.style.setProperty('display', 'none', 'important');
            target.style.setProperty('visibility', 'hidden', 'important');
            emit({
              type: 'hid',
              selector: sel,
              sessionCount: sessionSelectors.length,
              rect: { x: rect.left, y: rect.top, w: rect.width, h: rect.height }
            });
          }

          function onKeyDown(e) {
            if (e.key === 'Escape') {
              e.preventDefault();
              e.stopPropagation();
              emit({ type: 'escape' });
            }
          }

          function onMouseDown(e) {
            e.preventDefault();
            e.stopPropagation();
          }

          document.addEventListener('mousemove', onMouseMove, true);
          document.addEventListener('click', onClick, true);
          document.addEventListener('mousedown', onMouseDown, true);
          document.addEventListener('keydown', onKeyDown, true);
          window.addEventListener('scroll', onScrollOrResize, true);
          window.addEventListener('resize', onScrollOrResize, true);

          window.__sxDistractionController = {
            active: true,
            exit: function(commit) {
              if (!this.active) return;
              this.active = false;
              document.removeEventListener('mousemove', onMouseMove, true);
              document.removeEventListener('click', onClick, true);
              document.removeEventListener('mousedown', onMouseDown, true);
              document.removeEventListener('keydown', onKeyDown, true);
              window.removeEventListener('scroll', onScrollOrResize, true);
              window.removeEventListener('resize', onScrollOrResize, true);
              overlay.remove();
              if (!commit) {
                for (let i = sessionHiddenNodes.length - 1; i >= 0; i--) {
                  const rec = sessionHiddenNodes[i];
                  if (rec.el && rec.el.style) {
                    if (rec.prevDisplay) rec.el.style.display = rec.prevDisplay; else rec.el.style.removeProperty('display');
                    if (rec.prevVis) rec.el.style.visibility = rec.prevVis; else rec.el.style.removeProperty('visibility');
                  }
                }
              } else {
                const merged = existing.concat(sessionSelectors);
                let st = document.getElementById('__sx-distraction-style');
                if (!st && merged.length) {
                  st = document.createElement('style');
                  st.id = '__sx-distraction-style';
                  (document.head || document.documentElement).appendChild(st);
                }
                if (st) {
                  st.textContent = merged.map(s => s + ' { display: none !important; visibility: hidden !important; }').join('\\n');
                }
                for (const rec of sessionHiddenNodes) {
                  if (rec.el && rec.el.style) {
                    if (rec.prevDisplay) rec.el.style.display = rec.prevDisplay; else rec.el.style.removeProperty('display');
                    if (rec.prevVis) rec.el.style.visibility = rec.prevVis; else rec.el.style.removeProperty('visibility');
                  }
                }
              }
            }
          };
        })();
        """
    }

    /// Exits interactive mode (`commit: true` persists hidden elements; `commit: false` restores them).
    static func exitPickerScript(commit: Bool) -> String {
        return """
        (function(){
          if (window.__sxDistractionController && typeof window.__sxDistractionController.exit === 'function') {
            window.__sxDistractionController.exit(\(commit ? "true" : "false"));
          }
        })();
        """
    }

    /// Restores all hidden elements on the current page with a gentle fade-in.
    static func showHiddenItemsScript(selectors: [String]) -> String {
        let encoded = jsonString(selectors)
        return """
        (function(){
          const selectors = \(encoded);
          const st = document.getElementById('__sx-distraction-style');
          if (st) st.remove();
          for (const sel of selectors) {
            try {
              document.querySelectorAll(sel).forEach(el => {
                el.style.removeProperty('display');
                el.style.removeProperty('visibility');
                el.animate([{ opacity: 0 }, { opacity: 1 }], { duration: 240, easing: 'ease-out' });
              });
            } catch (_) {}
          }
        })();
        """
    }
}
