#include "safarium_app.hpp"
#ifdef __APPLE__
#include "external_open_mac.hpp"
#endif

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>

namespace safarium {
using namespace lg;
namespace {

constexpr const char* openOptions[] = {"Start Page", "Homepage", "Empty Page", "Same Page"};
constexpr const char* opensWithOptions[] = {
    "All windows from last session",
    "All non-private windows from last session",
    "A new window",
    "A new private window"
};
constexpr const char* removeHistoryOptions[] = {
    "After one day", "After one week", "After two weeks",
    "After one month", "After one year", "Manually"
};
constexpr const char* encodingOptions[] = {
    "Unicode (UTF-8)",
    "Western (ISO Latin 1)",
    "Western (Windows Latin 1)",
    "Central European (ISO Latin 2)",
    "Japanese (Shift JIS)"
};
constexpr float labelSpine = 336.f;

Rect formControl(Rect sheet, float y, float width, float height = 24.f) {
    const float x = sheet.x + labelSpine + 12.f;
    return {x, sheet.y + y, std::clamp(sheet.right() - x - 24.f, 0.f, width), height};
}

int downloadOption(const std::string& path) {
    if (path == "Ask" || path == "Ask for each download") return 3;
    const auto folder = std::filesystem::path(path).filename();
    if (folder == "Desktop") return 2;
    if (path.empty() || folder == "Downloads") return 1;
    return 4;
}

float btnWidth(Renderer* renderer, const std::string& label, float minW = 84.f) {
    if (!renderer) return std::max(minW, float(label.size()) * 7.5f + 26.f);
    return std::ceil(std::max(minW, renderer->measureTextWidth(label, 13.f, FontWeight::Regular) + 26.f));
}

void drawWrappedCaption(const ElementContext& ctx, DrawList& out, Renderer* renderer,
                        const ThemeColors& tc, float x, float startY, float maxW, const std::string& text) {
    if (maxW <= 0.f) return;
    if (!renderer) {
        putTextCmd(ctx, out, text, x, startY, 11.5f, FontWeight::Regular, tc.textSecondary, 0, 2,
                   {x, startY - 8.f, maxW, 16.f});
        return;
    }
    std::string rem = text;
    float y = startY;
    while (!rem.empty()) {
        size_t n = rem.size();
        while (n > 1 && renderer->measureTextWidth(rem.substr(0, n), 11.5f, FontWeight::Regular) > maxW) {
            auto sp = rem.rfind(' ', n - 1);
            if (sp == std::string::npos || sp == 0) break;
            n = sp;
        }
        putTextCmd(ctx, out, rem.substr(0, n), x, y, 11.5f, FontWeight::Regular, tc.textSecondary, 0, 2,
                   {x, y - 8.f, maxW, 16.f});
        rem.erase(0, std::min(rem.size(), n + (n < rem.size() && rem[n] == ' ' ? 1u : 0u)));
        y += 14.5f;
    }
}

void openSystemTarget(const char* macTarget, const char* linuxTarget) {
#if defined(__APPLE__)
    if (macTarget && *macTarget) {
        std::string cmd = std::string("open '") + macTarget + "' >/dev/null 2>&1 &";
        (void)std::system(cmd.c_str());
    }
#elif defined(_WIN32)
    (void)macTarget; (void)linuxTarget;
#else
    if (linuxTarget && *linuxTarget) {
        std::string cmd = std::string("xdg-open '") + linuxTarget + "' >/dev/null 2>&1 &";
        (void)std::system(cmd.c_str());
    }
#endif
}

const char* helpTopicForPane(int pane) {
    switch (pane) {
    case 0: return "General Settings";
    case 1: return "Search Settings";
    case 2: return "Privacy Settings";
    case 3: return "Websites Settings";
    case 4: return "Extensions Settings";
    case 5: return "Advanced Settings";
    case 6: return "Tabs Settings";
    case 7: return "Security Settings";
    case 8: return "AutoFill Settings";
    case 9: return "Developer Settings";
    default: return "Settings";
    }
}

} // namespace

void SafariumApp::openImportAccessSettings() {
    if (importNeedsAccess())
        openSystemTarget("x-apple.systempreferences:com.apple.preference.security?Privacy_AllFiles", nullptr);
}

void SafariumApp::configureSettingsForms() {
    for (auto* popup : {&settingsStartupPopup_, &settingsNewWinPopup_, &settingsNewTabPopup_,
                        &settingsDownloadsPopup_, &settingsSearchPopup_, &settingsPrivateSearchPopup_, &settingsUI_.suggestionLayoutPopup,
                        &settingsUI_.removeHistoryPopup, &settingsUI_.removeDownloadsPopup,
                        &settingsUI_.appNamePopup,
                        &settingsUI_.styleSheetPopup, &settingsUI_.defaultEncodingPopup,
                        &protectionLevel_, &minFont_, &trackingScope_}) {
        configureSettingsPopup(*popup);
    }

    for (int i = 0; i < int(std::size(opensWithOptions)); ++i)
        settingsStartupPopup_.addItem(opensWithOptions[i], i + 1);
    settingsStartupPopup_.onChange = [this](int id) {
        settingsStore_.data().opensWith = std::clamp(id - 1, 0, 3);
        settingsStore_.data().restoreSessionOnLaunch = (settingsStore_.data().opensWith == 0 || settingsStore_.data().opensWith == 1);
        settingsStore_.save();
    };

    for (int i = 0; i < int(std::size(openOptions)); ++i) {
        settingsNewWinPopup_.addItem(openOptions[i], i + 1);
        settingsNewTabPopup_.addItem(openOptions[i], i + 1);
    }
    settingsNewWinPopup_.onChange = [this](int id) {
        settingsStore_.data().newWindowsOpenWith = openOptions[id - 1];
        settingsStore_.save();
    };
    settingsNewTabPopup_.onChange = [this](int id) {
        settingsStore_.data().newTabsOpenWith = openOptions[id - 1];
        settingsStore_.save();
    };

    for (int i = 0; i < int(std::size(removeHistoryOptions)); ++i)
        settingsUI_.removeHistoryPopup.addItem(removeHistoryOptions[i], i + 1);
    settingsUI_.removeHistoryPopup.onChange = [this](int id) {
        settingsStore_.data().removeHistoryItems = std::clamp(id - 1, 0, 5);
        settingsStore_.save();
    };

    settingsDownloadsPopup_.addItem("Downloads", 1);
    settingsDownloadsPopup_.addItem("Desktop", 2);
    settingsDownloadsPopup_.addItem("Ask for each download", 3);
    settingsDownloadsPopup_.addItem("Other…", 4);
    settingsDownloadsPopup_.onCommit = [this](int id) {
        const auto saveLocation = [this](std::string path) {
            settingsStore_.data().downloadsLocation = std::move(path);
            settingsStore_.save();
            WebEngine::shared().setDownloadsDirectory(settingsStore_.data().downloadsLocation);
        };
        if (id == 4) {
            FileDialogOptions dialog;
            dialog.mode = FileDialogMode::OpenFolders;
            dialog.title = "Choose Download Folder";
            const auto& current = settingsStore_.data().downloadsLocation;
            if (downloadOption(current) != 3) dialog.initialDirectory = current;
            showFileDialog(std::move(dialog), [saveLocation](FileDialogResult result) {
                if (result.status == FileDialogStatus::Accepted && !result.paths.empty())
                    saveLocation(std::move(result.paths.front()));
            });
        } else {
            saveLocation(id == 3 ? "Ask for each download" :
                         safariumHomeDir() + (id == 2 ? "/Desktop" : "/Downloads"));
        }
    };

    settingsUI_.removeDownloadsPopup.addItem("After one day", 1);
    settingsUI_.removeDownloadsPopup.addItem("When " + settingsStore_.data().effectiveAppName() + " quits", 2);
    settingsUI_.removeDownloadsPopup.addItem("Upon successful download", 3);
    settingsUI_.removeDownloadsPopup.addItem("Manually", 4);
    settingsUI_.removeDownloadsPopup.onChange = [this](int id) {
        settingsStore_.data().removeDownloadItems = std::clamp(id - 1, 0, 3);
        settingsStore_.save();
    };

    settingsUI_.appNamePopup.addItem("Safarium", 1);
    settingsUI_.appNamePopup.addItem("Safari", 2);
    settingsUI_.appNamePopup.onChange = [this](int id) {
        settingsStore_.data().useSafariAppName = (id == 2);
        settingsStore_.save();
        applyAppAppearance();
        if (settingsUI_.removeDownloadsPopup.contextMenu.items.size() > 1) {
            settingsUI_.removeDownloadsPopup.contextMenu.items[1].label =
                "When " + settingsStore_.data().effectiveAppName() + " quits";
        }
    };

    for (const auto& engine : BrowserSettingsStore::searchEngines()) {
        const int id = static_cast<int>(engine.id) + 1;
        settingsSearchPopup_.addItem(engine.name, id);
        settingsPrivateSearchPopup_.addItem(engine.name, id);
    }
    settingsSearchPopup_.onChange = [this](int id) {
        settingsStore_.data().searchEngine = static_cast<SearchEngineId>(id - 1);
        settingsStore_.save();
    };
    settingsPrivateSearchPopup_.onChange = [this](int id) {
        settingsStore_.data().privateSearchEngine = static_cast<SearchEngineId>(id - 1);
        settingsStore_.save();
    };

    settingsUI_.suggestionLayoutPopup.addItem("Default", 1);
    settingsUI_.suggestionLayoutPopup.addItem("GoldenGate", 2);
    settingsUI_.suggestionLayoutPopup.onChange = [this](int id) {
        settingsStore_.data().goldenGateSuggestionLayout = id == 2;
        settingsStore_.save();
    };

    // Advanced popups: Style sheet & Default encoding
    settingsUI_.styleSheetPopup.addItem("None Selected", 1);
    settingsUI_.styleSheetPopup.addItem("Other…", 2);
    settingsUI_.styleSheetPopup.onCommit = [this](int id) {
        if (id == 1) {
            settingsStore_.data().customStyleSheetPath.clear();
            settingsStore_.save();
            return;
        }
        FileDialogOptions dialog;
        dialog.mode = FileDialogMode::OpenFiles;
        dialog.title = "Choose Custom Style Sheet (.css)";
        dialog.filters = {{"CSS Style Sheet", {"css"}}};
        showFileDialog(std::move(dialog), [this](FileDialogResult result) {
            if (result.status == FileDialogStatus::Accepted && !result.paths.empty()) {
                settingsStore_.data().customStyleSheetPath = std::move(result.paths.front());
                settingsStore_.save();
            }
        });
    };

    for (int i = 0; i < int(std::size(encodingOptions)); ++i)
        settingsUI_.defaultEncodingPopup.addItem(encodingOptions[i], i + 1);
    settingsUI_.defaultEncodingPopup.onChange = [this](int id) {
        settingsStore_.data().defaultEncoding = std::clamp(id - 1, 0, 4);
        settingsStore_.save();
    };

    settingsHomepage_.overlay = true;
    settingsHomepage_.placeholder = "https://example.com";
    settingsHomepage_.config.useGlassSurface = true;
    settingsHomepage_.config.cornerRadius = 13.f;
    settingsHomepage_.config.showFocusRing = false;
    settingsHomepage_.config.showClearButton = false;
    settingsHomepage_.onEndEditing = [this](const std::string& value) {
        auto& homepage = settingsStore_.data().homepage;
        if (homepage != value) {
            homepage = value;
            settingsStore_.save();
        }
    };
    settingsHomepage_.onSubmit = [this](const std::string&) { settingsHomepage_.blur(); };

    // Shared interactive glass capsule buttons.
    auto styleBtn = [](GlassButton& btn, const char* label, bool emphasized = false, float h = 24.f) {
        configureGlassCapsuleButton(btn, label, emphasized, h);
    };
    styleBtn(settingsUI_.setDefaultBtn, "Set Default…");
    settingsUI_.setDefaultBtn.config.onClick = [this] {
#ifdef __APPLE__
        if (settingsUI_.defaultBrowserPending || settingsUI_.defaultBrowser) return;
        settingsUI_.defaultBrowserPending = true;
        requestDefaultBrowser([weak = profile_->settingsWindow](std::string error) {
            auto window = weak.lock();
            if (!window) return;
            auto& ui = window->settingsUI_;
            ui.defaultBrowserPending = false;
            ui.defaultBrowser = isDefaultBrowser();
            if (!error.empty() && !ui.defaultBrowser) {
                AlertOptions opts;
                opts.headline = "The default browser was not changed";
                opts.informativeText = error;
                opts.actions = {{1, "OK", AlertActionRole::Default}};
                ui.helpAlert.present(std::move(opts), [](AlertResult) {});
            }
            window->wakeDisplay();
        });
#else
        AlertOptions opts;
        opts.severity = AlertSeverity::Informational;
        opts.headline = "Set " + settingsStore_.data().effectiveAppName() + " as Default Browser";
        opts.informativeText = "Choose " + settingsStore_.data().effectiveAppName() + " in your operating system's default applications settings.";
        opts.actions = {{1, "OK", AlertActionRole::Default}};
        settingsUI_.helpAlert.present(std::move(opts), [](AlertResult) {});
#endif
    };

    styleBtn(settingsUI_.setHomepageBtn, "Set to Current Page");
    settingsUI_.setHomepageBtn.config.onClick = [this] {
        const auto& page = profile_->settingsCurrentPage;
        if (page.empty()) {
            AlertOptions opts;
            opts.severity = AlertSeverity::Informational;
            opts.headline = "No Webpage Open";
            opts.informativeText = "Open a webpage in the active tab to set it as your homepage.";
            opts.actions = {{1, "OK", AlertActionRole::Default}};
            settingsUI_.helpAlert.present(std::move(opts), [](AlertResult) {});
            return;
        }
        settingsStore_.data().homepage = page;
        settingsHomepage_.setValue(page);
        settingsStore_.save();
    };

    styleBtn(settingsUI_.passwordsBtn, "Passwords…");
    settingsUI_.passwordsBtn.config.onClick = [this] {
#ifdef __APPLE__
        if (std::filesystem::exists("/System/Applications/Passwords.app")) {
            openSystemTarget("/System/Applications/Passwords.app", nullptr);
            return;
        }
#endif
        AlertOptions opts;
        opts.severity = AlertSeverity::Informational;
        opts.headline = "Passwords App Unavailable";
        opts.informativeText = "Manage saved user names and passwords in System Settings → Passwords.";
        opts.actions = {{1, "OK", AlertActionRole::Default}};
        settingsUI_.helpAlert.present(std::move(opts), [](AlertResult) {});
    };

    styleBtn(settingsUI_.manageDataBtn, "Manage Website Data…");
    settingsUI_.manageDataBtn.config.onClick = [this] {
        // A shared Settings window follows the browser that opened it.
        // Keep that profile fixed for the lifetime of this sheet.
        auto* browser = auxiliaryWindow_ == AuxiliaryWindow::Settings ? profile_->activeBrowserWindow : this;
        configureWebsiteData(websiteData_, browser ? browser->activeProfileId_ : activeProfileId_);
        websiteData_.open();
    };

    styleBtn(settingsUI_.clearAllDataBtn, "Clear All Data…");
    settingsUI_.clearAllDataBtn.config.onClick = [this] {
        if (auxiliaryWindow_ == AuxiliaryWindow::None) setSettingsSheetOpen(false);
        setClearHistorySheetOpen(true);
    };

    styleBtn(settingsUI_.privacyReportBtn, "View Privacy Report…");
    settingsUI_.privacyReportBtn.config.onClick = [this] {
        if (auxiliaryWindow_ == AuxiliaryWindow::None) setSettingsSheetOpen(false);
        setPrivacySheetOpen(true);
    };

    styleBtn(settingsUI_.advancedJumpBtn, "Advanced Settings");
    settingsUI_.advancedJumpBtn.config.onClick = [this] { setSettingsTab(5); };

    styleBtn(settingsUI_.proxiesBtn, "Change Settings…");
    settingsUI_.proxiesBtn.config.onClick = [this] {
        (void)this;
#ifdef __APPLE__
        openSystemTarget("x-apple.systempreferences:com.apple.Network-Settings.extension", nullptr);
#else
        AlertOptions opts;
        opts.severity = AlertSeverity::Informational;
        opts.headline = "Network Proxies";
        opts.informativeText = "Configure proxy settings in your system Network settings.";
        opts.actions = {{1, "OK", AlertActionRole::Default}};
        settingsUI_.helpAlert.present(std::move(opts), [](AlertResult) {});
#endif
    };

    styleBtn(settingsUI_.devInspectBtn, "Inspect…");
    settingsUI_.devInspectBtn.config.onClick = [this] {
        auto* browser = auxiliaryWindow_ == AuxiliaryWindow::None ? this : profile_->activeBrowserWindow;
        if (browser && browser->openDevToolsForActiveTab()) browser->activateWindow();
    };

    styleBtn(settingsUI_.devRemoteDebugBtn, "Remote Debugging…");
    settingsUI_.devRemoteDebugBtn.config.onClick = [this] {
        AlertOptions options;
        options.headline = "Remote Debugging";
        options.informativeText = "Remote device inspection is unavailable in this build. Use Inspect to examine the active page.";
        options.actions = {{1, "OK", AlertActionRole::Default}};
        extensionManagementAlert_.present(std::move(options), [](AlertResult) {});
    };

    styleBtn(settingsUI_.helpBtn, "?", false, 22.f);
    settingsUI_.helpBtn.config.padX = 0.f;
    settingsUI_.helpBtn.config.fontSize = 12.5f;
    settingsUI_.helpBtn.config.fontWeight = FontWeight::Regular;
    settingsUI_.helpBtn.config.onClick = [this] {
        const std::string topic = helpTopicForPane(settingsTab_);
        std::string lowerTopic = topic;
        for (char& ch : lowerTopic) ch = char(std::tolower(static_cast<unsigned char>(ch)));
        AlertOptions opts;
        opts.severity = AlertSeverity::Informational;
        opts.headline = topic;
        opts.informativeText = "Configure " + lowerTopic + " for " + settingsStore_.data().effectiveAppName() +
                               ". Changes are saved automatically to your local profile.";
        opts.actions = {{1, "OK", AlertActionRole::Default}};
        settingsUI_.helpAlert.present(std::move(opts), [](AlertResult) {});
    };

    styleBtn(settingsUI_.doneBtn, "Done", true, 26.f);
    settingsUI_.doneBtn.config.onClick = [this] { setSettingsSheetOpen(false); };

    // Configure animated Checkboxes across all form panes
    auto bindCheck = [this](Checkbox& cb, const char* label, bool BrowserSettingsData::*member,
                            bool applyWeb = false, bool refreshDev = false) {
        cb.overlay = true;
        cb.config.animate = true;
        cb.config.borderColor = Vec4::rgba(0.f, 0.f, 0.f, 0.f);
        cb.label = label;
        cb.setChecked(settingsStore_.data().*member, true);
        cb.onChange = [this, member, applyWeb, refreshDev](bool checked) {
            auto& sd = settingsStore_.data();
            sd.*member = checked;
            settingsStore_.save();
            if (applyWeb) WebEngine::shared().applySettings(sd);
            if (refreshDev && profile_->nativeLifecycle) installApplicationMenu();
        };
    };

    bindCheck(settingsUI_.openSafeFilesCheck, "Open “safe” files after downloading", &BrowserSettingsData::openSafeFiles);
    bindCheck(settingsUI_.pullToRefreshCheck, "Pull down to refresh", &BrowserSettingsData::pullToRefresh);
    settingsUI_.pullToRefreshCheck.onChange = [this](bool checked) {
        settingsStore_.data().pullToRefresh = checked;
        settingsStore_.save();
        if (!checked && profile_) {
            for (auto* window : profile_->browserWindows) {
                if (window) window->cancelPullToRefresh();
            }
        }
    };
    bindCheck(settingsUI_.samePrivateSearchCheck, "Also use in Private Browsing", &BrowserSettingsData::samePrivateSearch);
    bindCheck(settingsUI_.searchSuggestionsCheck, "Include search engine suggestions", &BrowserSettingsData::includeSearchSuggestions);
    bindCheck(settingsUI_.showFavoritesInSearchCheck, "Show Start Page Favorites", &BrowserSettingsData::showFavoritesInSearch);

    bindCheck(settingsUI_.preventTrackingCheck, "Prevent cross-site tracking", &BrowserSettingsData::preventCrossSiteTracking, true);
    bindCheck(settingsUI_.stripParamsCheck, "Strip tracking parameters from links", &BrowserSettingsData::stripTrackingParameters, true);
    bindCheck(settingsUI_.trimReferrerCheck, "Trim cross-origin referrers", &BrowserSettingsData::referrerTrimming, true);
    bindCheck(settingsUI_.webrtcIPCheck, "Protect local IP address from WebRTC leaks", &BrowserSettingsData::hideIPAddressFromTrackers, true);
    settingsUI_.touchIDCheck.overlay = true;
    settingsUI_.touchIDCheck.config.animate = true;
    settingsUI_.touchIDCheck.config.borderColor = Vec4::rgba(0.f, 0.f, 0.f, 0.f);
    settingsUI_.touchIDCheck.setChecked(settingsStore_.data().requireTouchIDForPrivate, true);
    settingsUI_.touchIDCheck.onChange = [this](bool) {
        togglePrivateLockPreference();
        settingsUI_.touchIDCheck.setChecked(settingsStore_.data().requireTouchIDForPrivate, false);
    };

    bindCheck(settingsUI_.showFullAddrCheck, "Show full website address", &BrowserSettingsData::showFullWebsiteAddress);
    bindCheck(settingsUI_.minFontCheck, "Never use font sizes smaller than", &BrowserSettingsData::minFontEnabled, true);
    bindCheck(settingsUI_.tabHighlightsCheck, "Press Tab to highlight each item on a webpage", &BrowserSettingsData::tabHighlightsAll);
    bindCheck(settingsUI_.advFingerprintCheck, "Use advanced tracking and fingerprinting protection", &BrowserSettingsData::advancedFingerprint, true);
    bindCheck(settingsUI_.gpcCheck, "Use Global Privacy Control", &BrowserSettingsData::globalPrivacyControl, true);
    bindCheck(settingsUI_.blockCookiesCheck, "Block all cookies", &BrowserSettingsData::blockAllCookies, true);
    bindCheck(settingsUI_.showDevCheck, "Show features for web developers", &BrowserSettingsData::showDevelopMenu, false, true);

    bindCheck(settingsUI_.warnFraudulentCheck, "Warn when visiting a fraudulent website", &BrowserSettingsData::fraudulentWebsiteWarning, true);
    bindCheck(settingsUI_.enableJSCheck, "Enable JavaScript", &BrowserSettingsData::enableJavaScript, true);
    bindCheck(settingsUI_.httpsOnlyCheck, "Automatically upgrade connections to HTTPS", &BrowserSettingsData::upgradeToHTTPS, true);
    bindCheck(settingsUI_.warnHTTPCheck, "Warn before connecting to a website over HTTP", &BrowserSettingsData::warnHTTP, true);

    bindCheck(settingsUI_.autofillPasswordsCheck, "User names and passwords", &BrowserSettingsData::autofillPasswords);
    bindCheck(settingsUI_.autofillAddressesCheck, "Addresses and contact info", &BrowserSettingsData::autofillAddresses);
    bindCheck(settingsUI_.autofillCardsCheck, "Credit cards", &BrowserSettingsData::autofillCards);

    bindCheck(settingsUI_.devAllowUnsignedCheck, "Allow unsigned and unpacked extensions", &BrowserSettingsData::devAllowUnsigned);
    bindCheck(settingsUI_.devSeparateDevToolsCheck, "Open Web Inspector in separate window", &BrowserSettingsData::devSeparateDevTools);
    bindCheck(settingsUI_.devDisableCacheCheck, "Disable caches while Web Inspector is open", &BrowserSettingsData::devDisableCache);

    const Vec4 noBorder = Vec4::rgba(0.f, 0.f, 0.f, 0.f);
    settingsUI_.alwaysShowTitlesCheck.config.borderColor = noBorder;
    settingsUI_.activateNewTabsCheck.config.borderColor = noBorder;
    settingsUI_.cmdNumberSwitchCheck.config.borderColor = noBorder;
    settingsUI_.extPrivateCheck.config.borderColor = noBorder;
    settingsUI_.alwaysShowTitlesCheck.setChecked(settingsStore_.data().alwaysShowTabTitles, true);
    settingsUI_.activateNewTabsCheck.setChecked(settingsStore_.data().activateNewTabs, true);
    settingsUI_.cmdNumberSwitchCheck.setChecked(settingsStore_.data().cmdNumberSwitch, true);

    aiSettingsPane_.onLayoutChanged = [this] {
        if (auxiliaryWindow_ == AuxiliaryWindow::Settings && settingsTab_ == 10) {
            syncSettingsWindowHeight();
        }
    };

    settingsUI_.initialized = true;
}

void SafariumApp::tickSettingsAnimations(float dt) {
    if (!settingsSheet_.isOpen() && auxiliaryWindow_ != AuxiliaryWindow::Settings) return;
    const bool anim = !prefersReducedMotion();
    for (auto* button : {
        &settingsUI_.setDefaultBtn, &settingsUI_.setHomepageBtn,
        &settingsUI_.manageDataBtn, &settingsUI_.clearAllDataBtn,
        &settingsUI_.privacyReportBtn, &settingsUI_.advancedJumpBtn,
        &settingsUI_.websiteRemoveBtn, &settingsUI_.extUninstallBtn,
        &settingsUI_.extClearStorageBtn, &settingsUI_.extEditBtn,
        &settingsUI_.extProfilesBtn, &settingsUI_.extWebsitesBtn, &settingsUI_.extRestoreBtn,
        &settingsUI_.describedDeleteBtn, &settingsUI_.describedCancelBtn,
        &settingsUI_.describedSaveBtn, &settingsUI_.proxiesBtn,
        &settingsUI_.passwordsBtn, &settingsUI_.devInspectBtn,
        &settingsUI_.devRemoteDebugBtn, &settingsUI_.helpBtn, &settingsUI_.doneBtn
    }) button->tick(dt, !anim);
    for (auto* cb : {
        &settingsUI_.openSafeFilesCheck, &settingsUI_.pullToRefreshCheck, &settingsUI_.samePrivateSearchCheck,
        &settingsUI_.searchSuggestionsCheck, &settingsUI_.showFavoritesInSearchCheck,
        &settingsUI_.preventTrackingCheck, &settingsUI_.stripParamsCheck,
        &settingsUI_.trimReferrerCheck, &settingsUI_.webrtcIPCheck, &settingsUI_.touchIDCheck,
        &settingsUI_.showFullAddrCheck, &settingsUI_.minFontCheck, &settingsUI_.tabHighlightsCheck,
        &settingsUI_.advFingerprintCheck, &settingsUI_.gpcCheck, &settingsUI_.blockCookiesCheck,
        &settingsUI_.showDevCheck, &settingsUI_.alwaysShowTitlesCheck,
        &settingsUI_.activateNewTabsCheck, &settingsUI_.cmdNumberSwitchCheck,
        &settingsUI_.warnFraudulentCheck,
        &settingsUI_.enableJSCheck, &settingsUI_.httpsOnlyCheck, &settingsUI_.warnHTTPCheck,
        &settingsUI_.autofillPasswordsCheck, &settingsUI_.autofillAddressesCheck,
        &settingsUI_.autofillCardsCheck, &settingsUI_.devAllowUnsignedCheck,
        &settingsUI_.devSeparateDevToolsCheck, &settingsUI_.devDisableCacheCheck,
        &settingsUI_.extPrivateCheck
    }) {
        cb->config.animate = anim;
        cb->tick(dt);
    }
    for (const auto& ext : extensionStore_.extensions()) {
        auto it = settingsUI_.extCheckAnim.find(ext.id);
        if (it != settingsUI_.extCheckAnim.end())
            stepCheckboxAnim(it->second, ext.enabled, dt, 0.14f, anim);
    }
    if (settingsTab_ == 10) aiSettingsPane_.tick(dt, !anim);
}

void SafariumApp::layoutSettingsForms(Rect sheet) {
    const auto& prefs = settingsStore_.data();
    const float ctrlX = sheet.x + labelSpine + 12.f;
    const float checkW = std::max(120.f, sheet.right() - ctrlX - 24.f);

    // Shared Help `?` button (bottom-right on all panes except AI) & modal Done button
    if (auxiliaryWindow_ == AuxiliaryWindow::None) {
        settingsUI_.doneBtn.frame = {sheet.right() - 84.f, sheet.bottom() - 38.f, 64.f, 26.f};
        settingsUI_.helpBtn.frame = (settingsTab_ == 10)
            ? Rect{}
            : Rect{sheet.right() - 116.f, sheet.bottom() - 36.f, 22.f, 22.f};
    } else {
        settingsUI_.doneBtn.frame = {};
        settingsUI_.helpBtn.frame = (settingsTab_ == 10)
            ? Rect{}
            : Rect{sheet.right() - 18.f - 22.f, sheet.bottom() - 14.f - 22.f, 22.f, 22.f};
    }

    if (settingsTab_ == 0) {
        const auto openOption = [](const std::string& value) {
            auto item = std::find(std::begin(openOptions), std::end(openOptions), value);
            return item == std::end(openOptions) ? 1 : int(item - std::begin(openOptions)) + 1;
        };
        const std::string appName = prefs.effectiveAppName();
        const std::string defText = appName + (settingsUI_.defaultBrowser
            ? " is your default web browser." : " is not your default web browser.");
        const float defTextW = rendererRef_
            ? rendererRef_->measureTextWidth(defText, 13.f, FontWeight::Regular)
            : float(defText.size()) * 6.8f;
        const float defBtnW = btnWidth(rendererRef_, "Set Default…", 104.f);
        const float totalDefW = defTextW + 12.f + defBtnW;
        settingsUI_.setDefaultBtn.setEnabled(!settingsUI_.defaultBrowser && !settingsUI_.defaultBrowserPending);
        settingsUI_.setDefaultBtn.frame = settingsUI_.defaultBrowser ? Rect{} :
            Rect{sheet.center().x - totalDefW * .5f + defTextW + 12.f, sheet.y + 114.f, defBtnW, 24.f};

        const int dlOpt = downloadOption(prefs.downloadsLocation);
        if (settingsDownloadsPopup_.contextMenu.items.size() > 3) {
            settingsDownloadsPopup_.contextMenu.items[3].label = (dlOpt == 4)
                ? std::filesystem::path(prefs.downloadsLocation).filename().string()
                : "Other…";
        }
        const float maxFormPopupW = std::max(120.f, sheet.w - (ctrlX - sheet.x) - 28.f);
        auto popupW = [&](const PopUpButton& p) {
            return settingsPopupContentWidth(p, rendererRef_, 76.f, maxFormPopupW);
        };
        settingsStartupPopup_.frame = formControl(sheet, 154.f, popupW(settingsStartupPopup_));
        settingsNewWinPopup_.frame = formControl(sheet, 188.f, popupW(settingsNewWinPopup_));
        settingsNewTabPopup_.frame = formControl(sheet, 222.f, popupW(settingsNewTabPopup_));
        settingsHomepage_.frame = formControl(sheet, 256.f, 296.f, 26.f);
        settingsUI_.setHomepageBtn.frame = formControl(sheet, 290.f, btnWidth(rendererRef_, "Set to Current Page", 152.f));
        settingsUI_.setHomepageBtn.setEnabled(true);
        settingsUI_.removeHistoryPopup.frame = formControl(sheet, 330.f, popupW(settingsUI_.removeHistoryPopup));
        settingsDownloadsPopup_.frame = formControl(sheet, 374.f, popupW(settingsDownloadsPopup_));
        settingsUI_.removeDownloadsPopup.frame = formControl(sheet, 408.f, popupW(settingsUI_.removeDownloadsPopup));
        settingsUI_.openSafeFilesCheck.frame = formControl(sheet, 442.f, checkW, 20.f);
        settingsUI_.appNamePopup.frame = formControl(sheet, 510.f, popupW(settingsUI_.appNamePopup));
        settingsUI_.pullToRefreshCheck.frame = formControl(sheet, 548.f, checkW, 20.f);

        settingsStartupPopup_.setValue(std::clamp(prefs.opensWith, 0, 3) + 1);
        settingsNewWinPopup_.setValue(openOption(prefs.newWindowsOpenWith));
        settingsNewTabPopup_.setValue(openOption(prefs.newTabsOpenWith));
        settingsUI_.removeHistoryPopup.setValue(std::clamp(prefs.removeHistoryItems, 0, 5) + 1);
        settingsDownloadsPopup_.setValue(dlOpt);
        settingsUI_.removeDownloadsPopup.setValue(std::clamp(prefs.removeDownloadItems, 0, 3) + 1);
        settingsUI_.openSafeFilesCheck.setChecked(prefs.openSafeFiles, false);
        settingsUI_.appNamePopup.setValue(prefs.useSafariAppName ? 2 : 1);
        settingsUI_.pullToRefreshCheck.setChecked(prefs.pullToRefresh, false);
    } else if (settingsTab_ == 1) {
        const float maxSearchPopupW = std::max(120.f, sheet.w - (ctrlX - sheet.x) - 28.f);
        settingsSearchPopup_.frame = formControl(sheet, 118.f, settingsPopupContentWidth(settingsSearchPopup_, rendererRef_, 76.f, maxSearchPopupW));
        settingsUI_.samePrivateSearchCheck.frame = formControl(sheet, 152.f, checkW, 20.f);
        settingsPrivateSearchPopup_.frame = formControl(sheet, 186.f, settingsPopupContentWidth(settingsPrivateSearchPopup_, rendererRef_, 76.f, maxSearchPopupW));
        settingsUI_.searchSuggestionsCheck.frame = formControl(sheet, 228.f, checkW, 20.f);
        settingsUI_.showFavoritesInSearchCheck.frame = formControl(sheet, 294.f, checkW, 20.f);

        auto& layout = settingsUI_.suggestionLayoutPopup;
        layout.frame = formControl(sheet, 328.f, settingsPopupContentWidth(layout, rendererRef_, 96.f, maxSearchPopupW));
        layout.setValue(prefs.goldenGateSuggestionLayout ? 2 : 1);
        settingsSearchPopup_.setValue(static_cast<int>(prefs.searchEngine) + 1);
        settingsPrivateSearchPopup_.setValue(static_cast<int>(prefs.privateSearchEngine) + 1);
        settingsPrivateSearchPopup_.setEnabled(!prefs.samePrivateSearch);
        settingsUI_.samePrivateSearchCheck.setChecked(prefs.samePrivateSearch, false);
        settingsUI_.searchSuggestionsCheck.setChecked(prefs.includeSearchSuggestions, false);
        settingsUI_.showFavoritesInSearchCheck.setChecked(prefs.showFavoritesInSearch, false);
    } else if (settingsTab_ == 2) {
        const float maxPrivPopupW = std::max(120.f, sheet.w - (ctrlX - sheet.x) - 28.f);
        settingsUI_.preventTrackingCheck.frame = formControl(sheet, 116.f, checkW, 20.f);
        protectionLevel_.frame = formControl(sheet, 148.f, settingsPopupContentWidth(protectionLevel_, rendererRef_, 76.f, maxPrivPopupW));
        settingsUI_.stripParamsCheck.frame = formControl(sheet, 186.f, checkW, 20.f);
        settingsUI_.trimReferrerCheck.frame = formControl(sheet, 213.f, checkW, 20.f);
        settingsUI_.webrtcIPCheck.frame = formControl(sheet, 240.f, checkW, 20.f);
        settingsUI_.manageDataBtn.frame = formControl(sheet, 276.f, btnWidth(rendererRef_, "Manage Website Data…", 174.f));
        settingsUI_.clearAllDataBtn.frame = formControl(sheet, 312.f, btnWidth(rendererRef_, "Clear All Data…", 136.f));
        settingsUI_.privacyReportBtn.frame = formControl(sheet, 348.f, btnWidth(rendererRef_, "View Privacy Report…", 168.f));
        settingsUI_.touchIDCheck.frame = formControl(sheet, 386.f, checkW, 20.f);
        settingsUI_.advancedJumpBtn.frame = {sheet.x + 20.f, sheet.bottom() - 40.f,
                                             btnWidth(rendererRef_, "Advanced Settings", 142.f), 24.f};

        protectionLevel_.setValue(prefs.privacyProtectionLevel + 1);
        settingsUI_.preventTrackingCheck.setChecked(prefs.preventCrossSiteTracking, false);
        settingsUI_.stripParamsCheck.setChecked(prefs.stripTrackingParameters, false);
        settingsUI_.trimReferrerCheck.setChecked(prefs.referrerTrimming, false);
        settingsUI_.webrtcIPCheck.setChecked(prefs.hideIPAddressFromTrackers, false);
        if (!privatePreferenceCaps_) privatePreferenceCaps_ = lg::queryDeviceAuthCapabilities();
        const auto& caps = *privatePreferenceCaps_;
        settingsUI_.touchIDCheck.label = caps.biometryLabel.empty()
            ? "Require authentication to view locked tabs"
            : ("Require " + caps.biometryLabel + " to view locked tabs");
        settingsUI_.touchIDCheck.setChecked(prefs.requireTouchIDForPrivate, false);
    } else if (settingsTab_ == 5) {
        const float maxAdvPopupW = std::max(120.f, sheet.w - (ctrlX - sheet.x) - 28.f);
        const float minFontW = settingsPopupContentWidth(minFont_, rendererRef_, 58.f, 120.f);
        const float minFontLabelW = rendererRef_
            ? rendererRef_->measureTextWidth("Never use font sizes smaller than", 13.f, FontWeight::Regular) + 28.f
            : 236.f;
        settingsUI_.showFullAddrCheck.frame = formControl(sheet, 116.f, checkW, 20.f);
        settingsUI_.minFontCheck.frame = formControl(sheet, 152.f, std::min(checkW, minFontLabelW), 20.f);
        minFont_.frame = {ctrlX + std::min(checkW - (minFontW + 10.f), minFontLabelW + 8.f), sheet.y + 150.f, minFontW, 24.f};
        settingsUI_.tabHighlightsCheck.frame = formControl(sheet, 184.f, checkW, 20.f);
        settingsUI_.advFingerprintCheck.frame = formControl(sheet, 236.f, checkW, 20.f);
        trackingScope_.frame = {ctrlX + 24.f, sheet.y + 262.f, settingsPopupContentWidth(trackingScope_, rendererRef_, 96.f, maxAdvPopupW - 24.f), 24.f};
        settingsUI_.gpcCheck.frame = formControl(sheet, 296.f, checkW, 20.f);
        settingsUI_.blockCookiesCheck.frame = formControl(sheet, 358.f, checkW, 20.f);
        settingsUI_.styleSheetPopup.frame = formControl(sheet, 394.f, settingsPopupContentWidth(settingsUI_.styleSheetPopup, rendererRef_, 76.f, maxAdvPopupW));
        settingsUI_.defaultEncodingPopup.frame = formControl(sheet, 428.f, settingsPopupContentWidth(settingsUI_.defaultEncodingPopup, rendererRef_, 76.f, maxAdvPopupW));
        settingsUI_.proxiesBtn.frame = formControl(sheet, 464.f, btnWidth(rendererRef_, "Change Settings…", 138.f));
        settingsUI_.showDevCheck.frame = formControl(sheet, 506.f, checkW, 20.f);

        minFont_.setEnabled(prefs.minFontEnabled);
        minFont_.setValue(prefs.minFontSize + 1);
        trackingScope_.setEnabled(prefs.advancedFingerprint);
        trackingScope_.setValue(prefs.advancedFingerprintScope + 1);
        if (settingsUI_.styleSheetPopup.contextMenu.items.size() > 1) {
            settingsUI_.styleSheetPopup.contextMenu.items[1].label = prefs.customStyleSheetPath.empty()
                ? "Other…"
                : std::filesystem::path(prefs.customStyleSheetPath).filename().string();
        }
        settingsUI_.styleSheetPopup.setValue(prefs.customStyleSheetPath.empty() ? 1 : 2);
        settingsUI_.defaultEncodingPopup.setValue(std::clamp(prefs.defaultEncoding, 0, 4) + 1);

        settingsUI_.showFullAddrCheck.setChecked(prefs.showFullWebsiteAddress, false);
        settingsUI_.minFontCheck.setChecked(prefs.minFontEnabled, false);
        settingsUI_.tabHighlightsCheck.setChecked(prefs.tabHighlightsAll, false);
        settingsUI_.advFingerprintCheck.setChecked(prefs.advancedFingerprint, false);
        settingsUI_.gpcCheck.setChecked(prefs.globalPrivacyControl, false);
        settingsUI_.blockCookiesCheck.setChecked(prefs.blockAllCookies, false);
        settingsUI_.showDevCheck.setChecked(prefs.showDevelopMenu, false);
    } else if (settingsTab_ == 7) {
        settingsUI_.warnFraudulentCheck.frame = formControl(sheet, 120.f, checkW, 20.f);
        settingsUI_.enableJSCheck.frame = formControl(sheet, 174.f, checkW, 20.f);
        settingsUI_.httpsOnlyCheck.frame = formControl(sheet, 210.f, checkW, 20.f);
        settingsUI_.warnHTTPCheck.frame = formControl(sheet, 264.f, checkW, 20.f);

        settingsUI_.warnFraudulentCheck.setChecked(prefs.fraudulentWebsiteWarning, false);
        settingsUI_.enableJSCheck.setChecked(prefs.enableJavaScript, false);
        settingsUI_.httpsOnlyCheck.setChecked(prefs.upgradeToHTTPS, false);
        settingsUI_.warnHTTPCheck.setChecked(prefs.warnHTTP, false);
    } else if (settingsTab_ == 8) {
        settingsUI_.autofillPasswordsCheck.frame = formControl(sheet, 120.f, 240.f, 20.f);
        settingsUI_.passwordsBtn.frame = {ctrlX + 248.f, sheet.y + 118.f,
                                          btnWidth(rendererRef_, "Passwords…", 104.f), 24.f};
        settingsUI_.autofillAddressesCheck.frame = formControl(sheet, 156.f, checkW, 20.f);
        settingsUI_.autofillCardsCheck.frame = formControl(sheet, 190.f, checkW, 20.f);

        settingsUI_.autofillPasswordsCheck.setChecked(prefs.autofillPasswords, false);
        settingsUI_.autofillAddressesCheck.setChecked(prefs.autofillAddresses, false);
        settingsUI_.autofillCardsCheck.setChecked(prefs.autofillCards, false);
    } else if (settingsTab_ == 9) {
        settingsUI_.devAllowUnsignedCheck.frame = formControl(sheet, 120.f, checkW, 20.f);
        settingsUI_.devSeparateDevToolsCheck.frame = formControl(sheet, 174.f, checkW, 20.f);
        settingsUI_.devDisableCacheCheck.frame = formControl(sheet, 202.f, checkW, 20.f);
        const float inspectW = btnWidth(rendererRef_, "Inspect…", 84.f);
        const float remoteW = btnWidth(rendererRef_, "Remote Debugging…", 154.f);
        settingsUI_.devInspectBtn.frame = formControl(sheet, 240.f, inspectW);
        settingsUI_.devRemoteDebugBtn.frame = {settingsUI_.devInspectBtn.frame.right() + 10.f,
                                               sheet.y + 240.f, remoteW, 24.f};

        settingsUI_.devAllowUnsignedCheck.setChecked(prefs.devAllowUnsigned, false);
        settingsUI_.devSeparateDevToolsCheck.setChecked(prefs.devSeparateDevTools, false);
        settingsUI_.devDisableCacheCheck.setChecked(prefs.devDisableCache, false);
    }
}

bool SafariumApp::settingsFormsInput(const InputEvent& event, const ElementContext& ctx, Rect sheet) {
    if (settingsUI_.helpAlert.isOpen()) {
        settingsUI_.helpAlert.input(event, time_);
        return true;
    }
    layoutSettingsForms(sheet);

    if (settingsUI_.helpBtn.frame.w > 0 && settingsUI_.helpBtn.input(event)) return true;
    if (settingsUI_.doneBtn.frame.w > 0 && settingsUI_.doneBtn.input(event)) return true;

    auto handlePopups = [&](std::initializer_list<PopUpButton*> popups) -> bool {
        for (auto* p : popups) if (p->isOpen()) return p->input(event, ctx);
        for (auto* p : popups) if (p->input(event, ctx)) return true;
        return false;
    };

    if (settingsTab_ == 0) {
        if (handlePopups({&settingsStartupPopup_, &settingsNewWinPopup_, &settingsNewTabPopup_,
                          &settingsUI_.removeHistoryPopup, &settingsDownloadsPopup_,
                          &settingsUI_.removeDownloadsPopup, &settingsUI_.appNamePopup})) return true;
        if (settingsHomepage_.input(event, time_)) return true;
        if (!settingsUI_.defaultBrowser && settingsUI_.setDefaultBtn.input(event)) return true;
        if (settingsUI_.setHomepageBtn.input(event)) return true;
        if (settingsUI_.openSafeFilesCheck.input(event)) return true;
        if (settingsUI_.pullToRefreshCheck.input(event)) return true;
    } else if (settingsTab_ == 1) {
        if (handlePopups({&settingsSearchPopup_, &settingsPrivateSearchPopup_, &settingsUI_.suggestionLayoutPopup})) return true;
        if (settingsUI_.samePrivateSearchCheck.input(event)) return true;
        if (settingsUI_.searchSuggestionsCheck.input(event)) return true;
        if (settingsUI_.showFavoritesInSearchCheck.input(event)) return true;
    } else if (settingsTab_ == 2) {
        if (handlePopups({&protectionLevel_})) return true;
        if (settingsUI_.manageDataBtn.input(event)) return true;
        if (settingsUI_.clearAllDataBtn.input(event)) return true;
        if (settingsUI_.privacyReportBtn.input(event)) return true;
        if (settingsUI_.advancedJumpBtn.input(event)) return true;
        if (settingsUI_.preventTrackingCheck.input(event)) return true;
        if (settingsUI_.stripParamsCheck.input(event)) return true;
        if (settingsUI_.trimReferrerCheck.input(event)) return true;
        if (settingsUI_.webrtcIPCheck.input(event)) return true;
        if (settingsUI_.touchIDCheck.input(event)) return true;
    } else if (settingsTab_ == 5) {
        if (handlePopups({&minFont_, &trackingScope_, &settingsUI_.styleSheetPopup,
                          &settingsUI_.defaultEncodingPopup})) return true;
        if (settingsUI_.proxiesBtn.input(event)) return true;
        if (settingsUI_.showFullAddrCheck.input(event)) return true;
        if (settingsUI_.minFontCheck.input(event)) return true;
        if (settingsUI_.tabHighlightsCheck.input(event)) return true;
        if (settingsUI_.advFingerprintCheck.input(event)) return true;
        if (settingsUI_.gpcCheck.input(event)) return true;
        if (settingsUI_.blockCookiesCheck.input(event)) return true;
        if (settingsUI_.showDevCheck.input(event)) return true;
    } else if (settingsTab_ == 7) {
        if (settingsUI_.warnFraudulentCheck.input(event)) return true;
        if (settingsUI_.enableJSCheck.input(event)) return true;
        if (settingsUI_.httpsOnlyCheck.input(event)) return true;
        if (settingsUI_.warnHTTPCheck.input(event)) return true;
    } else if (settingsTab_ == 8) {
        if (settingsUI_.passwordsBtn.input(event)) return true;
        if (settingsUI_.autofillPasswordsCheck.input(event)) return true;
        if (settingsUI_.autofillAddressesCheck.input(event)) return true;
        if (settingsUI_.autofillCardsCheck.input(event)) return true;
    } else if (settingsTab_ == 9) {
        if (settingsUI_.devInspectBtn.input(event)) return true;
        if (settingsUI_.devRemoteDebugBtn.input(event)) return true;
        if (settingsUI_.devAllowUnsignedCheck.input(event)) return true;
        if (settingsUI_.devSeparateDevToolsCheck.input(event)) return true;
        if (settingsUI_.devDisableCacheCheck.input(event)) return true;
    }
    return false;
}

void SafariumApp::drawSettingsForms(const ElementContext& ctx, DrawList& out, const ThemeColors& colors, Rect sheet) {
    layoutSettingsForms(sheet);
    const auto& prefs = settingsStore_.data();
    const std::string appName = prefs.effectiveAppName();
    const float ctrlX = sheet.x + labelSpine + 12.f;
    const float capMaxW = std::max(0.f, std::min(410.f, sheet.right() - ctrlX - 48.f));

    auto label = [&](float centerY, const std::string& title) {
        putTextCmd(ctx, out, title, sheet.x + labelSpine, sheet.y + centerY, 13.f, FontWeight::Regular,
                   colors.textPrimary, 2, 2);
    };
    auto drawPopupsOrdered = [&](std::initializer_list<PopUpButton*> popups) {
        for (auto* p : popups) if (!p->isOpen()) p->draw(ctx, out, rendererRef_);
        for (auto* p : popups) if (p->isOpen()) p->draw(ctx, out, rendererRef_);
    };

    if (settingsTab_ == 0) {
        // Default browser centered row
        const std::string defText = appName + (settingsUI_.defaultBrowser
            ? " is your default web browser." : " is not your default web browser.");
        const bool current = settingsUI_.defaultBrowser;
        putTextCmd(ctx, out, defText, current ? sheet.center().x : settingsUI_.setDefaultBtn.frame.x - 12.f,
                   sheet.y + 126.f, 13.f, FontWeight::Regular, colors.textPrimary, current ? 1 : 2, 2);
        if (!current) settingsUI_.setDefaultBtn.draw(ctx, out);

        label(166.f, appName + " opens with:");
        label(200.f, "New windows open with:");
        label(234.f, "New tabs open with:");
        label(269.f, "Homepage:");
        label(342.f, "Remove history items:");
        label(386.f, "File download location:");
        label(420.f, "Remove download list items:");
        label(522.f, "App name:");
        label(558.f, "Gestures:");

        if (rendererRef_) settingsHomepage_.draw(ctx, out, *rendererRef_);
        settingsUI_.setHomepageBtn.draw(ctx, out);
        settingsUI_.openSafeFilesCheck.draw(ctx, out);
        settingsUI_.pullToRefreshCheck.draw(ctx, out);
        drawWrappedCaption(ctx, out, rendererRef_, colors, ctrlX + 24.f, sheet.y + 470.f, std::min(capMaxW, settingsDownloadsPopup_.frame.w - 24.f),
                           "“Safe” files include movies, pictures, sounds, text documents, and archives.");

        drawPopupsOrdered({&settingsStartupPopup_, &settingsNewWinPopup_, &settingsNewTabPopup_,
                           &settingsUI_.removeHistoryPopup, &settingsDownloadsPopup_,
                           &settingsUI_.removeDownloadsPopup, &settingsUI_.appNamePopup});
    } else if (settingsTab_ == 1) {
        label(130.f, "Search engine:");
        label(198.f, "Private Browsing search engine:");
        label(238.f, "Smart Search field:");
        label(340.f, "Suggestion layout:");

        settingsUI_.samePrivateSearchCheck.draw(ctx, out);
        settingsUI_.searchSuggestionsCheck.draw(ctx, out);
        drawWrappedCaption(ctx, out, rendererRef_, colors, ctrlX + 24.f, sheet.y + 256.f, capMaxW,
                           "Private Browsing uses on-device information to provide search suggestions. No data is shared with the service provider.");
        settingsUI_.showFavoritesInSearchCheck.draw(ctx, out);

        drawPopupsOrdered({&settingsSearchPopup_, &settingsPrivateSearchPopup_, &settingsUI_.suggestionLayoutPopup});
    } else if (settingsTab_ == 2) {
        label(126.f, "Website tracking:");
        label(160.f, "Protection level:");
        label(196.f, "Link & referrer privacy:");
        label(288.f, "Website data:");
        label(324.f, "Reset profile:");
        label(360.f, "Privacy Report:");
        label(396.f, "Private Browsing:");

        settingsUI_.preventTrackingCheck.draw(ctx, out);
        settingsUI_.stripParamsCheck.draw(ctx, out);
        settingsUI_.trimReferrerCheck.draw(ctx, out);
        settingsUI_.webrtcIPCheck.draw(ctx, out);
        settingsUI_.manageDataBtn.draw(ctx, out);
        settingsUI_.clearAllDataBtn.draw(ctx, out);
        settingsUI_.privacyReportBtn.draw(ctx, out);
        settingsUI_.touchIDCheck.draw(ctx, out);
        settingsUI_.advancedJumpBtn.draw(ctx, out);

        protectionLevel_.draw(ctx, out, rendererRef_);
    } else if (settingsTab_ == 5) {
        label(126.f, "Smart Search field:");
        label(162.f, "Accessibility:");
        label(246.f, "Privacy:");
        label(406.f, "Style sheet:");
        label(440.f, "Default encoding:");
        label(476.f, "Proxies:");

        settingsUI_.showFullAddrCheck.draw(ctx, out);
        settingsUI_.minFontCheck.draw(ctx, out);
        settingsUI_.tabHighlightsCheck.draw(ctx, out);
        drawWrappedCaption(ctx, out, rendererRef_, colors, ctrlX + 24.f, sheet.y + 211.f, capMaxW,
                           "Option-Tab highlights each item.");
        settingsUI_.advFingerprintCheck.draw(ctx, out);
        settingsUI_.gpcCheck.draw(ctx, out);
        drawWrappedCaption(ctx, out, rendererRef_, colors, ctrlX + 24.f, sheet.y + 324.f, capMaxW,
                           appName + " can ask websites to not sell or share your data. This may cause some websites to not function properly or work at all.");
        settingsUI_.blockCookiesCheck.draw(ctx, out);
        settingsUI_.proxiesBtn.draw(ctx, out);
        settingsUI_.showDevCheck.draw(ctx, out);

        drawPopupsOrdered({&minFont_, &trackingScope_, &settingsUI_.styleSheetPopup,
                           &settingsUI_.defaultEncodingPopup});
    } else if (settingsTab_ == 7) {
        label(130.f, "Fraudulent sites:");
        label(184.f, "Web content:");
        label(220.f, "HTTPS connections:");
        label(274.f, "Non-secure site connections:");

        settingsUI_.warnFraudulentCheck.draw(ctx, out);
        drawWrappedCaption(ctx, out, rendererRef_, colors, ctrlX + 24.f, sheet.y + 148.f, capMaxW,
                           appName + " uses Google Safe Browsing to identify fraudulent websites.");
        settingsUI_.enableJSCheck.draw(ctx, out);
        settingsUI_.httpsOnlyCheck.draw(ctx, out);
        drawWrappedCaption(ctx, out, rendererRef_, colors, ctrlX + 24.f, sheet.y + 238.f, capMaxW,
                           appName + " automatically switches HTTP links to secure HTTPS when available.");
        settingsUI_.warnHTTPCheck.draw(ctx, out);
    } else if (settingsTab_ == 8) {
        label(130.f, "AutoFill web forms:");
        settingsUI_.autofillPasswordsCheck.draw(ctx, out);
        settingsUI_.passwordsBtn.draw(ctx, out);
        settingsUI_.autofillAddressesCheck.draw(ctx, out);
        settingsUI_.autofillCardsCheck.draw(ctx, out);
        drawWrappedCaption(ctx, out, rendererRef_, colors, ctrlX + 24.f, sheet.y + 218.f, capMaxW,
                           "Built-in Chromium AutoFill is disabled. Use a third-party password manager extension such as Bitwarden.");
    } else if (settingsTab_ == 9) {
        label(130.f, "Extensions:");
        label(184.f, "Web Inspector:");
        label(252.f, "Developer tools:");

        settingsUI_.devAllowUnsignedCheck.draw(ctx, out);
        drawWrappedCaption(ctx, out, rendererRef_, colors, ctrlX + 24.f, sheet.y + 148.f, capMaxW,
                           "Allows loading extensions from local folders.");
        settingsUI_.devSeparateDevToolsCheck.draw(ctx, out);
        settingsUI_.devDisableCacheCheck.draw(ctx, out);
        settingsUI_.devInspectBtn.draw(ctx, out);
        settingsUI_.devRemoteDebugBtn.draw(ctx, out);
    }
}

} // namespace safarium
