#include "cef_render_process.hpp"
#include "web_elements_scripts.hpp"
#include "include/cef_browser.h"
#include "include/cef_frame.h"
#include "include/cef_process_message.h"
#include "include/cef_render_process_handler.h"
#include "include/cef_v8.h"

#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace safarium {
namespace {

// Cross-platform CEF renderer-process hooks for Windows & Linux so web pages get
// byte-for-byte identical native Safari form controls, Liquid Glass <video controls>
// Shadow DOM HUD, fullscreen hooks, and tab audio detection as macOS (SXHelperMain.mm).
class SafariumRenderV8Handler final : public CefV8Handler {
public:
    explicit SafariumRenderV8Handler(CefRefPtr<CefFrame> frame) : frame_(std::move(frame)) {}

    bool Execute(const CefString& name,
                 CefRefPtr<CefV8Value>,
                 const CefV8ValueList& arguments,
                 CefRefPtr<CefV8Value>&,
                 CefString&) override {
        if (!frame_ || !frame_->IsValid()) return false;
        if (name == "reportMetrics" && arguments.size() >= 11) {
            auto msg = CefProcessMessage::Create("sx.telemetry");
            auto args = msg->GetArgumentList();
            args->SetSize(11);
            for (int i : {0, 1, 2, 4, 10}) args->SetDouble(i, arguments[i]->GetDoubleValue());
            for (int i : {3, 5, 6, 7, 8, 9}) args->SetBool(i, arguments[i]->GetBoolValue());
            frame_->SendProcessMessage(PID_BROWSER, msg);
            return true;
        }
        if (name == "reportAudible" && arguments.size() >= 1) {
            auto msg = CefProcessMessage::Create("sx.audible");
            msg->GetArgumentList()->SetBool(0, arguments[0]->GetBoolValue());
            frame_->SendProcessMessage(PID_BROWSER, msg);
            return true;
        }
        if (name == "reportNativeVideo" && arguments.size() >= 8) {
            auto msg = CefProcessMessage::Create("sx.native_video");
            auto args = msg->GetArgumentList();
            args->SetString(0, arguments[0]->GetStringValue());
            args->SetString(1, arguments[1]->GetStringValue());
            args->SetDouble(2, arguments[2]->GetDoubleValue());
            args->SetDouble(3, arguments[3]->GetDoubleValue());
            args->SetDouble(4, arguments[4]->GetDoubleValue());
            args->SetDouble(5, arguments[5]->GetDoubleValue());
            args->SetBool(6, arguments[6]->GetBoolValue());
            args->SetBool(7, arguments[7]->GetBoolValue());
            frame_->SendProcessMessage(PID_BROWSER, msg);
            return true;
        }
        return false;
    }

private:
    CefRefPtr<CefFrame> frame_;
    IMPLEMENT_REFCOUNTING(SafariumRenderV8Handler);
};

class SafariumRenderApp final : public CefApp, public CefRenderProcessHandler {
public:
    CefRefPtr<CefRenderProcessHandler> GetRenderProcessHandler() override { return this; }

    void OnBrowserCreated(CefRefPtr<CefBrowser> browser,
                          CefRefPtr<CefDictionaryValue> extra_info) override {
        if (!browser) return;
        bool deferMedia = false;
        if (extra_info && extra_info->HasKey("sx_defer_media")) {
            deferMedia = extra_info->GetBool("sx_defer_media");
        }
        deferMediaByBrowser_[browser->GetIdentifier()] = deferMedia;
    }

    void OnBrowserDestroyed(CefRefPtr<CefBrowser> browser) override {
        if (!browser) return;
        deferMediaByBrowser_.erase(browser->GetIdentifier());
    }

