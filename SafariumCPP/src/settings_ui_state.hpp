#pragma once
#include "elements.hpp"
#include "browser_alert.hpp"
#include <string>
#include <unordered_map>

namespace safarium {

inline void configureGlassCapsuleButton(lg::GlassButton& btn, const std::string& title,
                                        bool emphasized = false, float height = 24.f) {
    btn.overlay = true;
    btn.interactiveMotion = true;
    btn.emphasized = emphasized;
    btn.config.label = title;
    btn.config.height = height;
    btn.config.glass.variant = emphasized ? lg::GlassVariant::Tinted : lg::GlassVariant::ControlPill;
    if (emphasized) {
        btn.config.glass.tintColor = lg::Vec4::hex(0x007aff);
        btn.config.labelColor = lg::Vec4::hex(0xffffff);
    }
}

inline void configureSettingsPopup(lg::PopUpButton& popup) {
    popup.overlay = true;
    popup.config.cornerRadius = -1.f;
    popup.glassStyle.reset();
}

inline void drawSettingsGlassPanel(const lg::ElementContext& ctx, lg::DrawList& out,
                                   lg::Rect frame, float radius = 14.f) {
    lg::GlassEffect panel;
    panel.overlay = true;
    panel.radius = radius;
    panel.style.variant = lg::GlassVariant::Regular;
    panel.style.effectIsInteractive = false;
    panel.draw(ctx, out, frame);
}

// Shared settings and Privacy Report controls use the interactive LiquidGlassCPP surfaces.
struct SettingsUIState {
    // General pane (0)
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

    bool initialized = false;
};

} // namespace safarium
