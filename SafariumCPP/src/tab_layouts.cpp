#include "safarium_app.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace safarium {
using namespace lg;
namespace {
constexpr const char* layouts[] = {"separate", "compact", "vertical"};
constexpr const char* names[] = {"Separate", "Compact", "Vertical"};
constexpr const char* glassNames[] = {"Default", "Liquid Glass"};
constexpr float settingsLabelX = 336.f;
constexpr float settingsControlX = settingsLabelX + 12.f;

Rect layoutCardRect(Rect sheet, int index) {
    return {sheet.x + settingsControlX + float(index) * 102.f, sheet.y + 186.f, 88.f, 82.f};
}
Rect glassCardRect(Rect sheet, int index) {
    return {sheet.x + settingsControlX + float(index) * 102.f, sheet.y + 280.f, 88.f, 82.f};
}
} // namespace

void SafariumApp::configureTabLayouts() {
    auto& prefs = settingsStore_.data();
    bar_.tabLayout = prefs.tabLayout;
    bar_.cmdNumberSwitch = prefs.cmdNumberSwitch;
    bar_.alwaysShowTabTitles = prefs.alwaysShowTabTitles;
    bar_.separateTabRect = [this](int index) { return separateStrip_.tabRect(index); };
    verticalRail_.tabIdentity = [this](int index) {
        return index >= 0 && index < int(webTabs_.size()) ? webTabs_[index].slotId : uint64_t{};
    };
    separateStrip_.refractiveGlass = prefs.refractiveGlassToolbar;
    int i = 0;
    for (auto title : {"Automatically", "Always", "Never"}) openPagesPopup_.addItem(title, ++i);
    i = 0;
    for (auto title : {"Manually", "After one day", "After one week", "After one month"}) autoClosePopup_.addItem(title, ++i);
    for (auto popup : {&openPagesPopup_, &autoClosePopup_}) {
        configureSettingsPopup(*popup);
    }
    openPagesPopup_.onChange = [this](int choice) {
        settingsStore_.data().openPagesInTabs = choice - 1;
        settingsStore_.save();
    };
    autoClosePopup_.onChange = [this](int choice) {
        settingsStore_.data().autoCloseTabs = choice - 1;
        settingsStore_.save();
    };
}

void SafariumApp::pruneInactiveTabs(double now) {
    const auto age = settingsStore_.data().autoCloseSeconds();
    if (!age || bar_.tabs.size() < 2) return;
    for (int i = int(webTabs_.size()) - 1; i >= 0 && bar_.tabs.size() > 1; --i) {
        if (i != bar_.selected && now - webTabs_[i].lastActive >= age) closeTab(i);
    }
}

void SafariumApp::syncTabLayout() {
    const auto& prefs = settingsStore_.data();
    const double now = notificationTime();
    if (now >= nextPrune_ || closeTabsPref_ != prefs.autoCloseTabs) {
        nextPrune_ = now + 300;
        closeTabsPref_ = prefs.autoCloseTabs;
        pruneInactiveTabs(now);
    }
    const bool materialChanged = separateStrip_.refractiveGlass != prefs.refractiveGlassToolbar;
    separateStrip_.refractiveGlass = prefs.refractiveGlassToolbar;
    const bool visible = !webFullscreen_ && (bar_.tabs.size() > 1 || (!bar_.tabs.empty() && bar_.tabs.front().pinned));
    float strip = visible && prefs.tabLayout == "separate" ? SeparateStrip::kHeight : 0;
    float rail = visible && prefs.tabLayout == "vertical" ? VerticalRail::width : 0;
    syncActiveLoadingProgress();
    bar_.cmdNumberSwitch = prefs.cmdNumberSwitch;
    bar_.alwaysShowTabTitles = prefs.alwaysShowTabTitles;
    if (!materialChanged && stripHeight_ == strip && railWidth_ == rail && bar_.tabLayout == prefs.tabLayout &&
        bar_.favoritesBarVisible == prefs.showFavoritesBar) return;
    stripHeight_ = strip;
    railWidth_ = rail;
    bar_.tabLayout = prefs.tabLayout;
    bar_.dismissTabPreview();
    favoritesMenu_.close();
    bar_.layout(vpW_, vpH_);
    resizeWebTabs();
}