    bool OnProcessMessageReceived(CefRefPtr<CefBrowser> browser,
                                  CefRefPtr<CefFrame> frame,
                                  CefProcessId,
                                  CefRefPtr<CefProcessMessage> message) override {
        if (!browser || !message) return false;
        const auto name = message->GetName();
        if (name == "sx.probe_point" || name == "sx.scroll_to") {
            auto it = frame ? scrollHooks_.find(frame->GetIdentifier().ToString()) : scrollHooks_.end();
            if (it == scrollHooks_.end() || !it->second.context->Enter()) return true;
            auto args = message->GetArgumentList();
            if (name == "sx.probe_point" && args->GetSize() >= 2) {
                it->second.probe->ExecuteFunction(nullptr, {CefV8Value::CreateInt(args->GetInt(0)), CefV8Value::CreateInt(args->GetInt(1))});
            } else if (name == "sx.scroll_to" && args->GetSize() >= 1) {
                it->second.scrollTo->ExecuteFunction(nullptr, {CefV8Value::CreateDouble(args->GetDouble(0))});
            }
            it->second.context->Exit();
            return true;
        }
        if (message->GetName() == "sx.bg_media_gate") {
            auto args = message->GetArgumentList();
            bool deferMedia = args && args->GetSize() >= 1 ? args->GetBool(0) : false;
            deferMediaByBrowser_[browser->GetIdentifier()] = deferMedia;
            const std::string code = std::string("if(typeof window.__sxSetDeferMedia==='function')window.__sxSetDeferMedia(") +
                                     (deferMedia ? "true" : "false") + ");";
            if (frame && frame->IsValid()) {
                frame->ExecuteJavaScript(code, frame->GetURL(), 0);
            } else {
                std::vector<CefString> ids;
                browser->GetFrameIdentifiers(ids);
                for (const auto& fid : ids) {
                    if (auto f = browser->GetFrameByIdentifier(fid); f && f->IsValid()) {
                        f->ExecuteJavaScript(code, f->GetURL(), 0);
                    }
                }
            }
            return true;
        }
        return false;
    }

    void OnContextReleased(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame,
                           CefRefPtr<CefV8Context> context) override {
        if (!frame || !context) return;
        const auto it = scrollHooks_.find(frame->GetIdentifier().ToString());
        if (it != scrollHooks_.end() && it->second.context->IsSame(context)) scrollHooks_.erase(it);
    }

