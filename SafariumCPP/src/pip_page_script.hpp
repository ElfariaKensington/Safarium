#pragma once

#include <cstdint>

namespace safarium {

inline constexpr uint32_t kPipFrameMagic = 0x53585050u; // 'SXPP'

struct PipFramePacketHeader {
    uint32_t magic;
    uint32_t width;
    uint32_t height;
    uint32_t flags; // bit 0: 1 = BGRA8, 0 = RGBA8
    uint64_t seq;
};

inline constexpr const char* pipPageControllerScript() {
    // Keep individual raw literals below the MSVC C2026 size limit.
    return R"JS(
(function(reportPipEvent, pushPipFrame) {
  if (typeof reportPipEvent !== 'function' || typeof pushPipFrame !== 'function') return;
  if (window.__sxPipInstalled) return;
  window.__sxPipInstalled = true;

  let activeVideo = null;
  let activePipWin = null;
  let canvas = null;
  let ctx2d = null;
  let targetW = 960;
  let targetH = 540;
  let frameSeq = 0;
  let rvfcId = 0;
  let watchdogId = 0;
  let lastCapturedMediaTime = -1;
  let lastCaptureWallMs = 0;
  let lastStateWallMs = 0;
  let forceNextCapture = false;
  let taintedReported = false;
  let lastHasVideo = null;
  let scanTimer = 0;
  let placeholderHost = null;
  let placeholderStyleEl = null;
  let placeholderRaf = 0;
  let placeholderCleanup = [];
  let savedVideoOpacity = null;
  let savedVideoOpacityPriority = '';
  let savedVideoPointerEvents = null;
  let savedVideoPointerEventsPriority = '';
  let cleanupListeners = [];

  function collectVideos(root, out, depth) {
    if (!root || depth > 5) return;
    try {
      const list = root.querySelectorAll ? root.querySelectorAll('video') : [];
      for (let i = 0; i < list.length; i++) out.push(list[i]);
      const all = root.querySelectorAll ? root.querySelectorAll('*') : [];
      const limit = Math.min(all.length, 600);
      for (let i = 0; i < limit; i++) {
        const sr = all[i].shadowRoot;
        if (sr) collectVideos(sr, out, depth + 1);
      }
    } catch (_) {}
  }

  function isPlayableVideo(v) {
    if (!v || !v.isConnected) return false;
    const hasSrc = !!(v.currentSrc || v.src || v.srcObject || v.querySelector('source'));
    if (!hasSrc && v.readyState < 1 && v.videoWidth <= 0) return false;
    const r = v.getBoundingClientRect();
    const visibleBox = (r.width >= 40 && r.height >= 30);
    const hasDims = (v.videoWidth > 0 && v.videoHeight > 0);
    return visibleBox || hasDims || !v.paused;
  }

  function pickBestVideo() {
    const videos = [];
    collectVideos(document, videos, 0);
    let best = null;
    let bestScore = -1;
    const vw = window.innerWidth || 1;
    const vh = window.innerHeight || 1;
    for (let i = 0; i < videos.length; i++) {
      const v = videos[i];
      if (!isPlayableVideo(v)) continue;
      let score = 0;
      if (!v.paused && !v.ended) score += 10000;
      if (!v.muted && v.volume > 0) score += 2000;
      if (v.videoWidth > 0 && v.videoHeight > 0) score += 500;
      if (v.readyState >= 2) score += 300;
      const r = v.getBoundingClientRect();
      const ix = Math.max(0, Math.min(r.right, vw) - Math.max(r.left, 0));
      const iy = Math.max(0, Math.min(r.bottom, vh) - Math.max(r.top, 0));
      score += Math.min(4000, (ix * iy) * 0.008);
      if (score > bestScore) {
        bestScore = score;
        best = v;
      }
    }
    return best;
  }

  function videoAtPoint(x, y) {
    try {
      const stack = document.elementsFromPoint ? document.elementsFromPoint(x, y) : [];
      for (let i = 0; i < stack.length; i++) {
        const el = stack[i];
        if (!el) continue;
        if (el.tagName === 'VIDEO' && isPlayableVideo(el)) return el;
        if (el.querySelector) {
          const inner = el.querySelector('video');
          if (inner && isPlayableVideo(inner)) return inner;
        }
      }
    } catch (_) {}
    return pickBestVideo();
  }

  function reportAvailabilityNow() {
    scanTimer = 0;
    const has = !!activeVideo || !!pickBestVideo();
    if (has !== lastHasVideo) {
      lastHasVideo = has;
      try {
        reportPipEvent('available', JSON.stringify({ hasVideo: has, active: !!activeVideo }));
      } catch (_) {}
    }
  }

  function scheduleAvailabilityScan(delayMs) {
    if (scanTimer) return;
    scanTimer = setTimeout(reportAvailabilityNow, delayMs || 250);
  }

  function buildStatePayload(v) {
    const dur = (v && isFinite(v.duration) && v.duration > 0) ? v.duration : 0;
    const live = !!(v && (v.duration === Infinity || (v.readyState >= 1 && !isFinite(v.duration))));
    const cur = (v && isFinite(v.currentTime) && v.currentTime >= 0) ? v.currentTime : 0;
    const nw = (v && v.videoWidth > 0) ? v.videoWidth : 16;
    const nh = (v && v.videoHeight > 0) ? v.videoHeight : 9;
    return {
      cur: cur,
      dur: dur,
      paused: v ? !!v.paused : true,
      muted: v ? (!!v.muted || v.volume <= 0.001) : false,
      live: live,
      natW: nw,
      natH: nh,
      src: v ? (v.currentSrc || v.src || '') : ''
    };
  }

  function sendState(eventName, force) {
    if (!activeVideo) return;
    const now = performance.now();
    if (!force && (now - lastStateWallMs) < 200) return;
    lastStateWallMs = now;
    try {
      reportPipEvent(eventName || 'state', JSON.stringify(buildStatePayload(activeVideo)));
    } catch (_) {}
  }

  function ensureCanvas(w, h) {
    if (!canvas || canvas.width !== w || canvas.height !== h) {
      if (typeof OffscreenCanvas !== 'undefined') {
        canvas = new OffscreenCanvas(w, h);
      } else {
        canvas = document.createElement('canvas');
        canvas.width = w;
        canvas.height = h;
      }
      ctx2d = canvas.getContext('2d', { willReadFrequently: true, alpha: false });
    }
    return ctx2d;
  }

  function computeCaptureDims(v) {
    const nw = (v && v.videoWidth > 0) ? v.videoWidth : 1280;
    const nh = (v && v.videoHeight > 0) ? v.videoHeight : 720;
    const maxW = Math.min(Math.max(240, targetW), nw, 1280);
    const aspect = nw / Math.max(1, nh);
    let w = Math.max(160, Math.round(maxW));
    let h = Math.max(90, Math.round(w / Math.max(0.4, Math.min(3.5, aspect))));
    if (h > 720) {
      h = 720;
      w = Math.max(160, Math.round(h * aspect));
    }
    w = (w + 1) & ~1;
    h = (h + 1) & ~1;
    return [w, h];
  }

  function captureFrameNow(force) {
    const v = activeVideo;
    if (!v || v.readyState < 2 || v.videoWidth <= 0 || v.videoHeight <= 0) return;
    const now = performance.now();
    const curTime = v.currentTime;
    if (!force && !forceNextCapture && curTime === lastCapturedMediaTime && (now - lastCaptureWallMs) < 500) {
      return;
    }
    // Cap frame rate cleanly around 60fps so V8/IPC never piles up.
    if (!force && !forceNextCapture && (now - lastCaptureWallMs) < 14) return;
    forceNextCapture = false;
    lastCapturedMediaTime = curTime;
    lastCaptureWallMs = now;

    const dims = computeCaptureDims(v);
    const w = dims[0], h = dims[1];
    const ctx = ensureCanvas(w, h);
    if (!ctx) return;
    try {
      ctx.drawImage(v, 0, 0, w, h);
      const img = ctx.getImageData(0, 0, w, h);
      frameSeq++;
      pushPipFrame(img.data.buffer, w, h, frameSeq);
      taintedReported = false;
    } catch (err) {
      if (!taintedReported) {
        taintedReported = true;
        try {
          reportPipEvent('tainted', JSON.stringify(buildStatePayload(v)));
        } catch (_) {}
      }
    }
  }

  function scheduleRVFC() {
    if (!activeVideo || typeof activeVideo.requestVideoFrameCallback !== 'function') return;
    const v = activeVideo;
    rvfcId = v.requestVideoFrameCallback(function() {
      if (activeVideo !== v) return;
      captureFrameNow(true);
      sendState('state', false);
      scheduleRVFC();
    });
  }

  function removePlaceholder(v) {
    if (placeholderRaf) {
      cancelAnimationFrame(placeholderRaf);
      placeholderRaf = 0;
    }
    for (let i = 0; i < placeholderCleanup.length; i++) {
      try { placeholderCleanup[i](); } catch (_) {}
    }
    placeholderCleanup = [];
    if (placeholderHost) {
      try { placeholderHost.remove(); } catch (_) {}
      placeholderHost = null;
    }
    if (placeholderStyleEl) {
      try { placeholderStyleEl.remove(); } catch (_) {}
      placeholderStyleEl = null;
    }
    const target = v || activeVideo;
    if (target) {
      try { target.removeAttribute('data-sx-pip-hidden'); } catch (_) {}
    }
    if (target && savedVideoOpacity !== null) {
      try {
        if (savedVideoOpacity === '') target.style.removeProperty('opacity');
        else target.style.setProperty('opacity', savedVideoOpacity, savedVideoOpacityPriority || '');
        if (savedVideoPointerEvents === '') target.style.removeProperty('pointer-events');
        else target.style.setProperty('pointer-events', savedVideoPointerEvents, savedVideoPointerEventsPriority || '');
      } catch (_) {}
      savedVideoOpacity = null;
      savedVideoOpacityPriority = '';
      savedVideoPointerEvents = null;
      savedVideoPointerEventsPriority = '';
    }
  }

  function resolveBlockerAnchor(v) {
    // Prefer a tightly enclosing video player container (e.g. YouTube .html5-video-player)
    // bounded strictly to the video section — never stretching to the whole page.
    try {
      const vr = v.getBoundingClientRect();
      if (vr.width < 20 || vr.height < 20) return v;
      const vw = window.innerWidth || 1;
      const vh = window.innerHeight || 1;
      const player = v.closest && v.closest('.html5-video-player, [data-sx-vp-host], .video-js, .jwplayer, .vp-video-wrapper');
      if (player && player !== document.body && player !== document.documentElement) {
        const pr = player.getBoundingClientRect();
        const fitsVideo = pr.width >= vr.width * 0.9 && pr.height >= vr.height * 0.9 &&
                          pr.width <= vr.width * 1.35 + 40 && pr.height <= vr.height * 1.35 + 60;
        const notWholePage = !(pr.width >= vw * 0.98 && pr.height >= vh * 0.92 && vr.height < vh * 0.85);
        if (fitsVideo && notWholePage) return player;
      }
    } catch (_) {}
    return v;
  }

  function buildPlaceholderContent(container) {
    // Build strictly via DOM APIs (zero innerHTML) so Trusted-Types sites like YouTube never throw.
    const box = document.createElement('div');
    box.style.cssText =
      'width:100%;height:100%;box-sizing:border-box;display:flex;flex-direction:column;' +
      'align-items:center;justify-content:center;gap:14px;background:#000000;color:#8e8e93;' +
      'font-family:-apple-system,BlinkMacSystemFont,"SF Pro Text",system-ui,sans-serif;' +
      'text-align:center;padding:16px;cursor:default;user-select:none;-webkit-user-select:none;';

    const svgNS = 'http://www.w3.org/2000/svg';
    const svg = document.createElementNS(svgNS, 'svg');
    svg.setAttribute('viewBox', '0 0 68 50');
    svg.setAttribute('fill', 'none');
    svg.style.cssText = 'width:min(68px,24%);height:auto;max-height:52px;min-width:28px;display:block;flex:0 0 auto;';

    const outer = document.createElementNS(svgNS, 'rect');
    outer.setAttribute('x', '2');
    outer.setAttribute('y', '2');
    outer.setAttribute('width', '54');
    outer.setAttribute('height', '40');
    outer.setAttribute('rx', '4');
    outer.setAttribute('stroke', '#8e8e93');
    outer.setAttribute('stroke-width', '2.4');
    svg.appendChild(outer);

    const inset = document.createElementNS(svgNS, 'rect');
    inset.setAttribute('x', '34');
    inset.setAttribute('y', '24');
    inset.setAttribute('width', '32');
    inset.setAttribute('height', '24');
    inset.setAttribute('rx', '3.5');
    inset.setAttribute('fill', '#000000');
    inset.setAttribute('stroke', '#8e8e93');
    inset.setAttribute('stroke-width', '2.4');
    svg.appendChild(inset);

    const lbl = document.createElement('div');
    lbl.textContent = 'This video is playing in picture in picture.';
    lbl.style.cssText = 'font-size:13px;font-weight:400;letter-spacing:-0.005em;color:#8e8e93;line-height:1.35;max-width:320px;';

    box.appendChild(svg);
    box.appendChild(lbl);
    container.appendChild(box);
  }
)JS" R"JS(
  function installPlaceholder(v) {
    removePlaceholder(v);
    try {
      // Hide the in-page video via both an !important stylesheet rule (immune to YouTube
      // overwriting video.style.cssText) and inline opacity while keeping opacity > 0 so
      // Chromium continues decoding frames for PiP.
      savedVideoOpacity = v.style.getPropertyValue('opacity');
      savedVideoOpacityPriority = v.style.getPropertyPriority('opacity');
      savedVideoPointerEvents = v.style.getPropertyValue('pointer-events');
      savedVideoPointerEventsPriority = v.style.getPropertyPriority('pointer-events');
      v.setAttribute('data-sx-pip-hidden', '1');
      v.style.setProperty('opacity', '0.001', 'important');
      v.style.setProperty('pointer-events', 'none', 'important');

      const styleEl = document.createElement('style');
      styleEl.setAttribute('data-sx-pip-style', '1');
      styleEl.textContent =
        'video[data-sx-pip-hidden="1"]{opacity:0.001 !important;pointer-events:none !important;}';
      (document.head || document.documentElement).appendChild(styleEl);
      placeholderStyleEl = styleEl;

      const host = document.createElement('div');
      host.setAttribute('data-sx-pip-placeholder', '1');
      const sr = host.attachShadow ? host.attachShadow({ mode: 'closed' }) : host;
      buildPlaceholderContent(sr);
      const swallow = function(e) { e.preventDefault(); e.stopPropagation(); };
      ['mousedown', 'mouseup', 'click', 'dblclick', 'contextmenu', 'pointerdown', 'pointerup'].forEach(function(evName) {
        host.addEventListener(evName, swallow, true);
      });

      const anchor = resolveBlockerAnchor(v);
      let mountedInsideAnchor = false;
      if (anchor && anchor !== v && anchor !== document.body && anchor !== document.documentElement) {
        try {
          const cs = getComputedStyle(anchor);
          if (cs && cs.position !== 'static') {
            host.style.cssText =
              'position:absolute;inset:0;width:100%;height:100%;z-index:2147483647;' +
              'pointer-events:auto;overflow:hidden;background:#000000;cursor:default;' +
              'border-radius:inherit;display:block;';
            anchor.appendChild(host);
            mountedInsideAnchor = true;
          }
        } catch (_) {}
      }

      if (!mountedInsideAnchor) {
        host.style.cssText =
          'position:fixed;z-index:2147483647;pointer-events:auto;overflow:hidden;' +
          'border-radius:0;display:none;background:#000000;cursor:default;';
        (document.documentElement || document.body).appendChild(host);
      }
      placeholderHost = host;

      const updateGeometry = function() {
        if (!activeVideo || activeVideo !== v || !placeholderHost) return;
        // Re-assert hidden attribute in case a player framework mutated the video element.
        if (v.getAttribute('data-sx-pip-hidden') !== '1') {
          try { v.setAttribute('data-sx-pip-hidden', '1'); } catch (_) {}
        }
        if (mountedInsideAnchor) {
          if (!host.isConnected && anchor.isConnected) {
            try { anchor.appendChild(host); } catch (_) {}
          }
          return;
        }
        const curAnchor = resolveBlockerAnchor(v);
        const r = curAnchor.getBoundingClientRect();
        const visible = r.width >= 20 && r.height >= 20 &&
                        r.bottom > 0 && r.right > 0 &&
                        r.top < window.innerHeight && r.left < window.innerWidth;
        if (!visible) {
          host.style.display = 'none';
        } else {
          host.style.display = 'block';
          host.style.left = Math.floor(r.left) + 'px';
          host.style.top = Math.floor(r.top) + 'px';
          host.style.width = Math.ceil(r.width) + 'px';
          host.style.height = Math.ceil(r.height) + 'px';
          try {
            const br = getComputedStyle(curAnchor).borderRadius || getComputedStyle(v).borderRadius;
            host.style.borderRadius = br || '0px';
          } catch (_) {}
        }
      };

      const onScrollOrResize = function() { updateGeometry(); };
      window.addEventListener('scroll', onScrollOrResize, true);
      window.addEventListener('resize', onScrollOrResize, true);
      placeholderCleanup.push(function() {
        window.removeEventListener('scroll', onScrollOrResize, true);
        window.removeEventListener('resize', onScrollOrResize, true);
      });

      const syncBox = function() {
        if (!activeVideo || activeVideo !== v || !placeholderHost) return;
        updateGeometry();
        placeholderRaf = requestAnimationFrame(syncBox);
      };
      updateGeometry();
      placeholderRaf = requestAnimationFrame(syncBox);
    } catch (_) {}
  }

  const SxPictureInPictureWindow = (typeof EventTarget === 'function')
    ? class SxPictureInPictureWindow extends EventTarget {
        constructor() {
          super();
          this.width = 514;
          this.height = 289;
          this._onresize = null;
        }
        get onresize() { return this._onresize; }
        set onresize(fn) {
          if (this._onresize) this.removeEventListener('resize', this._onresize);
          this._onresize = (typeof fn === 'function') ? fn : null;
          if (this._onresize) this.addEventListener('resize', this._onresize);
        }
      }
    : null;

  function makePipWindow() {
    const pipWin = SxPictureInPictureWindow ? new SxPictureInPictureWindow() : {};
    pipWin.width = 514;
    pipWin.height = 289;
    pipWin.onresize = null;
    return pipWin;
  }

  function makePipEvent(type, pipWin) {
    const ev = new Event(type, { bubbles: true });
    try { Object.defineProperty(ev, 'pictureInPictureWindow', { value: pipWin || null, enumerable: true }); } catch (_) {}
    return ev;
  }

  function detachActiveVideo(notifyBrowser, reason, pauseVideo) {
    const v = activeVideo;
    if (!v) return;
    const pipWin = activePipWin;
    activeVideo = null;
    activePipWin = null;
    if (rvfcId && typeof v.cancelVideoFrameCallback === 'function') {
      try { v.cancelVideoFrameCallback(rvfcId); } catch (_) {}
    }
    rvfcId = 0;
    if (watchdogId) {
      clearInterval(watchdogId);
      watchdogId = 0;
    }
    for (let i = 0; i < cleanupListeners.length; i++) {
      try { cleanupListeners[i](); } catch (_) {}
    }
    cleanupListeners = [];
    removePlaceholder(v);
    if (pauseVideo) {
      try { v.pause(); } catch (_) {}
    }
    try {
      v.dispatchEvent(makePipEvent('leavepictureinpicture', pipWin));
    } catch (_) {}
    if (notifyBrowser) {
      try {
        reportPipEvent('exit', JSON.stringify({ reason: reason || 'api' }));
      } catch (_) {}
    }
    lastHasVideo = null;
    scheduleAvailabilityScan(80);
  }

  function enterPipForVideo(v) {
    if (!v || !isPlayableVideo(v)) return null;
    if (activeVideo && activeVideo !== v) {
      detachActiveVideo(false, 'replace', false);
    }
    activeVideo = v;
    taintedReported = false;
    lastCapturedMediaTime = -1;
    forceNextCapture = true;

    const pipWin = makePipWindow();
    activePipWin = pipWin;

    const onMeta = function() { forceNextCapture = true; captureFrameNow(true); sendState('state', true); };
    const onPlayPause = function() { forceNextCapture = true; captureFrameNow(true); sendState('state', true); };
    const onSeeked = function() { forceNextCapture = true; captureFrameNow(true); sendState('state', true); };
    const onTime = function() { sendState('state', false); };
    const onEmptied = function() {
      if (activeVideo === v && !v.isConnected) detachActiveVideo(true, 'removed', false);
    };

    const bind = function(ev, fn) {
      v.addEventListener(ev, fn);
      cleanupListeners.push(function() { v.removeEventListener(ev, fn); });
    };
    bind('loadedmetadata', onMeta);
    bind('resize', onMeta);
    bind('play', onPlayPause);
    bind('playing', onPlayPause);
    bind('pause', onPlayPause);
    bind('ended', onPlayPause);
    bind('seeked', onSeeked);
    bind('durationchange', onMeta);
    bind('ratechange', onPlayPause);
    bind('timeupdate', onTime);
    bind('emptied', onEmptied);

    installPlaceholder(v);
    sendState('enter', true);
    captureFrameNow(true);
    scheduleRVFC();

    watchdogId = setInterval(function() {
      if (!activeVideo) return;
      if (!activeVideo.isConnected) {
        detachActiveVideo(true, 'removed', false);
        return;
      }
      captureFrameNow(false);
      sendState('state', false);
    }, 33);

    try {
      v.dispatchEvent(makePipEvent('enterpictureinpicture', pipWin));
    } catch (_) {}

    lastHasVideo = true;
    try { reportPipEvent('available', JSON.stringify({ hasVideo: true, active: true })); } catch (_) {}
    return pipWin;
  }

  // Override standard Web Picture-in-Picture API so YouTube, HTML5 HUD, and web players use LiquidGlass PiP.
  )JS" R"JS(
  try {
    if (typeof window.PictureInPictureWindow === 'undefined' && SxPictureInPictureWindow) {
      Object.defineProperty(window, 'PictureInPictureWindow', {
        value: SxPictureInPictureWindow,
        writable: true,
        configurable: true
      });
    }
    if (typeof window.PictureInPictureEvent === 'undefined' && typeof Event === 'function') {
      class PictureInPictureEvent extends Event {
        constructor(type, eventInitDict) {
          super(type, eventInitDict);
          this.pictureInPictureWindow = (eventInitDict && eventInitDict.pictureInPictureWindow) || null;
        }
      }
      Object.defineProperty(window, 'PictureInPictureEvent', {
        value: PictureInPictureEvent,
        writable: true,
        configurable: true
      });
    }
    if (typeof HTMLVideoElement !== 'undefined') {
      const defineEventProp = function(proto, propName, evName) {
        const map = new WeakMap();
        Object.defineProperty(proto, propName, {
          get: function() { return map.get(this) || null; },
          set: function(fn) {
            const prev = map.get(this);
            if (prev) this.removeEventListener(evName, prev);
            const next = (typeof fn === 'function') ? fn : null;
            if (next) {
              map.set(this, next);
              this.addEventListener(evName, next);
            } else {
              map.delete(this);
            }
          },
          configurable: true
        });
      };
      Object.defineProperty(HTMLVideoElement.prototype, 'requestPictureInPicture', {
        value: function requestPictureInPicture() {
          try {
            if (!this || this.tagName !== 'VIDEO') {
              return Promise.reject(new DOMException('Element is not a video.', 'InvalidStateError'));
            }
            const win = enterPipForVideo(this);
            if (win) return Promise.resolve(win);
            return Promise.reject(new DOMException('Video is not ready for Picture-in-Picture.', 'InvalidStateError'));
          } catch (e) {
            return Promise.reject(e);
          }
        },
        writable: true,
        configurable: true
      });
      Object.defineProperty(HTMLVideoElement.prototype, 'disablePictureInPicture', {
        get: function() { return this.hasAttribute('disablepictureinpicture'); },
        set: function(val) {
          if (val) this.setAttribute('disablepictureinpicture', '');
          else this.removeAttribute('disablepictureinpicture');
        },
        configurable: true
      });
      Object.defineProperty(HTMLVideoElement.prototype, 'autoPictureInPicture', {
        get: function() { return this.hasAttribute('autopictureinpicture'); },
        set: function(val) {
          if (val) this.setAttribute('autopictureinpicture', '');
          else this.removeAttribute('autopictureinpicture');
        },
        configurable: true
      });
      defineEventProp(HTMLVideoElement.prototype, 'onenterpictureinpicture', 'enterpictureinpicture');
      defineEventProp(HTMLVideoElement.prototype, 'onleavepictureinpicture', 'leavepictureinpicture');
    }
    if (typeof Document !== 'undefined') {
      Object.defineProperty(Document.prototype, 'pictureInPictureEnabled', {
        get: function() { return true; },
        configurable: true
      });
      Object.defineProperty(Document.prototype, 'pictureInPictureElement', {
        get: function() { return activeVideo; },
        configurable: true
      });
      Object.defineProperty(Document.prototype, 'exitPictureInPicture', {
        value: function exitPictureInPicture() {
          if (!activeVideo) {
            return Promise.reject(new DOMException('There is no Picture-in-Picture element in this document.', 'InvalidStateError'));
          }
          detachActiveVideo(true, 'api', false);
          return Promise.resolve();
        },
        writable: true,
        configurable: true
      });
    }
  } catch (_) {}

  document.addEventListener('__sx_pip_request', function(e) {
    try {
      const target = (e && e.composedPath && e.composedPath()[0]) || (e && e.target);
      if (target && target.tagName === 'VIDEO') enterPipForVideo(target);
    } catch (_) {}
  }, true);
  document.addEventListener('__sx_pip_exit', function() {
    try {
      if (activeVideo) detachActiveVideo(true, 'api', false);
    } catch (_) {}
  }, true);
  )JS" R"JS(

  window.__sxPip = {
    enterFromBrowser: function() {
      const v = activeVideo || pickBestVideo();
      return !!enterPipForVideo(v);
    },
    enterAtPoint: function(x, y) {
      const v = videoAtPoint(x, y);
      return !!enterPipForVideo(v);
    },
    exitFromBrowser: function(pauseVideo) {
      detachActiveVideo(false, 'browser', !!pauseVideo);
    },
    togglePlay: function() {
      if (!activeVideo) return;
      try {
        if (activeVideo.paused) {
          const p = activeVideo.play();
          if (p && p.catch) p.catch(function() {});
        } else {
          activeVideo.pause();
        }
      } catch (_) {}
      forceNextCapture = true;
      captureFrameNow(true);
      sendState('state', true);
    },
    seekRelative: function(delta) {
      if (!activeVideo || !isFinite(delta)) return;
      try {
        const dur = isFinite(activeVideo.duration) ? activeVideo.duration : Infinity;
        activeVideo.currentTime = Math.max(0, Math.min(dur, (activeVideo.currentTime || 0) + delta));
      } catch (_) {}
      forceNextCapture = true;
      captureFrameNow(true);
      sendState('state', true);
    },
    seekAbsolute: function(target) {
      if (!activeVideo || !isFinite(target)) return;
      try {
        const dur = isFinite(activeVideo.duration) ? activeVideo.duration : target;
        activeVideo.currentTime = Math.max(0, Math.min(dur, target));
      } catch (_) {}
      forceNextCapture = true;
      captureFrameNow(true);
      sendState('state', true);
    },
    setTargetSize: function(w, h) {
      if (isFinite(w) && w >= 160) targetW = Math.min(1280, Math.round(w));
      if (isFinite(h) && h >= 90)  targetH = Math.min(720, Math.round(h));
      if (activePipWin) {
        activePipWin.width = Math.round(targetW * 0.5);
        activePipWin.height = Math.round(targetH * 0.5);
        try {
          if (typeof activePipWin.dispatchEvent === 'function') activePipWin.dispatchEvent(new Event('resize'));
          if (typeof activePipWin.onresize === 'function') activePipWin.onresize(new Event('resize'));
        } catch (_) {}
      }
      forceNextCapture = true;
      captureFrameNow(true);
    },
    hasVideo: function() {
      return !!activeVideo || !!pickBestVideo();
    }
  };

  // Watch for video elements appearing, loading, playing, or changing source across SPA navigations.
  let observerAttached = false;
  function attachVideoObserver() {
    if (observerAttached || !document.documentElement) return;
    observerAttached = true;
    try {
      const mo = new MutationObserver(function() { scheduleAvailabilityScan(200); });
      mo.observe(document.documentElement, {
        childList: true,
        subtree: true,
        attributes: true,
        attributeFilter: ['src']
      });
    } catch (_) {}
  }

  ['play', 'playing', 'canplay', 'loadeddata', 'loadedmetadata', 'durationchange', 'emptied'].forEach(function(evName) {
    document.addEventListener(evName, function(e) {
      if (e.target && e.target.tagName === 'VIDEO') scheduleAvailabilityScan(40);
    }, true);
  });
  if (document.documentElement) attachVideoObserver();
  document.addEventListener('DOMContentLoaded', function() {
    attachVideoObserver();
    scheduleAvailabilityScan(100);
  });
  window.addEventListener('pageshow', function() { attachVideoObserver(); scheduleAvailabilityScan(100); });
  window.addEventListener('popstate', function() { scheduleAvailabilityScan(150); });
  window.addEventListener('yt-navigate-finish', function() { scheduleAvailabilityScan(150); });
  window.addEventListener('pagehide', function() {
    if (activeVideo) detachActiveVideo(true, 'pagehide', false);
  });
  scheduleAvailabilityScan(150);
})
)JS";
}

