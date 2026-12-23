#pragma once
#include <string>
namespace safarium {
inline std::string audibleTrackerScript() {
    std::string out;
    out.reserve(6896);
    out.append(R"SXWEB(      (function(report) {
        if (window.__sxAudibleInstalled) return;
        window.__sxAudibleInstalled = true;
        const els = new Set();
        const roots = new Set();
        const audioCtxs = new Set();
        let shown = false, offTimer = 0, poll = 0;
        function hasAudioTrackOrDecoded(el) {
          try {
            if (typeof el.webkitAudioDecodedByteCount === 'number' && el.webkitAudioDecodedByteCount > 0) return true;
            if (el.audioTracks && typeof el.audioTracks.length === 'number') return el.audioTracks.length > 0;
            if (typeof el.mozHasAudio === 'boolean') return el.mozHasAudio;
            if (el.tagName === 'AUDIO') return el.readyState >= 2;
            if (el.srcObject && typeof el.srcObject.getAudioTracks === 'function')
              return el.srcObject.getAudioTracks().some(function(t) { return t.enabled && t.readyState === 'live'; });
            return false;
          } catch (_) { return false; }
        }
        function sounds(el) {
          try {
            if (el.paused || el.ended || el.muted || !(el.volume > 0)) return false;
            if (el.tagName === 'VIDEO' && !el.isConnected && !el.srcObject) return false;
            return hasAudioTrackOrDecoded(el);
          } catch (_) { return false; }
        }
        function scanRoot(root) {
          try {
            if (!root || !root.querySelectorAll) return;
            const list = root.querySelectorAll('video, audio');
            for (let i = 0; i < list.length; i++) els.add(list[i]);
          } catch (_) {}
        }
        function anySound() {
          scanRoot(document);
          roots.forEach(function(r) {
            if (r && r.host && r.host.isConnected) scanRoot(r);
            else if (r && r.host && !r.host.isConnected) roots.delete(r);
          });
          let a = false;
          els.forEach(function(el) {
            if (sounds(el)) a = true;
            else if (el.ended) els.delete(el);
          });
          if (!a && audioCtxs.size) {
            audioCtxs.forEach(function(entry) {
              try {
                if (entry.ctx.state === 'closed') { audioCtxs.delete(entry); return; }
                if (entry.ctx.state === 'running' && entry.sources > 0) a = true;
              } catch (_) {}
            });
          }
          return a;
        }
        function ensurePoll() {
          if (!poll && (els.size || audioCtxs.size || shown)) {
            poll = setInterval(function() {
              sync();
              if (!els.size && !audioCtxs.size && !shown) { clearInterval(poll); poll = 0; }
            }, 650);
          }
        }
        function sync() {
          const a = anySound();
          if (a) {
            if (offTimer) { clearTimeout(offTimer); offTimer = 0; }
            if (!shown) { shown = true; report(true); }
          } else if (shown && !offTimer) {
            offTimer = setTimeout(function() {
              offTimer = 0;
              if (shown && !anySound()) { shown = false; report(false); }
            }, 1500);
          }
          ensurePoll();
        }
        function trackMedia(el) {
          if (!el || (el.tagName !== 'VIDEO' && el.tagName !== 'AUDIO')) return;
          if (!els.has(el)) {
            els.add(el);
            ['playing', 'timeupdate', 'pause', 'ended', 'volumechange', 'emptied'].forEach(function(ev) {
              try { el.addEventListener(ev, sync, { passive: true }); } catch (_) {}
            });
          }
          sync();
        }
        function onMedia(e) { trackMedia(e && e.target); }
        ['play', 'playing', 'pause', 'ended', 'emptied', 'volumechange', 'abort'].forEach(function(n) {
          window.addEventListener(n, onMedia, true);
        });
        try {
          if (window.HTMLMediaElement && HTMLMediaElement.prototype && HTMLMediaElement.prototype.play) {
            const origPlay = HTMLMediaElement.prototype.play;
            HTMLMediaElement.prototype.play = function() {
              trackMedia(this);
              const p = origPlay.apply(this, arguments);
              if (p && typeof p.then === 'function') p.then(sync, sync);
              setTimeout(sync, 120);
              return p;
            };
          }
        } catch (_) {}
        try {
          if (window.Element && Element.prototype && Element.prototype.attachShadow) {
            const origAttach = Element.prototype.attachShadow;
            Element.prototype.attachShadow = function() {
              const sr = origAttach.apply(this, arguments);
              if (sr) {
                roots.add(sr);
                ['play', 'playing', 'pause', 'ended', 'volumechange'].forEach(function(n) {
                  try { sr.addEventListener(n, onMedia, true); } catch (_) {}
                });
              }
              return sr;
            };
          }
        } catch (_) {}
        try {
          const AC = window.AudioContext || window.webkitAudioContext;
          if (AC && AC.prototype) {
            const map = new WeakMap();
            function getEntry(ctx) {
              let e = map.get(ctx);
              if (!e) {
                e = { ctx: ctx, sources: 0 };
                map.set(ctx, e);
                audioCtxs.add(e);
                try { ctx.addEventListener('statechange', sync); } catch (_) {}
              }
              return e;
            }
            ['createBufferSource', 'createOscillator', 'createMediaStreamSource', 'createMediaElementSource'].forEach(function(fn) {
              if (typeof AC.prototype[fn] !== 'function') return;
              const orig = AC.prototype[fn];
              AC.prototype[fn] = function() {
                const node = orig.apply(this, arguments);
                const entry = getEntry(this);
                if (fn === 'createMediaStreamSource' || fn === 'createMediaElementSource') {
                  entry.sources++;
                  setTimeout(sync, 80);
                } else if (node && typeof node.start === 'function') {
                  const origStart = node.start;
                  node.start = function() {
                    entry.sources++;
                    try { node.addEventListener('ended', function() { entry.sources = Math.max(0, entry.sources - 1); sync(); }, { once: true }); } catch (_) {}
                    const r = origStart.apply(this, arguments);
                    sync();
                    return r;
                  };
                }
                return node;
              };
            });
          }
        } catch (_) {}
        if (document.readyState === 'loading') {
          document.addEventListener('DOMContentLoaded', sync, { once: true });
        } else {
          setTimeout(sync, 60);
        }
        window.addEventListener('pagehide', function() {
          if (shown) { shown = false; report(false); }
        }, true);
      })
)SXWEB");
    return out;
}

