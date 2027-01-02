#include "safarium_app.hpp"
#include "cef_surface_mac.hpp"
#include "json_lite.hpp"
#include "live_text_page.hpp"
#include "include/cef_parser.h"

#include <algorithm>
#include <cmath>

namespace safarium {

extern "C" void* SafariumCreateLiveText();
extern "C" void SafariumClearLiveText(void* owner, bool release);
extern "C" void SafariumAnalyzeLiveText(void* owner, intptr_t window, const uint8_t* bytes, size_t size,
                                       double x, double y, double width, double height,
                                       double cropX, double cropY, double cropWidth, double cropHeight);
extern "C" bool SafariumEditLiveText(void* owner, int command);

class LiveTextSession : public std::enable_shared_from_this<LiveTextSession> {
    int context_ = 0;
    void* presentation_ = nullptr;
    uint64_t generation_ = 0;
    lg::Rect web_;
    float top_, backing_;
    uint64_t revision_;
    uintptr_t window_;

    void evaluate(std::string script, bool wait) {
        Json args;
        args["expression"] = std::move(script);
        args["contextId"] = context_;
        args["returnByValue"] = true;
        args["awaitPromise"] = wait;
        tab->requestPageInfo("Runtime.evaluate", args, [weak = weak_from_this(), wait](Json response) {
            if (auto self = weak.lock(); self && wait) self->receive(response.get("result").get("value"));
        }, wait ? WebTab::RequestScope::LiveText : WebTab::RequestScope::Window);
    }

    void receive(const Json& result) {
        ++generation_;
        SafariumClearLiveText(presentation_, false);
        if (!result.isObject() || result.get("stop").asBool()) { stopped = true; return; }
        // Wait for a change before starting the asynchronous capture. A seek
        // or a new document must invalidate both capture and recognition.
        evaluate("safariumMedia.next()", true);
        if (result.get("clear").asBool()) return;
        const double scale = result.get("scale").asDouble() / backing_;
        const double x = result.get("left").asDouble() * scale;
        const double y = result.get("top").asDouble() * scale;
        const double l = std::max(0., x);
        const double t = std::max(double(top_ - web_.y), y);
        const double width = result.get("width").asDouble() * scale;
        const double height = result.get("height").asDouble() * scale;
        const double r = std::min(double(web_.w), x + width);
        const double b = std::min(double(web_.h), y + height);
        if (!(r - l >= 32 && b - t >= 16)) return;
        // A paused HDR still covers the media box, not the whole viewport.
        const auto& still = result.get("still");
        if (still.isString() && !still.sval.empty()) {
            if (auto jpeg = CefBase64Decode(still.sval); jpeg && jpeg->GetSize()) {
                SafariumAnalyzeLiveText(presentation_, window_, static_cast<const uint8_t*>(jpeg->GetRawData()),
                                        jpeg->GetSize(), web_.x + l, web_.y + t, r - l, b - t,
                                        (l - x) / width, (t - y) / height, (r - l) / width, (b - t) / height);
                return;
            }
        }
        tab->captureLiveFrameFast([weak = weak_from_this(), generation = generation_, l,t,r,b](
                                      std::shared_ptr<lg::NativeImageSurface> surface, int, int) {
            auto self = weak.lock();
            if (!self || generation != self->generation_ || !surface) return;
            const auto frame = macNavigationData(*surface);
            if (!frame || frame->empty()) return;
            const auto web = self->web_;
            const auto inset = macCaptureViewport(*surface).cropTopFraction;
            const auto pixelsPerPoint = (1. - inset) / web.h;
            SafariumAnalyzeLiveText(self->presentation_, self->window_, frame->data(), frame->size(),
                                    web.x + l, web.y + t, r - l, b - t,
                                    l / web.w, inset + t * pixelsPerPoint, (r - l) / web.w, (b - t) * pixelsPerPoint);
        });
    }

public:
    const uint64_t slotId;
    WebTab* const tab;
    bool stopped = false;