void SafariumApp::layoutAlternateTabs() {
    float left = currentSidebarVisibleW();
    separateStrip_.layout(stripHeight_ ? Rect{left, Metrics::kToolbarHeight, vpW_ - left, stripHeight_} : Rect{}, bar_);
    verticalRail_.layout(railWidth_ ? Rect{left, 0, railWidth_, vpH_} : Rect{}, bar_);
}

float SafariumApp::tabsSettingsContentHeight() const {
    return settingsStore_.data().refractiveGlassToolbar ? 580.f : 522.f;
}

bool SafariumApp::tabSettingsInput(const InputEvent& ev, const ElementContext& ctx, Rect sh) {
    const float maxTabPopupW = std::max(120.f, sh.w - settingsControlX - 28.f);
    openPagesPopup_.frame = {sh.x + settingsControlX, sh.y + 116.f, settingsPopupContentWidth(openPagesPopup_, rendererRef_, 80.f, maxTabPopupW), 24.f};
    autoClosePopup_.frame = {sh.x + settingsControlX, sh.y + 150.f, settingsPopupContentWidth(autoClosePopup_, rendererRef_, 80.f, maxTabPopupW), 24.f};
    if (openPagesPopup_.isOpen()) { openPagesPopup_.input(ev, ctx); return true; }
    if (autoClosePopup_.isOpen()) { autoClosePopup_.input(ev, ctx); return true; }
    if (openPagesPopup_.input(ev, ctx) || autoClosePopup_.input(ev, ctx)) return true;

    auto& sd = settingsStore_.data();
    const Vec2 pt{ev.x, ev.y};

    if (ev.type == InputEvent::Cancel || ev.type == InputEvent::FocusLost) {
        settingsUI_.tabCardPressed = -1;
        settingsUI_.glassCardPressed = -1;
        settingsUI_.frostDragging = false;
    }

    auto wakeToolbarWindows = [this]() {
        syncTabLayout();
        wakeDisplay();
        if (profile_) {
            for (auto* w : profile_->browserWindows) {
                if (w) {
                    w->syncTabLayout();
                    w->wakeDisplay();
                }
            }
            if (auto sw = profile_->settingsWindow.lock()) sw->wakeDisplay();
        }
    };

    // Glass frost slider drag (using LiquidGlassCPP sliderNormFromX + LensKnob animation)
    auto updateFrost = [&](float mouseX) {
        const Rect sr = settingsUI_.frostSliderRect;
        if (sr.w <= 1.f) return;
        float t = sliderValueFromX(sr, mouseX);
        float val = std::round(t * 24.f);
        if (sd.refractiveGlassFrost != val) {
            sd.refractiveGlassFrost = val;
            settingsStore_.save();
            wakeToolbarWindows();
        }
    };
    if (settingsUI_.frostDragging) {
        if (ev.type == InputEvent::MouseMove) { updateFrost(pt.x); return true; }
        if (ev.type == InputEvent::MouseUp) { updateFrost(pt.x); settingsUI_.frostDragging = false; return true; }
    }
    if (sd.refractiveGlassToolbar && ev.type == InputEvent::MouseDown &&
        settingsUI_.frostSliderRect.w > 0 && settingsUI_.frostSliderRect.inset(-6.f, -8.f).contains(pt)) {
        settingsUI_.frostDragging = true;
        updateFrost(pt.x);
        return true;
    }

    // Stateful animated checkboxes (MouseDown capture -> MouseUp commit inside)
    if (sd.refractiveGlassToolbar) {
        settingsUI_.disableHDRCheck.onChange = [this, wakeToolbarWindows](bool v) {
            settingsStore_.data().disableToolbarGlassHDR = v;
            settingsStore_.save();
            wakeToolbarWindows();
        };
        if (settingsUI_.disableHDRCheck.input(ev)) return true;
    }
    settingsUI_.alwaysShowTitlesCheck.onChange = [this, wakeToolbarWindows](bool v) {
        settingsStore_.data().alwaysShowTabTitles = v;
        settingsStore_.save();
        wakeToolbarWindows();
    };
    settingsUI_.activateNewTabsCheck.onChange = [this](bool v) {
        settingsStore_.data().activateNewTabs = v;
        settingsStore_.save();
    };
    settingsUI_.cmdNumberSwitchCheck.onChange = [this, wakeToolbarWindows](bool v) {
        settingsStore_.data().cmdNumberSwitch = v;
        settingsStore_.save();
        wakeToolbarWindows();
    };
    if (settingsUI_.alwaysShowTitlesCheck.input(ev)) return true;
    if (settingsUI_.activateNewTabsCheck.input(ev)) return true;
    if (settingsUI_.cmdNumberSwitchCheck.input(ev)) return true;

    // Tab layout & Toolbar glass cards: capture on MouseDown, commit on MouseUp inside
    if (settingsUI_.tabCardPressed >= 0) {
        if (ev.type == InputEvent::MouseMove) return true;
        if (ev.type == InputEvent::MouseUp) {
            int idx = settingsUI_.tabCardPressed;
            settingsUI_.tabCardPressed = -1;
            if (idx >= 0 && idx < 3 && layoutCardRect(sh, idx).contains(pt)) {
                sd.tabLayout = layouts[idx];
                settingsStore_.save();
                wakeToolbarWindows();
            }
            return true;
        }
    }
    if (settingsUI_.glassCardPressed >= 0) {
        if (ev.type == InputEvent::MouseMove) return true;
        if (ev.type == InputEvent::MouseUp) {
            int idx = settingsUI_.glassCardPressed;
            settingsUI_.glassCardPressed = -1;
            if (idx >= 0 && idx < 2 && glassCardRect(sh, idx).contains(pt)) {
                bool enableGlass = (idx == 1);
                if (sd.refractiveGlassToolbar != enableGlass) {
                    sd.refractiveGlassToolbar = enableGlass;
                    settingsStore_.save();
                    wakeToolbarWindows();
                    displayedSettingsPane_ = -1;
                    syncSettingsWindowPane();
                }
            }
            return true;
        }
    }

    if (ev.type == InputEvent::MouseDown) {
        for (int i = 0; i < 3; ++i) {
            if (layoutCardRect(sh, i).contains(pt)) {
                settingsUI_.tabCardPressed = i;
                return true;
            }
        }
        for (int i = 0; i < 2; ++i) {
            if (glassCardRect(sh, i).contains(pt)) {
                settingsUI_.glassCardPressed = i;
                return true;
            }
        }
    }
    return false;
}