inline std::string fullscreenHooksScript() {
    std::string out;
    out.reserve(38780);
    out.append(R"SXWEB(      (function(reportNativeVideo, capturePlayer) {
        if (typeof reportNativeVideo !== 'function' || typeof Element === 'undefined' ||
            window.__sxFsSourceHooked) return;
        window.__sxFsSourceHooked = true;
        const isTopFrame = (window.top === window);
        // Keep bare F available to text and page keyboard handlers without
        // allowing that key gesture to toggle fullscreen. Pointer controls
        // and modified keys can still request the usual fullscreen change.
        let sxBareFullscreenKey = false;
        let sxFullscreenKeyEpoch = 0;
        const sxTrackFullscreenKey = function(e) {
          if (!e.isTrusted) return;
          ++sxFullscreenKeyEpoch;
          const key = typeof e.key === 'string' ? e.key.toLowerCase() : '';
          sxBareFullscreenKey = key === 'f' && !e.metaKey && !e.ctrlKey && !e.altKey;
        };
        const sxClearFullscreenKey = function() {
          ++sxFullscreenKeyEpoch;
          sxBareFullscreenKey = false;
        };
        window.addEventListener('keydown', sxTrackFullscreenKey, true);
        window.addEventListener('keypress', sxTrackFullscreenKey, true);
        window.addEventListener('keyup', function(e) {
          if (!e.isTrusted) return;
          const epoch = sxFullscreenKeyEpoch;
          setTimeout(function() {
            if (epoch === sxFullscreenKeyEpoch) sxClearFullscreenKey();
          }, 0);
        }, true);
        window.addEventListener('pointerdown', sxClearFullscreenKey, true);
        window.addEventListener('blur', sxClearFullscreenKey, true);
        const sxRejectBareFullscreenKey = function() {
          return Promise.reject(new DOMException('Fullscreen was not requested with a dedicated control.', 'NotAllowedError'));
        };
        const sxClosedShadows = new WeakMap();
        try {
          const origAttachShadow = Element.prototype.attachShadow;
          if (typeof origAttachShadow === 'function') {
            const wrappedAttach = ({ attachShadow(init) {
              const sr = origAttachShadow.apply(this, arguments);
              if (sr) { try { sxClosedShadows.set(this, sr); } catch (_) {} }
              return sr;
            } }).attachShadow;
            Object.defineProperty(Element.prototype, 'attachShadow', {
              value: wrappedAttach, writable: true, configurable: true, enumerable: true
            });
          }
        } catch (_) {}
        const sxShadowOf = function(el) {
          return (el && (el.shadowRoot || sxClosedShadows.get(el))) || null;
        };
        const sxIframeContentBox = function(ifr) {
          const r = ifr.getBoundingClientRect();
          const cs = getComputedStyle(ifr);
          const bl = parseFloat(cs.borderLeftWidth) || 0, pl = parseFloat(cs.paddingLeft) || 0;
          const bt = parseFloat(cs.borderTopWidth) || 0, pt = parseFloat(cs.paddingTop) || 0;
          const br = parseFloat(cs.borderRightWidth) || 0, pr = parseFloat(cs.paddingRight) || 0;
          const bb = parseFloat(cs.borderBottomWidth) || 0, pb = parseFloat(cs.paddingBottom) || 0;
          return {
            left: r.left + bl + pl,
            top: r.top + bt + pt,
            width: Math.max(1, r.width - bl - pl - br - pr),
            height: Math.max(1, r.height - bt - pt - bb - pb)
          };
        };
        const sxFindIframeByWindow = function(root, win) {
          if (!root || !win) return null;
          const seen = new WeakSet();
          const stack = [root];
          seen.add(root);
          const push = function(el) {
            if (!el || seen.has(el)) return;
            seen.add(el);
            stack.push(el);
          };
          while (stack.length) {
            const cur = stack.pop();
            if (!cur) continue;
            if (cur.tagName === 'IFRAME') {
              try { if (cur.contentWindow === win) return cur; } catch (_) {}
            }
            if (cur.tagName === 'SLOT' && typeof cur.assignedElements === 'function') {
              try { cur.assignedElements({ flatten: true }).forEach(push); } catch (_) {}
            }
            const sr = sxShadowOf(cur);
            if (sr) push(sr);
            try {
              const doc = cur.ownerDocument || (cur.nodeType === 9 ? cur : document);
              const tw = doc.createTreeWalker(cur, 1);
              let n;
              while ((n = tw.nextNode())) {
                if (n.tagName === 'IFRAME') {
                  try { if (n.contentWindow === win) return n; } catch (_) {}
                }
                if (n.tagName === 'SLOT' && typeof n.assignedElements === 'function') {
                  try { n.assignedElements({ flatten: true }).forEach(push); } catch (_) {}
                }
                const nsr = sxShadowOf(n);
                if (nsr) push(nsr);
              }
            } catch (_) {}
          }
          return null;
        };
        let sxStillCanvas = null, sxStillLastTime = -1;
        const sxPosterImage = function(video) {
          try {
            const url = video && video.poster;
            if (!url) return null;
            const img = new Image();
            img.src = url;
            if (img.complete && img.naturalWidth > 0 && img.naturalHeight > 0) return img;
          } catch (_) {}
          return null;
        };
        const sxGrabVideoFrame = function(video, tag, suppressTaintedReport) {
          try {
            let src = null, iw = 0, ih = 0;
            if (video && video.readyState >= 2 && video.videoWidth > 0 && video.videoHeight > 0) {
              if (tag === 'stream' && video.currentTime === sxStillLastTime) return true;
              sxStillLastTime = video.currentTime;
              src = video; iw = video.videoWidth; ih = video.videoHeight;
            } else {
              const poster = sxPosterImage(video);
              if (poster) { src = poster; iw = poster.naturalWidth; ih = poster.naturalHeight; }
            }
            if (!src || !iw || !ih) {
              if (!suppressTaintedReport) reportNativeVideo('fullscreen-frame', 'tainted', 0, 0, 0, 0, true, false);
              return false;
            }
            const s = Math.min(1, 1440 / iw);
            const c = sxStillCanvas || (sxStillCanvas = document.createElement('canvas'));
            const cw = Math.max(1, Math.round(iw * s)), ch = Math.max(1, Math.round(ih * s));
            if (c.width !== cw || c.height !== ch) { c.width = cw; c.height = ch; }
            (c.getContext('2d', { colorSpace: 'display-p3' }) || c.getContext('2d')).drawImage(src, 0, 0, cw, ch);
            reportNativeVideo('fullscreen-frame', c.toDataURL('image/jpeg', 0.88), 0, 0, cw, ch, true, false);
            return true;
          } catch (_) {
            if (!suppressTaintedReport) {
              try { reportNativeVideo('fullscreen-frame', 'tainted', 0, 0, 0, 0, true, false); } catch (__) {}
            }
            return false;
          }
        };
        let sxStillVideo = null, sxStillTimer = 0;
        const sxStartStillStream = function(video) {
          sxStillLastTime = -1;
          sxGrabVideoFrame(video, 'single', false);
        };
        const sxLargestVideoInfo = function(root) {
          if (!root) return null;
          const vw = window.innerWidth, vh = window.innerHeight;
          let best = null, bestArea = 0;
          let rootClipL = 0, rootClipT = 0, rootClipR = vw, rootClipB = vh;
          try {
            if (root.nodeType === 1 && root !== document.documentElement && root !== document.body) {
              const rcs = getComputedStyle(root);
              const rr = root.getBoundingClientRect();
              if (rr.width > 1 && rr.height > 1) {
                if (rcs.overflowX === 'hidden' || rcs.overflowX === 'clip' || rcs.overflowX === 'scroll' || rcs.overflowX === 'auto') {
                  rootClipL = Math.max(rootClipL, rr.left);
                  rootClipR = Math.min(rootClipR, rr.right);
                }
                if (rcs.overflowY === 'hidden' || rcs.overflowY === 'clip' || rcs.overflowY === 'scroll' || rcs.overflowY === 'auto') {
                  rootClipT = Math.max(rootClipT, rr.top);
                 )SXWEB");
    out.append(R"SXWEB( rootClipB = Math.min(rootClipB, rr.bottom);
                }
              }
            }
          } catch (_) {}
          const visitVideo = function(v, offX, offY, sx, sy, clipL, clipT, clipR, clipB) {
            try {
              const b = v.getBoundingClientRect();
              const x = offX + b.left * sx, y = offY + b.top * sy;
              const w = b.width * sx, h = b.height * sy;
              const a = Math.max(0, Math.min(clipR, x + w) - Math.max(clipL, x)) *
                        Math.max(0, Math.min(clipB, y + h) - Math.max(clipT, y));
              if (a > bestArea) {
                bestArea = a;
                best = { video: v, x: x, y: y, w: w, h: h, clipL: clipL, clipT: clipT, clipR: clipR, clipB: clipB };
              }
            } catch (_) {}
          };
          const seen = new WeakSet();
          const stack = [];
          const pushItem = function(node, offX, offY, sx, sy, clipL, clipT, clipR, clipB) {
            if (!node || seen.has(node)) return;
            seen.add(node);
            stack.push({ node: node, offX: offX, offY: offY, sx: sx, sy: sy, clipL: clipL, clipT: clipT, clipR: clipR, clipB: clipB });
          };
          const pushSlot = function(sl, cur) {
            if (!sl || sl.tagName !== 'SLOT' || typeof sl.assignedElements !== 'function') return;
            try {
              const assigned = sl.assignedElements({ flatten: true });
              for (let i = 0; i < assigned.length; i++) {
                pushItem(assigned[i], cur.offX, cur.offY, cur.sx, cur.sy, cur.clipL, cur.clipT, cur.clipR, cur.clipB);
              }
            } catch (_) {}
          };
          pushItem(root, 0, 0, 1, 1, rootClipL, rootClipT, rootClipR, rootClipB);
          while (stack.length) {
            const cur = stack.pop();
            const node = cur.node;
            if (!node) continue;
            if (node.tagName === 'VIDEO') {
              visitVideo(node, cur.offX, cur.offY, cur.sx, cur.sy, cur.clipL, cur.clipT, cur.clipR, cur.clipB);
            }
            pushSlot(node, cur);
            const sr0 = sxShadowOf(node);
            if (sr0) pushItem(sr0, cur.offX, cur.offY, cur.sx, cur.sy, cur.clipL, cur.clipT, cur.clipR, cur.clipB);
            const pushIframe = function(ifr) {
              try {
                const cdoc = ifr.contentDocument;
                if (!cdoc || !cdoc.documentElement) return;
                const box = sxIframeContentBox(ifr);
                const cwin = ifr.contentWindow;
                const isx = (cwin && cwin.innerWidth > 0) ? (box.width / cwin.innerWidth) : 1;
                const isy = (cwin && cwin.innerHeight > 0) ? (box.height / cwin.innerHeight) : 1;
                const nx = cur.offX + box.left * cur.sx;
                const ny = cur.offY + box.top * cur.sy;
                const nw = box.width * cur.sx;
                const nh = box.height * cur.sy;
                const ncl = Math.max(cur.clipL, nx), nct = Math.max(cur.clipT, ny);
                const ncr = Math.min(cur.clipR, nx + nw), ncb = Math.min(cur.clipB, ny + nh);
                if (ncr > ncl && ncb > nct) {
                  pushItem(cdoc.documentElement, nx, ny, cur.sx * isx, cur.sy * isy, ncl, nct, ncr, ncb);
                }
              } catch (_) {}
            };
            if (node.tagName === 'IFRAME') pushIframe(node);
            try {
              const doc = node.ownerDocument || (node.nodeType === 9 ? node : document);
              const tw = doc.createTreeWalker(node, 1);
              let n;
              while ((n = tw.nextNode())) {
                if (n.tagName === 'VIDEO') {
                  visitVideo(n, cur.offX, cur.offY, cur.sx, cur.sy, cur.clipL, cur.clipT, cur.clipR, cur.clipB);
                }
                pushSlot(n, cur);
                const nsr = sxShadowOf(n);
                if (nsr) pushItem(nsr, cur.offX, cur.offY, cur.sx, cur.sy, cur.clipL, cur.clipT, cur.clipR, cur.clipB);
                if (n.tagName === 'IFRAME') pushIframe(n);
              }
            } catch (_) {}
          }
          return bestArea > 1600 ? best : null;
        };
        const sxLargestVideo = function(root) {
          const info = sxLargestVideoInfo(root);
          return info ? info.video : null;
        };
        Object.defineProperty(window, '__sxFsFrameGrab', { value: function(ms) {
          const fs = document.fullscreenElement || document.webkitFullscreenElement;
          const target = fs || (isTopFrame ? document.documentElement : null);
          if (!target) return;
          const v = sxLargestVideo(target);
          if (v) {
            sxStartStillStream(v, ms || 2500);
          } else if (isTopFrame && fs && fs.tagName !== 'IFRAME') {
            try { reportNativeVideo('fullscreen-frame', 'tainted', 0, 0, 0, 0, true, false); } catch (_) {}
          }
        }, configurable: true });
        let sxPreFs = null;
        let sxPreFsVideo = null;
        let sxFsChildWin = null;
        let sxPaintReplyToken = 0;
        let sxPendingPaintReply = null;
        const sxInFs = function() { return !!(document.fullscreenElement || document.webkitFullscreenElement); };
        const sxSnapPreFs = function(targetEl) {
          if (!isTopFrame || sxInFs()) return;
          const v = (targetEl && targetEl.isConnected)
            ? targetEl : sxLargestVideo(document.documentElement);
          const r = v ? v.getBoundingClientRect() : null;
          sxPreFsVideo = v || null;
          sxPreFs = { x: window.scrollX, y: window.scrollY, w: window.innerWidth,
                      r: r ? [r.left, r.top, r.width, r.height] : null };
        };
        if (isTopFrame) {
          window.addEventListener('pointerdown', function() { sxSnapPreFs(null); }, true);
          window.addEventListener('keydown', function() { sxSnapPreFs(null); }, true);
        }
        const sxWaitChildPaint = function(msgType, expectW, timeoutMs, done) {
          const child = sxFsChildWin;
          if (!child) { done(); return; }
          const tok = ++sxPaintReplyToken;
          let finished = false;
          const finish = function() {
            if (finished) return;
            finished = true;
            if (sxPendingPaintReply && sxPendingPaintReply.tok === tok) sxPendingPaintReply = null;
            done();
          };
          const timer = setTimeout(finish, timeoutMs);
          sxPendingPaintReply = { tok: tok, fn: function() { clearTimeout(timer); finish(); } };
          try {
            child.postMessage({ __sxFsMsg: msgType, expectW: expectW || 0, tok: tok }, '*');
          } catch (_) {
            clearTimeout(timer);
            finish();
          }
        };
        Object.defineProperty(window, '__sxFsNotifyPainted', { value: function(expectW, fs) {
          if (!isTopFrame) return;
          const t0 = performance.now();
          const report = function() {
            reportNativeVideo('fullscreen-painted', fs ? 'fs' : '', 0, 0, window.innerWidth, window.innerHeight, true, false);
          };
          const settle = function(pre, preVid) {
            const t1 = performance.now();
            let last = '', since = t1, frames = 0;
            const tick = function() {
              const now = performance.now();
              const v = (preVid && preVid.isConnected) ? preVid : sxLargestVideo(document.documentElement);
              const r = v ? v.getBoundingClientRect() : null;
              const rr = r ? [r.left, r.top, r.width, r.height] : null;
              const sig = Math.round(window.scrollY) + ':' + (rr ? rr.map(Math.round).join(',') : '-');
              if (sig !== last) { last = sig; since = now; frames = 0; } else { frames++; }
              const matches = !!(pre && pre.r && rr && pre.w === window.innerWidth &&
                                 rr.every(function(x, i) { return Math.abs(x - pre.r[i]) <= 2.5; }));
              if ((matches && frames >= 2) || (frames >= 4 && now - since >= 80) || now - t1 > 450) {
                sxWaitChildPaint('paint-win', 0, 260, function() {
                  sxFsChildWin = null;
                  report();
                });
                return;
     )SXWEB");
    out.append(R"SXWEB(         }
              requestAnimationFrame(tick);
            };
            requestAnimationFrame(tick);
          };
          const check = function() {
            if (performance.now() - t0 > 3000) return;
            const inFs = sxInFs();
            if (Math.abs(window.innerWidth - expectW) > 2 || inFs !== !!fs) { setTimeout(check, 16); return; }
            if (fs) {
              if (sxFsChildWin) {
                sxWaitChildPaint('paint-fs', expectW, 380, function() {
                  requestAnimationFrame(report);
                });
              } else {
                requestAnimationFrame(function() { requestAnimationFrame(report); });
              }
              return;
            }
            const pre = sxPreFs;
            const preVid = sxPreFsVideo;
            sxPreFs = null;
            sxPreFsVideo = null;
            if (pre && pre.w === window.innerWidth && (Math.abs(window.scrollY - pre.y) > 1 || Math.abs(window.scrollX - pre.x) > 1)) {
              window.scrollTo({ left: pre.x, top: pre.y, behavior: 'instant' });
            }
            settle(pre, preVid);
          };
          check();
        }, configurable: true });
        Object.defineProperty(window, '__sxFsStillPeriodic', { value: function() {}, configurable: true });
        let sxBlurTimer = 0, sxBlurCanvas = null, sxBlurLastTime = -1;
        const sxStopBlurPreview = function() {
          if (sxBlurTimer) { clearInterval(sxBlurTimer); sxBlurTimer = 0; }
          sxBlurLastTime = -1;
        };
        const sxGrabBlurFrame = function(force) {
          const fs = document.fullscreenElement || document.webkitFullscreenElement;
          if (!fs) { sxStopBlurPreview(); return; }
          const v = sxLargestVideo(fs);
          if (!v || v.readyState < 2 || !v.videoWidth || !v.videoHeight) return;
          if (!force && v.currentTime === sxBlurLastTime) return;
          sxBlurLastTime = v.currentTime;
          try {
            const cw = 160;
            const ch = Math.max(1, Math.round(cw * (v.videoHeight / v.videoWidth)));
            const c = sxBlurCanvas || (sxBlurCanvas = document.createElement('canvas'));
            if (c.width !== cw || c.height !== ch) { c.width = cw; c.height = ch; }
            const ctx = c.getContext('2d');
            if (!ctx) return;
            ctx.drawImage(v, 0, 0, cw, ch);
            reportNativeVideo('fullscreen-blur-frame', c.toDataURL('image/jpeg', 0.65), 0, 0, cw, ch, true, false);
          } catch (_) {
            sxStopBlurPreview();
          }
        };
        Object.defineProperty(window, '__sxFsBlurPreview', { value: function(active) {
          if (!active) { sxStopBlurPreview(); return; }
          const fs = document.fullscreenElement || document.webkitFullscreenElement;
          if (!fs || !sxLargestVideo(fs)) return;
          if (sxBlurTimer) return;
          sxBlurLastTime = -1;
          sxGrabBlurFrame(true);
          sxBlurTimer = setInterval(function() { sxGrabBlurFrame(false); }, 80);
        }, configurable: true });
        const sxOnFsChange = function() {
          if (!document.fullscreenElement && !document.webkitFullscreenElement) {
            sxStopBlurPreview();
            // Restore pre-fullscreen scroll immediately on exit so scrolled feed players (e.g. Reddit)
            // never transiently observe isIntersecting=false and auto-pause before the Space exit finishes.
            if (isTopFrame && sxPreFs &&
                (Math.abs(window.scrollY - sxPreFs.y) > 1 || Math.abs(window.scrollX - sxPreFs.x) > 1)) {
              try { window.scrollTo({ left: sxPreFs.x, top: sxPreFs.y, behavior: 'instant' }); } catch (_) {}
            }
          }
        };
        document.addEventListener('fullscreenchange', sxOnFsChange, true);
        document.addEventListener('webkitfullscreenchange', sxOnFsChange, true);
        Object.defineProperty(window, '__sxFsStillStop', { value: function() {
          sxStillVideo = null;
          if (sxStillTimer) { clearTimeout(sxStillTimer); sxStillTimer = 0; }
          sxStopBlurPreview();
        }, configurable: true });
        // Cross-frame relay for subframe fullscreen source rects and OOPIF paint synchronization.
        window.addEventListener('message', function(ev) {
          const d = ev && ev.data;
          if (!d || typeof d !== 'object' || typeof d.__sxFsMsg !== 'string') return;
          try { ev.stopImmediatePropagation(); } catch (_) {}
          const type = d.__sxFsMsg;
          if (type === 'source') {
            sxFsChildWin = ev.source || null;
            const ifr = sxFindIframeByWindow(document.documentElement || document, ev.source);
            let cx = 0, cy = 0, cw2 = 0, ch2 = 0;
            if (ifr) {
              const box = sxIframeContentBox(ifr);
              const sx = (d.iw > 0) ? (box.width / d.iw) : 1;
              const sy = (d.ih > 0) ? (box.height / d.ih) : 1;
              const mx = box.left + (d.x || 0) * sx;
              const my = box.top + (d.y || 0) * sy;
              const mw = (d.w || 0) * sx;
              const mh = (d.h || 0) * sy;
              const minX = Math.max(0, box.left), minY = Math.max(0, box.top);
              const maxX = Math.min(window.innerWidth, box.left + box.width);
              const maxY = Math.min(window.innerHeight, box.top + box.height);
              cx = Math.max(minX, mx); cy = Math.max(minY, my);
              cw2 = Math.min(maxX, mx + mw) - cx; ch2 = Math.min(maxY, my + mh) - cy;
            }
            if (!isTopFrame) {
              try {
                window.parent.postMessage({
                  __sxFsMsg: 'source',
                  kind: d.kind || 'element',
                  x: cx, y: cy, w: Math.max(0, cw2), h: Math.max(0, ch2),
                  iw: window.innerWidth, ih: window.innerHeight,
                  natW: d.natW || 0, natH: d.natH || 0,
                  stillSent: !!d.stillSent
                }, '*');
              } catch (_) {}
              return;
            }
            if (ifr) sxSnapPreFs(ifr);
            if (d.natW > 1 && d.natH > 1) {
              reportNativeVideo('fullscreen-aspect', '', 0, 0, d.natW, d.natH, true, false);
            }
            if (cw2 > 40 && ch2 > 40) {
              reportNativeVideo('fullscreen-source', d.kind || 'video', cx, cy, cw2, ch2, true, false);
            }
            const stillReady = capturePlayer || !!d.stillSent;
            const willCaptureTainted = !stillReady && cw2 > 40 && ch2 > 40;
            reportNativeVideo('fullscreen-gate', willCaptureTainted ? 'tainted' : 'ready', window.scrollY || 0, 0, 0, 0, true, false);
            if (willCaptureTainted) {
              reportNativeVideo('fullscreen-frame', 'tainted', 0, 0, 0, 0, true, false);
            }
            return;
          }
          if (type === 'paint-fs-done' || type === 'paint-win-done') {
            if (sxPendingPaintReply && sxPendingPaintReply.tok === d.tok) {
              sxPendingPaintReply.fn();
            }
            return;
          }
          if (type === 'paint-fs' || type === 'paint-win') {
            const replyType = (type === 'paint-fs') ? 'paint-fs-done' : 'paint-win-done';
            const replyTo = ev.source;
            const tok = d.tok;
            const sendDone = function() {
              try { if (replyTo) replyTo.postMessage({ __sxFsMsg: replyType, tok: tok }, '*'); } catch (_) {}
            };
            if (sxFsChildWin) {
              sxWaitChildPaint(type, d.expectW || 0, type === 'paint-fs' ? 320 : 220, function() {
                if (type === 'paint-win') sxFsChildWin = null;
                requestAnimationFrame(sendDone);
              });
              return;
            }
            const started = performance.now();
            const expectFs = (type === 'paint-fs');
            const expectW = d.expectW || 0;
            const waitLocal = function() {
              const ready = (sxInFs() === expectFs) &&
                            (!expectFs || !expectW || Math.abs(window.innerWidth - expectW) <= 2);
              if (ready || performance.now() - started > (expectFs ? 280 : 180)) {
                requestAnimationFr)SXWEB");
    out.append(R"SXWEB(ame(function() { requestAnimationFrame(sendDone); });
                return;
              }
              setTimeout(waitLocal, 16);
            };
            waitLocal();
          }
        }, true);
        let sxPendingExitProceed = null;
        let sxPendingExitTimer = 0;
        Object.defineProperty(window, '__sxProceedExitFullscreen', { value: function() {
          if (sxPendingExitTimer) { clearTimeout(sxPendingExitTimer); sxPendingExitTimer = 0; }
          const fn = sxPendingExitProceed;
          sxPendingExitProceed = null;
          if (fn) fn();
        }, configurable: true });
        ['exitFullscreen', 'webkitExitFullscreen', 'webkitCancelFullScreen'].forEach(function(name) {
          const orig = Document.prototype[name];
          if (typeof orig !== 'function') return;
          const wrapped = ({ [name](...args) {
            const fsEl = document.fullscreenElement || document.webkitFullscreenElement;
            if (!fsEl) return orig.apply(this, args);
            if (sxBareFullscreenKey) return sxRejectBareFullscreenKey();
            const doc = this;
            const v = sxLargestVideo(fsEl);
            const poster = (v && (!v.videoWidth || !v.videoHeight)) ? sxPosterImage(v) : null;
            const vw = (v && v.videoWidth) ? v.videoWidth : (poster ? poster.naturalWidth : 0);
            const vh = (v && v.videoHeight) ? v.videoHeight : (poster ? poster.naturalHeight : 0);
            if (sxPendingExitProceed) {
              return orig.apply(doc, args);
            }
            return new Promise(function(resolve, reject) {
              let done = false;
              const finish = function() {
                if (done) return;
                done = true;
                if (sxPendingExitTimer) { clearTimeout(sxPendingExitTimer); sxPendingExitTimer = 0; }
                if (sxPendingExitProceed === finish) sxPendingExitProceed = null;
                try {
                  const res = orig.apply(doc, args);
                  if (res && typeof res.then === 'function') res.then(resolve, reject);
                  else resolve(res);
                } catch (e) { reject(e); }
              };
              sxPendingExitProceed = finish;
              sxPendingExitTimer = setTimeout(finish, 420);
              try { reportNativeVideo('fullscreen-will-exit', '', 0, 0, vw, vh, true, false); } catch (_) { finish(); }
            });
          } })[name];
          try {
            Object.defineProperty(Document.prototype, name, { value: wrapped, writable: true, configurable: true, enumerable: true });
          } catch (_) {}
        });
        let sxPendingEnterProceed = null;
        let sxPendingEnterTimer = 0;
        Object.defineProperty(window, '__sxProceedEnterFullscreen', { value: function() {
          if (sxPendingEnterTimer) { clearTimeout(sxPendingEnterTimer); sxPendingEnterTimer = 0; }
          const fn = sxPendingEnterProceed;
          sxPendingEnterProceed = null;
          if (fn) fn();
        }, configurable: true });
        const sxReportFsSource = function(el) {
          try {
            if (!el || document.fullscreenElement || document.webkitFullscreenElement) return true;
            const vw = window.innerWidth, vh = window.innerHeight;
            const info = sxLargestVideoInfo(el);
            const best = info ? info.video : null;
            if (isTopFrame) {
              sxFsChildWin = null;
              sxSnapPreFs(best);
            }
            // The fullscreen element owns the controls and overlays. The OSR
            // shell captures its composited frame before releasing the gate.
            let kind = best ? 'video' : 'element', r = el.getBoundingClientRect();
            let x = r.left, y = r.top, w = r.width, h = r.height;
            let natW = 0, natH = 0;
            if (best && !capturePlayer) {
              x = info.x; y = info.y; w = info.w; h = info.h;
              const poster = (!best.videoWidth || !best.videoHeight) ? sxPosterImage(best) : null;
              natW = best.videoWidth || (poster ? poster.naturalWidth : 0);
              natH = best.videoHeight || (poster ? poster.naturalHeight : 0);
              const vWin = (best.ownerDocument && best.ownerDocument.defaultView) || window;
              const fit = vWin.getComputedStyle(best).objectFit;
              if (natW > 0 && natH > 0 && w > 0 && h > 0 && fit !== 'fill') {
                const s = (fit === 'cover') ? Math.max(w / natW, h / natH) : Math.min(w / natW, h / natH);
                const cw = natW * s, ch = natH * s;
                if (fit !== 'cover') { x += (w - cw) / 2; y += (h - ch) / 2; w = cw; h = ch; }
              }
            } else if (!best && isTopFrame && (el === document.documentElement || el === document.body)) {
              return true;
            }
            const clipL = (!capturePlayer && info && isFinite(info.clipL)) ? info.clipL : 0;
            const clipT = (!capturePlayer && info && isFinite(info.clipT)) ? info.clipT : 0;
            const clipR = (!capturePlayer && info && isFinite(info.clipR)) ? info.clipR : vw;
            const clipB = (!capturePlayer && info && isFinite(info.clipB)) ? info.clipB : vh;
            const cx = Math.max(clipL, x), cy = Math.max(clipT, y);
            const cw2 = Math.min(clipR, x + w) - cx, ch2 = Math.min(clipB, y + h) - cy;
            if (!(cw2 > 40 && ch2 > 40)) return best && !capturePlayer ? (sxStillLastTime = -1, sxGrabVideoFrame(best, 'enter', false)) : true;
            if (!isTopFrame) {
              const stillSent = best && !capturePlayer ? (sxStillLastTime = -1, sxGrabVideoFrame(best, 'enter', true)) : true;
              try {
                window.parent.postMessage({
                  __sxFsMsg: 'source',
                  kind: kind,
                  x: cx, y: cy, w: cw2, h: ch2,
                  iw: vw, ih: vh,
                  natW: natW, natH: natH,
                  stillSent: !!stillSent
                }, '*');
                return false;
              } catch (_) {
                return true;
              }
            }
            if (natW > 1 && natH > 1) {
              reportNativeVideo('fullscreen-aspect', '', 0, 0, natW, natH, true, false);
            }
            reportNativeVideo('fullscreen-source', kind, cx, cy, cw2, ch2, true, false);
            const stillSent = best && !capturePlayer ? (sxStillLastTime = -1, sxGrabVideoFrame(best, 'enter', false)) : true;
            reportNativeVideo('fullscreen-gate', stillSent ? 'ready' : 'tainted', window.scrollY || 0, 0, 0, 0, true, false);
            return false;
          } catch (_) {}
          return true;
        };
        let sxRestorePlayerCorners = null;
        let sxRestorePlayerCornersTimer = 0;
        const sxClearPlayerCorners = function() {
          if (sxRestorePlayerCornersTimer) clearTimeout(sxRestorePlayerCornersTimer);
          sxRestorePlayerCornersTimer = 0;
          const restore = sxRestorePlayerCorners;
          sxRestorePlayerCorners = null;
          if (restore) restore();
        };
        Object.defineProperty(window, '__sxRestorePlayerCorners', { value: sxClearPlayerCorners, configurable: true });
        document.addEventListener('fullscreenerror', sxClearPlayerCorners, true);
        document.addEventListener('fullscreenchange', function() {
          if (!capturePlayer || !sxRestorePlayerCorners || sxInFs()) return;
          // The exit animation also needs a square windowed player while Blink settles.
          if (sxRestorePlayerCornersTimer) clearTimeout(sxRestorePlayerCornersTimer);
          sxRestorePlayerCornersTimer = setTimeout(sxClearPlayerCorners, 550);
        }, true);
        const sxSquarePlayerForCapture = function(player) {
          if (!capturePlayer || !player || sxInFs()) return false;
          sxClearPlayerCorners();
          const corners = ['border-top-left-radius', 'border-top-right-radius',
                           'border-bottom-right-radius', 'border-bottom-left-radius'];
          const nodes = new Set([player]);
          const video = sxLargestVideo(player);
          let node = video;
          while (node && node !== player && node.owner)SXWEB");
    out.append(R"SXWEB(Document === player.ownerDocument) {
            nodes.add(node);
            const root = node.getRootNode();
            node = node.parentElement || (root && root.host);
          }
          const playerRect = player.getBoundingClientRect();
          node = player.parentElement;
          for (let i = 0; node && node !== document.body && i < 4; ++i, node = node.parentElement) {
            const r = node.getBoundingClientRect();
            if (Math.abs(r.left - playerRect.left) > 2 || Math.abs(r.top - playerRect.top) > 2 ||
                Math.abs(r.width - playerRect.width) > 2 || Math.abs(r.height - playerRect.height) > 2) break;
            nodes.add(node);
          }
          const changes = [];
          nodes.forEach(function(el) {
            if (!el.style || el === document.body || el === document.documentElement) return;
            const css = getComputedStyle(el);
            if (!corners.some(function(prop) { return parseFloat(css.getPropertyValue(prop)) > 0; })) return;
            ['transition-property'].concat(corners).forEach(function(prop) {
              const applied = prop === 'transition-property' ? 'none' : '0px';
              changes.push([el, prop, el.style.getPropertyValue(prop), el.style.getPropertyPriority(prop), applied]);
              el.style.setProperty(prop, applied, 'important');
            });
          });
          if (!changes.length) return false;
          sxRestorePlayerCorners = function() {
            changes.reverse().forEach(function([el, prop, value, priority, applied]) {
              if (el.style.getPropertyValue(prop) !== applied || el.style.getPropertyPriority(prop) !== 'important') return;
              if (value) el.style.setProperty(prop, value, priority);
              else el.style.removeProperty(prop);
            });
          };
          return true;
        };
        const sxEnterAfterPlayerPaint = function(origFn, target, args) {
          const proceedNow = sxReportFsSource(target);
          if (proceedNow || sxPendingEnterProceed) {
            return origFn.apply(target, args);
          }
          return new Promise(function(resolve, reject) {
            let done = false;
            const finish = function() {
              if (done) return;
              done = true;
              if (sxPendingEnterTimer) { clearTimeout(sxPendingEnterTimer); sxPendingEnterTimer = 0; }
              if (sxPendingEnterProceed === finish) sxPendingEnterProceed = null;
              try {
                const res = origFn.apply(target, args);
                if (res && typeof res.then === 'function') res.then(resolve, reject);
                else resolve(res);
              } catch (e) { sxClearPlayerCorners(); reject(e); }
            };
            sxPendingEnterProceed = finish;
            sxPendingEnterTimer = setTimeout(finish, 700);
          });
        };
        const sxInvokeEnterFullscreen = function(origFn, target, args) {
          if (sxBareFullscreenKey) return sxRejectBareFullscreenKey();
          if (!sxSquarePlayerForCapture(target)) return sxEnterAfterPlayerPaint(origFn, target, args);
          return new Promise(function(resolve, reject) {
            let finished = false;
            const ready = function() {
              if (finished) return;
              finished = true;
              clearTimeout(timer);
              Promise.resolve().then(function() {
                return sxEnterAfterPlayerPaint(origFn, target, args);
              }).then(resolve, function(error) {
                sxClearPlayerCorners();
                reject(error);
              });
            };
            const timer = setTimeout(ready, 100);
            requestAnimationFrame(function() { requestAnimationFrame(ready); });
          });
        };
        let origRequestFullscreen = null;
        ['requestFullscreen', 'webkitRequestFullscreen', 'webkitRequestFullScreen'].forEach(function(name) {
          const orig = Element.prototype[name];
          if (typeof orig !== 'function') return;
          if (!origRequestFullscreen) origRequestFullscreen = orig;
          const wrapped = ({ [name](...args) {
            if (sxBareFullscreenKey) return sxRejectBareFullscreenKey();
            let target = this;
            try {
              const ensureHost = window.__sxEnsureVideoFullscreenHost;
              if (target && target.tagName === 'VIDEO' && typeof ensureHost === 'function') {
                const host = ensureHost(target);
                if (host && host.isConnected) target = host;
              }
            } catch (_) {}
            return sxInvokeEnterFullscreen(orig, target, args);
          } })[name];
          try {
            Object.defineProperty(Element.prototype, name, { value: wrapped, writable: true, configurable: true, enumerable: true });
          } catch (_) {}
        });
        if (typeof HTMLVideoElement !== 'undefined' && origRequestFullscreen) {
          ['webkitEnterFullscreen', 'webkitEnterFullScreen'].forEach(function(name) {
            const orig = HTMLVideoElement.prototype[name];
            if (typeof orig !== 'function') return;
            const wrapped = ({ [name](...args) {
              if (sxBareFullscreenKey) return sxRejectBareFullscreenKey();
              try {
                const ensureHost = window.__sxEnsureVideoFullscreenHost;
                if (this && this.tagName === 'VIDEO' && typeof ensureHost === 'function') {
                  const host = ensureHost(this);
                  if (host && host.isConnected) {
                    return sxInvokeEnterFullscreen(origRequestFullscreen, host, []);
                  }
                }
              } catch (_) {}
              return sxInvokeEnterFullscreen(orig, this, args);
            } })[name];
            try {
              Object.defineProperty(HTMLVideoElement.prototype, name, { value: wrapped, writable: true, configurable: true, enumerable: true });
            } catch (_) {}
          });
        }
      })
)SXWEB");
    return out;
}