inline constexpr const char* pipIsolatedWorldBridgeScript() {
    return R"JS(
(function() {
  if (window.__sxPipIsoInstalled) return;
  window.__sxPipIsoInstalled = true;
  try {
    if (typeof HTMLVideoElement !== 'undefined') {
      Object.defineProperty(HTMLVideoElement.prototype, 'requestPictureInPicture', {
        value: function requestPictureInPicture() {
          try {
            if (!this || this.tagName !== 'VIDEO') {
              return Promise.reject(new DOMException('Element is not a video.', 'InvalidStateError'));
            }
            this.dispatchEvent(new CustomEvent('__sx_pip_request', { bubbles: true, composed: true }));
            const win = (typeof EventTarget !== 'undefined') ? new EventTarget() : {};
            win.width = 514;
            win.height = 289;
            win.onresize = null;
            return Promise.resolve(win);
          } catch (e) {
            return Promise.reject(e);
          }
        },
        writable: true,
        configurable: true
      });
    }
    if (typeof Document !== 'undefined') {
      Object.defineProperty(Document.prototype, 'pictureInPictureEnabled', {
        get: function() { return true; },
        configurable: true
      });
      Object.defineProperty(Document.prototype, 'exitPictureInPicture', {
        value: function exitPictureInPicture() {
          try {
            document.dispatchEvent(new CustomEvent('__sx_pip_exit'));
            return Promise.resolve();
          } catch (e) {
            return Promise.reject(e);
          }
        },
        writable: true,
        configurable: true
      });
    }
  } catch (_) {}
})();
)JS";
}

} // namespace safarium
