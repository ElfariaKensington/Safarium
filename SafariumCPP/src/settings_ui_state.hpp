#pragma once
#include "elements.hpp"
#include "browser_alert.hpp"
#include "toolbar_menu_style.hpp"
#include <string>
#include <unordered_map>

namespace safarium {

inline void configureSettingsPopup(lg::PopUpButton& popup) {
    popup.overlay = true;
    popup.config.cornerRadius = -1.f;
    popup.config.fontWeight = lg::FontWeight::Regular;
    popup.glassStyle.reset();
}

inline float settingsPopupContentWidth(const lg::PopUpButton& popup, lg::Renderer* renderer,
                                       float minW = 68.f, float maxW = 360.f) {
    const float fontSize = popup.config.fontSize > 0.f ? popup.config.fontSize : 13.f;
    const lg::FontWeight weight = popup.config.fontWeight;
    const float padX = popup.config.padX > 0.f ? popup.config.padX : 10.f;
    auto measure = [&](const std::string& s) -> float {
        if (s.empty()) return 0.f;
        return renderer ? renderer->measureTextWidth(s, fontSize, weight)
                        : float(s.size()) * (fontSize * 0.56f);
    };
    float widest = 0.f;
    for (const auto& item : popup.contextMenu.items) {
        if (item.isSeparator()) continue;
        widest = std::max(widest, measure(item.label));
    }
    if (widest <= 0.f) widest = measure(popup.placeholder);
    const float hi = std::max(minW, maxW);
    return std::clamp(std::ceil(widest + padX * 2.f + 26.f), minW, hi);
}

inline void drawSettingsGlassPanel(const lg::ElementContext& ctx, lg::DrawList& out,
                                   lg::Rect frame, float radius = 14.f, bool hdrBrightness = false) {
    lg::ElementContext panelCtx = ctx;
    lg::GlassEffect panel;
    panel.overlay = true;
    panel.radius = radius;
    panel.style.variant = lg::GlassVariant::Regular;
    panel.style.effectIsInteractive = false;
    if (hdrBrightness && ctx.windowActive && ctx.displayHeadroom > 1.02f) {
        const float lin = std::min(ctx.displayHeadroom, ctx.darkMode ? 1.18f : 1.36f);
        const float enc = 1.055f * std::pow(lin, 1.f / 2.4f) - 0.055f;
        panelCtx.hdrMaxHeadroom = std::max(panelCtx.hdrMaxHeadroom, enc);
        panelCtx.hdrRestingExposure = lin;
        panelCtx.hdrRestingRimStrength = ctx.darkMode ? 0.24f : 0.20f;
        panelCtx.hdrRestingSheenOpacity = ctx.darkMode ? 0.045f : 0.45f;
        panel.style.hdrRestingExposure = lin;
        panel.style.hdrRestingRimStrength = panelCtx.hdrRestingRimStrength;
        panel.style.hdrRestingSheenOpacity = panelCtx.hdrRestingSheenOpacity;
    }
    panel.draw(panelCtx, out, frame);
}

// Shared settings and Privacy Report controls use the interactive LiquidGlassCPP surfaces.
struct SettingsUIState {
    // General pane (0)
    bool defaultBrowser = false;
    bool defaultBrowserPending = false;
    lg::GlassButton setDefaultBtn{};
    lg::GlassButton setHomepageBtn{};
    lg::PopUpButton removeHistoryPopup{};
    lg::PopUpButton removeDownloadsPopup{};
    lg::PopUpButton appIconPopup{};
    lg::PopUpButton appNamePopup{};
    lg::Checkbox openSafeFilesCheck{};

    // Search pane (1)
    lg::Checkbox samePrivateSearchCheck{};
    lg::Checkbox searchSuggestionsCheck{};
    lg::Checkbox showFavoritesInSearchCheck{};

    // Privacy pane (2)
    lg::Checkbox preventTrackingCheck{};
    lg::Checkbox stripParamsCheck{};
    lg::Checkbox trimReferrerCheck{};
    lg::Checkbox webrtcIPCheck{};
    lg::Checkbox touchIDCheck{};
    lg::GlassButton manageDataBtn{};
    lg::GlassButton clearAllDataBtn{};
    lg::GlassButton privacyReportBtn{};
    lg::GlassButton advancedJumpBtn{};

    // Websites pane (3)
    lg::GlassButton websiteRemoveBtn{};

    // Extensions pane (4) & Described Editor
    lg::GlassButton extUninstallBtn{};
    lg::GlassButton extClearStorageBtn{};
    lg::GlassButton extEditBtn{};
    lg::Checkbox extPrivateCheck{};
    std::unordered_map<std::string, float> extCheckAnim{};
    std::string extCheckPressedId{};
    lg::GlassButton describedDeleteBtn{};
    lg::GlassButton describedCancelBtn{};
    lg::GlassButton describedSaveBtn{};

    // Advanced pane (5)
    lg::Checkbox showFullAddrCheck{};
    lg::Checkbox minFontCheck{};
    lg::Checkbox tabHighlightsCheck{};
    lg::Checkbox advFingerprintCheck{};
    lg::Checkbox gpcCheck{};
    lg::Checkbox blockCookiesCheck{};
    lg::Checkbox showDevCheck{};
    lg::PopUpButton styleSheetPopup{};
    lg::PopUpButton defaultEncodingPopup{};
    lg::GlassButton proxiesBtn{};

    // Tabs pane (6)
    lg::Checkbox alwaysShowTitlesCheck{};
    lg::Checkbox activateNewTabsCheck{};
    lg::Checkbox cmdNumberSwitchCheck{};
    lg::Checkbox disableHDRCheck{};
    int tabCardPressed = -1;
    int glassCardPressed = -1;
    bool frostDragging = false;
    lg::Spring1D frostLensAnim{0.f, 0.22f, 0.80f};
    lg::Rect frostSliderRect{};

    // Security pane (7)
    lg::Checkbox warnFraudulentCheck{};
    lg::Checkbox enableJSCheck{};
    lg::Checkbox httpsOnlyCheck{};
    lg::Checkbox warnHTTPCheck{};

    // AutoFill pane (8)
    lg::Checkbox autofillPasswordsCheck{};
    lg::Checkbox autofillAddressesCheck{};
    lg::Checkbox autofillCardsCheck{};
    lg::GlassButton passwordsBtn{};

    // Developer pane (9)
    lg::Checkbox devAllowUnsignedCheck{};
    lg::Checkbox devSeparateDevToolsCheck{};
    lg::Checkbox devDisableCacheCheck{};
    lg::GlassButton devInspectBtn{};
    lg::GlassButton devRemoteDebugBtn{};

    // Shared Settings chrome
    lg::GlassButton helpBtn{};
    lg::GlassButton doneBtn{};
    BrowserAlert helpAlert{};

    // Privacy Report window
    lg::GlassButton reportSettingsBtn{};
    lg::GlassButton reportClearBtn{};
    bool reportClearFilterPressed = false;
    int reportSegmentPressed = -1;
    lg::Spring1D reportSegSpring{0.f, 0.26f, 0.84f};
    lg::Spring1D reportSegLift{0.f, 0.22f, 0.82f};
    bool reportSegDragging = false;
    float reportSegDragPos = 0.f;
    bool reportSegSnapped = false;

    bool initialized = false;
};

} // namespace safarium