    void OnContextCreated(CefRefPtr<CefBrowser> browser,
                          CefRefPtr<CefFrame> frame,
                          CefRefPtr<CefV8Context> context) override {
        if (!browser || !frame || !context) return;
        CefRefPtr<CefV8Context> mainCtx = frame->GetV8Context();
        if (!mainCtx || !mainCtx->IsSame(context)) return;
        const std::string url = frame->GetURL().ToString();
        if (url.starts_with("chrome-extension://") || url.starts_with("devtools://") ||
            url.starts_with("chrome://")) return;
        if (!context->Enter()) return;

        static const char* kMediaGateJS = R"JS(
          (function(initialDeferMedia) {
            if (window.__sxMediaGateInstalled) {
              if (typeof window.__sxSetDeferMedia === 'function') window.__sxSetDeferMedia(!!initialDeferMedia);
              return;
            }
            window.__sxMediaGateInstalled = true;
            let sxDeferMedia = !!initialDeferMedia;
            const deferredMedia = new Set(), deferredAutoplay = new Set(), pendingPlayResolvers = new Map();
            const origPlay = (typeof HTMLMediaElement !== 'undefined' && HTMLMediaElement.prototype && typeof HTMLMediaElement.prototype.play === 'function') ? HTMLMediaElement.prototype.play : null;
            const origPause = (typeof HTMLMediaElement !== 'undefined' && HTMLMediaElement.prototype && typeof HTMLMediaElement.prototype.pause === 'function') ? HTMLMediaElement.prototype.pause : null;
            const origAutoplayDesc = (typeof HTMLMediaElement !== 'undefined' && HTMLMediaElement.prototype) ? Object.getOwnPropertyDescriptor(HTMLMediaElement.prototype, 'autoplay') : null;
            const origSetAttr = (typeof Element !== 'undefined' && Element.prototype) ? Element.prototype.setAttribute : null;
            function isMediaEl(el) { return !!(el && (el.tagName === 'VIDEO' || el.tagName === 'AUDIO')); }
            function suppressMedia(el, forceRecord) {
              if (!isMediaEl(el)) return;
              let hadAutoplay = false;
              try { if (el.hasAttribute && el.hasAttribute('autoplay')) { hadAutoplay = true; el.removeAttribute('autoplay'); } } catch (_) {}
              try { if (origAutoplayDesc && origAutoplayDesc.get && origAutoplayDesc.get.call(el)) { hadAutoplay = true; if (origAutoplayDesc.set) origAutoplayDesc.set.call(el, false); } } catch (_) {}
              if (hadAutoplay) { try { deferredAutoplay.add(el); } catch (_) {} }
              let wasPlaying = false;
              try { wasPlaying = !el.paused; } catch (_) {}
              if (forceRecord || hadAutoplay || wasPlaying) { try { deferredMedia.add(el); } catch (_) {} }
              if (wasPlaying || forceRecord || hadAutoplay) { try { if (origPause) origPause.call(el); else el.pause(); } catch (_) {} }
            }
            function scanDocumentMedia() {
              if (!sxDeferMedia || typeof document === 'undefined' || !document.querySelectorAll) return;
              try { const list = document.querySelectorAll('video, audio'); for (let i = 0; i < list.length; i++) suppressMedia(list[i], false); } catch (_) {}
            }
            if (origPlay) {
              const gatedPlay = function() {
                if (sxDeferMedia) {
                  suppressMedia(this, true);
                  const selfEl = this;
                  return new Promise(function(resolve, reject) {
                    let list = pendingPlayResolvers.get(selfEl);
                    if (!list) { list = []; pendingPlayResolvers.set(selfEl, list); }
                    list.push([resolve, reject]);
                  });
                }
                return origPlay.apply(this, arguments);
              };
              try { Object.defineProperty(HTMLMediaElement.prototype, 'play', { value: gatedPlay, configurable: true, writable: true }); }
              catch (_) { HTMLMediaElement.prototype.play = gatedPlay; }
            }
            if (origAutoplayDesc && origAutoplayDesc.set && origAutoplayDesc.get) {
              try {
                Object.defineProperty(HTMLMediaElement.prototype, 'autoplay', {
                  configurable: true, enumerable: origAutoplayDesc.enumerable,
                  get: function() { if (sxDeferMedia && deferredAutoplay.has(this)) return true; return origAutoplayDesc.get.call(this); },
                  set: function(v) { if (sxDeferMedia && v) { try { deferredAutoplay.add(this); deferredMedia.add(this); } catch (_) {} return origAutoplayDesc.set.call(this, false); } return origAutoplayDesc.set.call(this, v); }
                });
              } catch (_) {}
            }
            if (origSetAttr) {
              try {
                Element.prototype.setAttribute = function(name, value) {
                  if (sxDeferMedia && isMediaEl(this) && String(name).toLowerCase() === 'autoplay') {
                    try { deferredAutoplay.add(this); deferredMedia.add(this); } catch (_) {}
                    return;
                  }
                  return origSetAttr.apply(this, arguments);
                };
              } catch (_) {}
            }
            const onMediaEvent = function(ev) { if (!sxDeferMedia) return; const t = ev && ev.target; if (!isMediaEl(t)) return; suppressMedia(t, ev.type === 'play' || ev.type === 'playing'); };
            ['play', 'playing', 'loadedmetadata', 'canplay'].forEach(ev => document.addEventListener(ev, onMediaEvent, true));
            let observer = null;
            function syncObserver() {
              if (sxDeferMedia) {
                if (!observer && typeof MutationObserver !== 'undefined' && document) {
                  try {
                    observer = new MutationObserver(function(mutations) {
                      if (!sxDeferMedia) return;
                      for (let i = 0; i < mutations.length; i++) {
                        const m = mutations[i];
                        if (m.type === 'attributes') { suppressMedia(m.target, false); continue; }
                        const added = m.addedNodes;
                        if (!added) continue;
                        for (let j = 0; j < added.length; j++) {
                          const n = added[j];
                          if (!n || n.nodeType !== 1) continue;
                          if (isMediaEl(n)) suppressMedia(n, false);
                          if (n.querySelectorAll) { const sub = n.querySelectorAll('video, audio'); for (let k = 0; k < sub.length; k++) suppressMedia(sub[k], false); }
                        }
                      }
                    });
                    observer.observe(document, { childList: true, subtree: true, attributes: true, attributeFilter: ['autoplay'] });
                  } catch (_) {}
                }
                scanDocumentMedia();
              } else if (observer) { try { observer.disconnect(); } catch (_) {} observer = null; }
            }
            syncObserver();
            window.__sxSetDeferMedia = function(defer) {
              const next = !!defer;
              if (sxDeferMedia === next) { if (sxDeferMedia) scanDocumentMedia(); return; }
              sxDeferMedia = next;
              syncObserver();
              if (!sxDeferMedia) {
                const autoList = Array.from(deferredAutoplay); deferredAutoplay.clear();
                for (let i = 0; i < autoList.length; i++) { const el = autoList[i]; if (!el || !el.isConnected) continue; try { if (origAutoplayDesc && origAutoplayDesc.set) origAutoplayDesc.set.call(el, true); } catch (_) {} }
                const list = Array.from(deferredMedia); deferredMedia.clear();
                for (let i = 0; i < list.length; i++) {
                  const el = list[i], waiters = pendingPlayResolvers.get(el); pendingPlayResolvers.delete(el);
                  if (!el || !el.isConnected) { if (waiters) waiters.forEach(w => { try { w[0](); } catch (_) {} }); continue; }
                  try {
                    const p = origPlay ? origPlay.call(el) : el.play();
                    if (p && typeof p.then === 'function') p.then(v => { if (waiters) waiters.forEach(w => { try { w[0](v); } catch (_) {} }); }, e => { if (waiters) waiters.forEach(w => { try { w[1](e); } catch (_) {} }); });
                    else if (waiters) waiters.forEach(w => { try { w[0](p); } catch (_) {} });
                  } catch (err) { if (waiters) waiters.forEach(w => { try { w[1](err); } catch (_) {} }); }
                }
                pendingPlayResolvers.forEach(waiters => waiters.forEach(w => { try { w[0](); } catch (_) {} }));
                pendingPlayResolvers.clear();
              }
            };
          })
        )JS";
        {
            CefRefPtr<CefV8Value> installer;
            CefRefPtr<CefV8Exception> ex;
            bool deferMedia = false;
            if (auto it = deferMediaByBrowser_.find(browser->GetIdentifier()); it != deferMediaByBrowser_.end())
                deferMedia = it->second;
            if (context->Eval(kMediaGateJS, CefString(), 0, installer, ex) && installer && installer->IsFunction()) {
                CefV8ValueList args;
                args.push_back(CefV8Value::CreateBool(deferMedia));
                installer->ExecuteFunction(nullptr, args);
            }
        }