    LiveTextSession(const WebTabSlot& slot, uintptr_t window, lg::Rect web, float top, float backing)
        : presentation_(SafariumCreateLiveText()), web_(web), top_(top), backing_(backing),
          revision_(slot.navigationRevision), window_(window), slotId(slot.slotId), tab(slot.tab.get()) {}
    ~LiveTextSession() {
        if (presentation_) SafariumClearLiveText(presentation_, true);
    }
    bool matches(const WebTabSlot& slot, uintptr_t window, lg::Rect web, float top, float backing) const {
        return !stopped && slot.slotId == slotId && slot.tab.get() == tab && slot.navigationRevision == revision_ &&
               window == window_ && backing == backing_ && top == top_ && web.x == web_.x && web.y == web_.y &&
               web.w == web_.w && web.h == web_.h;
    }
    bool edit(int command) const { return presentation_ && SafariumEditLiveText(presentation_, command); }
    void disconnect() {
        if (context_ && !stopped) evaluate("globalThis.safariumMedia?.dispose()", false);
    }
    void start(lg::Vec2 point) {
        if (!presentation_) return;
        tab->requestPageInfo("Page.getFrameTree", {}, [weak = weak_from_this(), point](Json tree) {
            auto self = weak.lock();
            if (!self) return;
            Json options;
            options["frameId"] = tree.get("frameTree").get("frame").get("id");
            options["worldName"] = "Safarium Live Text";
            self->tab->requestPageInfo("Page.createIsolatedWorld", options, [weak, point](Json world) {
                auto session = weak.lock();
                if (!session) return;
                session->context_ = world.get("executionContextId").asInt();
                if (session->context_ <= 0) { session->stopped = true; return; }
                const auto web = session->web_;
                session->evaluate(std::string(liveTextPage) + "(" +
                    std::to_string((point.x - web.x) / web.w) + "*visualViewport.width+visualViewport.offsetLeft," +
                    std::to_string((point.y - web.y) / web.h) + "*visualViewport.height+visualViewport.offsetTop)", true);
            });
        });
    }
};

void SafariumApp::endLiveText() {
    if (!liveText_) return;
    const int i = findTabIndexBySlotId(liveText_->slotId);
    if (i >= 0 && webTabs_[i].tab.get() == liveText_->tab) liveText_->disconnect();
    liveText_.reset();
}

void SafariumApp::updateLiveText(bool hover) {
    const int i = bar_.selected;
    if (!tabWindowHandle_ || i < 0 || i >= int(webTabs_.size()) || i >= int(bar_.tabs.size()) ||
        (!bar_.tabs[i].isWebPage() && !bar_.tabs[i].address.starts_with("file:") &&
         !bar_.tabs[i].address.starts_with("data:")) ||
        (profile_->nativeLifecycle && profile_->activeKeyWindow != this) ||
        auxiliaryWindow_ != AuxiliaryWindow::None || privateLocked_ || tabOverviewOpen_ || overviewAnimating_ ||
        hasActiveGlassOverlay() || isFileDialogOpen() || findBarFocused_ || webFullscreen_ ||
        swipe_.visuals() || pinch_.active() || std::abs(pullRefresh_.overscrollOffset()) > .1f ||
        std::abs(elastic_.overscrollY()) > .1f) {
        endLiveText();
        return;
    }
    const auto& slot = webTabs_[i];
    if (!slot.tab || !slot.tab->hasNativeChildView() || slot.failure.error() || slot.reloadHold) {
        endLiveText();
        return;
    }
    const auto web = webBounds();
    const auto top = std::max(web.y, chromeBottom());
    const float backing = std::max(.5f, webDeviceScale());
    if (liveText_ && !liveText_->matches(slot, tabWindowHandle_, web, top, backing)) endLiveText();
    if (!liveText_ && hover && web.contains(mouse_) && mouse_.y >= top) {
        liveText_ = std::make_shared<LiveTextSession>(slot, tabWindowHandle_, web, top, backing);
        liveText_->start(mouse_);
    }
}

bool SafariumApp::handleLiveTextInput(const lg::InputEvent& event) {
    using E = lg::InputEvent;
    if (event.type == E::FocusLost || event.type == E::Cancel) {
        endLiveText();
    } else if (event.type == E::MouseDown || event.type == E::ContextMenu) {
        // Presses on recognized text are handled directly by VisionKit.
        liveText_->edit(0);
    } else if (event.type == E::KeyDown) {
        updateLiveText();
        if (!liveText_) return false;
        if (event.keyCode == lg::KeyCode::Escape) return liveText_->edit(0);
        if (event.cmd && !event.alt && !event.ctrl && !event.shift) {
            if (event.ch == 'c') return liveText_->edit(1);
            if (event.ch == 'a') return liveText_->edit(2);
        }
    }
    return false;
}

} // namespace safarium
