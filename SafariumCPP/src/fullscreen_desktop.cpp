#include "fullscreen_controller.hpp"
#include "json_lite.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace safarium {

struct FullscreenHost::Impl {
    FullscreenHostCallbacks cb;
    bool active = false;
    bool enteredWindowFullscreen = false;
    uint64_t fsSlot = 0;
    WebTab* activeTab = nullptr;

    explicit Impl(FullscreenHostCallbacks callbacks) : cb(std::move(callbacks)) {}

    void enterFullscreen(uint64_t slot, WebTab* tab) {
        if (active && fsSlot == slot) return;
        if (cb.onWillEnterFullscreen) cb.onWillEnterFullscreen();
        active = true;
        fsSlot = slot;
        activeTab = tab;
        const bool alreadyWinFs = cb.isWindowFullscreen ? cb.isWindowFullscreen() : false;
        enteredWindowFullscreen = !alreadyWinFs;
        if (cb.onInWindowFullscreenChanged) cb.onInWindowFullscreenChanged(true);
        if (enteredWindowFullscreen && cb.setWindowFullscreen) {
            cb.setWindowFullscreen(true);
        }
        if (tab) {
            tab->setFocus(true);
        }
    }

    void exitFullscreen(WebTab* tab, bool tellPage) {
        if (!active) return;
        WebTab* target = tab ? tab : activeTab;
        active = false;
        fsSlot = 0;
        activeTab = nullptr;
        if (tellPage && target) {
            target->exitHTMLFullscreen();
        }
        if (cb.onInWindowFullscreenChanged) cb.onInWindowFullscreenChanged(false);
        if (enteredWindowFullscreen && cb.setWindowFullscreen) {
            cb.setWindowFullscreen(false);
        }
        enteredWindowFullscreen = false;
        if (cb.onRestoreWindowedWebSize) cb.onRestoreWindowedWebSize();
        if (cb.onDidFinishExit) cb.onDidFinishExit();
    }
};

FullscreenHost::FullscreenHost(FullscreenHostCallbacks callbacks)
    : impl_(std::make_unique<Impl>(std::move(callbacks))) {}

FullscreenHost::~FullscreenHost() {
    cancelImmediately();
}

void FullscreenHost::handleNativeVideoEvent(uint64_t tabSlotId, WebTab* tab, const NativeVideoEvent& ev) {
    if (!tab) return;
    if (ev.id == "menu") {
        double rate = 1.0;
        bool showStats = false;
        Json obj;
        if (Json::parse(ev.srcUrl, obj) && obj.isObject()) {
            rate = obj.get("rate").asDouble(1.0);
            showStats = obj.get("showStats").asBool(false);
        }
        showVideoPlayerMenu(tab, rate, showStats, ev.x, ev.y);
        return;
    }
    // Standard full-monitor fullscreen on Linux & Windows never holds Blink's
    // enter/exit promise — release immediately so fullscreen transitions have 0 ms stall.
    if (ev.id == "fullscreen-gate") {
        tab->executeJavaScriptInAllFrames(
            "window.__sxProceedEnterFullscreen && window.__sxProceedEnterFullscreen();");
        return;
    }
    if (ev.id == "fullscreen-will-exit") {
        tab->executeJavaScriptInAllFrames(
            "window.__sxProceedExitFullscreen && window.__sxProceedExitFullscreen();");
        return;
    }
    (void)tabSlotId;
}

void FullscreenHost::handleFullscreenModeChange(uint64_t tabSlotId, WebTab* tab, bool fullscreen) {
    if (fullscreen) {
        impl_->enterFullscreen(tabSlotId, tab);
    } else if (impl_->active && (impl_->fsSlot == 0 || impl_->fsSlot == tabSlotId)) {
        impl_->exitFullscreen(tab, false);
    }
}

void FullscreenHost::requestUserExit(WebTab* tab) {
    if (!impl_->active) return;
    impl_->exitFullscreen(tab, true);
}

void FullscreenHost::onActiveTabChanged(uint64_t activeSlotId) {
    if (impl_->active && impl_->fsSlot != 0 && impl_->fsSlot != activeSlotId) {
        impl_->exitFullscreen(impl_->activeTab, true);
    }
}

void FullscreenHost::onTabClosing(uint64_t closingSlotId) {
    if (impl_->active && impl_->fsSlot == closingSlotId) {
        impl_->exitFullscreen(nullptr, false);
    }
}

void FullscreenHost::onBrowserWindowResized() {}

void FullscreenHost::cancelImmediately() {
    if (impl_ && impl_->active) {
        impl_->exitFullscreen(nullptr, false);
    }
}

bool FullscreenHost::isFullscreenActive() const {
    return impl_ && impl_->active;
}

bool FullscreenHost::hasActiveSession() const {
    return impl_ && impl_->active;
}

bool FullscreenHost::isDedicatedSpaceFullscreen() const {
    return false;
}

uint64_t FullscreenHost::fullscreenTabSlotId() const {
    return impl_ ? impl_->fsSlot : 0;
}

void FullscreenHost::showVideoPlayerMenu(WebTab* tab, double rate, bool showStats, float webX, float webY) {
    (void)tab;
    if (impl_ && impl_->cb.onShowVideoMenuFallback) {
        impl_->cb.onShowVideoMenuFallback(rate, showStats, webX, webY);
    }
}

bool FullscreenHost::showNativeContextMenu(const std::vector<FullscreenMenuItem>& items, float webX, float webY,
                                           std::function<void(int)> onAction) {
    (void)items; (void)webX; (void)webY; (void)onAction;
    return false;
}

} // namespace safarium
