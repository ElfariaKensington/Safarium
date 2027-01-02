#pragma once

#include "math_types.hpp"
#include "web_engine.hpp"
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace safarium {

struct FullscreenMenuItem {
    std::string label;
    int actionId = 0;
    bool enabled = true;
    bool separator = false;
    bool checked = false;
    std::vector<FullscreenMenuItem> children;
};

#ifdef __APPLE__
void installBrowserFullscreenToolbarHandling();
#endif

struct FullscreenHostCallbacks {
    // Returns the active browser window's web content rect in window-local top-down points.
    std::function<lg::Rect()> webBounds;
    // Returns the owning native OS window handle (NSWindow windowNumber on macOS), or 0 if unknown.
    std::function<uintptr_t()> ownerWindowHandle;
    // Returns the current page zoom factor for the active tab (default 1.0).
    std::function<float()> pageZoomFactor;
    std::function<bool(uint64_t)> isSelectedTab;
    std::function<std::string(uint64_t)> tabTitle;
    // Called when entering/exiting in-window or monitor fullscreen inside the owning window.
    std::function<void(bool active)> onInWindowFullscreenChanged;
    // Calls LiquidGlassCPP PlatformApp::setWindowFullscreen(bool) on Linux/Windows (or macOS in-window).
    std::function<void(bool fullscreen)> setWindowFullscreen;
    // Calls LiquidGlassCPP PlatformApp::isWindowFullscreen().
    std::function<bool()> isWindowFullscreen;
    // Called right as fullscreen begins entering (to disarm private lock timers & dismiss transient UI).
    std::function<void()> onWillEnterFullscreen;
    // Called when fullscreen restores the tab to its windowed viewport size.
    std::function<void()> onRestoreWindowedWebSize;
    // Called after fullscreen exit finishes completely.
    std::function<void()> onDidFinishExit;
    // Fallback menu callback on Linux/Windows for the HTML5 <video> "..." More Options button.
    std::function<void(double rate, bool showStats, float webX, float webY)> onShowVideoMenuFallback;
    // Called when user requests exit (e.g. clicking the frosted tab placeholder).
    std::function<void()> onRequestExitFullscreen;
};

class FullscreenHost {
public:
    explicit FullscreenHost(FullscreenHostCallbacks callbacks);
    ~FullscreenHost();

    FullscreenHost(const FullscreenHost&) = delete;
    FullscreenHost& operator=(const FullscreenHost&) = delete;

    void handleNativeVideoEvent(uint64_t tabSlotId, WebTab* tab, const NativeVideoEvent& ev);
    void handleFullscreenModeChange(uint64_t tabSlotId, WebTab* tab, bool fullscreen);

    // Triggered by Esc / F11 / Ctrl+Cmd+F from the browser window while fullscreen.
    void requestUserExit(WebTab* tab);

    // Keep state consistent when tabs switch, close, or the owning browser window resizes.
    void onActiveTabChanged(uint64_t activeSlotId);
    void onTabClosing(uint64_t closingSlotId);
    void onBrowserWindowResized();

    // Immediate teardown when the owning browser window closes.
    void cancelImmediately();

    bool isFullscreenActive() const;
    bool hasActiveSession() const;
    bool isDedicatedSpaceFullscreen() const;
    uint64_t fullscreenTabSlotId() const;

    // Shows Playback Speed + Media Statistics menu for the Liquid Glass <video> HUD.
    void showVideoPlayerMenu(WebTab* tab, double rate, bool showStats, float webX, float webY);
    // Shows a native context menu inside the dedicated fullscreen window if active.
    bool showNativeContextMenu(const std::vector<FullscreenMenuItem>& items, float webX, float webY,
                               std::function<void(int)> onAction);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace safarium