inline std::string webElementsScript() {
    std::string out;
    out.reserve(83381);
    out.append(R"SXWEB((function(reportNativeVideo) {
  if (window.__sxWebElementsInstalled) return;
  window.__sxWebElementsInstalled = true;
  let sxEnsureVideoFullscreenHost = null;
  const sxTopInset = {
    px: 0, lastScrollAt: -1e9,
    noteScroll: function() { this.lastScrollAt = performance.now(); },
    isScrolling: function() { return (performance.now() - this.lastScrollAt) < 100; },
    onDomChildMutation: null, probeNow: null, forgetReported: null
  };
        (function installRootScrollbarAndOverscrollStyle() {
          let sheet = null;
          let styleEl = null;
          let lastText = null;
          function isFullscreenActive() {
            return !!(document.fullscreenElement || document.webkitFullscreenElement);
          }
          function syncStyle() {
            const obRule = '[data-sx-oby]{overscroll-behavior-y:contain !important;}' +
                           '[data-sx-obx]{overscroll-behavior-x:contain !important;}';
            const hideRootSb = (!isFullscreenActive() && window.top === window && !window.opener &&
                                location.protocol !== 'devtools:' && location.protocol !== 'chrome-extension:')
              ? ''
              : '';
            const text = '@media screen{' + obRule + hideRootSb + '}';
            if (text !== lastText) {
              lastText = text;
              try {
                if (!sheet) sheet = new CSSStyleSheet();
                sheet.replaceSync(text);
              } catch (_) {}
            }
            try {
              if (sheet) {
                const list = document.adoptedStyleSheets || [];
                if (list.indexOf(sheet) === -1) document.adoptedStyleSheets = list.concat([sheet]);
              }
            } catch (_) {}
            try {
              const root = document.documentElement;
              if (root) {
                if (!styleEl) { styleEl = document.createElement('style'); styleEl.setAttribute('data-sx-inset', ''); }
                if (styleEl.textContent !== text) styleEl.textContent = text;
                if (styleEl.parentNode !== root) root.appendChild(styleEl);
              }
            } catch (_) {}
          }
          syncStyle();
          if (document.readyState === 'loading') {
            document.addEventListener('DOMContentLoaded', syncStyle, { once: true, passive: true });
          }
          document.addEventListener('fullscreenchange', syncStyle, { passive: true });
          document.addEventListener('webkitfullscreenchange', syncStyle, { passive: true });
          try {
            const childObserver = new MutationObserver(function(records) {
              const onMut = sxTopInset.onDomChildMutation;
              if (!onMut) return;
              for (let r = 0; r < records.length; r++) {
                const rec = records[r];
                if (rec.type === 'childList' && rec.addedNodes && rec.addedNodes.length > 0) {
                  onMut(rec.addedNodes);
                }
              }
            });
            childObserver.observe(document, { childList: true, subtree: true });
          } catch (_) {}
        })();


        (function installNativeMacWebElements() {
          const proto = (window.location && window.location.protocol) || '';
          if (proto === 'devtools:' || proto === 'chrome:' || proto === 'chrome-extension:') return;

          // Safari opens the calendar from the segmented field itself, without a separate calendar glyph.
          // Keep Blink's native picker, value validation and keyboard editing; respect site click cancellation.
          document.addEventListener('click', function(event) {
            const field = event.target;
            if (!event.isTrusted || !field || field.tagName !== 'INPUT' || field.type !== 'date' ||
                field.disabled || field.readOnly || typeof field.showPicker !== 'function') return;
            setTimeout(function() {
              if (event.defaultPrevented || !field.isConnected || field.disabled || field.readOnly) return;
              try { field.showPicker(); } catch (_) {}
            }, 0);
          });

          const STYLE_ID = '__sx_native_mac_controls_style__';
          function injectNativeControlStyles() {
            try {
              const parent = document.head || document.documentElement;
              if (!parent) return;
              let style = document.getElementById(STYLE_ID);
              if (!style) {
                style = document.createElement('style');
                style.id = STYLE_ID;
                style.textContent = `
                @layer __sx_ua_controls__ {
                  :where(html) {
                    accent-color: #007AFF;
                  }
                  @media (prefers-color-scheme: dark) {
                    :where(html) { accent-color: #0A84FF; }
                  }

                  /* Native macOS 27 Safari Borderless Soft-Gray Push Buttons
                     Declared in lowest-priority @layer + 0-specificity :where(...) so all site CSS (including @layer systems like Primer/Tailwind) wins cleanly */
                  :where(button, input[type="button"], input[type="reset"]) {
                    font-family: -apple-system, BlinkMacSystemFont, "SF Pro Text", sans-serif;
                    font-size: 12px;
                    font-weight: 400;
                    line-height: 1.25;
                    color: rgba(0, 0, 0, 0.85);
                    background-color: rgba(0, 0, 0, 0.08);
                    border: 0;
                    border-radius: 5.5px;
                    padding: 2.5px 9px;
                    box-shadow: none;
                    cursor: default;
                  }
                  :where(button:active:not(:disabled), input[type="button"]:active:not(:disabled), input[type="reset"]:active:not(:disabled)) {
                    background-color: rgba(0, 0, 0, 0.14);
                  }
                  :where(button:disabled, input[type="button"]:disabled, input[type="reset"]:disabled) {
                    background-color: rgba(0, 0, 0, 0.045);
                    color: rgba(0, 0, 0, 0.30);
                  }
                  :where(input[type="submit"], button[type="submit"]) {
                    font-family: -apple-system, BlinkMacSystemFont, "SF Pro Text", sans-serif;
                    font-size: 12px;
                    font-weight: 500;
                    line-height: 1.25;
                    color: #FFFFFF;
                    background-color: #007AFF;
                    border: 0;
                    border-radius: 5.5px;
                    padding: 2.5px 10px;
                    box-shadow: none;
                    cursor: default;
                  }
                  :where(input[type="submit"]:active:not(:disabled), button[type="submit"]:active:not(:disabled)) {
                    background-color: #0066D6;
                  }
                  :where(input[type="submit"]:disabled, button[type="submit"]:disabled) {
                    background-color: rgba(0, 122, 255, 0.35);
                    color: rgba(255, 255, 255, 0.72);
                  }

                  /* Safari's compact upload button; the real file input still owns selection, labels and drops. */
                  :where(input[type="file"]) {
                    font-family: -apple-system, BlinkMacSystemFont, "SF Pro Text", sans-serif;
                    font-size: 11px;
                    color: FieldText;
                  }
                  :where(input[type="file"])::file-selector-button {
                    font: inherit;
                    line-height: 1.25;
                    color: rgba(0, 0, 0, 0.85);
                    background-color: rgba(0, 0, 0, 0.08);
                    border: 0;
                    border-radius: 5.5px;
                    padding: 1px 7px;
                    margin-inline-end: 5px;
                    box-shadow: none;
                    cursor: default;
                  }
                  :where(input[type="file"]:active:not(:disabled))::file-selector-button {
                    background-color: rgba(0, 0, 0, 0.14);
                  }
                  :where(input[type)SXWEB");
    out.append(R"SXWEB(="file"]:disabled)::file-selector-button {
                    background-color: rgba(0, 0, 0, 0.045);
                    color: rgba(0, 0, 0, 0.30);
                  }

                  /* Safari's segmented date field and capsule color well. Keep the native input/shadow controls. */
                  :where(input[type="date"]) {
                    -webkit-appearance: none;
                    appearance: none;
                    font: 12px/1.25 -apple-system, BlinkMacSystemFont, "SF Pro Text", sans-serif;
                    color: FieldText;
                    background-color: Field;
                    border: 0.5px solid rgba(0, 0, 0, 0.24);
                    border-radius: 5px;
                    padding: 4px 8px;
                    min-height: 25px;
                    box-sizing: border-box;
                  }
                  :where(input[type="date"])::-webkit-datetime-edit { padding: 0; }
                  :where(input[type="date"])::-webkit-calendar-picker-indicator {
                    opacity: 0;
                    width: 0;
                    padding: 0;
                    margin: 0;
                  }
                  :where(input[type="date"]:disabled) { opacity: 0.45; }
                  :where(input[type="color"]) {
                    -webkit-appearance: none;
                    appearance: none;
                    width: 44px;
                    height: 23px;
                    padding: 3px;
                    border: 0;
                    border-radius: 999px;
                    background-color: rgba(0, 0, 0, 0.05);
                    box-sizing: border-box;
                    cursor: default;
                  }
                  :where(input[type="color"])::-webkit-color-swatch-wrapper { padding: 0; }
                  :where(input[type="color"])::-webkit-color-swatch {
                    border: 0.5px solid rgba(0, 0, 0, 0.10);
                    border-radius: 999px;
                  }
                  :where(input[type="color"]:disabled) { opacity: 0.45; }

                  /* Native macOS Checkboxes */
                  :where(input[type="checkbox"]) {
                    -webkit-appearance: none;
                    appearance: none;
                    width: 14px;
                    height: 14px;
                    vertical-align: -2px;
                    border-radius: 3.5px;
                    border: 0.5px solid rgba(0, 0, 0, 0.28);
                    background: linear-gradient(180deg, #FFFFFF 0%, #F4F4F6 100%);
                    box-shadow: inset 0 0.5px 1px rgba(0, 0, 0, 0.08);
                    display: inline-grid;
                    place-content: center;
                    margin: 0 4px 0 0;
                    cursor: default;
                  }
                  :where(input[type="checkbox"]:checked) {
                    border-color: #007AFF;
                    background: #007AFF url("data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 12 12'%3E%3Cpath d='M2.4 6.2l2.3 2.4 4.9-5.1' fill='none' stroke='%23ffffff' stroke-width='1.85' stroke-linecap='round' stroke-linejoin='round'/%3E%3C/svg%3E") center/10px 10px no-repeat;
                    box-shadow: none;
                  }
                  :where(input[type="checkbox"]:indeterminate) {
                    border-color: #007AFF;
                    background: #007AFF url("data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 12 12'%3E%3Cpath d='M2.8 6h6.4' stroke='%23ffffff' stroke-width='1.9' stroke-linecap='round'/%3E%3C/svg%3E") center/10px 10px no-repeat;
                    box-shadow: none;
                  }
                  :where(input[type="checkbox"]:focus-visible) {
                    outline: 3px solid rgba(0, 122, 255, 0.45);
                    outline-offset: 0px;
                  }

                  /* Native macOS Radio Buttons */
                  :where(input[type="radio"]) {
                    -webkit-appearance: none;
                    appearance: none;
                    width: 14px;
                    height: 14px;
                    vertical-align: -2px;
                    border-radius: 50%;
                    border: 0.5px solid rgba(0, 0, 0, 0.28);
                    background: linear-gradient(180deg, #FFFFFF 0%, #F4F4F6 100%);
                    box-shadow: inset 0 0.5px 1px rgba(0, 0, 0, 0.08);
                    margin: 0 4px 0 0;
                    cursor: default;
                  }
                  :where(input[type="radio"]:checked) {
                    border: 4.5px solid #007AFF;
                    background: #FFFFFF;
                    box-shadow: none;
                  }
                  :where(input[type="radio"]:focus-visible) {
                    outline: 3px solid rgba(0, 122, 255, 0.45);
                    outline-offset: 0px;
                  }
                  :where(input[type="checkbox"]:disabled, input[type="radio"]:disabled) {
                    opacity: 0.45;
                  }

                  /* Native macOS 27 Tahoe Pill Popup Dropdown Lists (preserves native NSMenu popup!) */
                  :where(select:not([multiple]):not([size])) {
                    -webkit-appearance: none;
                    appearance: none;
                    font-family: -apple-system, BlinkMacSystemFont, "SF Pro Text", sans-serif;
                    font-size: 13px;
                    line-height: 1.3;
                    height: auto;
                    color: rgba(0, 0, 0, 0.85);
                    background-color: rgba(0, 0, 0, 0.08);
                    background-image: url("data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='10' height='12' viewBox='0 0 10 12'%3E%3Cpath d='M2.5 4.4L5 1.9l2.5 2.5M2.5 7.6L5 10.1l2.5-2.5' fill='none' stroke='%231d1d1f' stroke-width='1.45' stroke-linecap='round' stroke-linejoin='round'/%3E%3C/svg%3E");
                    background-repeat: no-repeat;
                    background-position: right 8px center;
                    background-size: 9px 11px;
                    border: 0;
                    border-radius: 9999px;
                    padding: 3.5px 26px 3.5px 10px;
                    box-sizing: border-box;
                    box-shadow: none;
                    cursor: default;
                  }
                  :where(select:not([multiple]):not([size]):active:not(:disabled)) {
                    background-color: rgba(0, 0, 0, 0.14);
                  }
                  :where(select:not([multiple]):not([size]):disabled) {
                    background-color: rgba(0, 0, 0, 0.045);
                    color: rgba(0, 0, 0, 0.30);
                  }
                  :where(select:not([multiple]):not([size]):focus-visible) {
                    outline: 2.5px solid rgba(0, 122, 255, 0.55);
                    outline-offset: 0px;
                  }

                  /* Native macOS Text Inputs & Textareas */
                  :where(input[type="text"], input[type="search"], input[type="email"], input[type="password"], input[type="url"], input[type="number"], input[type="tel"], input:not([type]), textarea) {
                    font-family: -apple-system, BlinkMacSystemFont, "SF Pro Text", sans-serif;
                    font-size: 13px;
                    border: 0.5px solid rgba(0, 0, 0, 0.24);
                    border-top-color: rgba(0, 0, 0, 0.30);
                    border-radius: 5px;
                    padding: 1px 6px;
                  }
                  :where(textarea) {
                    padding: 4px 6px;
                  }
                  /* Strictly 0-specificity focus rings (pseudo-classes INSIDE :where) so site CSS always wins */
                  :where(input:focus-visible, textarea:focus-visible, select:focus-visible) {
                    outline: 2.5px solid rgba(0, 122, 255, 0.55);
                    outline-offset: -1px;
                  }
                  :where(button:focus:not(:focus-visible), input[type="button"]:focus:not(:focus-visible), input[type="submit"]:focus:not(:focus-visible), input[type="reset"]:focus:not(:focus-visible)) {
                    outlin)SXWEB");
    out.append(R"SXWEB(e: none;
                  }
                  :where(button:focus-visible, input[type="button"]:focus-visible, input[type="submit"]:focus-visible, input[type="reset"]:focus-visible) {
                    outline: 2.5px solid rgba(0, 122, 255, 0.55);
                    outline-offset: 0px;
                  }

                  /* Native macOS Sliders & Progress Bars */
                  :where(input[type="range"]) {
                    -webkit-appearance: none;
                    appearance: none;
                    background: transparent;
                    height: 18px;
                  }
                  :where(input[type="range"])::-webkit-slider-runnable-track {
                    height: 4px;
                    border-radius: 2px;
                    background: rgba(0, 0, 0, 0.14);
                  }
                  :where(input[type="range"])::-webkit-slider-thumb {
                    -webkit-appearance: none;
                    width: 16px;
                    height: 16px;
                    border-radius: 50%;
                    background: #FFFFFF;
                    border: 0.5px solid rgba(0, 0, 0, 0.22);
                    box-shadow: 0 1px 2.5px rgba(0, 0, 0, 0.22);
                    margin-top: -6px;
                  }
                  :where(progress) {
                    -webkit-appearance: none;
                    appearance: none;
                    height: 6px;
                    border-radius: 3px;
                    overflow: hidden;
                  }
                  :where(progress)::-webkit-progress-bar {
                    background: rgba(0, 0, 0, 0.12);
                    border-radius: 3px;
                  }
                  :where(progress)::-webkit-progress-value {
                    background: #007AFF;
                    border-radius: 3px;
                  }

                  @media (prefers-color-scheme: dark) {
                    :where(input[type="file"])::file-selector-button {
                      color: rgba(255, 255, 255, 0.90);
                      background-color: rgba(255, 255, 255, 0.14);
                    }
                    :where(input[type="file"]:active:not(:disabled))::file-selector-button {
                      background-color: rgba(255, 255, 255, 0.22);
                    }
                    :where(input[type="file"]:disabled)::file-selector-button {
                      background-color: rgba(255, 255, 255, 0.07);
                      color: rgba(255, 255, 255, 0.32);
                    }
                    :where(input[type="date"]) { border-color: rgba(255, 255, 255, 0.20); }
                    :where(input[type="color"]) { background-color: rgba(255, 255, 255, 0.10); }
                    :where(input[type="color"])::-webkit-color-swatch { border-color: rgba(255, 255, 255, 0.15); }
                    :where(button, input[type="button"], input[type="reset"]) {
                      color: rgba(255, 255, 255, 0.90);
                      background-color: rgba(255, 255, 255, 0.14);
                    }
                    :where(button:active:not(:disabled), input[type="button"]:active:not(:disabled), input[type="reset"]:active:not(:disabled)) {
                      background-color: rgba(255, 255, 255, 0.22);
                    }
                    :where(button:disabled, input[type="button"]:disabled, input[type="reset"]:disabled) {
                      background-color: rgba(255, 255, 255, 0.07);
                      color: rgba(255, 255, 255, 0.32);
                    }
                    :where(input[type="submit"], button[type="submit"]) {
                      background-color: #0A84FF;
                      color: #FFFFFF;
                    }
                    :where(input[type="submit"]:active:not(:disabled), button[type="submit"]:active:not(:disabled)) {
                      background-color: #0070E0;
                    }
                    :where(input[type="submit"]:disabled, button[type="submit"]:disabled) {
                      background-color: rgba(10, 132, 255, 0.35);
                      color: rgba(255, 255, 255, 0.55);
                    }
                    :where(input[type="checkbox"]:not(:checked):not(:indeterminate), input[type="radio"]:not(:checked)) {
                      background: #2C2C2E;
                      border-color: rgba(255, 255, 255, 0.24);
                      box-shadow: none;
                    }
                    :where(input[type="checkbox"]:checked) {
                      border-color: #0A84FF;
                      background: #0A84FF url("data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 12 12'%3E%3Cpath d='M2.4 6.2l2.3 2.4 4.9-5.1' fill='none' stroke='%23ffffff' stroke-width='1.85' stroke-linecap='round' stroke-linejoin='round'/%3E%3C/svg%3E") center/10px 10px no-repeat;
                      box-shadow: none;
                    }
                    :where(input[type="checkbox"]:indeterminate) {
                      border-color: #0A84FF;
                      background: #0A84FF url("data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 12 12'%3E%3Cpath d='M2.8 6h6.4' stroke='%23ffffff' stroke-width='1.9' stroke-linecap='round'/%3E%3C/svg%3E") center/10px 10px no-repeat;
                      box-shadow: none;
                    }
                    :where(input[type="radio"]:checked) {
                      border-color: #0A84FF;
                      background: #FFFFFF;
                    }
                    :where(select:not([multiple]):not([size])) {
                      color: rgba(255, 255, 255, 0.90);
                      background-color: rgba(255, 255, 255, 0.14);
                      background-image: url("data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='10' height='12' viewBox='0 0 10 12'%3E%3Cpath d='M2.5 4.4L5 1.9l2.5 2.5M2.5 7.6L5 10.1l2.5-2.5' fill='none' stroke='%23f5f5f7' stroke-width='1.45' stroke-linecap='round' stroke-linejoin='round'/%3E%3C/svg%3E");
                    }
                    :where(select:not([multiple]):not([size]):active:not(:disabled)) {
                      background-color: rgba(255, 255, 255, 0.22);
                    }
                    :where(select:not([multiple]):not([size]):disabled) {
                      background-color: rgba(255, 255, 255, 0.07);
                      color: rgba(255, 255, 255, 0.32);
                    }
                    :where(input[type="text"], input[type="search"], input[type="email"], input[type="password"], input[type="url"], input[type="number"], input[type="tel"], input:not([type]), textarea) {
                      border-color: rgba(255, 255, 255, 0.20);
                    }
                    :where(input[type="range"])::-webkit-slider-runnable-track,
                    :where(progress)::-webkit-progress-bar {
                      background: rgba(255, 255, 255, 0.18);
                    }
                    :where(progress)::-webkit-progress-value {
                      background: #0A84FF;
                    }
                  }
                }

                /* Hide Chromium's default gray <video controls> bar; embedded Shadow DOM Liquid Glass controls render inside static DOM host */
                video[data-sx-vp="1"]::-webkit-media-controls,
                video[data-sx-vp="1"]::-webkit-media-controls-enclosure,
                video[data-sx-vp="1"]::-webkit-media-controls-panel {
                  display: none !important;
                  opacity: 0 !important;
                  pointer-events: none !important;
                }
                .sx-vp-host {
                  position: relative !important;
                  line-height: 0 !important;
                  overflow: hidden !important;
                  box-sizing: border-box !important;
                  vertical-align: top;
                  max-width: 100%;
                }
                .sx-vp-host > video[data-sx-vp="1"] {
                  display: block !important;
                  margin: 0 !important;
                  max-width: 100%;
                }
                .sx-vp-host:fullsc)SXWEB");
    out.append(R"SXWEB(reen,
                .sx-vp-host:-webkit-full-screen {
                  width: 100vw !important;
                  height: 100vh !important;
                  max-width: 100vw !important;
                  max-height: 100vh !important;
                  margin: 0 !important;
                  border-radius: 0 !important;
                  background: #000 !important;
                  display: flex !important;
                  align-items: center !important;
                  justify-content: center !important;
                }
                .sx-vp-host:fullscreen > video[data-sx-vp="1"],
                .sx-vp-host:-webkit-full-screen > video[data-sx-vp="1"] {
                  width: 100% !important;
                  height: 100% !important;
                  max-width: 100% !important;
                  max-height: 100% !important;
                  object-fit: contain !important;
                  background: #000 !important;
                }
              `;
              }
              if (style.parentNode !== parent || parent.firstChild !== style) {
                parent.insertBefore(style, parent.firstChild);
              }
            } catch (_) {}
          }

          // === Embedded Static-Position DOM macOS Safari Video Player + Same-Origin MP4/H.264 Fallback ===
          const supportsH264 = (function() {
            try {
              const tv = document.createElement("video");
              const res = tv.canPlayType && tv.canPlayType('video/mp4; codecs="avc1.42E01E, mp4a.40.2"');
              return res === "probably" || res === "maybe";
            } catch (_) { return false; }
          })();

          function isStandaloneMediaDoc(video) {
            try {
              if (document.contentType && document.contentType.indexOf("video/") === 0) return true;
              if (document.body && document.body.children.length === 1 &&
                  (document.body.children[0] === video ||
                   (video.parentElement && video.parentElement.hasAttribute("data-sx-vp-host") && document.body.children[0] === video.parentElement))) {
                return true;
              }
            } catch (_) {}
            return false;
          }

          function stripSXParams(url) {
            if (!url || typeof url !== "string") return url;
            try {
              const abs = new URL(url, document.baseURI).href;
              const qIdx = abs.indexOf("?");
              if (qIdx < 0) return abs;
              const hIdx = abs.indexOf("#", qIdx);
              const base = abs.slice(0, qIdx);
              const query = hIdx >= 0 ? abs.slice(qIdx + 1, hIdx) : abs.slice(qIdx + 1);
              const hash = hIdx >= 0 ? abs.slice(hIdx) : "";
              const kept = query.split("&").filter(function(p) {
                return p && p !== "__sx_tc=1" && p !== "__sx_meta=1" && p.indexOf("__sx_t=") !== 0 && p.indexOf("__sx_dur=") !== 0;
              });
              return base + (kept.length ? "?" + kept.join("&") : "") + hash;
            } catch (_) { return url; }
          }

          function withSXParams(url, pairs) {
            const clean = stripSXParams(url);
            const hIdx = clean.indexOf("#");
            const base = hIdx >= 0 ? clean.slice(0, hIdx) : clean;
            const hash = hIdx >= 0 ? clean.slice(hIdx) : "";
            const extra = [];
            for (const k in pairs) {
              if (pairs[k] !== null && pairs[k] !== undefined) {
                extra.push(encodeURIComponent(k) + "=" + encodeURIComponent(String(pairs[k])));
              }
            }
            if (!extra.length) return clean;
            return base + (base.indexOf("?") >= 0 ? "&" : "?") + extra.join("&") + hash;
          }

          function resolveOriginalMediaURL(video) {
            if (video.dataset && video.dataset.sxOrigSrc) return video.dataset.sxOrigSrc;
            let raw = video.getAttribute("src") || "";
            if (!raw) {
              const srcEl = video.querySelector("source[src]");
              if (srcEl) raw = srcEl.getAttribute("src") || srcEl.src || "";
            }
            if (!raw) raw = video.currentSrc || "";
            if (!raw && document.contentType && document.contentType.indexOf("video/") === 0) {
              raw = window.location.href;
            }
            if (!raw) return "";
            return stripSXParams(raw);
          }

          function isLikelyUnsupportedFormat(url) {
            if (!url) return false;
            if (url.indexOf("http://") !== 0 && url.indexOf("https://") !== 0) return false;
            if (supportsH264) return false;
            return /\.(mp4|m4v|mov|m4a|m3u8|mpd)(\?|#|$)/i.test(url) || /[?&]format=mp4(&|#|$)/i.test(url) || /\/\/v\.redd\.it\//i.test(url);
          }

          function formatTime(sec) {
            if (!isFinite(sec) || sec < 0) return "00:00";
            const total = Math.floor(sec);
            const h = Math.floor(total / 3600);
            const m = Math.floor((total % 3600) / 60);
            const s = total % 60;
            const mm = m < 10 ? "0" + m : "" + m;
            const ss = s < 10 ? "0" + s : "" + s;
            if (h > 0) return h + ":" + mm + ":" + ss;
            return mm + ":" + ss;
          }

          const SHADOW_CSS = `
            :host {
              position: relative;
              box-sizing: border-box;
              /* Keep the HUD's z-index below page UI layered above the video. */
              isolation: isolate;
            }
            :host(.sx-vp-fs-only:not(:fullscreen):not(:-webkit-full-screen)) .hud {
              display: none !important;
            }
            .hud {
              position: absolute;
              inset: 0;
              z-index: 2;
              pointer-events: none;
              user-select: none;
              -webkit-user-select: none;
              font-family: -apple-system, BlinkMacSystemFont, "SF Pro Text", sans-serif;
            }
            .backdrop {
              position: absolute;
              inset: 0;
              pointer-events: auto;
              cursor: pointer;
            }
            .chrome {
              position: absolute;
              inset: 0;
              pointer-events: none;
              opacity: 1;
              transition: opacity 0.2s ease;
            }
            .hud.hidden .chrome {
              opacity: 0;
            }
            .hud.hidden .chrome * {
              pointer-events: none !important;
            }
            .glass {
              background: rgba(68, 68, 72, 0.34);
              backdrop-filter: blur(28px) saturate(165%);
              -webkit-backdrop-filter: blur(28px) saturate(165%);
              border: none;
              box-shadow: none;
              color: #fff;
            }
            .icon-btn {
              border: 0;
              background: transparent;
              color: #fff;
              display: inline-flex;
              align-items: center;
              justify-content: center;
              padding: 0;
              margin: 0;
              width: 32px;
              height: 32px;
              border-radius: 9999px;
              cursor: pointer;
              pointer-events: auto;
              outline: none;
              flex: 0 0 auto;
            }
            .icon-btn svg {
              display: block;
              pointer-events: none;
            }
            /* Top-left pill: Fullscreen + PiP */
            .tl-pill {
              position: absolute;
              top: 16px;
              left: 16px;
              height: 44px;
              padding: 0 11px;
              gap: 6px;
              border-radius: 22px;
              display: inline-flex;
              align-items: center;
              pointer-events: auto;
              box-sizing: border-box;
            }
            /* Top-right pill: horizontal volume slider + speaker icon */
            .tr-pill {
              position: absolute;
              top: 16px;
              right: 16px;
              height: 44px;
              width: 215px;
              padding: 0 12px 0 18px;
              gap: 10px;
              border-radius)SXWEB");
    out.append(R"SXWEB(: 22px;
              display: inline-flex;
              align-items: center;
              pointer-events: auto;
              box-sizing: border-box;
            }
            /* Bottom-center full Safari pill */
            .bot-pill {
              position: absolute;
              left: 50%;
              transform: translateX(-50%);
              bottom: 16px;
              width: min(calc(100% - 36px), 840px);
              height: 48px;
              padding: 0 16px;
              gap: 10px;
              border-radius: 24px;
              display: flex;
              align-items: center;
              pointer-events: auto;
              box-sizing: border-box;
            }
            .time {
              font-size: 13.5px;
              font-weight: 500;
              font-variant-numeric: tabular-nums;
              color: rgba(255, 255, 255, 0.96);
              white-space: nowrap;
              flex: 0 0 auto;
              min-width: 42px;
              text-align: center;
            }
            .slider-wrap {
              position: relative;
              flex: 1 1 auto;
              height: 28px;
              display: flex;
              align-items: center;
              cursor: pointer;
              min-width: 48px;
              pointer-events: auto;
            }
            .slider-track {
              position: relative;
              width: 100%;
              height: 7px;
              border-radius: 9999px;
              background: rgba(255, 255, 255, 0.28);
            }
            .slider-fill {
              position: absolute;
              left: 0;
              top: 0;
              bottom: 0;
              width: 0%;
              border-radius: 9999px;
              background: #fff;
            }
            .slider-knob {
              position: absolute;
              top: 50%;
              left: 0%;
              width: 18px;
              height: 18px;
              border-radius: 50%;
              background: #fff;
              transform: translate(-50%, -50%);
              box-shadow: 0 1px 4px rgba(0, 0, 0, 0.25);
              pointer-events: none;
            }
            .tr-pill .slider-track {
              height: 6.5px;
            }
            .tr-pill .slider-knob {
              width: 17px;
              height: 17px;
            }
            .stats-box {
              display: none;
              position: absolute;
              top: 50%;
              left: 50%;
              transform: translate(-50%, -50%);
              padding: 13px 18px;
              border-radius: 14px;
              background: rgba(58, 58, 66, 0.44);
              -webkit-backdrop-filter: blur(22px) saturate(160%);
              backdrop-filter: blur(22px) saturate(160%);
              border: none;
              box-shadow: 0 10px 28px rgba(0, 0, 0, 0.28);
              color: #FFFFFF;
              font-size: 12.5px;
              line-height: 1.48;
              font-variant-numeric: tabular-nums;
              pointer-events: none;
              z-index: 25;
              min-width: 220px;
              max-width: 340px;
            }
            .stats-table {
              border-collapse: collapse;
              width: 100%;
            }
            .stats-k {
              font-weight: 700;
              text-align: right;
              padding: 1px 10px 1px 0;
              color: rgba(255, 255, 255, 0.96);
              white-space: nowrap;
            }
            .stats-v {
              font-weight: 400;
              text-align: left;
              padding: 1px 0;
              color: rgba(255, 255, 255, 0.94);
              white-space: nowrap;
            }
            .stats-box.open {
              display: block;
            }
            /* Compact bottom-left rounded-square Play/Pause button (matches Safari thumbnail player) */
            .compact-play {
              display: none;
              position: absolute;
              left: 8px;
              bottom: 8px;
              width: 50px;
              height: 50px;
              border-radius: 15px;
              align-items: center;
              justify-content: center;
              padding: 0;
              cursor: pointer;
              pointer-events: auto;
              outline: none;
              transform-origin: bottom left;
            }
            .hud.compact .tl-pill {
              top: 8px;
              left: 8px;
              height: 44px;
              padding: 0 12px;
              gap: 10px;
              border-radius: 22px;
              transform-origin: top left;
            }
            .hud.compact .tl-pill .icon-btn {
              width: 32px;
              height: 32px;
            }
            .hud.compact .tr-pill,
            .hud.compact .bot-pill {
              display: none !important;
            }
            .hud.compact .compact-play {
              display: flex;
            }
            .hud.narrow .time,
            .hud.narrow .btn-back,
            .hud.narrow .btn-fwd {
              display: none !important;
            }
            .spinner {
              position: absolute;
              left: 50%;
              top: 50%;
              width: 34px;
              height: 34px;
              margin: -17px 0 0 -17px;
              border-radius: 50%;
              border: 3px solid rgba(255, 255, 255, 0.28);
              border-top-color: #fff;
              animation: sxspin 0.75s linear infinite;
              opacity: 0;
              pointer-events: none;
              z-index: 3;
              transition: opacity 0.15s ease;
            }
            .hud.loading .spinner {
              opacity: 1;
            }
            @keyframes sxspin {
              to { transform: rotate(360deg); }
            }
          `;

          const ICON_PLAY = '<svg width="19" height="19" viewBox="0 0 24 24" fill="currentColor"><path d="M7.5 4.8v14.4c0 .8.88 1.3 1.56.86l11.2-7.2a1 1 0 0 0 0-1.72l-11.2-7.2A1 1 0 0 0 7.5 4.8z"/></svg>';
          const ICON_PAUSE = '<svg width="19" height="19" viewBox="0 0 24 24" fill="currentColor"><rect x="6" y="4.5" width="4.4" height="15" rx="1.4"/><rect x="13.6" y="4.5" width="4.4" height="15" rx="1.4"/></svg>';
          const ICON_BACK15 = '<svg width="21" height="21" viewBox="0 0 24 24"><path fill="none" stroke="currentColor" stroke-width="1.8" stroke-linecap="round" stroke-linejoin="round" d="M12 5a7 7 0 1 1-6.32 4M12 5V2.2L8.8 5.1 12 7.8"/><text x="12" y="15.3" text-anchor="middle" font-size="7.4" font-weight="700" fill="currentColor">15</text></svg>';
          const ICON_FWD15 = '<svg width="21" height="21" viewBox="0 0 24 24"><path fill="none" stroke="currentColor" stroke-width="1.8" stroke-linecap="round" stroke-linejoin="round" d="M12 5a7 7 0 1 0 6.32 4M12 5V2.2l3.2 2.9L12 7.8"/><text x="12" y="15.3" text-anchor="middle" font-size="7.4" font-weight="700" fill="currentColor">15</text></svg>';
          const ICON_FS = '<svg width="20" height="20" viewBox="0 0 24 24"><path fill="none" stroke="currentColor" stroke-width="2.1" stroke-linecap="round" stroke-linejoin="round" d="M10 4H4v6M4 4l6.5 6.5M14 20h6v-6M20 20l-6.5-6.5"/></svg>';
          const ICON_PIP = '<svg width="21" height="21" viewBox="0 0 24 24"><rect x="2.5" y="4.5" width="19" height="14.5" rx="2.6" fill="none" stroke="currentColor" stroke-width="1.9"/><rect x="11.5" y="11" width="7.8" height="5.6" rx="1.3" fill="currentColor"/><path fill="none" stroke="currentColor" stroke-width="1.7" stroke-linecap="round" stroke-linejoin="round" d="M6.5 8.2l3 3M9.5 8.2v3h-3"/></svg>';
          const ICON_VOL = '<svg width="19" height="19" viewBox="0 0 24 24"><path fill="currentColor" d="M11 5.5L6.5 9.2H3.5v5.6h3L11 18.5v-13z"/><path fill="none" stroke="currentColor" stroke-width="1.9" stroke-linecap="round" d="M15 8.8a4.6 4.6 0 0 1 0 6.4M17.8 6.2a8.2 8.2 0 0 1 0 11.6"/></svg>';
          const ICON_MUTE = '<svg width="19" height="19" viewBox="0 0 24 24"><path fill="currentColor" d="M11 5.5L6.5 9.2H3.5v5.6h3L11 18.5v-13z"/><path fill="none" stroke="currentColor" stroke-width="1.9" stroke-linecap="round" d="M15.5 9.2l5 5.6M20.5 9.2l-5 5.6"/></svg>';
          const ICON)SXWEB");
    out.append(R"SXWEB(_MORE = '<svg width="18" height="18" viewBox="0 0 24 24"><path fill="none" stroke="currentColor" stroke-width="1.9" stroke-linecap="round" stroke-linejoin="round" d="M6 7l5 5-5 5M13 7l5 5-5 5"/></svg>';

          const embeddedVideos = new WeakSet();
          const bareFallbackVideos = new WeakSet();
          // Videos embedded because the page shipped `<video controls>`, and videos whose page later took the controls
          // over (a custom player such as Plyr or video.js removes `controls` once its own UI is built).
          const controlsHostedVideos = new WeakSet();
          const siteControlledVideos = new WeakSet();

          // The page replaced the native controls with its own player: take the Liquid Glass HUD out again so the two
          // never stack, and leave fullscreen to the page's player.
          function releaseVideoPlayer(video, host) {
            if (document.fullscreenElement === host || document.webkitFullscreenElement === host) {
              document.addEventListener("fullscreenchange", function() { embedVideoPlayer(video); }, { once: true });
              return;
            }
            siteControlledVideos.add(video);
            embeddedVideos.delete(video);
            controlsHostedVideos.delete(video);
            try {
              const wasPlaying = !video.paused && !video.ended;
              video.removeAttribute("data-sx-vp");
              const parent = host.parentNode;
              if (parent) {
                while (host.firstChild) {
                  const ch = host.firstChild;
                  if (typeof parent.moveBefore === "function") {
                    try { parent.moveBefore(ch, host); } catch (_) { parent.insertBefore(ch, host); }
                  } else {
                    parent.insertBefore(ch, host);
                  }
                }
                parent.removeChild(host);
              }
              if (wasPlaying && video.paused) {
                const p = video.play();
                if (p && p.catch) p.catch(function() {});
              }
            } catch (_) {}
            installBareTranscodeFallback(video);
          }

          // Videos WITHOUT the `controls` attribute (autoplay/background video, custom-control players) get no HUD, but
          // they must still fall back to the same-origin transcode when the engine cannot decode their H.264/AAC.
          function installBareTranscodeFallback(video) {
            if (!video || bareFallbackVideos.has(video) || supportsH264) return;
            bareFallbackVideos.add(video);
            const fallback = function(force) {
              try {
                if (!force) {
                  const err = video.error;
                  if (!err || (err.code !== 3 && err.code !== 4)) return;
                }
                const orig = resolveOriginalMediaURL(video);
                if (!orig || (orig.indexOf("http://") !== 0 && orig.indexOf("https://") !== 0)) return;
                if ((video.currentSrc || video.src || "").indexOf("__sx_tc=1") >= 0) return;  // already the transcode
                const wasPlaying = !video.paused || video.autoplay;
                video.dataset.sxOrigSrc = orig;
                try {
                  const sources = video.querySelectorAll("source");
                  for (let i = 0; i < sources.length; i++) sources[i].remove();
                } catch (_) {}
                video.src = withSXParams(orig, { __sx_tc: 1 });
                video.load();
                if (wasPlaying) {
                  const p = video.play();
                  if (p && p.catch) p.catch(function() {});
                }
              } catch (_) {}
            };
            const checkNoVideoTrack = function() {
              if (video.readyState >= 1 && video.videoWidth === 0 && isLikelyUnsupportedFormat(resolveOriginalMediaURL(video))) {
                fallback(true);
              }
            };
            video.addEventListener("error", function() { fallback(false); });
            video.addEventListener("loadedmetadata", checkNoVideoTrack);
            if (video.error) fallback(false);
            else checkNoVideoTrack();
          }

          function embedVideoPlayer(video, forceForFullscreen) {
            if (!video || !video.isConnected) return null;
            if (siteControlledVideos.has(video)) { installBareTranscodeFallback(video); return null; }
            if (embeddedVideos.has(video)) {
              // A custom player may have wrapped the video in its own container inside our host.
              const near = video.closest ? video.closest("[data-sx-vp-host]") : null;
              const existingHost = (near && near.classList && near.classList.contains("sx-vp-host")) ? near : null;
              if (existingHost && controlsHostedVideos.has(video) && !video.hasAttribute("controls")) {
                releaseVideoPlayer(video, existingHost);
                return null;
              }
              if (existingHost && video.hasAttribute("controls")) {
                existingHost.classList.remove("sx-vp-fs-only");
                controlsHostedVideos.add(video);
              }
              return existingHost;
            }
            if (!forceForFullscreen && !video.hasAttribute("controls")) { installBareTranscodeFallback(video); return null; }
            if (!video.parentNode) return null;
            injectNativeControlStyles();
            embeddedVideos.add(video);
            if (video.hasAttribute("controls")) controlsHostedVideos.add(video);

            const cs = window.getComputedStyle ? window.getComputedStyle(video) : null;
            const standalone = isStandaloneMediaDoc(video);

            const host = document.createElement("div");
            host.className = video.hasAttribute("controls") ? "sx-vp-host" : "sx-vp-host sx-vp-fs-only";
            host.setAttribute("data-sx-vp-host", "1");

            if (standalone) {
              host.style.position = "fixed";
              host.style.inset = "0";
              host.style.display = "flex";
              host.style.alignItems = "center";
              host.style.justifyContent = "center";
              host.style.width = "100vw";
              host.style.height = "100vh";
              host.style.background = "#000";
              video.style.width = "100%";
              video.style.height = "100%";
              video.style.objectFit = "contain";
              video.style.background = "#000";
              if (document.body) {
                document.body.style.margin = "0";
                document.body.style.background = "#000";
                document.body.style.overflow = "hidden";
              }
            } else if (cs) {
              const disp = cs.display || "inline-block";
              host.style.display = (disp === "block" || disp === "flex" || disp === "grid") ? "block" : "inline-block";
              if (cs.marginTop && cs.marginTop !== "0px") host.style.marginTop = cs.marginTop;
              if (cs.marginRight && cs.marginRight !== "0px") host.style.marginRight = cs.marginRight;
              if (cs.marginBottom && cs.marginBottom !== "0px") host.style.marginBottom = cs.marginBottom;
              if (cs.marginLeft && cs.marginLeft !== "0px") host.style.marginLeft = cs.marginLeft;
              if (cs.borderRadius && cs.borderRadius !== "0px") host.style.borderRadius = cs.borderRadius;
              if (cs.float && cs.float !== "none") host.style.cssFloat = cs.float;
            } else {
              host.style.display = "inline-block";
            }

            const wasPlayingBeforeWrap = !video.paused && !video.ended;
            video.setAttribute("data-sx-vp", "1");
            video.parentNode.insertBefore(host, video);
            if (typeof host.moveBefore === "function") {
              try { host.moveBefore(video, null); } catch (_) { host.appendChild(video); }
            } else {
              host.appendChild(video);
            }
            if (wasPlayingBeforeWrap && video.paused) {
              try {
                const p = video.play();
                if (p && p.catch) p.catch(function() {});
              } catch (_) {}
  )SXWEB");
    out.append(R"SXWEB(          }

            const shadow = host.attachShadow({ mode: "closed" });
            shadow.innerHTML =
              "<style>" + SHADOW_CSS + "</style>" +
              "<slot></slot>" +
              '<div class="hud">' +
                '<div class="backdrop"></div>' +
                '<div class="spinner"></div>' +
                '<div class="chrome">' +
                  '<div class="tl-pill glass">' +
                    '<button class="icon-btn btn-fs" type="button" aria-label="Fullscreen">' + ICON_FS + '</button>' +
                    '<button class="icon-btn btn-pip" type="button" aria-label="Picture in Picture">' + ICON_PIP + '</button>' +
                  '</div>' +
                  '<div class="tr-pill glass">' +
                    '<div class="slider-wrap vol-slider">' +
                      '<div class="slider-track"><div class="slider-fill vol-fill"></div><div class="slider-knob vol-knob"></div></div>' +
                    '</div>' +
                    '<button class="icon-btn vol-btn" type="button" aria-label="Mute">' + ICON_VOL + '</button>' +
                  '</div>' +
                  '<button class="compact-play glass" type="button" aria-label="Play">' + ICON_PLAY + '</button>' +
                  '<div class="bot-pill glass">' +
                    '<button class="icon-btn btn-back" type="button" aria-label="Back 15 seconds">' + ICON_BACK15 + '</button>' +
                    '<button class="icon-btn btn-play" type="button" aria-label="Play">' + ICON_PLAY + '</button>' +
                    '<button class="icon-btn btn-fwd" type="button" aria-label="Forward 15 seconds">' + ICON_FWD15 + '</button>' +
                    '<span class="time t-cur">00:00</span>' +
                    '<div class="slider-wrap scrub-slider">' +
                      '<div class="slider-track"><div class="slider-fill scrub-fill"></div><div class="slider-knob scrub-knob"></div></div>' +
                    '</div>' +
                    '<span class="time t-dur">00:00</span>' +
                    '<button class="icon-btn speed-btn" type="button" aria-label="More Options">' + ICON_MORE + '</button>' +
                  '</div>' +
                  '<div class="stats-box glass"></div>' +
                '</div>' +
              '</div>';

            const hud = shadow.querySelector(".hud");
            if (standalone) hud.classList.add("standalone");
            const backdrop = shadow.querySelector(".backdrop");
            const btnFs = shadow.querySelector(".btn-fs");
            const btnPip = shadow.querySelector(".btn-pip");
            const btnBack = shadow.querySelector(".btn-back");
            const btnPlay = shadow.querySelector(".btn-play");
            const btnCompactPlay = shadow.querySelector(".compact-play");
            const btnFwd = shadow.querySelector(".btn-fwd");
            const btnSpeed = shadow.querySelector(".speed-btn");
            const statsBox = shadow.querySelector(".stats-box");
            const tCur = shadow.querySelector(".t-cur");
            const tDur = shadow.querySelector(".t-dur");
            const scrubSlider = shadow.querySelector(".scrub-slider");
            const scrubFill = shadow.querySelector(".scrub-fill");
            const scrubKnob = shadow.querySelector(".scrub-knob");
            const volSlider = shadow.querySelector(".vol-slider");
            const volFill = shadow.querySelector(".vol-fill");
            const volKnob = shadow.querySelector(".vol-knob");
            const volBtn = shadow.querySelector(".vol-btn");

            let isScrubbing = false;
            let isDraggingVol = false;
            let isMenuOpen = false;
            let showStats = false;
            let autoHideTimer = 0;

            let transcoded = false;
            let transcodeInFlight = false;
            let seekOffset = 0;
            let knownDuration = 0;
            let metaFetched = false;

            let scrubPendingSec = null;

            function getEffectiveDuration() {
              if (knownDuration > 0) return knownDuration;
              if (isFinite(video.duration) && video.duration > 0) return seekOffset + video.duration;
              return 0;
            }

            function getEffectiveTime() {
              if (scrubPendingSec !== null) return scrubPendingSec;
              const ct = isFinite(video.currentTime) ? video.currentTime : 0;
              if (transcoded && seekOffset > 0) {
                return seekOffset + ct;
              }
              return ct;
            }

            function isInSeekableRange(localSec) {
              if (!isFinite(localSec) || localSec < 0) return false;
              try {
                for (let i = 0; i < video.seekable.length; i++) {
                  const s = video.seekable.start(i);
                  const e = video.seekable.end(i);
                  if (isFinite(e) && localSec >= s - 0.05 && localSec <= e + 0.05) {
                    return true;
                  }
                }
              } catch (_) {}
              return false;
            }

            function fetchMetaDuration(origUrl) {
              if (metaFetched) return;
              metaFetched = true;
              const metaUrl = withSXParams(origUrl, { __sx_meta: 1 });
              fetch(metaUrl).then(function(r) { return r.json(); }).then(function(data) {
                if (data && isFinite(data.duration) && data.duration > 0) {
                  knownDuration = data.duration;
                  syncUI();
                }
              }).catch(function() {});
            }

            function startTranscode(startSec, autoPlay) {
              const origUrl = resolveOriginalMediaURL(video);
              if (!origUrl || (origUrl.indexOf("http://") !== 0 && origUrl.indexOf("https://") !== 0)) return false;
              video.dataset.sxOrigSrc = origUrl;
              transcoded = true;
              transcodeInFlight = true;
              seekOffset = Math.max(0, startSec || 0);
              hud.classList.add("loading");
              fetchMetaDuration(origUrl);

              const params = { __sx_tc: 1 };
              if (seekOffset > 0.05) params.__sx_t = seekOffset.toFixed(2);
              const proxyUrl = withSXParams(origUrl, params);

              try {
                const sources = video.querySelectorAll("source");
                for (let i = 0; i < sources.length; i++) sources[i].remove();
              } catch (_) {}
              video.src = proxyUrl;
              video.load();
              if (autoPlay) {
                const p = video.play();
                if (p && p.catch) p.catch(function() {});
              }
              return true;
            }

            function cancelAutoHide() {
              if (autoHideTimer) { clearTimeout(autoHideTimer); autoHideTimer = 0; }
            }

            function scheduleAutoHide(ms) {
              cancelAutoHide();
              if (video.paused || video.ended || isScrubbing || isDraggingVol || isMenuOpen) {
                hud.classList.remove("hidden");
                return;
              }
              autoHideTimer = setTimeout(function() {
                if (!video.paused && !video.ended && !isScrubbing && !isDraggingVol && !isMenuOpen) {
                  hud.classList.add("hidden");
                }
              }, ms || 2200);
            }

            function updateLayoutMetrics() {
              const r = host.getBoundingClientRect();
              const w = r.width || 0;
              const h = r.height || 0;
              if (w < 10 || h < 10) return;
              const compact = (w < 360 || h < 180);
              hud.classList.toggle("compact", compact);
              hud.classList.toggle("narrow", !compact && w < 520);
              const tlPill = shadow.querySelector(".tl-pill");
              if (compact) {
                const s = Math.min(1, Math.max(0.65, (h - 20) / 100));
                if (tlPill) tlPill.style.transform = s < 0.99 ? ("scale(" + s.toFixed(3) + ")") : "";
                btnCompactPlay.style.transform = s < 0.99 ? ("scale(" + s.toFixed(3) + ")") : "";
              } else {
                if (tlPill) )SXWEB");
    out.append(R"SXWEB(tlPill.style.transform = "";
                btnCompactPlay.style.transform = "";
              }
            }

            function syncUI() {
              const paused = !!(video.paused || video.ended);
              const icon = paused ? ICON_PLAY : ICON_PAUSE;
              btnPlay.innerHTML = icon;
              btnCompactPlay.innerHTML = icon;
              btnPlay.setAttribute("aria-label", paused ? "Play" : "Pause");
              btnCompactPlay.setAttribute("aria-label", paused ? "Play" : "Pause");

              const dur = getEffectiveDuration();
              const cur = Math.min(dur > 0 ? dur : Infinity, getEffectiveTime());
              tCur.textContent = formatTime(cur);
              tDur.textContent = formatTime(dur);
              const pct = (dur > 0) ? Math.max(0, Math.min(100, (cur / dur) * 100)) : 0;
              scrubFill.style.width = pct.toFixed(2) + "%";
              scrubKnob.style.left = pct.toFixed(2) + "%";

              const effVol = video.muted ? 0 : (isFinite(video.volume) ? video.volume : 1);
              const vpct = Math.round(effVol * 100);
              volBtn.innerHTML = (video.muted || effVol <= 0.001) ? ICON_MUTE : ICON_VOL;
              volFill.style.width = vpct + "%";
              volKnob.style.left = vpct + "%";

              if (showStats) {
                const srcUrl = resolveOriginalMediaURL(video) || "";
                const isBlobOrMse = srcUrl.startsWith("blob:") || srcUrl.startsWith("data:") || (!srcUrl && video.srcObject != null);
                const sourceType = isBlobOrMse ? "MediaSource" : "File";

                const rect = video.getBoundingClientRect();
                const vwCss = Math.round(rect.width || video.clientWidth || 0);
                const vhCss = Math.round(rect.height || video.clientHeight || 0);
                const dpr = Math.max(1, Math.round((window.devicePixelRatio || 1) * 100) / 100);
                const viewportText = (vwCss && vhCss)
                  ? (vwCss + "\u00d7" + vhCss + " (" + dpr + "\u00d7)")
                  : "\u2014";

                let totalFrames = 0;
                let droppedFrames = 0;
                if (typeof video.getVideoPlaybackQuality === "function") {
                  try {
                    const q = video.getVideoPlaybackQuality();
                    if (q) {
                      totalFrames = q.totalVideoFrames || 0;
                      droppedFrames = q.droppedVideoFrames || 0;
                    }
                  } catch (_) {}
                } else {
                  totalFrames = video.webkitDecodedFrameCount || 0;
                  droppedFrames = video.webkitDroppedFrameCount || 0;
                }
                const framesText = droppedFrames + " dropped of " + totalFrames;

                const natW = video.videoWidth || 0;
                const natH = video.videoHeight || 0;
                let fps = 30;
                if (typeof video.getVideoPlaybackQuality === "function") {
                  try {
                    const q = video.getVideoPlaybackQuality();
                    const nowMs = performance.now();
                    if (q && typeof q.totalVideoFrames === "number") {
                      if (!video.__sxFpsSample) {
                        video.__sxFpsSample = { t: nowMs, f: q.totalVideoFrames, fps: 30 };
                      } else {
                        const dtSec = (nowMs - video.__sxFpsSample.t) / 1000;
                        const df = q.totalVideoFrames - video.__sxFpsSample.f;
                        if (dtSec >= 0.4 && df >= 0) {
                          const measured = Math.round(df / dtSec);
                          if (measured >= 1 && measured <= 240) {
                            video.__sxFpsSample.fps = measured;
                          }
                          video.__sxFpsSample.t = nowMs;
                          video.__sxFpsSample.f = q.totalVideoFrames;
                        }
                      }
                      fps = video.__sxFpsSample.fps || 30;
                    }
                  } catch (_) {}
                }
                const resolutionText = (natW && natH)
                  ? (natW + "\u00d7" + natH + " (" + fps + "fps)")
                  : "\u2014";

                let codecText = "";
                try {
                  const sEl = video.querySelector("source[type]");
                  if (sEl) {
                    const tAttr = sEl.getAttribute("type") || "";
                    const m = tAttr.match(/codecs\s*=\s*["']?([^"';]+)/i);
                    if (m && m[1]) codecText = m[1].trim();
                  }
                } catch (_) {}
                if (!codecText) {
                  const low = srcUrl.toLowerCase();
                  if (low.includes(".mp4") || low.includes(".m4v") || low.includes(".mov")) codecText = "avc1.640033";
                  else if (low.includes(".webm")) codecText = "vp9";
                  else if (low.includes(".ogg") || low.includes(".ogv")) codecText = "theora";
                  else codecText = "avc1.640033";
                }

                const colorText = "bt709 / bt709 / bt709";

                const esc = function(x) {
                  return String(x)
                    .replace(/&/g, "&amp;")
                    .replace(/</g, "&lt;")
                    .replace(/>/g, "&gt;")
                    .replace(/"/g, "&quot;");
                };
                const rows = [
                  ["Source", sourceType],
                  ["Viewport", viewportText],
                  ["Frames", framesText],
                  ["Resolution", resolutionText],
                  ["Codecs", codecText],
                  ["Color", colorText]
                ];
                let html = '<table class="stats-table">';
                for (let i = 0; i < rows.length; i++) {
                  html += '<tr><td class="stats-k">' + esc(rows[i][0]) + '</td><td class="stats-v">' + esc(rows[i][1]) + '</td></tr>';
                }
                html += '</table>';
                statsBox.innerHTML = html;
              }
            }

            function togglePlay() {
              hud.classList.remove("hidden");
              if (video.paused || video.ended) {
                if (!transcoded && isLikelyUnsupportedFormat(resolveOriginalMediaURL(video))) {
                  startTranscode(0, true);
                  return;
                }
                const p = video.play();
                if (p && p.catch) {
                  p.catch(function() {
                    if (!transcoded) startTranscode(0, true);
                  });
                }
              } else {
                video.pause();
              }
            }

            function seekToSeconds(targetSec) {
              const dur = getEffectiveDuration();
              const clamped = Math.max(0, dur > 0 ? Math.min(dur, targetSec) : Math.max(0, targetSec));
              if (transcoded) {
                const localTarget = clamped - seekOffset;
                if (localTarget >= 0 && isInSeekableRange(localTarget)) {
                  try { video.currentTime = localTarget; } catch (_) {}
                  syncUI();
                  return;
                }
                startTranscode(clamped, !video.paused);
                syncUI();
                return;
              }
              try { video.currentTime = clamped; } catch (_) {}
              syncUI();
            }

            btnPlay.addEventListener("click", function(e) { e.stopPropagation(); togglePlay(); scheduleAutoHide(2200); });
            btnCompactPlay.addEventListener("click", function(e) { e.stopPropagation(); togglePlay(); scheduleAutoHide(2200); });
            btnBack.addEventListener("click", function(e) { e.stopPropagation(); seekToSeconds(getEffectiveTime() - 15); scheduleAutoHide(2200); });
            btnFwd.addEventListener("click", function(e) { e.stopPropagation(); seekToSeconds(getEffectiveTime() + 15); scheduleAutoHide(2200); });
            btnFs.addEventListener("click", function(e) {
              e.stopPropagation();
              if (document.fullscreenElement) {
            )SXWEB");
    out.append(R"SXWEB(    document.exitFullscreen().catch(function() {});
              } else if (host.requestFullscreen) {
                host.requestFullscreen().catch(function() {
                  if (video.requestFullscreen) video.requestFullscreen().catch(function() {});
                });
              }
            });
            btnPip.addEventListener("click", function(e) {
              e.stopPropagation();
              if (document.pictureInPictureElement === video) {
                document.exitPictureInPicture().catch(function() {});
              } else if (video.requestPictureInPicture) {
                video.requestPictureInPicture().catch(function() {});
              }
            });
            btnSpeed.addEventListener("click", function(e) {
              e.stopPropagation();
              window.__sxActiveVideoMenu = {
                setRate: function(r) {
                  video.playbackRate = r;
                  syncUI();
                },
                toggleStats: function() {
                  showStats = !showStats;
                  statsBox.classList.toggle("open", showStats);
                  syncUI();
                }
              };
              const r = btnSpeed.getBoundingClientRect();
              if (typeof reportNativeVideo === "function") {
                reportNativeVideo("menu", JSON.stringify({ rate: video.playbackRate || 1, showStats: showStats }), r.right, r.top, r.width, r.height, true, false);
              }
              scheduleAutoHide(2200);
            });
            volBtn.addEventListener("click", function(e) {
              e.stopPropagation();
              video.muted = !video.muted;
              if (!video.muted && video.volume === 0) video.volume = 0.7;
              syncUI();
              scheduleAutoHide(2200);
            });

            backdrop.addEventListener("click", function(e) {
              e.stopPropagation();
              togglePlay();
              scheduleAutoHide(2200);
            });
            backdrop.addEventListener("dblclick", function(e) {
              e.stopPropagation();
              if (document.fullscreenElement) {
                document.exitFullscreen().catch(function() {});
              } else if (host.requestFullscreen) {
                host.requestFullscreen().catch(function() {});
              }
            });

            function applyScrubEvent(e, commit) {
              const r = scrubSlider.getBoundingClientRect();
              if (r.width <= 0) return;
              const frac = Math.max(0, Math.min(1, (e.clientX - r.left) / r.width));
              const dur = getEffectiveDuration();
              if (dur > 0) {
                const target = frac * dur;
                const localTarget = target - seekOffset;
                const canNativeSeek = !transcoded || (localTarget >= 0 && isInSeekableRange(localTarget));
                if (commit === false && !canNativeSeek) {
                  scrubPendingSec = target;
                  syncUI();
                  return;
                }
                scrubPendingSec = null;
                seekToSeconds(target);
              }
            }
            scrubSlider.addEventListener("pointerdown", function(e) {
              e.stopPropagation();
              isScrubbing = true;
              cancelAutoHide();
              try { scrubSlider.setPointerCapture(e.pointerId); } catch (_) {}
              applyScrubEvent(e, false);
            });
            scrubSlider.addEventListener("pointermove", function(e) {
              if (!isScrubbing) return;
              e.stopPropagation();
              applyScrubEvent(e, false);
            });
            scrubSlider.addEventListener("pointerup", function(e) {
              if (!isScrubbing) return;
              e.stopPropagation();
              isScrubbing = false;
              if (scrubPendingSec !== null) {
                const t = scrubPendingSec;
                scrubPendingSec = null;
                seekToSeconds(t);
              }
              scheduleAutoHide(2000);
            });

            function applyVolEvent(e) {
              const r = volSlider.getBoundingClientRect();
              if (r.width <= 0) return;
              const v = Math.max(0, Math.min(1, (e.clientX - r.left) / r.width));
              video.muted = v <= 0.001;
              video.volume = v;
              syncUI();
            }
            volSlider.addEventListener("pointerdown", function(e) {
              e.stopPropagation();
              isDraggingVol = true;
              cancelAutoHide();
              try { volSlider.setPointerCapture(e.pointerId); } catch (_) {}
              applyVolEvent(e);
            });
            volSlider.addEventListener("pointermove", function(e) {
              if (!isDraggingVol) return;
              e.stopPropagation();
              applyVolEvent(e);
            });
            volSlider.addEventListener("pointerup", function(e) {
              if (!isDraggingVol) return;
              e.stopPropagation();
              isDraggingVol = false;
              scheduleAutoHide(2000);
            });

            host.addEventListener("mouseenter", function() {
              hud.classList.remove("hidden");
              scheduleAutoHide(2200);
            });
            host.addEventListener("mousemove", function() {
              hud.classList.remove("hidden");
              scheduleAutoHide(2200);
            });
            host.addEventListener("mouseleave", function() {
              if (!video.paused && !video.ended && !isScrubbing && !isDraggingVol) {
                scheduleAutoHide(400);
              }
            });

            const checkNoVideoTrack = function() {
              if (!transcoded && video.readyState >= 1 && video.videoWidth === 0 && isLikelyUnsupportedFormat(resolveOriginalMediaURL(video))) {
                startTranscode(0, !video.paused || video.autoplay);
              }
            };
            video.addEventListener("play", function() {
              checkNoVideoTrack();
              syncUI();
              scheduleAutoHide(2200);
            }, { passive: true });
            video.addEventListener("playing", function() {
              transcodeInFlight = false;
              hud.classList.remove("loading");
              syncUI();
              scheduleAutoHide(2200);
            }, { passive: true });
            video.addEventListener("loadeddata", function() {
              transcodeInFlight = false;
              hud.classList.remove("loading");
              syncUI();
            }, { passive: true });
            video.addEventListener("waiting", function() {
              if (transcodeInFlight) hud.classList.add("loading");
            }, { passive: true });
            video.addEventListener("pause", function() {
              cancelAutoHide();
              hud.classList.remove("hidden");
              syncUI();
            }, { passive: true });
            video.addEventListener("ended", function() {
              cancelAutoHide();
              hud.classList.remove("hidden");
              hud.classList.remove("loading");
              syncUI();
            }, { passive: true });
            ["timeupdate", "durationchange", "volumechange", "loadedmetadata"].forEach(function(ev) {
              video.addEventListener(ev, syncUI, { passive: true });
            });
            video.addEventListener("loadedmetadata", checkNoVideoTrack, { passive: true });
            checkNoVideoTrack();
            video.addEventListener("error", function() {
              hud.classList.remove("loading");
              if (!transcoded && video.error && (video.error.code === 3 || video.error.code === 4)) {
                startTranscode(0, !video.paused || video.autoplay || standalone);
              }
            }, { passive: true });

            if (typeof ResizeObserver !== "undefined") {
              try {
                new ResizeObserver(updateLayoutMetrics).observe(host);
              } catch (_) {}
            }
            updateLayoutMetrics();
            syncUI();

            // On standalone MP4 media documents, proactively start same-origin tra)SXWEB");
    out.append(R"SXWEB(nscode immediately.
            if (standalone && isLikelyUnsupportedFormat(resolveOriginalMediaURL(video))) {
              startTranscode(0, true);
            }
            return host;
          }

          sxEnsureVideoFullscreenHost = function(video) {
            if (!video || video.tagName !== "VIDEO" || !video.isConnected) return null;
            return embedVideoPlayer(video, true);
          };
          try {
            Object.defineProperty(window, "__sxEnsureVideoFullscreenHost", { value: sxEnsureVideoFullscreenHost, configurable: true });
          } catch (_) {}

          function pickPackagedMediaInfo(host) {
            try {
              const raw = host.getAttribute("packaged-media-json");
              let duration = Number(host.getAttribute("duration")) || 0;
              if (!raw) return { url: "", duration: duration };
              const pm = JSON.parse(raw);
              if (pm && pm.playbackMp4s && isFinite(Number(pm.playbackMp4s.duration)) && Number(pm.playbackMp4s.duration) > 0) {
                duration = Number(pm.playbackMp4s.duration);
              }
              const perms = (pm && pm.playbackMp4s && pm.playbackMp4s.permutations) || [];
              let best = "", bestH = 0;
              for (let i = 0; i < perms.length; i++) {
                const src = perms[i] && perms[i].source;
                const u = src && src.url;
                if (!u || (u.indexOf("http://") !== 0 && u.indexOf("https://") !== 0)) continue;
                const h = (src.dimensions && src.dimensions.height) || 0;
                if (h <= 1080 && (h > bestH || !best)) { best = u; bestH = h; }
              }
              return { url: best, duration: duration };
            } catch (_) { return { url: "", duration: 0 }; }
          }

          function hookShadowMediaHost(host) {
            if (!host || supportsH264) return;
            const video = (host.shadowRoot && host.shadowRoot.querySelector("video")) || host.querySelector("video");
            if (!video) return;
            const pmInfo = pickPackagedMediaInfo(host);
            const rawSrc = pmInfo.url || host.getAttribute("src") || video.getAttribute("src") || video.currentSrc || "";
            if (!rawSrc || (rawSrc.indexOf("http://") !== 0 && rawSrc.indexOf("https://") !== 0)) return;
            const cleanSrc = stripSXParams(rawSrc);
            if (!isLikelyUnsupportedFormat(cleanSrc)) return;
            const tcParams = { __sx_tc: 1 };
            if (pmInfo.duration > 0 && isFinite(pmInfo.duration)) {
              tcParams.__sx_dur = pmInfo.duration.toFixed(2);
            }
            const tcURL = withSXParams(cleanSrc, tcParams);
            if (video.dataset.sxTcBound === tcURL) return;
            video.dataset.sxTcBound = tcURL;
            const clearErrorOverlay = function() {
              try {
                const errEl = host.shadowRoot && host.shadowRoot.querySelector("shreddit-error-overlay");
                if (errEl) errEl.remove();
              } catch (_) {}
            };
            const swap = function(autoPlay) {
              if ((video.getAttribute("src") || "").indexOf("__sx_tc=1") >= 0) return;
              clearErrorOverlay();
              video.removeAttribute("crossorigin");
              video.src = tcURL;
              video.load();
              if (autoPlay) { const p = video.play(); if (p && p.catch) p.catch(function() {}); }
            };
            video.addEventListener("play", function() { swap(true); }, { passive: true });
            video.addEventListener("error", function() {
              if (video.error && (video.error.code === 3 || video.error.code === 4)) swap(video.autoplay || !video.paused || video.loop);
            }, { passive: true });
            const r = host.getBoundingClientRect();
            const inView = r.width > 0 && r.height > 0 && r.bottom >= -200 && r.top <= (window.innerHeight || 900) + 200;
            if (video.error || inView) {
              const cur = video.getAttribute("src") || video.currentSrc || "";
              if (video.error || !cur || cur.indexOf("blob:") === 0 || video.readyState === 0) {
                swap(video.autoplay || !video.paused || video.loop);
              }
            }
          }

          let scanRaf = 0;
          const pendingMediaNodes = new Set();
          function processMediaNode(node) {
            if (!node || node.nodeType !== 1) return;
            const tag = node.tagName;
            if (tag === "VIDEO") {
              embedVideoPlayer(node);
              return;
            }
            if (!supportsH264 && (tag === "SHREDDIT-PLAYER" || tag === "SHREDDIT-PLAYER-2")) {
              hookShadowMediaHost(node);
              return;
            }
            if (node.querySelectorAll) {
              const vids = node.querySelectorAll("video");
              for (let i = 0; i < vids.length; i++) embedVideoPlayer(vids[i]);
              if (!supportsH264) {
                const hosts = node.querySelectorAll("shreddit-player, shreddit-player-2");
                for (let j = 0; j < hosts.length; j++) hookShadowMediaHost(hosts[j]);
              }
            }
          }
          function flushPendingMediaNodes() {
            scanRaf = 0;
            try {
              if (pendingMediaNodes.size === 0) return;
              const batch = Array.from(pendingMediaNodes);
              pendingMediaNodes.clear();
              for (let i = 0; i < batch.length; i++) {
                processMediaNode(batch[i]);
              }
            } catch (_) {}
          }
          function scanVideos() {
            try {
              const vids = document.querySelectorAll("video");  // embedVideoPlayer decides: HUD for [controls], bare transcode fallback otherwise
              for (let i = 0; i < vids.length; i++) {
                embedVideoPlayer(vids[i]);
              }
              if (!supportsH264) {
                const hosts = document.querySelectorAll("shreddit-player, shreddit-player-2");
                for (let j = 0; j < hosts.length; j++) hookShadowMediaHost(hosts[j]);
              }
            } catch (_) {}
          }
          function queueMediaNode(node) {
            if (!node || node.nodeType !== 1) return;
            pendingMediaNodes.add(node);
            if (!scanRaf) scanRaf = requestAnimationFrame(flushPendingMediaNodes);
          }

          injectNativeControlStyles();
          if (document.readyState === "loading") {
            document.addEventListener("DOMContentLoaded", function() {
              injectNativeControlStyles();
              scanVideos();
            }, { once: true, passive: true });
          } else {
            scanVideos();
          }
          window.addEventListener("load", scanVideos, { passive: true });
          try {
            // Reuse sxTopInset's single childList observer with O(1) live HTMLCollection length guards
            // so pages without <video> elements pay zero extra MutationObserver or subtree scan cost.
            const liveVideos = document.getElementsByTagName("video");
            const liveShreddit1 = !supportsH264 ? document.getElementsByTagName("shreddit-player") : null;
            const liveShreddit2 = !supportsH264 ? document.getElementsByTagName("shreddit-player-2") : null;
            let lastVideoCount = liveVideos.length;
            let lastShredditCount = liveShreddit1 ? (liveShreddit1.length + liveShreddit2.length) : 0;
            let videoAttrObserver = null;
            const observedVideos = new WeakSet();
            const watchVideoAttrs = function(v) {
              if (!v || observedVideos.has(v)) return;
              observedVideos.add(v);
              if (!videoAttrObserver && typeof MutationObserver !== "undefined") {
                videoAttrObserver = new MutationObserver(function(muts) {
                  for (let i = 0; i < muts.length; i++) {
                    if (muts[i].target) queueMediaNode(muts[i].target);
                  }
                });
              }
              if (videoAttrObserver) {
                try { videoAttrObserver.observe(v, { attributes: true, attributeFilter: ["cont)SXWEB");
    out.append(R"SXWEB(rols", "src"] }); } catch (_) {}
              }
            };
            const syncObservedVideos = function() {
              const vc = liveVideos.length;
              for (let i = 0; i < vc; i++) watchVideoAttrs(liveVideos[i]);
            };
            syncObservedVideos();
            sxTopInset.onDomChildMutation = function(addedNodes) {
              const vc = liveVideos.length;
              const sc = liveShreddit1 ? (liveShreddit1.length + liveShreddit2.length) : 0;
              if (vc === 0 && sc === 0 && lastVideoCount === 0 && lastShredditCount === 0) return;
              if (vc !== lastVideoCount || sc !== lastShredditCount) {
                lastVideoCount = vc;
                lastShredditCount = sc;
                syncObservedVideos();
                if (!scanRaf) scanRaf = requestAnimationFrame(function() { scanRaf = 0; scanVideos(); });
                return;
              }
              for (let k = 0; k < addedNodes.length; k++) {
                const n = addedNodes[k];
                if (!n || n.nodeType !== 1) continue;
                const tag = n.tagName;
                if (tag === "VIDEO") {
                  watchVideoAttrs(n);
                  queueMediaNode(n);
                } else if (!supportsH264 && (tag === "SHREDDIT-PLAYER" || tag === "SHREDDIT-PLAYER-2")) {
                  queueMediaNode(n);
                }
              }
            };
          } catch (_) {}
        })();


}))SXWEB");
    return out;
}

} // namespace safarium