        auto invokeWithFn = [&](const std::string& script, const char* fnName) {
            CefRefPtr<CefV8Value> installer;
            CefRefPtr<CefV8Exception> ex;
            if (context->Eval(script, CefString(), 0, installer, ex) && installer && installer->IsFunction()) {
                CefV8ValueList args;
                args.push_back(CefV8Value::CreateFunction(fnName, new SafariumRenderV8Handler(frame)));
                installer->ExecuteFunction(nullptr, args);
            }
        };

        invokeWithFn(audibleTrackerScript(), "reportAudible");
        invokeWithFn(fullscreenHooksScript(), "reportNativeVideo");
        if (frame->IsMain()) {
            invokeWithFn(webElementsScript(), "reportNativeVideo");
            constexpr auto scrollTelemetry = R"JS((function(report) {
              let target = null, pending = false, previous = '', inner = [];
              const documentRoot = () => document.scrollingElement || document.documentElement;
              function setTarget(node) {
                if (node === target) return;
                target = node;
                inner = [];
                const root = documentRoot();
                for (let el = node; el instanceof Element && el !== root && el !== document.body; el = el.parentElement || (el.getRootNode().host || null)) {
                  if (!el.isConnected) break;
                  const style = getComputedStyle(el);
                  const scrollY = /auto|scroll|overlay/.test(style.overflowY);
                  const scrollX = /auto|scroll|overlay/.test(style.overflowX);
                  if (scrollY || scrollX) inner.push({el,scrollY,scrollX});
                }
              }
              function probe(x, y) {
                let node = document.elementFromPoint(x,y);
                while (node && node.shadowRoot) {
                  const nested = node.shadowRoot.elementFromPoint(x,y);
                  if (!nested || nested === node) break;
                  node = nested;
                }
                setTarget(node);
                emit();
              }
              function emit() {
                pending = false;
                const root = documentRoot();
                if (!root) return;
                const vv = window.visualViewport;
                const scale = vv ? vv.scale : 1;
                const y = Math.max(0, root.scrollTop + (vv && scale > 1 ? vv.offsetTop : 0));
                const x = Math.max(0, root.scrollLeft + (vv && scale > 1 ? vv.offsetLeft : 0));
                let up = false, down = false, left = x > 1;
                let right = root.scrollLeft + root.clientWidth < root.scrollWidth - 1;
                for (const {el,scrollY,scrollX} of inner) {
                  if (!el.isConnected) continue;
                  if (scrollY && el.scrollHeight > el.clientHeight + 1) {
                    up = up || el.scrollTop > 1;
                    down = down || el.scrollTop + el.clientHeight < el.scrollHeight - 1;
                  }
                  if (scrollX && el.scrollWidth > el.clientWidth + 1) {
                    left = left || el.scrollLeft > 1;
                    right = right || el.scrollLeft + el.clientWidth < el.scrollWidth - 1;
                  }
                }
                const metrics = [y, Math.max(root.scrollHeight, innerHeight), scale, false, innerHeight, up, down, left, right, false, x];
                const key = metrics.join(',');
                if (key !== previous) { previous = key; report(...metrics); }
              }
              function schedule() { if (!pending) { pending = true; requestAnimationFrame(emit); } }
              addEventListener('scroll', schedule, {passive:true,capture:true});
              addEventListener('resize', schedule, {passive:true});
              addEventListener('pointerover', e => { setTarget(e.composedPath()[0]); schedule(); }, {passive:true,capture:true});
              if (visualViewport) { visualViewport.addEventListener('resize',schedule); visualViewport.addEventListener('scroll',schedule); }
              const observer = new ResizeObserver(schedule);
              if (document.documentElement) observer.observe(document.documentElement);
              if (document.body) observer.observe(document.body);
              else document.addEventListener('DOMContentLoaded', () => { if (document.body) observer.observe(document.body); schedule(); }, {once:true});
              addEventListener('load', schedule, {once:true});
              schedule();
              return [probe, y => { window.scrollTo({top:Math.max(0,y),behavior:'instant'}); schedule(); }];
            }))JS";
            CefRefPtr<CefV8Value> installer;
            CefRefPtr<CefV8Exception> ex;
            if (context->Eval(scrollTelemetry, CefString(), 0, installer, ex) && installer && installer->IsFunction()) {
                auto hooks = installer->ExecuteFunction(nullptr, {CefV8Value::CreateFunction("reportMetrics", new SafariumRenderV8Handler(frame))});
                if (hooks && hooks->IsArray() && hooks->GetArrayLength() == 2) {
                    scrollHooks_[frame->GetIdentifier().ToString()] = {context, hooks->GetValue(0), hooks->GetValue(1)};
                }
            }
        }
        context->Exit();
    }

private:
    struct ScrollHooks {
        CefRefPtr<CefV8Context> context;
        CefRefPtr<CefV8Value> probe;
        CefRefPtr<CefV8Value> scrollTo;
    };
    std::unordered_map<std::string, ScrollHooks> scrollHooks_;
    std::unordered_map<int, bool> deferMediaByBrowser_;
    IMPLEMENT_REFCOUNTING(SafariumRenderApp);
};
} // namespace

CefRefPtr<CefApp> makeCefRenderApp() {
    return new SafariumRenderApp();
}

} // namespace safarium
