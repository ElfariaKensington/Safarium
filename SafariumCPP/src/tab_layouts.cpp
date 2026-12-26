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
                    syncSettingsWindowHeight();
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

    // Paint all five miniatures in the same passes. The glass samples the
    // completed artwork, then the address pills sample the finished toolbars.
    struct Preview {
        Rect card;
        const char* name;
        bool selected, pressed, refractive;
        int layout;
        Rect box() const { return {card.x, card.y, card.w, 62.f}; }
        Rect window() const { return {card.x + 7.f, card.y + 9.f, card.w - 14.f, 46.f}; }
    };
    Preview previews[5];
    for (int i = 0; i < 3; ++i)
        previews[i] = {layoutCardRect(sh, i), names[i], sd.tabLayout == layouts[i],
                       settingsUI_.tabCardPressed == i, sd.refractiveGlassToolbar, i};
    for (int i = 0; i < 2; ++i)
        previews[3+i] = {glassCardRect(sh, i), glassNames[i], (i == 1) == sd.refractiveGlassToolbar,
                         settingsUI_.glassCardPressed == i, i == 1, 1};

    const auto paper = Vec4::hex(c.darkMode ? 0x252529 : 0xffffff);
    const auto ink = toolbarInk(c, .22f);
    for (const auto& p : previews) {
        const auto box = p.box(), win = p.window();
        fill(box, 10.f, Vec4::hex(c.darkMode ? 0x293055 : 0x8197cf));
        fill({box.x, box.y+28, box.w, 34}, 10, Vec4::hex(c.darkMode ? 0x5c416d : 0xf2ac94));
        fill(win, 6, paper, Vec4::hex(0, .16f), .5f);
        const float left = win.x + (p.layout == 2 ? 21 : 0);
        const float top = win.y + (p.layout == 0 ? 24 : 16);
        if (p.layout == 0) {
            fill({left, top-8, win.w, 8}, 0, toolbarInk(c, .09f));
            fill({left+2, top-7, 24, 6}, 3, paper);
            fill({left+49, top-6, 1, 4}, 0, ink);
        } else if (p.layout == 2) {
            fill({win.x, win.y, 20, win.h}, 6, toolbarInk(c, .10f));
            for (int row = 0; row < 3; ++row)
                fill({win.x+3, win.y+16+row*9, 14, 6}, 3, row == 0 ? tc.accentBlue : ink);
        }
        const Rect hero{left, p.refractive ? win.y : top, win.right()-left, win.bottom()-12-(p.refractive ? win.y : top)};
        fill(hero, p.refractive ? 5 : 0, Vec4::hex(0x2389d5));
        fill({hero.right()-26, hero.y, 26, hero.h}, p.refractive ? 5 : 0, Vec4::hex(0xf47654));
        fill({hero.right()-20, hero.y+2, 9, 9}, 4.5f, Vec4::hex(0xffdd7a));
        fill({left+5, win.bottom()-9, 24, 2}, 1, ink);
        fill({left+5, win.bottom()-5, 16, 1.5f}, .75f, ink);
    }
    ElementContext glassContext = c;
    if (sd.disableToolbarGlassHDR) {
        glassContext.hdrMaxHeadroom = glassContext.displayHeadroom = 1.f;
        glassContext.hdrRestingExposure = 1.f;
        glassContext.hdrRestingSheenOpacity = glassContext.hdrRestingRimStrength = 0.f;
    }
    {
        DrawList::ScopedOverlayGroup group(dl, DrawList::OverlayLayer::Panel);
        for (const auto& p : previews) {
            if (!p.refractive) continue;
            const auto win = p.window();
            const float rail = p.layout == 2 ? 21.f : 0.f;
            const Rect bar{win.x + rail, win.y, win.w - rail, 16};
            auto surface = makeGlassCmd(glassContext, bar, 5, GlassVariant::Regular);
            surface.blurMix = clampf(sd.refractiveGlassFrost / 24.f * c.optBlur, 0, 1);
            surface.refractionHeight = 3.f * c.optBevel;
            surface.refractionAmount = 3.f * c.optRefract;
            surface.shadowAlpha = 0;
            surface.fillColor = Vec4::hex(c.darkMode ? 0x19191d : 0xffffff, .16f);
            dl.glassOverlay.push_back(surface);
        }
        dl.beginOverlayGroup();
        for (const auto& p : previews) {
            const auto box = p.box(), win = p.window();
            const bool hover = p.card.contains(c.mouse);
            const Rect pill{win.x+25, win.y+4, win.w-32, 8};
            auto lens = makeTabGlassCmd(p.refractive ? glassContext : c, pill, 1.f);
            lens.shapes[0].radius = 4;
            lens.shadowBlur = 2;
            lens.shadowOffsetY = 1;
            lens.refractionHeight = 2;
            lens.refractionAmount = 2 * c.optRefract;
            lens.hoverAmount = hover ? 1 : 0;
            lens.pressAmount = hover && p.pressed ? 1 : 0;
            dl.glassOverlay.push_back(lens);
            constexpr unsigned dots[] = {0xff6058, 0xffbd44, 0x28c840};
            for (int d = 0; d < 3; ++d)
                fill({win.x+3+d*5.5f, win.y+6, 4, 4}, 2, Vec4::hex(dots[d]));
            if (hover && p.pressed) fill(box, 10, Vec4::hex(0, .12f));
            fill(box, 10, {}, p.selected ? tc.accentBlue : tc.separator, p.selected ? 2.5f : .75f);
            putTextCmd(c, dl, p.name, box.center().x, box.bottom()+13, 12,
                       p.selected ? FontWeight::Semibold : FontWeight::Regular,
                       p.selected ? tc.textPrimary : tc.textSecondary, 1, 2);
        }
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