void SafariumApp::drawTabSettings(const ElementContext& c, DrawList& dl, const ThemeColors& tc, Rect sh) {
    auto& sd = settingsStore_.data();
    auto label = [&](float y, const std::string& text) {
        putTextCmd(c, dl, text, sh.x + settingsLabelX, sh.y + y, 13.f, FontWeight::Regular, tc.textPrimary, 2, 2);
    };
    auto fill = [&](Rect r, float radius, Vec4 color, Vec4 border = {}, float stroke = 0.f, Vec4 clip = {}) {
        dl.uiOverlayRects.push_back(makeRectCmd(c, r, radius, color, border, stroke, {}, 0, 0, clip));
    };

    label(128.f, "Open pages in tabs instead of windows:");
    label(162.f, "Automatically close tabs:");
    label(218.f, "Tab layout:");
    label(312.f, "Toolbar glass:");

    // 1. Tab layout 3 preview cards (Separate / Compact / Vertical)
    for (int i = 0; i < 3; ++i) {
        Rect card = layoutCardRect(sh, i);
        Rect box{card.x, card.y, card.w, 62.f};
        bool active = sd.tabLayout == layouts[i];
        bool pressed = settingsUI_.tabCardPressed == i && card.contains(c.mouse);
        Vec4 borderCol = active ? tc.accentBlue : Vec4::rgba(tc.separator.x, tc.separator.y, tc.separator.z, .65f);
        float borderW = active ? 2.5f : .75f;

        // Miniature wallpaper gradient backdrop
        const Vec4 cardClip{box.x + 1.f, box.y + 1.f, box.w - 2.f, box.h - 2.f};
        fill(box, 10.f, Vec4::hex(0x405c8f));
        fill({box.x, box.y + 30.f, box.w, 32.f}, 9.f, Vec4::hex(0xad8070, .92f), {}, 0.f, cardClip);
        // Miniature Safari window (clamped cleanly inside card bounds)
        Rect mini{box.x + 7.f, box.y + 10.f, box.w - 11.f, box.h - 11.f};
        fill(mini, 6.f, Vec4::hex(0xf5f5f5, .96f), {}, 0.f, cardClip);
        const unsigned int dots[] = {0xff6058, 0xffbd44, 0x28c840};
        for (int d = 0; d < 3; ++d) fill({mini.x + 5.f + float(d) * 6.5f, mini.y + 7.f, 4.f, 4.f}, 2.f, Vec4::hex(dots[d], .9f), {}, 0.f, cardClip);

        if (i == 0) {
            // Separate: address pill + tab strip + page area
            fill({mini.center().x - 13.f, mini.y + 5.f, 36.f, 7.f}, 3.5f, Vec4::hex(0xffffff), Vec4::rgba(0, 0, 0, .14f), .5f, cardClip);
            fill({mini.x, mini.y + 16.f, mini.w, 8.f}, 0.f, Vec4::rgba(0, 0, 0, .06f), {}, 0.f, cardClip);
            fill({mini.x, mini.y + 24.f, mini.w, mini.h - 24.f}, 0.f, Vec4::hex(0xffffff), {}, 0.f, cardClip);
        } else if (i == 1) {
            // Compact: single pill + page area
            fill({mini.center().x - 15.f, mini.y + 5.f, 42.f, 8.f}, 3.5f, Vec4::hex(0xffffff), Vec4::rgba(0, 0, 0, .14f), .5f, cardClip);
            fill({mini.x, mini.y + 18.f, mini.w, mini.h - 18.f}, 0.f, Vec4::hex(0xffffff), {}, 0.f, cardClip);
        } else {
            // Vertical: left sidebar + pill + page area
            fill({mini.x, mini.y, 24.f, mini.h}, 4.f, Vec4::hex(0xe6e6e6), {}, 0.f, cardClip);
            for (int d = 0; d < 3; ++d) fill({mini.x + 5.f + float(d) * 6.5f, mini.y + 7.f, 4.f, 4.f}, 2.f, Vec4::hex(dots[d], .9f), {}, 0.f, cardClip);
            fill({mini.x + 30.f, mini.y + 5.f, mini.w - 36.f, 7.f}, 3.5f, Vec4::hex(0xffffff), Vec4::rgba(0, 0, 0, .14f), .5f, cardClip);
            fill({mini.x + 24.f, mini.y + 16.f, mini.w - 24.f, mini.h - 16.f}, 0.f, Vec4::hex(0xffffff), {}, 0.f, cardClip);
        }
        if (pressed) fill(box, 10.f, Vec4::rgba(0, 0, 0, .12f));
        fill(box, 10.f, {}, borderCol, borderW);

        putTextCmd(c, dl, names[i], card.center().x, box.bottom() + 13.f, 12.f,
                   active ? FontWeight::Semibold : FontWeight::Regular,
                   active ? tc.textPrimary : tc.textSecondary, 1, 2);
    }

    // 2. Toolbar glass 2 preview cards (Default / Liquid Glass — exact Swift lines 3256-3410)
    for (int i = 0; i < 2; ++i) {
        Rect card = glassCardRect(sh, i);
        Rect box{card.x, card.y, card.w, 62.f};
        bool active = (i == 1) == sd.refractiveGlassToolbar;
        bool pressed = settingsUI_.glassCardPressed == i && card.contains(c.mouse);
        Vec4 borderCol = active ? tc.accentBlue : Vec4::rgba(tc.separator.x, tc.separator.y, tc.separator.z, .65f);
        float borderW = active ? 2.5f : .75f;

        const Vec4 cardClip{box.x + 1.f, box.y + 1.f, box.w - 2.f, box.h - 2.f};
        fill(box, 10.f, Vec4::hex(0x405c8f));
        fill({box.x, box.y + 30.f, box.w, 32.f}, 9.f, Vec4::hex(0xad8070, .92f), {}, 0.f, cardClip);
        Rect mini{box.x + 7.f, box.y + 10.f, box.w - 11.f, box.h - 11.f};
        fill(mini, 6.f, Vec4::hex(0xf5f5f5, .96f), {}, 0.f, cardClip);
        const unsigned int dots[] = {0xff6058, 0xffbd44, 0x28c840};

        if (i == 0) {
            // Default opaque toolbar separated by hairline from colorful hero
            fill({mini.x, mini.y + 18.f, mini.w, 1.f}, 0.f, Vec4::rgba(0, 0, 0, .12f), {}, 0.f, cardClip);
            fill({mini.x, mini.y + 19.f, mini.w, 20.f}, 0.f, Vec4::hex(0x389edb), {}, 0.f, cardClip);
            fill({mini.x + mini.w * .55f, mini.y + 19.f, mini.w * .45f, 20.f}, 0.f, Vec4::hex(0xeb7047, .85f), {}, 0.f, cardClip);
            fill({mini.x, mini.y + 39.f, mini.w, mini.h - 39.f}, 0.f, Vec4::hex(0xffffff), {}, 0.f, cardClip);
            for (int d = 0; d < 3; ++d) fill({mini.x + 5.f + float(d) * 6.5f, mini.y + 7.f, 4.f, 4.f}, 2.f, Vec4::hex(dots[d], .9f), {}, 0.f, cardClip);
            fill({mini.center().x - 15.f, mini.y + 5.f, 42.f, 8.f}, 3.5f, Vec4::hex(0xffffff), Vec4::rgba(0, 0, 0, .14f), .5f, cardClip);
        } else {
            // Liquid Glass: full-bleed vibrant hero behind translucent frosted glass toolbar
            fill({mini.x, mini.y, mini.w, 34.f}, 5.f, Vec4::hex(0x2994e0), {}, 0.f, cardClip);
            fill({mini.x + mini.w * .52f, mini.y, mini.w * .48f, 34.f}, 5.f, Vec4::hex(0xf06b42, .88f), {}, 0.f, cardClip);
            fill({mini.right() - 24.f, mini.y + 6.f, 14.f, 14.f}, 7.f, Vec4::hex(0xffdb6b, .92f), {}, 0.f, cardClip);
            fill({mini.x + 10.f, mini.y + 14.f, 36.f, 4.f}, 2.f, Vec4::rgba(.06f, .08f, .16f, .55f), {}, 0.f, cardClip);
            fill({mini.x, mini.y + 34.f, mini.w, mini.h - 34.f}, 0.f, Vec4::hex(0xffffff), {}, 0.f, cardClip);
            // Translucent glass toolbar overlay + specular top rim
            fill({mini.x + 1.f, mini.y + 1.f, mini.w - 2.f, 18.f}, 5.f, Vec4::rgba(1, 1, 1, .34f), Vec4::rgba(1, 1, 1, .65f), .6f, cardClip);
            for (int d = 0; d < 3; ++d) fill({mini.x + 5.f + float(d) * 6.5f, mini.y + 7.f, 4.f, 4.f}, 2.f, Vec4::hex(dots[d], .9f), {}, 0.f, cardClip);
            fill({mini.center().x - 15.f, mini.y + 5.f, 42.f, 8.f}, 3.5f, Vec4::rgba(1, 1, 1, .36f), Vec4::rgba(1, 1, 1, .75f), .6f, cardClip);
        }
        if (pressed) fill(box, 10.f, Vec4::rgba(0, 0, 0, .12f));
        fill(box, 10.f, {}, borderCol, borderW);

        putTextCmd(c, dl, glassNames[i], card.center().x, box.bottom() + 13.f, 12.f,
                   active ? FontWeight::Semibold : FontWeight::Regular,
                   active ? tc.textPrimary : tc.textSecondary, 1, 2);
    }

    float y = 372.f;

    // 3. Conditional Glass frost LensSlider & Disable HDR checkbox (when Liquid Glass is selected)
    settingsUI_.frostSliderRect = {};
    settingsUI_.disableHDRCheck.frame = {};
    if (sd.refractiveGlassToolbar) {
        label(y + 11.f, "Glass frost:");
        Rect trackR{sh.x + settingsControlX, sh.y + y + 8.5f, 180.f, 5.f};
        settingsUI_.frostSliderRect = trackR;
        const float frac = clampf(sd.refractiveGlassFrost / 24.f, 0.f, 1.f);
        // The idle thumb and the pressed glass lens crossfade on separate layers.
        const auto rectStart = dl.uiOverlayRects.size();
        const auto lensStart = dl.glassOverlay.size();
        drawLensSlider(c, dl, tc, trackR, frac, settingsUI_.frostLensAnim.value, 0, false, {}, /*overlay=*/true);
        for (auto i = rectStart; i < dl.uiOverlayRects.size(); ++i) {
            dl.uiOverlayRects[i].shadowColor = {};
            dl.uiOverlayRects[i].shadowBlur = 0.f;
        }
        for (auto i = lensStart; i < dl.glassOverlay.size(); ++i)
            dl.glassOverlay[i].shadowAlpha = 0.f;
        char frostBuf[24];
        std::snprintf(frostBuf, sizeof(frostBuf), "%.0f pt", std::round(sd.refractiveGlassFrost));
        putTextCmd(c, dl, frostBuf, trackR.right() + 10.f, trackR.center().y, 11.5f, FontWeight::Medium, tc.textSecondary, 0, 2);
        y += 28.f;

        settingsUI_.disableHDRCheck.overlay = true;
        settingsUI_.disableHDRCheck.config.animate = !prefersReducedMotion();
        settingsUI_.disableHDRCheck.label = "Disable HDR on toolbar glass";
        settingsUI_.disableHDRCheck.frame = {sh.x + settingsControlX, sh.y + y, sh.w - settingsControlX - 24.f, 20.f};
        settingsUI_.disableHDRCheck.setChecked(sd.disableToolbarGlassHDR, false);
        settingsUI_.disableHDRCheck.draw(c, dl);
        y += 29.f;
    }

    // 4. Always show website titles + Navigation checkboxes (animated lg::Checkbox!)
    const float checkW = sh.w - settingsControlX - 24.f;
    settingsUI_.alwaysShowTitlesCheck.overlay = true;
    settingsUI_.alwaysShowTitlesCheck.config.animate = !prefersReducedMotion();
    settingsUI_.alwaysShowTitlesCheck.label = "Always show website titles in tabs";
    settingsUI_.alwaysShowTitlesCheck.frame = {sh.x + settingsControlX, sh.y + y, checkW, 20.f};
    settingsUI_.alwaysShowTitlesCheck.setChecked(sd.alwaysShowTabTitles, false);
    settingsUI_.alwaysShowTitlesCheck.draw(c, dl);
    y += 36.f;

    label(y + 10.f, "Navigation:");
    settingsUI_.activateNewTabsCheck.overlay = true;
    settingsUI_.activateNewTabsCheck.config.animate = !prefersReducedMotion();
    settingsUI_.activateNewTabsCheck.label = "When a new tab or window opens, make it active";
    settingsUI_.activateNewTabsCheck.frame = {sh.x + settingsControlX, sh.y + y, checkW, 20.f};
    settingsUI_.activateNewTabsCheck.setChecked(sd.activateNewTabs, false);
    settingsUI_.activateNewTabsCheck.draw(c, dl);
    y += 27.f;

    settingsUI_.cmdNumberSwitchCheck.overlay = true;
    settingsUI_.cmdNumberSwitchCheck.config.animate = !prefersReducedMotion();
#ifdef __APPLE__
    settingsUI_.cmdNumberSwitchCheck.label = "Use ⌘-1 through ⌘-9 to switch tabs";
#else
    settingsUI_.cmdNumberSwitchCheck.label = "Use Ctrl+1 through Ctrl+9 to switch tabs";
#endif
    settingsUI_.cmdNumberSwitchCheck.frame = {sh.x + settingsControlX, sh.y + y, checkW, 20.f};
    settingsUI_.cmdNumberSwitchCheck.setChecked(sd.cmdNumberSwitch, false);
    settingsUI_.cmdNumberSwitchCheck.draw(c, dl);
    y += 34.f;

    // 5. Classic right-aligned Safari shortcut legend (exact Swift wording lines 898-903)
    struct Shortcut { const char* mac; const char* other; const char* description; };
    constexpr Shortcut shortcuts[] = {
        {"⌘-click:", "Ctrl+click:", "Opens a link in a new tab."},
        {"⌘-Shift-click:", "Ctrl+Shift+click:", "Opens a link in a new tab, and makes it the active tab."},
        {"⌘-Option-click:", "Ctrl+Alt+click:", "Opens a link in a new window."},
        {"⌘-Option-Shift-click:", "Ctrl+Alt+Shift+click:", "Opens a link in a new window, and makes it the active window."}
    };
    float shortcutY = sh.y + y;
    for (const auto& shortcut : shortcuts) {
#ifdef __APPLE__
        const char* key = shortcut.mac;
#else
        const char* key = shortcut.other;
#endif
        putTextCmd(c, dl, key, sh.x + settingsLabelX, shortcutY, 11.5f, FontWeight::Regular, tc.textSecondary, 2, 2);
        putTextCmd(c, dl, shortcut.description, sh.x + settingsControlX, shortcutY, 11.5f, FontWeight::Regular, tc.textSecondary, 0, 2);
        shortcutY += 20.f;
    }

    openPagesPopup_.setValue(sd.openPagesInTabs + 1);
    autoClosePopup_.setValue(sd.autoCloseTabs + 1);
    const float maxTabPopupW = std::max(120.f, sh.w - settingsControlX - 28.f);
    openPagesPopup_.frame = {sh.x + settingsControlX, sh.y + 116.f, settingsPopupContentWidth(openPagesPopup_, rendererRef_, 80.f, maxTabPopupW), 24.f};
    autoClosePopup_.frame = {sh.x + settingsControlX, sh.y + 150.f, settingsPopupContentWidth(autoClosePopup_, rendererRef_, 80.f, maxTabPopupW), 24.f};
    if (openPagesPopup_.isOpen()) {
        autoClosePopup_.draw(c, dl, rendererRef_);
        openPagesPopup_.draw(c, dl, rendererRef_);
    } else {
        openPagesPopup_.draw(c, dl, rendererRef_);
        autoClosePopup_.draw(c, dl, rendererRef_);
    }
}
} // namespace safarium
