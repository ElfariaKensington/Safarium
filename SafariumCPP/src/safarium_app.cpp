#include "json_lite.hpp"
#include "distraction_scripts.hpp"
#include "safarium_app.hpp"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#endif

namespace safarium {

using namespace lg;
using A = BrowserToolbar::Action;

namespace {

std::string selectorJson(const DistractionControlStore& store, const std::string& host) {
    Json selectors = Json::array();
    for (const auto& selector : store.selectorsForHost(host)) selectors.push(Json(selector));
    return selectors.dump(0);
}

float evalCubicBezier(float t, float x1, float y1, float x2, float y2) {
    t = clampf(t, 0.0f, 1.0f);
    float u = t;
    for (int i = 0; i < 8; ++i) {
        float inv = 1.0f - u;
        float x = 3.0f * inv * inv * u * x1 + 3.0f * inv * u * u * x2 + u * u * u;
        float dx = 3.0f * inv * inv * x1 + 6.0f * inv * u * (x2 - x1) + 3.0f * u * u * (1.0f - x2);
        if (std::fabs(dx) < 1e-6f) break;
        u = clampf(u - (x - t) / dx, 0.0f, 1.0f);
    }
    float inv = 1.0f - u;
    return 3.0f * inv * inv * u * y1 + 3.0f * inv * u * u * y2 + u * u * u;
}

float easeFocusRing(float t) { return evalCubicBezier(t, 0.22f, 1.00f, 0.36f, 1.00f); }
float easeFindHide(float t)  { return evalCubicBezier(t, 0.40f, 0.00f, 0.20f, 1.00f); }
float easeTint(float t)      { return evalCubicBezier(t, 0.25f, 0.10f, 0.25f, 1.00f); }
float easeOut(float t)       { return evalCubicBezier(t, 0.00f, 0.00f, 0.58f, 1.00f); }
float easeIn(float t)        { return evalCubicBezier(t, 0.42f, 0.00f, 1.00f, 1.00f); }

float criticallyDampedProgress(float elapsed, float duration = 0.35f, float omega = 20.5f) {
    if (duration <= 0.0f) return 1.0f;
    float t = clampf(elapsed, 0.0f, duration);
    float wt = omega * t;
    float wD = omega * duration;
    float num = 1.0f - (1.0f + wt) * std::exp(-wt);
    float den = 1.0f - (1.0f + wD) * std::exp(-wD);
    if (den < 1e-6f) return 1.0f;
    return clampf(num / den, 0.0f, 1.0f);
}

float easeOverviewExp(float u) {
    u = clampf(u, 0.0f, 1.0f);
    constexpr float kExp = 3.8f;
    float raw = 1.0f - std::exp(-kExp * u);
    float norm = 1.0f - std::exp(-kExp);
    return clampf(raw / norm, 0.0f, 1.0f);
}

Vec4 lerpVec4(const Vec4& a, const Vec4& b, float t) {
    return {lerpf(a.x, b.x, t), lerpf(a.y, b.y, t), lerpf(a.z, b.z, t), lerpf(a.w, b.w, t)};
}

Rect lerpRect(const Rect& a, const Rect& b, float t) {
    return {lerpf(a.x, b.x, t), lerpf(a.y, b.y, t), lerpf(a.w, b.w, t), lerpf(a.h, b.h, t)};
}

static std::string safariumHomeDir() {
#ifdef _WIN32
    if (const char* u = std::getenv("USERPROFILE"); u && *u) return u;
    const char* d = std::getenv("HOMEDRIVE");
    const char* p = std::getenv("HOMEPATH");
    if (d && p) return std::string(d) + p;
    return ".";
#else
    if (const char* h = std::getenv("HOME"); h && *h) return h;
    return ".";
#endif
}

static std::string safariumCacheDir() {
#ifdef _WIN32
    if (const char* l = std::getenv("LOCALAPPDATA"); l && *l) return std::string(l) + "\\Safarium\\Cache";
    return safariumHomeDir() + "\\AppData\\Local\\Safarium\\Cache";
#elif defined(__APPLE__)
    return safariumHomeDir() + "/Library/Caches/Safarium";
#else
    if (const char* x = std::getenv("XDG_CACHE_HOME"); x && *x) return std::string(x) + "/safarium";
    return safariumHomeDir() + "/.cache/safarium";
#endif
}

std::string ellipsizeLabel(const std::string& s, size_t maxChars) {
    if (s.size() <= maxChars) return s;
    if (maxChars <= 3) return s.substr(0, maxChars);
    return s.substr(0, maxChars - 1) + "…";
}

static std::vector<std::string> wrapTextLines(const std::string& text, size_t maxChars, size_t maxLines) {
    std::vector<std::string> lines;
    if (text.empty() || maxChars < 4 || maxLines == 0) return lines;
    size_t pos = 0;
    while (pos < text.size() && lines.size() < maxLines) {
        while (pos < text.size() && text[pos] == ' ') ++pos;
        if (pos >= text.size()) break;
        if (text.size() - pos <= maxChars) {
            lines.push_back(text.substr(pos));
            pos = text.size();
            break;
        }
        if (lines.size() + 1 == maxLines) {
            lines.push_back(ellipsizeLabel(text.substr(pos), maxChars));
            break;
        }
        size_t end = pos + maxChars;
        size_t sp = text.rfind(' ', end);
        if (sp != std::string::npos && sp > pos) {
            lines.push_back(text.substr(pos, sp - pos));
            pos = sp + 1;
        } else {
            lines.push_back(text.substr(pos, maxChars));
            pos = end;
        }
    }
    return lines;
}

static float extensionDetailPrivateRowY(const std::string& desc, float paneTop) {
    auto lines = wrapTextLines(desc, 44, 3);
    float descStartY = paneTop + 104.0f;
    float descLineH = 16.0f;
    return descStartY + (float)std::max<size_t>(1, lines.size()) * descLineH + 10.0f;
}

} // namespace

std::string SafariumApp::extractDomain(const std::string& url) {
    if (url.empty()) return {};
    size_t p = url.find("://");
    size_t start = (p != std::string::npos) ? p + 3 : 0;
    size_t end = url.find_first_of("/?#:", start);
    std::string host = (end == std::string::npos) ? url.substr(start) : url.substr(start, end - start);
    if (host.rfind("www.", 0) == 0) host.erase(0, 4);
    for (char& c : host) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return host;
}

ToolbarArtwork SafariumApp::makeDomainArtwork(const std::string& domain, uint32_t brandHex) {
    return [this, domain, brandHex](const ElementContext& c, DrawList& out, Rect r, float a) {
        auto it = images_.find("ico:" + domain);
        if (it != images_.end() && it->second) {
            ImageStyle st;
            st.layer = ImageLayer::Main;
            st.scale = ImageScale::Fill;
            st.opacity = a;
            st.radius = 3.5f;
            out.drawImage(it->second, r, st);
        } else {
            out.uiMainRects.push_back(makeRectCmd(c, r, 3.5f, Vec4::hex(brandHex, a)));
            std::string mono = domain.empty() ? "?" : std::string(1, (char)std::toupper((unsigned char)domain[0]));
            putTextCmd(c, out, mono, r.center().x, r.center().y, std::max(8.0f, r.w * 0.58f),
                       FontWeight::Bold, Vec4::rgba(1, 1, 1, a), 1, 1);
        }
    };
}

SafariumApp::SafariumApp(bool privateMode) : privateMode_(privateMode) {
    windowCfg_.forwardCloseShortcut = true;
    windowCfg_.title = "Safarium";
    windowCfg_.showTitle = false;
    windowCfg_.titlebarHeight = Metrics::kToolbarHeight;
    windowCfg_.titlebarBlur = true;
    windowCfg_.cornerRadius = Metrics::kWindowCornerRadius;
    windowCfg_.defaultWidth = Metrics::kWindowDefaultW;
    windowCfg_.defaultHeight = Metrics::kWindowDefaultH;
    windowCfg_.minWidth = Metrics::kWindowMinW;
    windowCfg_.minHeight = Metrics::kWindowMinH;

    vpW_ = windowCfg_.defaultWidth;
    vpH_ = windowCfg_.defaultHeight;

    sidebarCfg_.side = SidebarConfig::Side::Left;
    sidebarCfg_.dividerWidth = 0.5f;
    sidebarCfg_.insetLeft = 10.0f;
    sidebarCfg_.insetTop = Metrics::kToolbarHeight + 6.0f;
    sidebarCfg_.insetBottom = 10.0f;
    sidebarCfg_.selection.mode = SidebarSelectionConfig::Mode::Subtle;
    sidebarCfg_.selection.cornerRadius = 10.0f;
    startScroll_.vertical = true;
    startScroll_.horizontal = false;
    startScroll_.elastic = true;
    startScroll_.showsIndicators = true;
    startScroll_.autoHide = true;
    startScroll_.tick(2.0f);

    privacySheet_.size = {580.0f, 440.0f};
    privacySheet_.margin = 68.0f;
    privacySheet_.dismissOnEscape = true;
    privacySheet_.dismissOnOutsideClick = true;
    privacySheet_.onDismiss = [this]() {
        privacySheetOpen_ = false;
        privacySheetAnim_.target = 0.0f;
    };

    darkMix_.snap(0.0f);
    addressPopoverExpand_.snap(0.0f);

    favorites_.clear();
    recents_.clear();
    readingList_.clear();
    bookmarks_.clear();

    // Load wallpapers dynamically from SafariShell/Resources/Assets/Components/wallpapers/manifest.json
    {
        std::error_code ec;
        const auto dir = (BrowserSettingsStore::componentsDir() / "wallpapers").string();
        {
            std::string manifestPath = std::string(dir) + "/manifest.json";
            Json root;
            if (std::filesystem::exists(manifestPath, ec) && Json::loadFile(manifestPath, root) && root.isObject()) {
                const Json& arr = root.get("wallpapers");
                if (arr.isArray()) {
                    for (const auto& w : arr.aval) {
                        if (!w.isObject()) continue;
                        std::string id = w.get("id").asString();
                        std::string name = w.get("name").asString(id);
                        std::string file = w.get("file").asString();
                        std::string thumb = w.get("thumbnail").asString();
                        if (id.empty() || file.empty()) continue;
                        std::string fullPath = std::string(dir) + "/" + file;
                        std::string thumbPath = thumb.empty() ? fullPath : (std::string(dir) + "/" + thumb);
                        wallpapers_.push_back({id, name, fullPath, thumbPath});
                    }
                }
            }
        }
    }

    privacyEngine_.load();
    const auto& sd = settingsStore_.data();
    showRecentlyViewed_ = sd.showRecentlyViewed;
    showBackgroundImg_ = sd.showBackgroundImage;
    showFavorites_ = sd.showFavoritesInStartPage;
    showPrivacyReport_ = sd.showPrivacyReportInStartPage;
    selectedWallpaperIdx_ = std::clamp(sd.startPageWallpaperIndex, 0, std::max(0, (int)wallpapers_.size() - 1));
    if (privateMode_) {
        windowCfg_.title = "Safarium — Private Browsing";
        setDarkMode(true, true);
    }

    historyScroll_.vertical = true;
    historyScroll_.horizontal = false;
    historyScroll_.elastic = true;
    historyScroll_.showsIndicators = true;
    historyScroll_.autoHide = true;
    historyScroll_.tick(2.0f);

    settingsSheet_.size = {720.0f, 472.0f};
    settingsSheet_.margin = 68.0f;
    settingsSheet_.dismissOnEscape = true;
    settingsSheet_.dismissOnOutsideClick = true;
    settingsSheet_.onDismiss = [this]() {
        settingsSheetOpen_ = false;
        settingsHomepageFocused_ = false;
    };

    for (const auto& eng : BrowserSettingsStore::searchEngines()) {
        settingsSearchPopup_.addItem(eng.name, static_cast<int>(eng.id) + 1);
    }
    settingsSearchPopup_.setValue(static_cast<int>(sd.searchEngine) + 1);
    settingsSearchPopup_.overlay = true;
    settingsSearchPopup_.config.height = 24.0f;
    settingsSearchPopup_.onChange = [this](int val) {
        settingsStore_.data().searchEngine = static_cast<SearchEngineId>(std::max(0, val - 1));
        settingsStore_.save();
    };

    static const char* kOpenOpts[3] = {"Start Page", "Homepage", "Empty Page"};
    for (int i = 0; i < 3; ++i) {
        settingsNewWinPopup_.addItem(kOpenOpts[i], i + 1);
        settingsNewTabPopup_.addItem(kOpenOpts[i], i + 1);
    }
    auto openOptVal = [](const std::string& v) {
        if (v == "Homepage") return 2;
        if (v == "Empty Page") return 3;
        return 1;
    };
    settingsNewWinPopup_.setValue(openOptVal(sd.newWindowsOpenWith));
    settingsNewWinPopup_.overlay = true;
    settingsNewWinPopup_.config.height = 24.0f;
    settingsNewWinPopup_.onChange = [this](int val) {
        static const char* opts[3] = {"Start Page", "Homepage", "Empty Page"};
        settingsStore_.data().newWindowsOpenWith = opts[std::clamp(val - 1, 0, 2)];
        settingsStore_.save();
    };

    settingsNewTabPopup_.setValue(openOptVal(sd.newTabsOpenWith));
    settingsNewTabPopup_.overlay = true;
    settingsNewTabPopup_.config.height = 24.0f;
    settingsNewTabPopup_.onChange = [this](int val) {
        static const char* opts[3] = {"Start Page", "Homepage", "Empty Page"};
        settingsStore_.data().newTabsOpenWith = opts[std::clamp(val - 1, 0, 2)];
        settingsStore_.save();
    };

    settingsDownloadsPopup_.addItem("Downloads", 1);
    settingsDownloadsPopup_.addItem("Desktop", 2);
    settingsDownloadsPopup_.addItem("Ask for each download", 3);
    auto dlLocVal = [](const std::string& p) {
        if (p == "Ask" || p == "Ask for each download") return 3;
        if (p.find("/Desktop") != std::string::npos || p == "Desktop") return 2;
        return 1;
    };
    settingsDownloadsPopup_.setValue(dlLocVal(sd.downloadsLocation));
    settingsDownloadsPopup_.overlay = true;
    settingsDownloadsPopup_.config.height = 24.0f;
    settingsDownloadsPopup_.onChange = [this](int val) {
        std::string homeStr = safariumHomeDir(); const char* home = homeStr.c_str();
        std::string h = home ? home : ".";
        if (val == 2) settingsStore_.data().downloadsLocation = h + "/Desktop";
        else if (val == 3) settingsStore_.data().downloadsLocation = "Ask for each download";
        else settingsStore_.data().downloadsLocation = h + "/Downloads";
        settingsStore_.save();
        WebEngine::shared().setDownloadsDirectory(settingsStore_.data().downloadsLocation);
    };

    settingsHomepageEdit_.setText(sd.homepage);

    clearHistorySheet_.size = {400.0f, 236.0f};
    clearHistorySheet_.margin = 68.0f;
    clearHistorySheet_.dismissOnEscape = true;
    clearHistorySheet_.dismissOnOutsideClick = true;
    clearHistorySheet_.onDismiss = [this]() { clearHistorySheetOpen_ = false; };

    WebEngine::shared().applySettings(sd);

    syncStoresToUi();
    setupToolbar();
}

SafariumApp::~SafariumApp() {
    closeWebTabs();
}

void SafariumApp::closeWebTabs() {
    bar_.downloads.entries.clear();
    if (extensionPopupTab_) {
        extensionPopupTab_->close();
        extensionPopupTab_.reset();
    }
    for (auto& slot : webTabs_) {
        if (slot.tab) {
            slot.tab->close();
            slot.tab.reset();
        }
    }
}

void SafariumApp::openDefaultPage(const std::string& choice) {
    if (choice == "Homepage") navigateActiveTab(settingsStore_.data().homepage);
    else if (choice == "Empty Page") navigateActiveTab("about:blank");
}

void SafariumApp::openInitialTabs(bool restore) {
    primaryWindow_ = restore;
    int active = tabGroupStore_.activeIndex();
    if (restore && !privateMode_ && settingsStore_.data().restoreSessionOnLaunch &&
        !tabGroupStore_.groups()[active].tabs.empty()) {
        loadTabGroup(active);
    } else {
        openDefaultPage(settingsStore_.data().newWindowsOpenWith);
    }
}

void SafariumApp::saveSession() {
    if (privateMode_) return;
    std::vector<TabGroupTab> tabs;
    int selected = 0;
    for (int i = 0; i < (int)bar_.tabs.size(); ++i) {
        const auto& tab = bar_.tabs[i];
        if (tab.address.starts_with("devtools:") || tab.address.starts_with("data:")) continue;
        if (i == bar_.selected) selected = (int)tabs.size();
        tabs.push_back({tab.title, tab.address, tab.pinned});
    }
    tabGroupStore_.updateGroupTabs(tabGroupStore_.activeIndex(), tabs, selected);
}

void SafariumApp::refreshExtensionButtons() {
    // 3. Extensions capsule built dynamically from real enabled extensions in extensionStore_
    bar_.extensions.buttons.clear();
    {
        std::vector<const InstalledExtension*> enabledExts;
        for (const auto& e : extensionStore_.extensions()) {
            if (e.enabled && (!privateMode_ || e.allowInPrivate)) enabledExts.push_back(&e);
        }
        for (int i = 0; i < (int)enabledExts.size(); ++i) {
            std::string extId = enabledExts[i]->id;
            ToolbarButton b;
            b.size = 16.0f;
            b.opticalOffset = {0.0f, 0.0f};
            b.badge = "";
            b.toolTip = enabledExts[i]->name;
            b.artwork = [this, extId](const ElementContext& c, DrawList& out, Rect r, float a) {
                auto it = images_.find("ext_ico:" + extId);
                if (it != images_.end() && it->second) {
                    ImageStyle st;
                    st.layer = ImageLayer::Main;
                    st.scale = ImageScale::Fill;
                    st.opacity = a;
                    st.radius = 3.8f;
                    out.drawImage(it->second, r, st);
                    return;
                }
                Vec4 ink = c.darkMode ? Vec4::rgba(1, 1, 1, 0.78f * a) : Vec4::rgba(0, 0, 0, 0.68f * a);
                putTextCmd(c, out, "sf:puzzlepiece.extension", r.center().x, r.center().y, 13.0f, FontWeight::Regular, ink, 1);
            };
            bar_.extensions.buttons.push_back(b);
        }
    }
    bar_.layout(vpW_, vpH_);
}

void SafariumApp::setupToolbar() {
    // 1. Default Tab (single Start Page matching SafariShell)
    bar_.tabs = {
        {"Start Page", "", {}},
    };
    histories_.resize(bar_.tabs.size());
    for (size_t i = 0; i < bar_.tabs.size(); ++i) {
        if (!bar_.tabs[i].address.empty()) {
            histories_[i].stack = {"", bar_.tabs[i].address};
            histories_[i].cursor = 1;
        } else {
            histories_[i].stack = {""};
            histories_[i].cursor = 0;
        }
    }
    bar_.selected = 0;

    bar_.recentlyClosed.clear();

    // 2. Downloads Popover entries
    syncDownloadsToUi();
    bar_.downloads.onAction = [this](int idx, const std::string& action) {
        if (action == "reveal" || action == "open") {
            std::string target;
            if (idx >= 0 && idx < (int)bar_.downloads.entries.size() && !bar_.downloads.entries[idx].path.empty()) {
                target = bar_.downloads.entries[idx].path;
            } else {
                target = settingsStore_.data().downloadsLocation;
                if (target.empty() || target == "Ask for each download") target = safariumHomeDir() + "/Downloads";
            }
            std::string escaped;
            for (char c : target) {
                if (c == '\'' ) escaped += "'\\''";
                else escaped.push_back(c);
            }
#if defined(__APPLE__)
            std::string cmd = (action == "reveal" && idx >= 0 && idx < (int)bar_.downloads.entries.size() && !bar_.downloads.entries[idx].path.empty())
                ? ("open -R '" + escaped + "' >/dev/null 2>&1 &")
                : ("open '" + escaped + "' >/dev/null 2>&1 &");
            std::system(cmd.c_str());
#elif defined(_WIN32)
            auto path = std::filesystem::path(target).make_preferred();
            if (action == "reveal" && idx >= 0 && idx < (int)bar_.downloads.entries.size() && !bar_.downloads.entries[idx].path.empty()) {
                const auto args = L"/select,\"" + path.wstring() + L"\"";
                ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
            } else {
                ShellExecuteW(nullptr, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            }
#else
            std::string dir = target;
            auto sl = dir.find_last_of('/');
            if (sl != std::string::npos) dir = dir.substr(0, sl);
            std::string escDir;
            for (char c : dir) { if (c == '\'') escDir += "'\\''"; else escDir.push_back(c); }
            std::string cmd = "xdg-open '" + escDir + "' >/dev/null 2>&1 &";
            std::system(cmd.c_str());
#endif
        } else if (action == "remove" && idx >= 0 && idx < (int)bar_.downloads.entries.size()) {
            const auto& entry = bar_.downloads.entries[idx];
            if (!privateMode_ && !entry.path.empty()) downloadsStore_.removeByPath(entry.path);
            for (auto& [id, row] : cefDownloadIdx_) {
                if (row == idx) row = -1;
                else if (row > idx) --row;
            }
        }
    };

    // Website Settings Page Zoom PopUpButton (WebsiteSettingsPopoverController.swift:62)
    {
        static const int kZoomVals[] = {50, 75, 85, 100, 115, 125, 150, 175, 200, 250, 300};
        for (int z : kZoomVals) wsZoomPopup_.addItem(std::to_string(z) + "%", z);
        wsZoomPopup_.setValue(100);
        wsZoomPopup_.overlay = true;
        wsZoomPopup_.config.height = 24.0f;
        wsZoomPopup_.onChange = [this](int val) { applyZoomToActiveTab(val); };
    }

    refreshExtensionButtons();

    // 4. Page Menu items (exact PageMenuPopoverController.swift items via BrowserToolbar's native ContextMenu!)
    bar_.pageItems = {
        {"Hide Distracting Items…", 1, true, {}, "sf:eye.slash", {}, false, 10.5f},
        {"Describe Extension…",     2, true, {}, "sf:puzzlepiece.extension"},
        {"Notify Me…",              3, true, {}, "sf:bell"},
        {},
        {"Zoom", 0, true,
         {{"50%", 50}, {"75%", 75}, {"85%", 85}, {"100%", 100}, {"115%", 115},
          {"125%", 125}, {"150%", 150}, {"175%", 175}, {"200%", 200}, {"250%", 250}, {"300%", 300}},
         "sf:plus.magnifyingglass", "100%", true},
        {"Find on Page…",     7, true, {}, "sf:doc.text.magnifyingglass"},
        {"Reload Page",       8, true, {}, "sf:arrow.clockwise"},
        {"Save Page as PDF…", 9, true, {}, "sf:printer"},
        {"Mute / Unmute Tab", 11, true, {}, "sf:speaker.slash"},
        {},
        {"Website Settings…", 10, true, {}, "sf:gearshape", {}, false, 11.5f},
        {"Show Hidden Items", 12, true, {}, "sf:arrow.uturn.backward"},
        {"Cancel", 13},

    };
    bar_.preparePageMenu = [this] {
        auto& items = bar_.pageItems;
        int idx = bar_.selected;
        bool live = idx >= 0 && idx < (int)webTabs_.size() && webTabs_[idx].tab;
        bool picking = live && !webTabs_[idx].pickerHost.empty();
        items.front().label = picking ? "Done" : "Hide Distracting Items…";
        items.front().enabled = live && (!picking || !webTabs_[idx].pendingSelectors.empty());
        items.back().hidden = !picking;
        items[items.size()-2].hidden = !live || picking ||
            !distractionStore_.hiddenCountForHost(extractDomain(bar_.tabs[idx].address));
    };
    bar_.onPageItem = [this](int id) {
        if (id >= 50 && id <= 300) {
            applyZoomToActiveTab(id);
        } else if (id == 1 || id == 12 || id == 13) {
            int idx = bar_.selected;
            if (idx < 0 || idx >= (int)webTabs_.size() || !webTabs_[idx].tab) return;
            auto& slot = webTabs_[idx];
            auto host = extractDomain(bar_.tabs[idx].address);
            if (id == 13 || !slot.pickerHost.empty()) {
                finishDistractionControl(id == 1);
            } else if (id == 12) {
                slot.tab->executeJavaScript(distraction::showHiddenItemsScript(selectorJson(distractionStore_, host)));
                if (!privateMode_) distractionStore_.clearHost(host);
            } else if (!host.empty()) {
                slot.pickerHost = host;
                slot.tab->executeJavaScript(distraction::enterPickerScript(selectorJson(distractionStore_, host)));
            }
        } else if (id == 2) {
            setSettingsSheetOpen(true);
            settingsTab_ = 4;
        } else if (id == 3) {
            if (bar_.selected >= 0 && bar_.selected < (int)bar_.tabs.size() && !bar_.tabs[bar_.selected].address.empty()) {
                notifyMeStore_.addTask(bar_.tabs[bar_.selected].address, "Notify on page updates");
            }
        } else if (id == 7) {
            setFindBarOpen(!findBarOpen_);
            if (findBarOpen_) findBarFocused_ = true;
        } else if (id == 8) {
            if (bar_.selected >= 0 && bar_.selected < (int)webTabs_.size() && webTabs_[bar_.selected].tab) {
                webTabs_[bar_.selected].tab->reload(false);
            }
        } else if (id == 9) {
            saveActivePageAsPdf();
        } else if (id == 11) {
            toggleMuteTab(bar_.selected);
        } else if (id == 10) {
            setWebsiteSettingsOpen(true);
        }
    };

    // 5. Tab context menu enrichment (matching Safari/ToolbarPreview)
    bar_.prepareTabMenu = [this](int index, std::vector<ContextMenu::Item>& items) {
        ContextMenu::Item groups{"Move to Tab Group"};
        ContextMenu::Item create{"New Tab Group with This Tab"};
        create.action = [this, index] { moveTabToGroup(index, tabGroupStore_.createGroup("")); };
        groups.children.push_back(std::move(create));
        const auto& all = tabGroupStore_.groups();
        for (int i = 0; i < (int)all.size(); ++i) {
            ContextMenu::Item group{all[i].name};
            group.checked = i == tabGroupStore_.activeIndex();
            group.enabled = !group.checked;
            group.action = [this, index, i] { moveTabToGroup(index, i); };
            groups.children.push_back(std::move(group));
        }
        ContextMenu::Item move{"Move Tab to New Window"};
        move.enabled = bar_.tabs.size() > 1;
        move.action = [this, index] {
            if (index < 0 || index >= (int)bar_.tabs.size()) return;
            auto child = std::make_shared<SafariumApp>(privateMode_);
            child->navigateActiveTab(bar_.tabs[index].address, bar_.tabs[index].title);
            if (openWindow(child, WindowKind::Independent)) closeTab(index);
        };
        if (items.size() >= 2 && !privateMode_) items.insert(items.end() - 2, {move, groups});
    };

    // 6. Address Bar Focus Panel (Safarium Favorites / Recently Viewed / Reading List inside BrowserToolbar's native panel!)
    bar_.addressPanelHeight = 460.0f;
    bar_.drawAddressContent = [this](const ElementContext& ctx, DrawList& out, Rect b) {
        drawAddressPanelContent(ctx, out, b);
    };
    bar_.addressInput = [this](const InputEvent& ev, Rect b) {
        handleAddressPanelInput(ev, b);
    };

    // 7. Detached Tab Drag Preview (renders real web frame when available, else clean themed card)
    bar_.drawDragPreview = [this](const ElementContext& c, DrawList& out, int index, Rect b) {
        if (index < 0 || index >= (int)bar_.tabs.size()) return;
        bool isStart = bar_.tabs[index].address.empty();
        if (!isStart && index < (int)webTabs_.size() && webTabs_[index].frame) {
            ImageStyle st;
            st.layer = ImageLayer::Overlay;
            st.scale = ImageScale::Fill;
            st.radius = 6.0f;
            out.drawImage(webTabs_[index].frame, b, st);
        } else {
            out.uiOverlayRects.push_back(makeRectCmd(c, b, 6.0f, Vec4::hex(c.darkMode ? 0x1C1C1E : 0xF2F2F7)));
            std::string label = isStart ? "Start Page" : extractDomain(bar_.tabs[index].address);
            putTextCmd(c, out, label, b.center().x, b.center().y, 12.0f, FontWeight::Semibold,
                       Vec4::hex(c.darkMode ? 0xffffff : 0x1d1d1f, 0.78f), 1, 2);
        }
    };

    // 8. Wire EVERY BrowserToolbar action to real browser state
    bar_.onAction = [this](A act, int idx) {
        syncHistoriesSize();
        switch (act) {
        case A::Sidebar:
            setSidebarOpen(!sidebarOpen_);
            break;
        case A::Overview:
            setTabOverviewOpen(!tabOverviewOpen_);
            break;
        case A::Back: {
            syncWebTabsSize();
            if (bar_.selected >= 0 && bar_.selected < (int)webTabs_.size() &&
                webTabs_[bar_.selected].tab && webTabs_[bar_.selected].canGoBack) {
                webTabs_[bar_.selected].tab->goBack();
                break;
            }
            if (bar_.selected >= 0 && bar_.selected < (int)histories_.size()) {
                auto& h = histories_[bar_.selected];
                if (h.cursor > 0) {
                    h.cursor--;
                    std::string target = h.stack[h.cursor];
                    auto& t = bar_.tabs[bar_.selected];
                    t.address = target;
                    if (target.empty()) {
                        t.title = "Start Page";
                        t.favicon = {};
                    } else if (target == "safarium://history") {
                        t.title = "History";
                        t.favicon = {};
                    } else {
                        std::string dom = extractDomain(target);
                        t.title = dom;
                        t.favicon = makeDomainArtwork(dom);
                        ensureWebTabFor(bar_.selected, target);
                    }
                    syncNavState();
                }
            }
            break;
        }
        case A::Forward: {
            syncWebTabsSize();
            if (bar_.selected >= 0 && bar_.selected < (int)webTabs_.size() &&
                webTabs_[bar_.selected].tab && webTabs_[bar_.selected].canGoForward) {
                webTabs_[bar_.selected].tab->goForward();
                break;
            }
            if (bar_.selected >= 0 && bar_.selected < (int)histories_.size()) {
                auto& h = histories_[bar_.selected];
                if (h.cursor + 1 < (int)h.stack.size()) {
                    h.cursor++;
                    std::string target = h.stack[h.cursor];
                    auto& t = bar_.tabs[bar_.selected];
                    t.address = target;
                    if (target.empty()) {
                        t.title = "Start Page";
                        t.favicon = {};
                    } else if (target == "safarium://history") {
                        t.title = "History";
                        t.favicon = {};
                    } else {
                        std::string dom = extractDomain(target);
                        t.title = dom;
                        t.favicon = makeDomainArtwork(dom);
                        ensureWebTabFor(bar_.selected, target);
                    }
                    syncNavState();
                }
            }
            break;
        }
        case A::Reload: {
            syncWebTabsSize();
            if (bar_.selected >= 0 && bar_.selected < (int)webTabs_.size() && webTabs_[bar_.selected].tab) {
                webTabs_[bar_.selected].tab->reload(false);
            }
            break;
        }
        case A::Share: {
            openShareMenu();
            break;
        }
        case A::Navigate: {
            if (bar_.selected >= 0 && bar_.selected < (int)bar_.tabs.size()) {
                std::string raw = bar_.tabs[bar_.selected].address;
                navigateActiveTab(raw);
            }
            break;
        }
        case A::Select:
            setTabOverviewOpen(false);
            scrollY_ = 0.0f;
            syncNavState();
            if (bar_.selected >= 0 && bar_.selected < (int)bar_.tabs.size()) {
                const auto& addr = bar_.tabs[bar_.selected].address;
                if (!addr.empty() && addr.rfind("safarium://", 0) != 0) {
                    ensureWebTabFor(bar_.selected, addr);
                }
            }
            break;
        case A::NewTab:
            setTabOverviewOpen(false);
            syncHistoriesSize();
            syncWebTabsSize();
            syncStoresToUi();
            openDefaultPage(settingsStore_.data().newTabsOpenWith);
            syncNavState();
            break;
        case A::Close: {
            bool wasDevTools = false;
            if (idx >= 0 && idx < (int)webTabs_.size()) {
                if (webTabs_[idx].url.rfind("devtools://", 0) == 0) wasDevTools = true;
                if (idx < (int)histories_.size()) histories_.erase(histories_.begin() + idx);
                if (webTabs_[idx].tab) webTabs_[idx].tab->close();
                webTabs_.erase(webTabs_.begin() + idx);
            }
            if (wasDevTools) {
                for (auto& slot : webTabs_) {
                    if (slot.tab) slot.tab->clearDevToolsOverlay();
                }
            }
            syncWebTabsSize();
            syncHistoriesSize();
            syncNavState();
            restoreZoomForActiveTab();
            break;
        }
        case A::Duplicate:
            duplicateTab(idx);
            syncNavState();
            break;
        case A::Reorder:
        case A::Pin:
            reconcileWebTabsOrder();
            syncHistoriesSize();
            syncNavState();
            break;
        case A::Extension:
            setExtensionPopoverIdx((activeExtensionPopoverIdx_ == idx) ? -1 : idx);
            break;
        case A::ManageExtension:
            setExtensionPopoverIdx(-1);
            settingsTab_ = 4;
            setSettingsSheetOpen(true);
            break;
        default:
            break;
        }
    };

    bar_.layout(vpW_, vpH_);
    syncNavState();
}

void SafariumApp::syncHistoriesSize() {
    if (histories_.size() != bar_.tabs.size()) {
        histories_.resize(bar_.tabs.size());
        for (size_t i = 0; i < bar_.tabs.size(); ++i) {
            if (histories_[i].stack.empty()) {
                histories_[i].stack.push_back(bar_.tabs[i].address);
                histories_[i].cursor = 0;
            }
        }
    }
}

void SafariumApp::syncNavState() {
    syncHistoriesSize();
    if (bar_.selected >= 0 && bar_.selected < (int)histories_.size()) {
        const auto& h = histories_[bar_.selected];
        bar_.canGoBack = (h.cursor > 0);
        bar_.canGoForward = (h.cursor + 1 < (int)h.stack.size());
        bar_.canShare = !bar_.tabs[bar_.selected].address.empty();
    } else {
        bar_.canGoBack = false;
        bar_.canGoForward = false;
        bar_.canShare = false;
    }
    bar_.sidebarVisible = sidebarOpen_;
}

bool SafariumApp::activeTabIsStartPage() const {
    if (bar_.tabs.empty() || bar_.selected < 0 || bar_.selected >= (int)bar_.tabs.size()) return true;
    return bar_.tabs[bar_.selected].address.empty();
}

void SafariumApp::syncWebTabsSize() {
    if (webTabs_.size() != bar_.tabs.size()) {
        size_t oldSz = webTabs_.size();
        webTabs_.resize(bar_.tabs.size());
        for (size_t i = oldSz; i < webTabs_.size(); ++i) {
            if (webTabs_[i].slotId == 0) webTabs_[i].slotId = nextTabSlotId_++;
        }
    }
    for (auto& s : webTabs_) {
        if (s.slotId == 0) s.slotId = nextTabSlotId_++;
    }
}

int SafariumApp::findTabIndexBySlotId(uint64_t slotId) const {
    if (slotId == 0) return -1;
    for (int i = 0; i < (int)webTabs_.size(); ++i) {
        if (webTabs_[i].slotId == slotId) return i;
    }
    return -1;
}

void SafariumApp::reconcileWebTabsOrder() {
    std::vector<WebTabSlot> oldSlots = std::move(webTabs_);
    std::vector<bool> used(oldSlots.size(), false);
    webTabs_.clear();
    webTabs_.resize(bar_.tabs.size());
    for (size_t i = 0; i < bar_.tabs.size(); ++i) {
        const std::string& addr = bar_.tabs[i].address;
        int match = -1;
        for (size_t j = 0; j < oldSlots.size(); ++j) {
            if (!used[j] && oldSlots[j].url == addr && !addr.empty()) {
                match = (int)j;
                break;
            }
        }
        if (match < 0 && addr.empty()) {
            for (size_t j = 0; j < oldSlots.size(); ++j) {
                if (!used[j] && oldSlots[j].url.empty()) {
                    match = (int)j;
                    break;
                }
            }
        }
        if (match >= 0) {
            used[match] = true;
            webTabs_[i] = std::move(oldSlots[match]);
        } else {
            webTabs_[i].slotId = nextTabSlotId_++;
            webTabs_[i].url = addr;
        }
        updateTabAudioIndicator((int)i);
    }
}

void SafariumApp::updateTabAudioIndicator(int idx) {
    if (idx < 0 || idx >= (int)bar_.tabs.size() || idx >= (int)webTabs_.size()) return;
    bool muted = webTabs_[idx].muted;
    bool audible = webTabs_[idx].audible;
    if (muted) {
        bar_.tabs[idx].pageIndicator = [](const ElementContext& c, DrawList& out, Rect r, float a) {
            putTextCmd(c, out, "sf:speaker.slash.fill", r.center().x, r.center().y,
                       11.5f, FontWeight::Medium, Vec4::rgba(0.95f, 0.30f, 0.25f, a), 1, 1);
        };
    } else if (audible) {
        bar_.tabs[idx].pageIndicator = [](const ElementContext& c, DrawList& out, Rect r, float a) {
            putTextCmd(c, out, "sf:speaker.wave.2.fill", r.center().x, r.center().y,
                       11.5f, FontWeight::Medium, Vec4::rgba(0.0f, 0.48f, 1.0f, a), 1, 1);
        };
    } else {
        bar_.tabs[idx].pageIndicator = {};
    }
}

void SafariumApp::reorderTab(int from, int to) {
    if (from == to || from < 0 || to < 0 || from >= (int)bar_.tabs.size() || to >= (int)bar_.tabs.size()) return;
    syncWebTabsSize();
    syncHistoriesSize();
    auto movedTab = std::move(bar_.tabs[from]);
    bar_.tabs.erase(bar_.tabs.begin() + from);
    bar_.tabs.insert(bar_.tabs.begin() + to, std::move(movedTab));
    auto movedWeb = std::move(webTabs_[from]);
    webTabs_.erase(webTabs_.begin() + from);
    webTabs_.insert(webTabs_.begin() + to, std::move(movedWeb));
    auto movedHist = std::move(histories_[from]);
    histories_.erase(histories_.begin() + from);
    histories_.insert(histories_.begin() + to, std::move(movedHist));
    if (bar_.selected == from) bar_.selected = to;
    else if (from < bar_.selected && bar_.selected <= to) --bar_.selected;
    else if (to <= bar_.selected && bar_.selected < from) ++bar_.selected;
    bar_.layout(vpW_, vpH_);
    syncNavState();
}

void SafariumApp::togglePinTab(int idx) {
    if (idx < 0 || idx >= (int)bar_.tabs.size()) return;
    bool pin = bar_.tabs[idx].pinned = !bar_.tabs[idx].pinned;
    int at = 0;
    for (const auto& t : bar_.tabs) at += t.pinned ? 1 : 0;
    at -= pin ? 1 : 0;
    reorderTab(idx, std::clamp(at, 0, (int)bar_.tabs.size() - 1));
}

void SafariumApp::toggleMuteTab(int idx) {
    syncWebTabsSize();
    if (idx < 0 || idx >= (int)webTabs_.size()) return;
    webTabs_[idx].muted = !webTabs_[idx].muted;
    if (webTabs_[idx].tab) {
        webTabs_[idx].tab->setAudioMuted(webTabs_[idx].muted);
    }
    updateTabAudioIndicator(idx);
}

bool SafariumApp::isTabMuted(int idx) const {
    if (idx < 0 || idx >= (int)webTabs_.size()) return false;
    return webTabs_[idx].muted;
}

void SafariumApp::setTabAudioPlaying(int idx, bool playing) {
    syncWebTabsSize();
    if (idx < 0 || idx >= (int)webTabs_.size()) return;
    webTabs_[idx].audible = playing;
    updateTabAudioIndicator(idx);
}

bool SafariumApp::isTabAudioPlaying(int idx) const {
    if (idx < 0 || idx >= (int)webTabs_.size()) return false;
    return webTabs_[idx].audible;
}

void SafariumApp::setWebFullscreen(bool fs) {
    if (webFullscreen_ == fs) return;
    webFullscreen_ = fs;
    if (bar_.selected >= 0 && bar_.selected < (int)webTabs_.size() && webTabs_[bar_.selected].tab) {
        if (fs) {
            webTabs_[bar_.selected].tab->resize((int)std::round(vpW_), (int)std::round(vpH_), 2.0f);
        } else {
            Rect cb = contentBounds();
            webTabs_[bar_.selected].tab->resize(
                std::max(320, (int)std::round(cb.w)),
                std::max(240, (int)std::round(vpH_ - Metrics::kToolbarHeight)), 2.0f);
        }
    }
}

void SafariumApp::saveActivePageAsPdf(const std::string& path,
                                      std::function<void(const std::string&, bool)> onDone) {
    syncWebTabsSize();
    if (bar_.selected < 0 || bar_.selected >= (int)webTabs_.size() || !webTabs_[bar_.selected].tab) {
        if (onDone) onDone(path, false);
        return;
    }
    std::string outPath = path;
    if (outPath.empty()) {
        std::string dir = settingsStore_.data().downloadsLocation;
        if (dir.empty()) dir = std::filesystem::temp_directory_path().string();
        std::string title = (bar_.selected < (int)bar_.tabs.size() && !bar_.tabs[bar_.selected].title.empty())
                                ? bar_.tabs[bar_.selected].title
                                : "SafariumPage";
        std::string safe;
        for (char ch : title) {
            if (std::isalnum((unsigned char)ch) || ch == '-' || ch == '_') safe.push_back(ch);
            else if (ch == ' ') safe.push_back('_');
            if (safe.size() >= 36) break;
        }
        if (safe.empty()) safe = "SafariumPage";
        outPath = dir + "/" + safe + ".pdf";
    }
    webTabs_[bar_.selected].tab->printToPdf(outPath, [this, onDone](const std::string& savedPath, bool ok) {
        if (ok) {
            std::string fname = savedPath;
            auto slash = fname.find_last_of("/\\");
            if (slash != std::string::npos) fname = fname.substr(slash + 1);
            bar_.downloads.entries.insert(bar_.downloads.entries.begin(), {fname, "PDF Saved", 1.0f});
            bar_.downloads.entries.front().path = savedPath;
            for (auto& [k, v] : cefDownloadIdx_) if (v >= 0) ++v;
            if (!privateMode_) downloadsStore_.recordDownload(fname, "PDF Saved", savedPath, true);
        }
        if (onDone) onDone(savedPath, ok);
    });
}

void SafariumApp::openWebContextMenu(const WebContextMenuParams& params) {
    webContextParams_ = params;
    std::vector<ContextMenu::Item> items;
    if (!params.linkUrl.empty()) {
        items.push_back({"Open Link in New Tab", 101, true, {}, "sf:plus.square.on.square"});
        items.push_back({"Copy Link", 102, true, {}, "sf:link"});
        items.push_back({});
    }
    items.push_back({"Back", 103, params.canGoBack, {}, "sf:chevron.left"});
    items.push_back({"Forward", 104, params.canGoForward, {}, "sf:chevron.right"});
    items.push_back({"Reload", 105, true, {}, "sf:arrow.clockwise"});
    items.push_back({});
    items.push_back({"Copy", 106, !params.selectionText.empty(), {}, "sf:doc.on.doc"});
    items.push_back({"Paste", 107, params.isEditable, {}, "sf:doc.on.clipboard"});
    items.push_back({});
    bool muted = isTabMuted(bar_.selected);
    items.push_back({muted ? "Unmute Tab" : "Mute Tab", 108, true, {}, muted ? "sf:speaker.wave.2" : "sf:speaker.slash"});
    items.push_back({"Save Page as PDF…", 109, true, {}, "sf:printer"});
    items.push_back({"Inspect Element", 110, true, {}, "sf:hammer"});

    Rect cb = contentBounds();
    float sx = (webFullscreen_ ? 0.0f : cb.x) + (float)params.x;
    float sy = (webFullscreen_ ? 0.0f : Metrics::kToolbarHeight) + (float)params.y;
    webContextMenu_.open({sx, sy}, std::move(items), vpW_, vpH_);
}

void SafariumApp::triggerWebContextMenuAction(int actionId) {
    webContextMenu_.close();
    if (actionId <= 0) return;
    switch (actionId) {
    case 101: // Open Link in New Tab
        if (!webContextParams_.linkUrl.empty()) {
            std::string u = webContextParams_.linkUrl;
            std::string dom = extractDomain(u);
            bar_.tabs.push_back({dom.empty() ? "New Tab" : dom, u, makeDomainArtwork(dom)});
            syncHistoriesSize();
            syncWebTabsSize();
            selectTab((int)bar_.tabs.size() - 1);
            ensureWebTabFor(bar_.selected, u);
        }
        break;
    case 102: // Copy Link
        if (!webContextParams_.linkUrl.empty()) setClipboardText(webContextParams_.linkUrl);
        break;
    case 103:
        if (bar_.onAction) bar_.onAction(BrowserToolbar::Action::Back, bar_.selected);
        break;
    case 104:
        if (bar_.onAction) bar_.onAction(BrowserToolbar::Action::Forward, bar_.selected);
        break;
    case 105:
        if (bar_.onAction) bar_.onAction(BrowserToolbar::Action::Reload, bar_.selected);
        break;
    case 106:
        if (bar_.selected >= 0 && bar_.selected < (int)webTabs_.size() && webTabs_[bar_.selected].tab)
            webTabs_[bar_.selected].tab->copySelection();
        break;
    case 107:
        if (bar_.selected >= 0 && bar_.selected < (int)webTabs_.size() && webTabs_[bar_.selected].tab)
            webTabs_[bar_.selected].tab->pasteClipboard();
        break;
    case 108:
        toggleMuteTab(bar_.selected);
        break;
    case 109:
        saveActivePageAsPdf();
        break;
    case 110:
        openDevToolsForActiveTab(webContextParams_.x, webContextParams_.y);
        break;
    default:
        break;
    }
}

void SafariumApp::answerJsDialog(bool ok, const std::string& promptInput) {
    if (!jsDialogSheet_.isOpen()) return;
    std::string reply = promptInput.empty() ? jsDialogEdit_.text : promptInput;
    int idx = jsDialogTabIdx_;
    jsDialogSheet_.dismiss();
    jsDialogInputFocused_ = false;
    jsDialogTabIdx_ = -1;
    if (idx >= 0 && idx < (int)webTabs_.size() && webTabs_[idx].tab) {
        webTabs_[idx].tab->respondToJsDialog(ok, reply);
    }
}

void SafariumApp::answerFileDialog(const std::vector<std::string>& paths) {
    if (!fileDialogSheet_.isOpen()) return;
    int idx = fileDialogTabIdx_;
    fileDialogSheet_.dismiss();
    fileDialogInputFocused_ = false;
    fileDialogTabIdx_ = -1;
    if (choosingWallpaper_) {
        choosingWallpaper_ = false;
        if (!paths.empty()) {
            if (auto image = loadImageFile(paths.front())) {
                images_["customWallpaper"] = std::move(image);
                settingsStore_.data().customWallpaperPath = paths.front();
                settingsStore_.data().showBackgroundImage = showBackgroundImg_ = true;
                settingsStore_.save();
            }
        }
        return;
    }
    if (idx >= 0 && idx < (int)webTabs_.size() && webTabs_[idx].tab) {
        webTabs_[idx].tab->respondToFileDialog(paths);
    }
}

void SafariumApp::ensureWebTabFor(int index, const std::string& url) {
    syncWebTabsSize();
    if (index < 0 || index >= (int)webTabs_.size()) return;
    if (url.empty() || url.rfind("safarium://", 0) == 0) return;
    if (!WebEngine::shared().isAvailable()) return;

    auto& slot = webTabs_[index];
    if (slot.slotId == 0) slot.slotId = nextTabSlotId_++;
    uint64_t sid = slot.slotId;
    Rect cb = contentBounds();
    int w = std::max(320, (int)std::round(webFullscreen_ ? vpW_ : cb.w));
    int h = std::max(240, (int)std::round(webFullscreen_ ? vpH_ : (vpH_ - Metrics::kToolbarHeight)));

    if (!slot.tab) {
        WebTabCallbacks cbs;
        cbs.privateMode = privateMode_;
        cbs.initialDarkMode = darkMode_;
        cbs.onLoadStart = [this, sid](const std::string&) {
            int idx = findTabIndexBySlotId(sid);
            if (idx < 0) return;
            auto& slot = webTabs_[idx];
            slot.readerMode = false;
            slot.pickerHost.clear();
            slot.pendingSelectors.clear();
        };
        cbs.onConsoleMessage = [this, sid](const std::string& message) {
            constexpr std::string_view prefix = "__SX_DISTRACT__:";
            if (!message.starts_with(prefix)) return;
            int idx = findTabIndexBySlotId(sid);
            if (idx < 0 || idx != bar_.selected) return;
            auto& slot = webTabs_[idx];
            if (slot.pickerHost.empty() || slot.pickerHost != extractDomain(slot.url)) return;
            Json event;
            if (!Json::parse(message.substr(prefix.size()), event)) return;
            const auto type = event.get("type").asString();
            if (type == "escape") finishDistractionControl(false);
            if (type == "hid") {
                auto selector = event.get("selector").asString();
                if (!selector.empty() && selector.find_first_of("{}") == std::string::npos)
                    slot.pendingSelectors.push_back(std::move(selector));
            }
        };
        cbs.onFavicon = [this](const std::string& rawHost, const std::vector<uint8_t>& png) {
            auto host = BrowserSettingsStore::normalizeHost(rawHost);
            if (host.empty() || host.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789.-_") != std::string::npos) return;
            auto image = lg::loadImage(png);
            if (!image) return;
            images_["ico:" + host] = std::move(image);
            if (privateMode_) return;
            auto dir = std::filesystem::path(safariumCacheDir()) / "Favicons";
            std::error_code ec;
            std::filesystem::create_directories(dir, ec);
            if (!ec) {
                std::ofstream out(dir / (host + ".png"), std::ios::binary);
                out.write(reinterpret_cast<const char*>(png.data()), png.size());
            }
        };
        cbs.onLoadEnd = [this, sid](int status) {
            int idx = findTabIndexBySlotId(sid);
            if (privateMode_ || idx < 0 || idx >= (int)bar_.tabs.size() || status >= 400) return;
            const auto& tab = bar_.tabs[idx];
            if (!tab.address.starts_with("https://") && !tab.address.starts_with("http://")) return;
            historyStore_.recordVisit(tab.address, tab.title);
            syncStoresToUi();
        };
        cbs.onTitleChange = [this, sid](const std::string& title) {
            int idx = findTabIndexBySlotId(sid);
            if (idx >= 0 && idx < (int)bar_.tabs.size() && !title.empty()) {
                bar_.tabs[idx].title = title;
            }
        };
        cbs.onAddressChange = [this, sid](const std::string& newUrl) {
            int idx = findTabIndexBySlotId(sid);
            if (idx >= 0 && idx < (int)bar_.tabs.size() && !newUrl.empty()) {
                bar_.tabs[idx].address = newUrl;
                std::string dom = extractDomain(newUrl);
                if (!dom.empty()) bar_.tabs[idx].favicon = makeDomainArtwork(dom);
                if (idx < (int)webTabs_.size()) webTabs_[idx].url = newUrl;
            }
        };
        cbs.onLoadingStateChange = [this, sid](bool loading, bool back, bool fwd) {
            int idx = findTabIndexBySlotId(sid);
            if (idx >= 0 && idx < (int)webTabs_.size()) {
                webTabs_[idx].isLoading = loading;
                webTabs_[idx].canGoBack = back;
                webTabs_[idx].canGoForward = fwd;
                if (idx == bar_.selected) {
                    bar_.canGoBack = back || (idx < (int)histories_.size() && histories_[idx].cursor > 0);
                    bar_.canGoForward = fwd || (idx < (int)histories_.size() && histories_[idx].cursor + 1 < (int)histories_[idx].stack.size());
                }
                if (!loading && webTabs_[idx].tab && idx < (int)bar_.tabs.size()) {
                    std::string host = extractDomain(bar_.tabs[idx].address);
                    if (distractionStore_.hiddenCountForHost(host)) {
                        webTabs_[idx].tab->executeJavaScript(distraction::applyRulesScript(selectorJson(distractionStore_, host)));
                    }
                    SiteSettings ss = settingsStore_.siteSettingsForHost(host);
                    if (ss.readerAuto && idx == bar_.selected && !webTabs_[idx].readerMode) toggleReaderMode();
                    webTabs_[idx].tab->setZoomFactor(ss.pageZoom);
                    webTabs_[idx].tab->setColorScheme(darkMode_);
                    if (webTabs_[idx].muted) webTabs_[idx].tab->setAudioMuted(true);
                }
            }
        };
        cbs.onFindResult = [this, sid](int activeMatch, int totalMatches) {
            int idx = findTabIndexBySlotId(sid);
            if (idx >= 0 && idx < (int)webTabs_.size()) {
                webTabs_[idx].findActive = activeMatch;
                webTabs_[idx].findTotal = totalMatches;
            }
        };
        cbs.onContextMenu = [this](const WebContextMenuParams& params) {
            openWebContextMenu(params);
        };
        cbs.onJsDialog = [this, sid](const WebJsDialogRequest& req) {
            int idx = findTabIndexBySlotId(sid);
            jsDialogReq_ = req;
            jsDialogTabIdx_ = idx;
            jsDialogEdit_.setText(req.defaultPrompt);
            jsDialogInputFocused_ = (req.type == WebJsDialogType::Prompt);
            jsDialogSheet_.open();
        };
        cbs.onFileDialog = [this, sid](const WebFileDialogRequest& req) {
            int idx = findTabIndexBySlotId(sid);
            if (idx < 0 || idx >= (int)webTabs_.size()) return;
            if (choosingWallpaper_) {
                if (webTabs_[idx].tab) webTabs_[idx].tab->respondToFileDialog({});
                return;
            }
            fileDialogReq_ = req;
            fileDialogTabIdx_ = idx;
            fileDialogEdit_.setText(req.defaultFilePath);
            fileDialogInputFocused_ = true;
            fileDialogSheet_.open();
        };
        cbs.onFullscreenChange = [this](bool fs) {
            setWebFullscreen(fs);
        };
        cbs.onAudioStateChange = [this, sid](bool audible) {
            int idx = findTabIndexBySlotId(sid);
            if (idx >= 0) setTabAudioPlaying(idx, audible);
        };
        cbs.onOpenNewTab = [this](const std::string& newUrl) {
            std::lock_guard<std::mutex> lk(pendingNewTabMu_);
            pendingNewTabUrls_.push_back(newUrl);
        };
        cbs.onDownloadUpdated = [this](const WebDownloadUpdate& dl) {
            auto fmtSize = [](int64_t b) -> std::string {
                char buf[32];
                if (b >= 1024 * 1024) std::snprintf(buf, sizeof(buf), "%.1f MB", b / (1024.0 * 1024.0));
                else if (b >= 1024) std::snprintf(buf, sizeof(buf), "%.0f KB", b / 1024.0);
                else std::snprintf(buf, sizeof(buf), "%lld B", (long long)b);
                return buf;
            };
            std::string sub = dl.complete
                ? fmtSize(dl.totalBytes > 0 ? dl.totalBytes : dl.receivedBytes)
                : (dl.totalBytes > 0 ? (fmtSize(dl.receivedBytes) + " of " + fmtSize(dl.totalBytes))
                                     : fmtSize(dl.receivedBytes));
            float prog = dl.complete ? 1.0f : (dl.totalBytes > 0 ? std::clamp((float)dl.receivedBytes / (float)dl.totalBytes, 0.0f, 0.99f) : 0.0f);
            auto it = cefDownloadIdx_.find(dl.id);
            if (it == cefDownloadIdx_.end()) {
                bar_.downloads.entries.insert(bar_.downloads.entries.begin(), {dl.filename, sub, prog});
                for (auto& [k, v] : cefDownloadIdx_) if (v >= 0) ++v;
                cefDownloadIdx_[dl.id] = 0;
            } else if (it->second >= 0 && it->second < (int)bar_.downloads.entries.size()) {
                if (!dl.filename.empty()) bar_.downloads.entries[it->second].name = dl.filename;
                bar_.downloads.entries[it->second].detail = sub;
                bar_.downloads.entries[it->second].progress = prog;
            }
            int row = cefDownloadIdx_.at(dl.id);
            if (dl.canceled || dl.complete) cefDownloadIdx_.erase(dl.id);
            if (row < 0) return;
            auto& entry = bar_.downloads.entries[row];
            entry.path = dl.fullPath;
            entry.paused = dl.paused;
            entry.setPaused = dl.setPaused;
            if (dl.canceled) {
                bar_.downloads.entries.erase(bar_.downloads.entries.begin() + row);
                for (auto& [id, index] : cefDownloadIdx_) if (index > row) --index;
                return;
            }
            if (dl.complete && !dl.fullPath.empty()) {
                std::string nm = dl.filename;
                if (nm.empty()) {
                    auto sl = dl.fullPath.find_last_of("/\\");
                    nm = (sl != std::string::npos) ? dl.fullPath.substr(sl + 1) : dl.fullPath;
                }
                if (!privateMode_) downloadsStore_.recordDownload(nm, sub, dl.fullPath, true);
            }
        };
        slot.tab = WebEngine::shared().createTab(url, w, h, 2.0f, std::move(cbs));
        slot.url = url;
        if (slot.muted && slot.tab) slot.tab->setAudioMuted(true);
    } else if (slot.url != url) {
        slot.tab->navigate(url);
        slot.url = url;
    }
}

void SafariumApp::applyZoomToActiveTab(int percent) {
    zoomPercent_ = std::clamp(percent, 50, 300);
    wsZoomPopup_.setValue(zoomPercent_);
    if (bar_.pageItems.size() > 4) {
        bar_.pageItems[4].detail = std::to_string(zoomPercent_) + "%";
    }
    syncWebTabsSize();
    if (bar_.selected >= 0 && bar_.selected < (int)bar_.tabs.size()) {
        std::string host = extractDomain(bar_.tabs[bar_.selected].address);
        if (!host.empty()) {
            SiteSettings ss = settingsStore_.siteSettingsForHost(host);
            ss.pageZoom = zoomPercent_ / 100.0f;
            settingsStore_.setSiteSettingsForHost(host, ss);
        }
        if (bar_.selected < (int)webTabs_.size() && webTabs_[bar_.selected].tab) {
            webTabs_[bar_.selected].tab->setZoomFactor(zoomPercent_ / 100.0f);
        }
    }
}

void SafariumApp::restoreZoomForActiveTab() {
    syncWebTabsSize();
    int pct = static_cast<int>(std::lround(settingsStore_.data().defaultPageZoom * 100.0f));
    if (bar_.selected >= 0 && bar_.selected < (int)bar_.tabs.size()) {
        std::string host = extractDomain(bar_.tabs[bar_.selected].address);
        if (!host.empty()) {
            SiteSettings ss = settingsStore_.siteSettingsForHost(host);
            pct = static_cast<int>(std::lround(ss.pageZoom * 100.0f));
        }
    }
    zoomPercent_ = std::clamp(pct, 50, 300);
    wsZoomPopup_.setValue(zoomPercent_);
    if (bar_.pageItems.size() > 4) {
        bar_.pageItems[4].detail = std::to_string(zoomPercent_) + "%";
    }
    if (bar_.selected >= 0 && bar_.selected < (int)webTabs_.size() && webTabs_[bar_.selected].tab) {
        webTabs_[bar_.selected].tab->setZoomFactor(zoomPercent_ / 100.0f);
    }
}

void SafariumApp::closeTab(int idx) {
    if (bar_.tabs.size() <= 1 || idx < 0 || idx >= (int)bar_.tabs.size()) return;
    syncWebTabsSize();
    syncHistoriesSize();
    const auto closed = bar_.tabs[idx];
    bool wasDevTools = (closed.address.rfind("devtools://", 0) == 0);
    if (!closed.address.empty() && !wasDevTools && closed.address.rfind("safarium://", 0) != 0) {
        bar_.recentlyClosed.insert(bar_.recentlyClosed.begin(), closed);
        if (bar_.recentlyClosed.size() > 20) bar_.recentlyClosed.pop_back();
    }
    if (idx == bar_.selected && findBarOpen_) {
        findBarOpen_ = false;
        findBarFocused_ = false;
    }
    if (idx < (int)webTabs_.size()) {
        if (webTabs_[idx].tab) {
            webTabs_[idx].tab->stopFinding();
            webTabs_[idx].tab->close();
        }
        webTabs_.erase(webTabs_.begin() + idx);
    }
    bar_.tabs.erase(bar_.tabs.begin() + idx);
    if (idx < (int)histories_.size()) histories_.erase(histories_.begin() + idx);
    if (wasDevTools) {
        for (auto& slot : webTabs_) {
            if (slot.tab) slot.tab->clearDevToolsOverlay();
        }
    }
    selectTab(std::min(bar_.selected, (int)bar_.tabs.size() - 1));
}

bool SafariumApp::reopenLastClosedTab() {
    if (bar_.recentlyClosed.empty()) return false;
    auto t = bar_.recentlyClosed.front();
    bar_.recentlyClosed.erase(bar_.recentlyClosed.begin());
    bar_.tabs.push_back(t);
    syncHistoriesSize();
    syncWebTabsSize();
    int newIdx = (int)bar_.tabs.size() - 1;
    if (!t.address.empty()) {
        histories_[newIdx].stack = {"", t.address};
        histories_[newIdx].cursor = 1;
    }
    selectTab(newIdx);
    return true;
}

int SafariumApp::duplicateTab(int idx) {
    if (idx < 0 || idx >= (int)bar_.tabs.size()) return -1;
    syncHistoriesSize();
    syncWebTabsSize();
    auto copy = bar_.tabs[idx];
    int insertAt = idx + 1;
    bar_.tabs.insert(bar_.tabs.begin() + insertAt, copy);
    TabHistory h;
    if (!copy.address.empty()) {
        h.stack = {"", copy.address};
        h.cursor = 1;
    } else {
        h.stack = {""};
        h.cursor = 0;
    }
    histories_.insert(histories_.begin() + insertAt, std::move(h));
    WebTabSlot emptySlot;
    emptySlot.slotId = nextTabSlotId_++;
    webTabs_.insert(webTabs_.begin() + insertAt, std::move(emptySlot));
    selectTab(insertAt);
    return insertAt;
}

bool SafariumApp::moveTabToGroup(int tabIdx, int targetGroupIdx) {
    const auto& groups = tabGroupStore_.groups();
    int curGrp = tabGroupStore_.activeIndex();
    if (tabIdx < 0 || tabIdx >= (int)bar_.tabs.size()) return false;
    if (targetGroupIdx < 0 || targetGroupIdx >= (int)groups.size() || targetGroupIdx == curGrp) return false;

    const auto& moving = bar_.tabs[tabIdx];
    std::vector<TabGroupTab> targetTabs = groups[targetGroupIdx].tabs;
    targetTabs.push_back({moving.title, moving.address, moving.pinned});
    tabGroupStore_.updateGroupTabs(targetGroupIdx, targetTabs, groups[targetGroupIdx].selectedIdx);

    if (bar_.tabs.size() == 1) {
        syncWebTabsSize();
        if (webTabs_[0].tab) { webTabs_[0].tab->close(); webTabs_[0].tab.reset(); }
        bar_.tabs[0] = {"Start Page", "", {}};
        histories_[0] = {{""}, 0};
    } else {
        syncWebTabsSize();
        if (tabIdx < (int)webTabs_.size()) {
            if (webTabs_[tabIdx].tab) webTabs_[tabIdx].tab->close();
            webTabs_.erase(webTabs_.begin() + tabIdx);
        }
        bar_.tabs.erase(bar_.tabs.begin() + tabIdx);
        if (tabIdx < (int)histories_.size()) histories_.erase(histories_.begin() + tabIdx);
        selectTab(std::min(bar_.selected, (int)bar_.tabs.size() - 1));
    }

    std::vector<TabGroupTab> curTabs;
    for (const auto& t : bar_.tabs) curTabs.push_back({t.title, t.address, t.pinned});
    tabGroupStore_.updateGroupTabs(curGrp, curTabs, bar_.selected);
    return true;
}

void SafariumApp::copyActiveUrl() {
    if (bar_.selected >= 0 && bar_.selected < (int)bar_.tabs.size()) {
        std::string u = bar_.tabs[bar_.selected].address;
        if (!u.empty()) {
            lastSharedUrl_ = u;
            setClipboardText(u);
        }
    }
}

void SafariumApp::openShareMenu() {
    if (bar_.selected < 0 || bar_.selected >= (int)bar_.tabs.size()) return;
    bool hasUrl = !bar_.tabs[bar_.selected].address.empty();
    std::vector<ContextMenu::Item> items;
    items.push_back({"Copy URL", 301, hasUrl, {}, "sf:link"});
    items.push_back({"Copy Title & URL", 302, hasUrl, {}, "sf:doc.on.doc"});
    items.push_back({});
    items.push_back({"Add to Reading List", 303, hasUrl, {}, "sf:eyeglasses"});
    items.push_back({"Add Bookmark", 304, hasUrl, {}, "sf:book"});
    items.push_back({"Save Page as PDF…", 305, hasUrl, {}, "sf:printer"});
    shareMenu_.open({std::max(12.0f, vpW_ - 220.0f), Metrics::kToolbarHeight + 6.0f}, std::move(items), vpW_, vpH_);
}

void SafariumApp::triggerShareMenuAction(int actionId) {
    shareMenu_.close();
    if (bar_.selected < 0 || bar_.selected >= (int)bar_.tabs.size()) return;
    const auto& t = bar_.tabs[bar_.selected];
    switch (actionId) {
    case 301:
        copyActiveUrl();
        break;
    case 302:
        if (!t.address.empty()) {
            lastSharedUrl_ = t.title + " — " + t.address;
            setClipboardText(lastSharedUrl_);
        }
        break;
    case 303:
        if (!t.address.empty()) addToReadingList(t.title, t.address);
        break;
    case 304:
        if (!t.address.empty()) {
            bookmarksStore_.addBookmark(t.title, t.address, "Favorites");
            syncStoresToUi();
        }
        break;
    case 305:
        saveActivePageAsPdf();
        break;
    default:
        break;
    }
}

void SafariumApp::findNext(bool forward) {
    if (!findBarOpen_) {
        setFindBarOpen(true);
        findBarFocused_ = true;
    }
    syncWebTabsSize();
    if (!findBarEdit_.text.empty() &&
        bar_.selected >= 0 && bar_.selected < (int)webTabs_.size() && webTabs_[bar_.selected].tab) {
        webTabs_[bar_.selected].tab->find(findBarEdit_.text, forward, false, true);
    }
}

bool SafariumApp::toggleReaderMode() {
    syncWebTabsSize();
    if (bar_.selected < 0 || bar_.selected >= (int)webTabs_.size() || !webTabs_[bar_.selected].tab) return false;
    auto& slot = webTabs_[bar_.selected];
    auto readerStyleCss = [](bool dark) -> std::string {
        const char* bg = dark ? "#1c1c1e" : "#faf9f5";
        const char* heading = dark ? "#ffffff" : "#111113";
        const char* body = dark ? "#ebebf5" : "#1d1d1f";
        const char* link = dark ? "#64d2ff" : "#0066cc";
        const char* quote = dark ? "#c7c7cc" : "#48484a";
        const char* border = dark ? "#48484a" : "#d1d1d6";
        return std::string(
            "#safarium-reader-overlay{background:") + bg + " !important;color:" + body + " !important;}"
            "#safarium-reader-overlay h1,#safarium-reader-overlay h2,#safarium-reader-overlay h3{"
            "color:" + heading + " !important;background:transparent !important;border-bottom-color:" + border + " !important;}"
            "#safarium-reader-overlay p,#safarium-reader-overlay li{color:" + body + " !important;background:transparent !important;}"
            "#safarium-reader-overlay a{color:" + link + " !important;}"
            "#safarium-reader-overlay blockquote{color:" + quote + " !important;border-left:3px solid " + border + " !important;padding-left:16px !important;margin:16px 0 !important;}"
            "#safarium-reader-overlay hr{border-color:" + border + " !important;}";
    };
    slot.readerMode = !slot.readerMode;
    if (slot.readerMode) {
        const char* bg = darkMode_ ? "#1c1c1e" : "#faf9f5";
        const char* heading = darkMode_ ? "#ffffff" : "#111113";
        const char* fg = darkMode_ ? "#ebebf5" : "#1d1d1f";
        const char* border = darkMode_ ? "#48484a" : "#d1d1d6";
        std::string css = readerStyleCss(darkMode_);
        std::string js =
            "(function(){"
            "var old=document.getElementById('safarium-reader-overlay'); if(old) old.remove();"
            "var oldS=document.getElementById('safarium-reader-style'); if(oldS) oldS.remove();"
            "var st=document.createElement('style'); st.id='safarium-reader-style'; st.textContent='" + css + "';"
            "(document.head||document.documentElement).appendChild(st);"
            "var root=document.querySelector('#mw-content-text .mw-parser-output, article, main')||document.body;"
            "var seen=new Set();"
            "var titleTxt=(document.querySelector('h1')&&document.querySelector('h1').innerText.trim())||document.title||'Reader View';"
            "seen.add(titleTxt.toLowerCase());"
            "var blocks=[];"
            "var nodes=root.querySelectorAll('h2,h3,p,blockquote');"
            "for(var i=0;i<nodes.length&&blocks.length<120;i++){"
            "  var el=nodes[i]; if(el.closest('nav,header,footer,aside,.navbox,.infobox,.reflist')) continue;"
            "  var t=(el.innerText||'').replace(/\\[edit\\]/g,'').replace(/\\s+/g,' ').trim();"
            "  if(!t||t.length<3||/^[\\u2022\\u00B7|\\-*\\u2014]+$/.test(t)) continue;"
            "  var k=t.toLowerCase(); if(seen.has(k)) continue; seen.add(k);"
            "  blocks.push({tag:el.tagName.toLowerCase(),text:t});"
            "}"
            "if(blocks.length<2){"
            "  var raw=(root.innerText||'').split(/\\n+/);"
            "  for(var j=0;j<raw.length&&blocks.length<80;j++){"
            "    var t=raw[j].replace(/\\s+/g,' ').trim();"
            "    if(!t||t.length<3||/^[\\u2022\\u00B7|\\-*\\u2014]+$/.test(t)) continue;"
            "    var k=t.toLowerCase(); if(seen.has(k)) continue; seen.add(k);"
            "    blocks.push({tag:'p',text:t});"
            "  }"
            "}"
            "var ov=document.createElement('div'); ov.id='safarium-reader-overlay';"
            "ov.style.cssText='position:fixed;inset:0;z-index:2147483647;overflow-y:auto;padding:56px 24px;"
            "background:" + std::string(bg) + ";color:" + std::string(fg) + ";"
            "font-family:Georgia,Charter,serif;font-size:19px;line-height:1.68;';"
            "var col=document.createElement('div'); col.style.cssText='max-width:680px;margin:0 auto;';"
            "var h1=document.createElement('h1'); h1.textContent=titleTxt;"
            "h1.style.cssText='font-size:30px;line-height:1.25;margin:0 0 24px 0;font-weight:700;border-bottom:1px solid " + std::string(border) + ";padding-bottom:12px;color:" + std::string(heading) + " !important;';"
            "col.appendChild(h1);"
            "for(var b=0;b<blocks.length;b++){"
            "  var tg=blocks[b].tag;"
            "  var el=document.createElement((tg==='h2'||tg==='h3'||tg==='blockquote')?tg:'p');"
            "  el.textContent=blocks[b].text;"
            "  if(tg==='h2'||tg==='h3'){"
            "    el.style.cssText='font-size:22px;margin:28px 0 12px 0;font-weight:700;border-bottom:1px solid " + std::string(border) + ";padding-bottom:6px;color:" + std::string(heading) + " !important;';"
            "  }else if(tg==='blockquote'){"
            "    el.style.cssText='margin:16px 0;padding-left:16px;border-left:3px solid " + std::string(border) + ";color:" + std::string(fg) + " !important;';"
            "  }else{"
            "    el.style.cssText='margin:0 0 16px 0;color:" + std::string(fg) + " !important;';"
            "  }"
            "  col.appendChild(el);"
            "}"
            "ov.appendChild(col); document.body.appendChild(ov);"
            "})();";
        slot.tab->executeJavaScript(js);
    } else {
        slot.tab->executeJavaScript(
            "(function(){var ov=document.getElementById('safarium-reader-overlay'); if(ov) ov.remove();"
            "var st=document.getElementById('safarium-reader-style'); if(st) st.remove();})();");
    }
    return slot.readerMode;
}

bool SafariumApp::isReaderModeActive() const {
    if (bar_.selected < 0 || bar_.selected >= (int)webTabs_.size()) return false;
    return webTabs_[bar_.selected].readerMode;
}

int SafariumApp::contentBlockerHitsForHost(const std::string& host) const {
    return privacyEngine_.blockedCountForHost(host);
}

void SafariumApp::finishDistractionControl(bool commit) {
    if (bar_.selected < 0 || bar_.selected >= (int)webTabs_.size()) return;
    auto& slot = webTabs_[bar_.selected];
    if (!slot.tab || slot.pickerHost.empty()) return;
    if (commit && !privateMode_ && slot.pickerHost == extractDomain(slot.url)) {
        for (const auto& selector : slot.pendingSelectors) distractionStore_.addSelector(slot.pickerHost, selector);
    }
    slot.pickerHost.clear();
    slot.pendingSelectors.clear();
    slot.tab->executeJavaScript(distraction::exitPickerScript(commit ? "true" : "false"));
}

void SafariumApp::syncDownloadsToUi() {
    bar_.downloads.entries.clear();
    if (privateMode_) return;
    cefDownloadIdx_.clear();
    for (const auto& d : downloadsStore_.entries()) {
        bar_.downloads.entries.push_back({d.name, d.detail, d.complete ? 1.0f : 0.0f});
        bar_.downloads.entries.back().path = d.fullPath;
    }
}

void SafariumApp::syncStoresToUi() {
    const auto& hist = historyStore_.entries();
    recents_.clear();
    if (!privateMode_ && !hist.empty()) {
        std::unordered_map<std::string, int> hostEntryCount;
        for (const auto& e : hist) {
            if (!e.url.starts_with("https://") && !e.url.starts_with("http://")) continue;
            std::string host = BrowserSettingsStore::normalizeHost(e.url);
            if (!host.empty()) hostEntryCount[host]++;
        }
        std::unordered_map<std::string, bool> seenHost;
        for (const auto& e : hist) {
            if (!e.url.starts_with("https://") && !e.url.starts_with("http://")) continue;
            std::string host = BrowserSettingsStore::normalizeHost(e.url);
            if (host.empty() || seenHost[host]) continue;
            seenHost[host] = true;
            int cnt = std::max(1, hostEntryCount[host]);
            recents_.push_back({e.url, host, e.title, HistoryStore::formatRelativeTime(e.lastVisitedUnix), cnt, 0x007AFF});
            if (recents_.size() >= 3) break;
        }
    }
    // Sync Favorites, Reading List & Bookmarks strictly from BookmarksStore
    favorites_.clear();
    readingList_.clear();
    bookmarks_.clear();
    for (const auto& b : bookmarksStore_.all()) {
        std::string dom = extractDomain(b.url);
        if (b.folder == "Reading List") {
            readingList_.push_back({b.title, dom, b.url, b.colorHex});
        } else {
            bookmarks_.push_back({b.title, dom, b.url});
            if (b.folder == "Favorites" || b.folder.empty()) {
                std::string t1 = b.title, t2;
                if (t1.size() > 12) {
                    size_t sp = t1.find(' ');
                    if (sp != std::string::npos && sp > 0 && sp + 1 < t1.size()) {
                        t2 = t1.substr(sp + 1);
                        t1 = t1.substr(0, sp);
                    }
                }
                std::string mono = b.title.empty() ? (dom.empty() ? "?" : dom.substr(0, 1)) : b.title.substr(0, 1);
                favorites_.push_back({t1, t2, dom.empty() ? b.url : dom, b.url, b.colorHex, mono});
            }
        }
    }
}

void SafariumApp::setSettingsSelectedExtIdx(int idx) {
    const auto& exts = extensionStore_.extensions();
    if (exts.empty()) { settingsSelectedExtIdx_ = 0; return; }
    settingsSelectedExtIdx_ = std::clamp(idx, 0, (int)exts.size() - 1);
}

SafariumApp::ExtDetailMetrics SafariumApp::measureExtensionDetailLayout(int extIdx) const {
    ExtDetailMetrics m;
    const auto& exts = extensionStore_.extensions();
    if (exts.empty()) return m;
    int sel = std::clamp(extIdx, 0, (int)exts.size() - 1);
    const std::string& desc = exts[sel].description;
    auto lines = desc.empty() ? std::vector<std::string>{} : wrapTextLines(desc, 44, 3);
    Rect sh = settingsSheet_.frame();
    if (sh.h <= 1.0f) sh = {0.0f, 68.0f, 700.0f, 460.0f};
    float paneTop = sh.y + 114.0f;
    float descStartY = paneTop + 104.0f;
    m.descLines = (int)lines.size();
    m.descBottomY = descStartY + (float)lines.size() * 16.0f;
    m.privRowY = extensionDetailPrivateRowY(desc, paneTop);
    float permTitleY = m.privRowY + 28.0f;
    auto headLines = wrapTextLines(exts[sel].permissionHeadline, 54, 2);
    auto detLines = wrapTextLines(exts[sel].permissionDetail, 56, 2);
    float permY = permTitleY + 15.0f + (float)headLines.size() * 13.0f + (float)detLines.size() * 13.0f;
    m.permBottomY = permY;
    m.openPopupTopY = sh.bottom() - 78.0f;
    return m;
}

bool SafariumApp::openDevToolsForActiveTab(int inspectX, int inspectY) {
    syncWebTabsSize();
    if (bar_.selected < 0 || bar_.selected >= (int)webTabs_.size() || !webTabs_[bar_.selected].tab) {
        return false;
    }
    std::string srcTitle = (bar_.selected < (int)bar_.tabs.size() && !bar_.tabs[bar_.selected].title.empty())
                               ? bar_.tabs[bar_.selected].title
                               : "Page";
    Rect cb = contentBounds();
    int w = std::max(320, (int)std::round(cb.w));
    int h = std::max(240, (int)std::round(vpH_ - Metrics::kToolbarHeight));

    uint64_t sid = nextTabSlotId_++;
    WebTabCallbacks cbs;
    cbs.privateMode = privateMode_;
    cbs.initialDarkMode = darkMode_;
    cbs.onTitleChange = [this, sid](const std::string& title) {
        int idx = findTabIndexBySlotId(sid);
        if (idx >= 0 && idx < (int)bar_.tabs.size() && !title.empty()) {
            bar_.tabs[idx].title = "DevTools — " + title;
        }
    };
    auto devTab = webTabs_[bar_.selected].tab->createDevToolsTab(w, h, 2.0f, std::move(cbs), inspectX, inspectY);
    if (!devTab) return false;

    bar_.tabs.push_back({"DevTools — " + srcTitle, "devtools://inspector", {}});
    histories_.push_back({{"devtools://inspector"}, 0});
    WebTabSlot slot;
    slot.slotId = sid;
    slot.tab = std::move(devTab);
    slot.url = "devtools://inspector";
    webTabs_.push_back(std::move(slot));
    bar_.selected = (int)bar_.tabs.size() - 1;
    bar_.layout(vpW_, vpH_);
    syncNavState();
    return true;
}

void SafariumApp::addToReadingList(const std::string& title, const std::string& url) {
    if (url.empty()) return;
    bookmarksStore_.addBookmark(title.empty() ? extractDomain(url) : title, url, "Reading List");
    syncStoresToUi();
}

bool SafariumApp::removeFromReadingList(const std::string& url) {
    if (url.empty()) return false;
    bool removed = bookmarksStore_.removeBookmark(url, "Reading List");
    readingList_.erase(std::remove_if(readingList_.begin(), readingList_.end(),
                                      [&](const ReadingItem& r) { return r.summary == url; }),
                       readingList_.end());
    syncStoresToUi();
    return removed;
}

int SafariumApp::createTabGroup(const std::string& name) {
    std::vector<TabGroupTab> init;
    init.push_back({"Start Page", "", false});
    return tabGroupStore_.createGroup(name, init);
}

bool SafariumApp::switchTabGroup(int groupIdx) {
    if (groupIdx < 0 || groupIdx >= (int)tabGroupStore_.groups().size()) return false;
    if (privateMode_ || groupIdx == tabGroupStore_.activeIndex()) return false;
    saveSession();
    return loadTabGroup(groupIdx);
}

bool SafariumApp::loadTabGroup(int groupIdx) {
    // Close current live CEF webTabs cleanly
    for (auto& slot : webTabs_) {
        if (slot.tab) {
            slot.tab->close();
            slot.tab.reset();
        }
    }
    webTabs_.clear();
    histories_.clear();
    bar_.tabs.clear();

    tabGroupStore_.setActiveIndex(groupIdx);
    const auto& grp = tabGroupStore_.groups()[groupIdx];
    if (grp.tabs.empty()) {
        bar_.tabs.push_back({"Start Page", "", {}});
    } else {
        for (const auto& t : grp.tabs) {
            ToolbarArtwork art = t.url.empty() ? ToolbarArtwork{} : makeDomainArtwork(extractDomain(t.url));
            BrowserTab bt{t.title.empty() ? "Start Page" : t.title, t.url, art, t.pinned};
            bar_.tabs.push_back(std::move(bt));
        }
    }
    syncWebTabsSize();
    syncHistoriesSize();
    int sel = std::clamp(grp.selectedIdx, 0, (int)bar_.tabs.size() - 1);
    selectTab(sel);
    bar_.layout(vpW_, vpH_);
    return true;
}

bool SafariumApp::deleteTabGroup(int groupIdx) {
    if (groupIdx <= 0 || groupIdx >= (int)tabGroupStore_.groups().size()) return false;
    if (groupIdx == tabGroupStore_.activeIndex()) {
        switchTabGroup(0);
    }
    return tabGroupStore_.removeGroup(groupIdx);
}

bool SafariumApp::activeTabIsHistoryPage() const {
    if (bar_.tabs.empty() || bar_.selected < 0 || bar_.selected >= (int)bar_.tabs.size()) return false;
    return bar_.tabs[bar_.selected].address == "safarium://history";
}

void SafariumApp::openHistoryPage() {
    navigateActiveTab("safarium://history", "History");
}

bool SafariumApp::hasActiveWebFrame() const {
    if (bar_.selected < 0 || bar_.selected >= (int)webTabs_.size()) return false;
    return static_cast<bool>(webTabs_[bar_.selected].frame);
}

bool SafariumApp::isActiveWebLoading() const {
    if (bar_.selected < 0 || bar_.selected >= (int)webTabs_.size()) return false;
    return webTabs_[bar_.selected].isLoading;
}

int SafariumApp::activeWebFrameWidth() const {
    if (bar_.selected < 0 || bar_.selected >= (int)webTabs_.size()) return 0;
    return webTabs_[bar_.selected].frame ? webTabs_[bar_.selected].frame.width() : 0;
}

int SafariumApp::activeWebFrameHeight() const {
    if (bar_.selected < 0 || bar_.selected >= (int)webTabs_.size()) return 0;
    return webTabs_[bar_.selected].frame ? webTabs_[bar_.selected].frame.height() : 0;
}

float SafariumApp::activeWebFrameStdDev() const {
    if (bar_.selected < 0 || bar_.selected >= (int)webTabs_.size() || !webTabs_[bar_.selected].tab) return 0.0f;
    return webTabs_[bar_.selected].tab->framePixelStdDev();
}

bool SafariumApp::sampleActiveWebHeadingContrast(float& meanLum, float& maxLum, float& minLum) const {
    if (bar_.selected < 0 || bar_.selected >= (int)webTabs_.size() || !webTabs_[bar_.selected].tab) return false;
    return webTabs_[bar_.selected].tab->sampleHeadingBandContrast(meanLum, maxLum, minLum);
}

const InstalledExtension* SafariumApp::toolbarExtensionForSlot(int slot) const {
    const auto& exts = extensionStore_.extensions();
    if (exts.empty() || slot < 0) return nullptr;
    int seen = 0;
    for (const auto& e : exts) {
        if (!e.enabled || (privateMode_ && !e.allowInPrivate)) continue;
        if (seen == slot) return &e;
        ++seen;
    }
    return nullptr;
}

std::string SafariumApp::activeExtensionPopupName() const {
    const auto* ext = toolbarExtensionForSlot(activeExtensionPopoverIdx_);
    return ext ? ext->name : "";
}

void SafariumApp::executeActiveTabJs(const std::string& js) {
    if (bar_.selected >= 0 && bar_.selected < (int)webTabs_.size() && webTabs_[bar_.selected].tab) {
        webTabs_[bar_.selected].tab->executeJavaScript(js);
    }
}

void SafariumApp::startDownloadOnActiveTab(const std::string& url) {
    if (bar_.selected >= 0 && bar_.selected < (int)webTabs_.size() && webTabs_[bar_.selected].tab) {
        webTabs_[bar_.selected].tab->startDownload(url);
    }
}

std::vector<std::string> SafariumApp::settingsWebsiteHosts() const {
    std::vector<std::string> hosts;
    auto addUnique = [&](const std::string& h) {
        if (h.empty()) return;
        for (const auto& existing : hosts) {
            if (existing == h) return;
        }
        hosts.push_back(h);
    };
    for (const auto& t : bar_.tabs) {
        if (!t.address.empty() && t.address.rfind("safarium://", 0) != 0) {
            addUnique(BrowserSettingsStore::normalizeHost(t.address));
        }
    }
    for (const auto& [h, ps] : settingsStore_.data().perSite) {
        (void)ps;
        addUnique(h);
    }
    return hosts;
}

void SafariumApp::setExtensionPopoverIdx(int idx) {
    if (idx >= 0) {
        dismissPopovers();
        bar_.input(InputEvent::signal(InputEvent::PointerLeave));
        const auto* ext = toolbarExtensionForSlot(idx);
        if (!ext || ext->popupPath.empty() || !std::filesystem::exists(ext->popupPath)) {
            settingsTab_ = 4;
            setSettingsSheetOpen(true);
            return;
        }
        activeExtensionPopoverIdx_ = idx;
        extensionPopoverAnim_.target = 1.0f;
        if (ext && !ext->popupPath.empty() && std::filesystem::exists(ext->popupPath) &&
            WebEngine::shared().isAvailable()) {
            std::string relPopup = ext->popupPath;
            if (!ext->path.empty() && relPopup.rfind(ext->path, 0) == 0) {
                relPopup = relPopup.substr(ext->path.size());
                std::replace(relPopup.begin(), relPopup.end(), '\\', '/');
                while (!relPopup.empty() && relPopup.front() == '/') relPopup.erase(relPopup.begin());
            }
            std::string popupUrl = (!ext->id.empty() && !relPopup.empty())
                                       ? ("chrome-extension://" + ext->id + "/" + relPopup)
                                       : ([](const std::string& p) {
                                             std::string norm = p;
                                             for (char& ch : norm) if (ch == '\\') ch = '/';
                                             std::string enc;
                                             for (unsigned char c : norm) {
                                                 if (c == ' ') enc += "%20";
                                                 else if (c == '#') enc += "%23";
                                                 else if (c == '%') enc += "%25";
                                                 else enc.push_back(static_cast<char>(c));
                                             }
                                             if (!enc.empty() && enc[0] != '/') return std::string("file:///") + enc;
                                             return std::string("file://") + enc;
                                         })(ext->popupPath);

            if (extensionPopupUrl_ != popupUrl || !extensionPopupTab_) {
                extensionPopupTab_.reset();
                extensionPopupFrame_ = {};
                extensionPopupUrl_ = popupUrl;
                extensionPopupLoading_ = true;

                WebTabCallbacks cbs;
                cbs.privateMode = privateMode_;
                cbs.onLoadingStateChange = [this](bool isLoading, bool, bool) {
                    extensionPopupLoading_ = isLoading;
                };
                cbs.onLoadEnd = [this](int) {
                    extensionPopupLoading_ = false;
                };
                extensionPopupTab_ = WebEngine::shared().createTab(popupUrl, 344, 396, 2.0f, std::move(cbs));
            }
        } else {
            extensionPopupTab_.reset();
            extensionPopupFrame_ = {};
            extensionPopupUrl_.clear();
            extensionPopupLoading_ = false;
        }
    } else {
        activeExtensionPopoverIdx_ = -1;
        extensionPopoverAnim_.target = 0.0f;
        extensionPopupTab_.reset();
        extensionPopupFrame_ = {};
        extensionPopupUrl_.clear();
        extensionPopupLoading_ = false;
    }
}

void SafariumApp::setSettingsSheetOpen(bool open, bool snap) {
    settingsSheetOpen_ = open;
    if (open) {
        dismissPopovers();
        const auto& sd = settingsStore_.data();
        settingsHomepageEdit_.setText(sd.homepage);
        settingsHomepageFocused_ = false;
        settingsSheet_.open();
    } else {
        settingsHomepageFocused_ = false;
        settingsSheet_.dismiss();
    }
    (void)snap;
}

void SafariumApp::setClearHistorySheetOpen(bool open, bool snap) {
    clearHistorySheetOpen_ = open;
    if (open) {
        clearHistorySheet_.open();
    } else {
        clearHistorySheet_.dismiss();
    }
    (void)snap;
}

void SafariumApp::navigateActiveTab(const std::string& urlOrQuery, const std::string& titleHint) {
    if (bar_.tabs.empty() || bar_.selected < 0 || bar_.selected >= (int)bar_.tabs.size()) return;
    std::string url = urlOrQuery;
    if (!url.empty()) {
        url = BrowserSettingsStore::resolveInputToUrl(settingsStore_.data().searchEngine, url);
        if (url == "safarium://start") url.clear();
        else if (url.rfind("http:", 0) == 0 || url.rfind("https:", 0) == 0) {
            const auto& settings = settingsStore_.data();
            if (settingsStore_.siteSettingsForHost(url).contentBlockers) {
                url = privacyEngine_.sanitizeURL(url, settings.upgradeToHTTPS, settings.stripTrackingParameters,
                                                 settings.enablePrivacyReport, privateMode_);
            }
        }
    }
    auto& t = bar_.tabs[bar_.selected];
    t.address = url;
    if (url.empty()) {
        t.title = "Start Page";
        t.favicon = {};
    } else if (url == "safarium://history") {
        t.title = "History";
        t.favicon = {};
    } else {
        std::string dom = extractDomain(url);
        t.title = titleHint.empty() ? dom : titleHint;
        t.favicon = makeDomainArtwork(dom);
        SiteSettings ss = settingsStore_.siteSettingsForHost(dom);
        zoomPercent_ = (int)std::round(ss.pageZoom * 100.0f);
        wsZoomPopup_.setValue(zoomPercent_);
        if (bar_.pageItems.size() > 4) bar_.pageItems[4].detail = std::to_string(zoomPercent_) + "%";
        ensureWebTabFor(bar_.selected, url);
    }

    syncHistoriesSize();
    auto& h = histories_[bar_.selected];
    if (h.cursor + 1 < (int)h.stack.size()) {
        h.stack.resize((size_t)(h.cursor + 1));
    }
    if (h.stack.empty() || h.stack.back() != url) {
        h.stack.push_back(url);
        h.cursor = (int)h.stack.size() - 1;
    }

    if (bar_.editing()) {
        InputEvent esc{};
        esc.type = InputEvent::KeyDown;
        esc.keyCode = KeyCode::Escape;
        bar_.input(esc);
    }
    scrollY_ = 0.0f;
    setTabOverviewOpen(false);
    syncNavState();
    restoreZoomForActiveTab();
}

void SafariumApp::selectTab(int index) {
    if (bar_.tabs.empty()) return;
    int clamped = std::clamp(index, 0, (int)bar_.tabs.size() - 1);
    bar_.select(clamped);
    scrollY_ = 0.0f;
    syncNavState();
    const auto& addr = bar_.tabs[clamped].address;
    if (!addr.empty() && addr.rfind("safarium://", 0) != 0) {
        ensureWebTabFor(clamped, addr);
    }
    restoreZoomForActiveTab();
}

void SafariumApp::ensureAssetsLoaded(Renderer& renderer) {
    rendererRef_ = &renderer;
    if (assetsLoaded_) return;
    assetsLoaded_ = true;

    std::string cacheBase = safariumCacheDir();
    std::string touchDir = cacheBase + "/TouchIcons/";
    std::string favDir   = cacheBase + "/Favicons/";

    auto tryLoadDomain = [&](const std::string& domain) {
        if (domain.empty() || images_.count("ico:" + domain)) return;
        std::vector<std::string> candidates = {favDir + domain + ".png", touchDir + domain + ".png"};
        std::error_code ec;
        for (const auto& p : candidates) {
            if (std::filesystem::exists(p, ec)) {
                if (Image img = loadImageFile(p)) {
                    images_["ico:" + domain] = std::move(img);
                    return;
                }
            }
        }
    };

    for (const auto& f : favorites_) tryLoadDomain(f.domain);
    for (const auto& r : recents_)   tryLoadDomain(r.domain);
    for (const auto& rl : readingList_) tryLoadDomain(rl.domain);
    for (const auto& b : bookmarks_) tryLoadDomain(b.domain);
    for (const auto& t : bar_.tabs) if (!t.address.empty()) tryLoadDomain(extractDomain(t.address));

    std::error_code ec;
    const auto& customPath = settingsStore_.data().customWallpaperPath;
    if (!customPath.empty() && std::filesystem::is_regular_file(customPath, ec)) {
        if (auto img = loadImageFile(customPath)) images_["customWallpaper"] = std::move(img);
    }
    for (const auto& wp : wallpapers_) {
        if (std::filesystem::exists(wp.thumb, ec)) {
            if (Image img = loadImageFile(wp.thumb)) images_["wp_thumb:" + wp.id] = std::move(img);
        }
        if (std::filesystem::exists(wp.file, ec)) {
            if (Image img = loadImageFile(wp.file)) images_["wp_full:" + wp.id] = std::move(img);
        }
    }

    // Load icons for all installed extensions from ExtensionRegistryStore
    for (const auto& ext : extensionStore_.extensions()) {
        if (!ext.iconPath.empty() && std::filesystem::exists(ext.iconPath, ec)) {
            if (Image img = loadImageFile(ext.iconPath)) {
                images_["ext_ico:" + ext.id] = std::move(img);
            }
        }
    }
}

void SafariumApp::drawDomainIcon(const ElementContext& ctx, DrawList& out, Renderer& renderer,
                                 const std::string& domain, const std::string& fallbackLabel, uint32_t brandHex,
                                 const Rect& r, float radius, int tier, Vec4 clip, float alpha, bool castShadow) {
    (void)renderer;
    Vec4 cardShadow = castShadow ? Vec4::rgba(0.0f, 0.0f, 0.0f, 0.04f * alpha) : Vec4{};
    float shBlur = castShadow ? 6.0f : 0.0f;
    float shOffY = castShadow ? 2.0f : 0.0f;
    auto& rectVec = (tier == 0) ? out.backdropRects : (tier == 1 ? out.uiMainRects : out.uiOverlayRects);

    auto it = images_.find("ico:" + domain);
    if (it != images_.end() && it->second) {
        Vec4 cardFill = Vec4::rgba(1, 1, 1, 0.96f * alpha);
        rectVec.push_back(makeRectCmd(ctx, r, radius, cardFill, {}, 0.0f, cardShadow, shBlur, shOffY, clip));
        ImageStyle st;
        st.layer = (tier == 0) ? ImageLayer::Backdrop : (tier == 1 ? ImageLayer::Main : ImageLayer::Overlay);
        st.scale = ImageScale::Fill;
        st.opacity = alpha;
        st.radius = radius;
        st.clipRect = clip;
        out.drawImage(it->second, r, st);
    } else {
        Vec4 bg = Vec4::hex(brandHex);
        bg.w *= alpha;
        rectVec.push_back(makeRectCmd(ctx, r, radius, bg, {}, 0.0f, cardShadow, shBlur, shOffY, clip));
        std::string mono = fallbackLabel.empty()
            ? (domain.empty() ? "?" : std::string(1, (char)std::toupper((unsigned char)domain[0])))
            : fallbackLabel;
        float fontSz = std::max(8.0f, r.w * (mono.size() > 1 ? 0.36f : 0.44f));
        putTextCmd(ctx, out, mono, r.center().x, r.center().y, fontSz, FontWeight::Bold,
                   Vec4::rgba(1, 1, 1, alpha), 1, tier, clip);
    }
}

void SafariumApp::setViewport(float widthPt, float heightPt) {
    vpW_ = std::max(Metrics::kWindowMinW, widthPt);
    vpH_ = std::max(Metrics::kWindowMinH, heightPt);
    bar_.layout(vpW_, vpH_);
    Rect cb = contentBounds();
    int w = std::max(320, (int)std::round(cb.w));
    int h = std::max(240, (int)std::round(vpH_ - Metrics::kToolbarHeight));
    for (auto& slot : webTabs_) {
        if (slot.tab) slot.tab->resize(w, h, 2.0f);
    }
}

void SafariumApp::setWindowActionCallback(std::function<void(int)> cb) {
    bar_.windowAction = std::move(cb);
}

bool SafariumApp::isEmptyTitlebar(float x, float y) const {
    return bar_.isEmptyTitlebar(x, y);
}

void SafariumApp::setDarkMode(bool dark, bool snap) {
    darkMode_ = dark;
    float tgt = dark ? 1.0f : 0.0f;
    if (snap) darkMix_.snap(tgt);
    else darkMix_.animateTo(tgt, 0.22f);
    for (auto& slot : webTabs_) {
        if (slot.tab) {
            slot.tab->setColorScheme(dark);
            if (slot.readerMode) {
                const char* bg = dark ? "#1c1c1e" : "#faf9f5";
                const char* heading = dark ? "#ffffff" : "#111113";
                const char* body = dark ? "#ebebf5" : "#1d1d1f";
                const char* link = dark ? "#64d2ff" : "#0066cc";
                const char* quote = dark ? "#c7c7cc" : "#48484a";
                const char* border = dark ? "#48484a" : "#d1d1d6";
                std::string css = std::string(
                    "#safarium-reader-overlay{background:") + bg + " !important;color:" + body + " !important;}"
                    "#safarium-reader-overlay h1,#safarium-reader-overlay h2,#safarium-reader-overlay h3{"
                    "color:" + heading + " !important;background:transparent !important;border-bottom-color:" + border + " !important;}"
                    "#safarium-reader-overlay p,#safarium-reader-overlay li{color:" + body + " !important;background:transparent !important;}"
                    "#safarium-reader-overlay a{color:" + link + " !important;}"
                    "#safarium-reader-overlay blockquote{color:" + quote + " !important;border-left:3px solid " + border + " !important;}"
                    "#safarium-reader-overlay hr{border-color:" + border + " !important;}";
                slot.tab->executeJavaScript(
                    "(function(){var st=document.getElementById('safarium-reader-style');"
                    "if(!st){st=document.createElement('style');st.id='safarium-reader-style';(document.head||document.documentElement).appendChild(st);}"
                    "st.textContent='" + css + "';"
                    "var ov=document.getElementById('safarium-reader-overlay');"
                    "if(ov){ov.style.setProperty('background','" + std::string(bg) + "','important');"
                    "ov.style.setProperty('color','" + std::string(body) + "','important');"
                    "ov.querySelectorAll('h1,h2,h3').forEach(function(h){h.style.setProperty('color','" + std::string(heading) + "','important');h.style.setProperty('border-bottom-color','" + std::string(border) + "','important');});"
                    "ov.querySelectorAll('p,li').forEach(function(p){p.style.setProperty('color','" + std::string(body) + "','important');});"
                    "ov.querySelectorAll('blockquote').forEach(function(q){q.style.setProperty('color','" + std::string(quote) + "','important');q.style.setProperty('border-left-color','" + std::string(border) + "','important');});"
                    "}})();");
            }
        }
    }
    if (extensionPopupTab_) {
        extensionPopupTab_->setColorScheme(dark);
    }
}

void SafariumApp::setSidebarOpen(bool open, bool snap) {
    if (!open) bookmarkSearchFocused_ = false;
    sidebarOpen_ = open;
    bar_.sidebarVisible = open;
    float tgt = open ? 1.0f : 0.0f;
    if (snap) {
        sidebarProgress_ = sidebarAnimStart_ = sidebarAnimTarget_ = tgt;
        sidebarAnimElapsed_ = 0.35f;
        Rect cb = contentBounds();
        int w = std::max(320, (int)std::round(cb.w));
        int h = std::max(240, (int)std::round(vpH_ - Metrics::kToolbarHeight));
        for (auto& slot : webTabs_) {
            if (slot.tab) slot.tab->resize(w, h, 2.0f);
        }
    } else {
        sidebarAnimStart_ = sidebarProgress_;
        sidebarAnimTarget_ = tgt;
        sidebarAnimElapsed_ = 0.0f;
    }
}

void SafariumApp::setEditPopoverOpen(bool open, bool snap) {
    editPopoverOpen_ = open;
    if (open) { websiteSettingsOpen_ = false; bar_.downloads.close(); }
    editPopoverAnim_.target = open ? 1.0f : 0.0f;
    if (snap) editPopoverAnim_.snap(editPopoverAnim_.target);
}

void SafariumApp::setPrivacySheetOpen(bool open, bool snap) {
    privacySheetOpen_ = open;
    if (open) {
        editPopoverOpen_ = false;
        websiteSettingsOpen_ = false;
        bar_.downloads.close();
        privacySheet_.open();
    } else {
        privacySheet_.dismiss();
    }
    privacySheetAnim_.target = open ? 1.0f : 0.0f;
    if (snap) privacySheetAnim_.snap(privacySheetAnim_.target);
}

void SafariumApp::setWebsiteSettingsOpen(bool open, bool snap) {
    websiteSettingsOpen_ = open;
    if (open) {
        editPopoverOpen_ = false;
        bar_.downloads.close();
        if (bar_.selected >= 0 && bar_.selected < (int)bar_.tabs.size()) {
            const auto site = settingsStore_.siteSettingsForHost(bar_.tabs[bar_.selected].address);
            wsContentBlockers_ = site.contentBlockers;
            wsReaderAuto_ = site.readerAuto;
            wsAllowPopups_ = !site.popUpBlocker;
        }
    }
    websiteSettingsAnim_.target = open ? 1.0f : 0.0f;
    if (snap) websiteSettingsAnim_.snap(websiteSettingsAnim_.target);
}

void SafariumApp::setDownloadsPopoverOpen(bool open, bool snap) {
    if (open) {
        dismissPopovers();
        Rect btn = bar_.downloadButton();
        bar_.downloads.layout({btn.center().x, btn.bottom()}, vpW_, vpH_);
        if (!bar_.downloads.isOpen()) bar_.downloads.toggle();
        if (snap) {
            for (int i = 0; i < 120; ++i) bar_.downloads.tick(1.0f / 120.0f);
        }
    } else {
        bar_.downloads.close();
        if (snap) {
            for (int i = 0; i < 120; ++i) bar_.downloads.tick(1.0f / 120.0f);
        }
    }
}

SafariumApp::OverviewGridLayout SafariumApp::computeOverviewGrid(const Rect& cb) const {
    OverviewGridLayout g{};
    int totalItems = (int)bar_.tabs.size() + 1;
    g.cols = (totalItems <= 2) ? 2 : ((totalItems == 3 || cb.w < 900.0f) ? 3 : 4);
    float hMargin = (g.cols >= 4) ? 50.0f : ((g.cols == 3) ? 52.0f : 72.0f);
    g.colGap = (g.cols >= 4) ? 20.0f : ((g.cols == 3) ? 24.0f : 40.0f);
    g.rowGap = 45.0f;
    g.topY = Metrics::kToolbarHeight + 63.0f;
    float usableW = std::max(320.0f, cb.w - hMargin * 2.0f - g.colGap * (g.cols - 1));
    float maxCardW = (g.cols == 2) ? 460.0f : ((g.cols == 3) ? 360.0f : 320.0f);
    g.cardW = std::floor(std::min(usableW / (float)g.cols, maxCardW));
    float aspect = std::max(0.4f, std::min(4.0f, cb.w / std::max(1.0f, vpH_ - Metrics::kToolbarHeight)));
    g.cardH = std::round(g.cardW / aspect + Metrics::kOverviewCardHeaderH);
    float rowW = g.cols * g.cardW + (g.cols - 1) * g.colGap;
    g.startX = cb.x + std::floor((cb.w - rowW) * 0.5f);
    return g;
}

void SafariumApp::setTabOverviewOpen(bool open, bool snap) {
    if (tabOverviewOpen_ == open && !snap && !overviewAnimating_) return;
    tabOverviewOpen_ = open;
    if (open) dismissPopovers();

    Rect cb = contentBounds();
    OverviewGridLayout g = computeOverviewGrid(cb);
    int anchorIdx = std::clamp(bar_.selected, 0, std::max(0, (int)bar_.tabs.size() - 1));
    Rect cardR = g.cardRect(anchorIdx);
    Rect bodyDoc = {cardR.x, cardR.y + Metrics::kOverviewCardHeaderH,
                    cardR.w, std::max(10.0f, cardR.h - Metrics::kOverviewCardHeaderH)};
    Rect fullPage = {cb.x, Metrics::kToolbarHeight, cb.w, std::max(100.0f, vpH_ - Metrics::kToolbarHeight)};
    float fullK = std::max(1.05f, fullPage.w / std::max(1.0f, bodyDoc.w));

    overviewAnchorDoc_ = bodyDoc;
    overviewFullK_ = fullK;

    if (snap) {
        overviewAnimating_ = false;
        overviewElapsed_ = 1.0f;
        overviewDuration_ = open ? 0.165f : 0.180f;
        overviewKStart_ = overviewKTarget_ = overviewKCur_ = open ? 1.0f : fullK;
        overviewStartRect_ = overviewTargetRect_ = overviewZoomRect_ = open ? bodyDoc : fullPage;
        overviewCardProgress_ = open ? 1.0f : 0.0f;
        return;
    }

    float curK = overviewAnimating_ ? overviewKCur_ : (open ? fullK : 1.0f);
    Rect curRect = overviewAnimating_ ? overviewZoomRect_ : (open ? fullPage : bodyDoc);

    overviewKStart_ = curK;
    overviewKTarget_ = open ? 1.0f : fullK;
    overviewKCur_ = curK;
    overviewStartRect_ = curRect;
    overviewTargetRect_ = open ? bodyDoc : fullPage;
    overviewZoomRect_ = curRect;
    overviewCardProgress_ = clampf((overviewFullK_ - curK) / std::max(0.001f, overviewFullK_ - 1.0f), 0.0f, 1.0f);
    overviewDuration_ = open ? 0.165f : 0.180f;
    overviewElapsed_ = 0.0f;
    overviewAnimating_ = true;
}

void SafariumApp::setFindBarOpen(bool open, bool snap) {
    if (findBarOpen_ == open && !snap && !findBarHiding_) return;
    findBarOpen_ = open;
    if (!open) {
        syncWebTabsSize();
        if (bar_.selected >= 0 && bar_.selected < (int)webTabs_.size() && webTabs_[bar_.selected].tab) {
            webTabs_[bar_.selected].tab->stopFinding();
        }
    }
    if (snap) {
        findBarHiding_ = false;
        findBarElapsed_ = 1.0f;
        findBarSlideY_ = open ? 0.0f : -Metrics::kFindBarH;
        findBarAlpha_ = open ? 1.0f : 0.0f;
        return;
    }
    if (open) {
        findBarHiding_ = false;
        findBarElapsed_ = 0.0f;
        findBarSlideY_ = -Metrics::kFindBarH;
        findBarAlpha_ = 0.0f;
    } else {
        findBarHiding_ = true;
        findBarElapsed_ = 0.0f;
    }
}

void SafariumApp::dismissPopovers() {
    editPopoverOpen_ = false;
    privacySheetOpen_ = false;
    websiteSettingsOpen_ = false;
    activeExtensionPopoverIdx_ = -1;
    extensionPopoverAnim_.target = 0.0f;
    extensionPopupTab_.reset();
    extensionPopupFrame_ = {};
    extensionPopupUrl_.clear();
    extensionPopupLoading_ = false;
    bar_.downloads.close();
    bar_.input(InputEvent::signal(InputEvent::PointerLeave));
    if (bar_.editing()) {
        InputEvent esc{};
        esc.type = InputEvent::KeyDown;
        esc.keyCode = KeyCode::Escape;
        bar_.input(esc);
    }
}

float SafariumApp::currentSidebarProgress() const { return clampf(sidebarProgress_, 0.0f, 1.0f); }
float SafariumApp::currentSidebarVisibleW() const { return Metrics::kSidebarWidth * currentSidebarProgress(); }

Rect SafariumApp::contentBounds() const {
    float sbW = currentSidebarVisibleW();
    return {sbW, 0.0f, std::max(200.0f, vpW_ - sbW), vpH_};
}

Rect SafariumApp::startPageEditButtonRect() const {
    return {vpW_ - Metrics::kEditBtnRightPad - Metrics::kEditBtnW,
            vpH_ - Metrics::kEditBtnBottomPad - Metrics::kEditBtnH,
            Metrics::kEditBtnW, Metrics::kEditBtnH};
}

Rect SafariumApp::editPopoverBoxRect() const {
    Rect editBtn = startPageEditButtonRect();
    float w = 286.0f, h = 368.0f;
    float x = clampf(editBtn.right() - w, 12.0f, vpW_ - w - 12.0f);
    float y = std::max(Metrics::kToolbarHeight + 8.0f, editBtn.y - h - 10.0f);
    return {x, y, w, h};
}

Rect SafariumApp::websiteSettingsBoxRect() const {
    Rect activeR = bar_.tabRect(bar_.selected);
    float anchorX = activeR.w > 1.0f ? (activeR.right() - 18.0f) : (vpW_ * 0.5f);
    float w = 290.0f, h = 196.0f;
    float x = clampf(anchorX - w * 0.5f, 12.0f, vpW_ - w - 12.0f);
    float y = Metrics::kToolbarHeight + 10.0f;
    return {x, y, w, h};
}

Rect SafariumApp::overviewSearchRect() const {
    return {vpW_ - 9.0f - Metrics::kOverviewSearchW,
            Metrics::kToolbarHeight + 8.0f,
            Metrics::kOverviewSearchW, Metrics::kOverviewSearchH};
}

Rect SafariumApp::findBarRect() const {
    Rect cb = contentBounds();
    return {cb.x + 12.0f, Metrics::kToolbarHeight + 4.0f + findBarSlideY_, cb.w - 24.0f, Metrics::kFindBarH};
}

float SafariumApp::privacyCardTop() const {
    float y = Metrics::kStartTopOffset;
    if (showFavorites_) {
        int count = startShowAll_ ? (int)favorites_.size() : std::min((int)favorites_.size(), 16);
        int rows = std::max(1, (count + Metrics::kFavCols - 1) / Metrics::kFavCols);
        y += 26 + 24 + rows * Metrics::kFavCellH + (rows - 1) * Metrics::kFavRowGap + 24;
    }
    if (showRecentlyViewed_ && !recents_.empty()) y += 26 + 24 + Metrics::kRecentCardH + 24;
    return y + 26 + 24;
}

Rect SafariumApp::privacyShowMoreRect() const {
    Rect cb = contentBounds();
    float colW = std::min(Metrics::kStartColumnW, cb.w - 48.0f);
    float colX = cb.x + (cb.w - colW) * 0.5f;
    return {colX + 20, privacyCardTop() - scrollY_ + Metrics::kPrivacyCardH - 31, 84, 22};
}

void SafariumApp::tick(float dt) {
    dt = clampf(dt, 0.001f, 0.05f);
    time_ += dt;

    WebEngine::shared().pumpMessageLoop();
    {
        std::vector<std::string> urls;
        {
            std::lock_guard<std::mutex> lk(pendingNewTabMu_);
            urls.swap(pendingNewTabUrls_);
        }
        for (const auto& u : urls) {
            int insertIdx = std::clamp(bar_.selected + 1, 0, (int)bar_.tabs.size());
            std::string dom = extractDomain(u);
            bar_.tabs.insert(bar_.tabs.begin() + insertIdx, {dom.empty() ? u : dom, u, makeDomainArtwork(dom)});
            webTabs_.insert(webTabs_.begin() + insertIdx, WebTabSlot{});
            histories_.insert(histories_.begin() + insertIdx, TabHistory{});
            syncWebTabsSize();
            selectTab(insertIdx);
            navigateActiveTab(u);
        }
    }
    bar_.tick(dt);
    sidebarMenu_.tick(dt);
    historyScroll_.tick(dt);
    darkMix_.step(dt, easeTint);
    addressPopoverExpand_.step(dt, easeFocusRing);

    if (sidebarAnimElapsed_ < 0.35f) {
        sidebarAnimElapsed_ = std::min(0.35f, sidebarAnimElapsed_ + dt);
        float e = criticallyDampedProgress(sidebarAnimElapsed_, 0.35f, 20.5f);
        sidebarProgress_ = lerpf(sidebarAnimStart_, sidebarAnimTarget_, e);
    } else {
        sidebarProgress_ = sidebarAnimTarget_;
    }

    stepPopoverSpring(editPopoverAnim_, editPopoverOpen_, dt);
    stepPopoverSpring(privacySheetAnim_, privacySheetOpen_, dt);
    stepPopoverSpring(websiteSettingsAnim_, websiteSettingsOpen_, dt);
    stepPopoverSpring(extensionPopoverAnim_, activeExtensionPopoverIdx_ >= 0, dt);

    overviewSearchFocusAnim_.target = overviewSearchFocused_ ? 1.0f : 0.0f;
    startScroll_.tick(dt);
    scrollY_ = startScroll_.offset().y;
    float sbW = currentSidebarVisibleW();
    bool sbVis = (currentSidebarProgress() > 0.005f);
    if (bar_.sidebarVisible != sbVis || std::fabs(bar_.sidebarInset - sbW) > 0.25f) {
        bar_.sidebarVisible = sbVis;
        bar_.sidebarInset = sbW;
        bar_.layout(vpW_, vpH_);
    }
    overviewSearchFocusAnim_.step(dt);
    findBarFocusAnim_.target = findBarFocused_ ? 1.0f : 0.0f;
    findBarFocusAnim_.step(dt);

    if (overviewAnimating_) {
        overviewElapsed_ = std::min(overviewDuration_, overviewElapsed_ + dt);
        float u = overviewElapsed_ / std::max(0.001f, overviewDuration_);
        float ff = easeOverviewExp(u);
        float logStart = std::log(std::max(0.01f, overviewKStart_));
        float logTarget = std::log(std::max(0.01f, overviewKTarget_));
        overviewKCur_ = std::exp(logStart + (logTarget - logStart) * ff);
        float denom = overviewKTarget_ - overviewKStart_;
        float rectP = (std::fabs(denom) > 1e-5f) ? clampf((overviewKCur_ - overviewKStart_) / denom, 0.0f, 1.0f) : ff;
        overviewZoomRect_ = lerpRect(overviewStartRect_, overviewTargetRect_, rectP);
        overviewCardProgress_ = clampf((overviewFullK_ - overviewKCur_) / std::max(0.001f, overviewFullK_ - 1.0f), 0.0f, 1.0f);
        if (u >= 1.0f) {
            overviewAnimating_ = false;
            overviewKCur_ = overviewKTarget_;
            overviewZoomRect_ = overviewTargetRect_;
            overviewCardProgress_ = tabOverviewOpen_ ? 1.0f : 0.0f;
        }
    }

    if (findBarOpen_ && !findBarHiding_) {
        constexpr float showDur = 0.17f;
        constexpr float fadeDur = showDur * 0.70f;
        if (findBarElapsed_ < showDur) {
            findBarElapsed_ = std::min(showDur, findBarElapsed_ + dt);
            findBarSlideY_ = lerpf(-Metrics::kFindBarH, 0.0f, easeFocusRing(findBarElapsed_ / showDur));
            findBarAlpha_ = easeOut(clampf(findBarElapsed_ / fadeDur, 0.0f, 1.0f));
        } else {
            findBarSlideY_ = 0.0f;
            findBarAlpha_ = 1.0f;
        }
    } else if (findBarHiding_) {
        constexpr float hideDur = 0.15f;
        constexpr float fadeDur = hideDur * 0.85f;
        findBarElapsed_ = std::min(hideDur, findBarElapsed_ + dt);
        findBarSlideY_ = lerpf(0.0f, -Metrics::kFindBarH, easeFindHide(findBarElapsed_ / hideDur));
        findBarAlpha_ = 1.0f - easeIn(clampf(findBarElapsed_ / fadeDur, 0.0f, 1.0f));
        if (findBarElapsed_ >= hideDur) {
            findBarHiding_ = false;
            findBarAlpha_ = 0.0f;
        }
    }
}

void SafariumApp::onInput(const InputEvent& ev) {
    if (ev.type == InputEvent::MouseMove) {
        mouse_ = {ev.x, ev.y};
        if (ev.y > Metrics::kToolbarHeight && !bar_.downloads.isOpen() && !bar_.editing()) {
            bar_.input(InputEvent::signal(InputEvent::PointerLeave));
        }
    }
    if (ev.type == InputEvent::MouseDown) {
        mouse_ = {ev.x, ev.y};
        pointerDown_ = true;
        if (ev.y > Metrics::kToolbarHeight && !bar_.downloads.isOpen() && !bar_.editing()) {
            bar_.input(InputEvent::signal(InputEvent::PointerLeave));
        }
    }
    if (ev.type == InputEvent::MouseUp)   { pointerDown_ = false; }

    // 00. Web right-click context menu intercepts input when open
    if (webContextMenu_.isOpen()) {
        int id = webContextMenu_.input(ev);
        if (id > 0) triggerWebContextMenuAction(id);
        return;
    }
    if (shareMenu_.isOpen()) {
        int id = shareMenu_.input(ev);
        if (id > 0) triggerShareMenuAction(id);
        return;
    }

    // 00a. JavaScript alert/confirm/prompt ModalSheet intercepts input
    if (jsDialogSheet_.isOpen()) {
        if (ev.type == InputEvent::KeyDown) {
            if (ev.keyCode == KeyCode::Escape) { answerJsDialog(false); return; }
            if (jsDialogReq_.type == WebJsDialogType::Prompt && jsDialogInputFocused_) {
                auto act = jsDialogEdit_.handleKey(ev, time_);
                if (act == TextEditAction::Submitted) { answerJsDialog(true, jsDialogEdit_.text); return; }
                if (act == TextEditAction::Cancelled) { answerJsDialog(false); return; }
                return;
            }
            if (ev.keyCode == KeyCode::Return) { answerJsDialog(true, jsDialogEdit_.text); return; }
            return;
        }
        if (ev.type == InputEvent::MouseDown) {
            Rect sh = jsDialogSheet_.frame();
            if (jsDialogReq_.type == WebJsDialogType::Prompt) {
                Rect inpR = {sh.x + 24.0f, sh.y + 94.0f, sh.w - 48.0f, 28.0f};
                if (inpR.contains(mouse_)) {
                    jsDialogInputFocused_ = true;
                    jsDialogEdit_.handleMouseDown(mouse_.x, ev.clickCount, ev.shift, time_);
                    return;
                }
            }
            Rect okR = {sh.right() - 96.0f, sh.bottom() - 38.0f, 76.0f, 26.0f};
            if (okR.contains(mouse_)) { answerJsDialog(true, jsDialogEdit_.text); return; }
            if (jsDialogReq_.type != WebJsDialogType::Alert) {
                Rect cancelR = {sh.right() - 180.0f, sh.bottom() - 38.0f, 76.0f, 26.0f};
                if (cancelR.contains(mouse_)) { answerJsDialog(false); return; }
            }
        }
        if (jsDialogSheet_.input(ev)) return;
        return;
    }

    // 00b. File Upload Chooser ModalSheet intercepts input
    if (fileDialogSheet_.isOpen()) {
        if (ev.type == InputEvent::KeyDown) {
            if (ev.keyCode == KeyCode::Escape) { answerFileDialog({}); return; }
            if (fileDialogInputFocused_) {
                auto act = fileDialogEdit_.handleKey(ev, time_);
                if (act == TextEditAction::Submitted) {
                    if (!fileDialogEdit_.text.empty()) answerFileDialog({fileDialogEdit_.text});
                    else answerFileDialog({});
                    return;
                }
                if (act == TextEditAction::Cancelled) { answerFileDialog({}); return; }
                return;
            }
            return;
        }
        if (ev.type == InputEvent::MouseDown) {
            Rect sh = fileDialogSheet_.frame();
            Rect inpR = {sh.x + 24.0f, sh.y + 88.0f, sh.w - 48.0f, 28.0f};
            if (inpR.contains(mouse_)) {
                fileDialogInputFocused_ = true;
                fileDialogEdit_.handleMouseDown(mouse_.x, ev.clickCount, ev.shift, time_);
                return;
            }
            Rect chooseR = {sh.right() - 104.0f, sh.bottom() - 38.0f, 84.0f, 26.0f};
            Rect cancelR = {sh.right() - 190.0f, sh.bottom() - 38.0f, 78.0f, 26.0f};
            if (chooseR.contains(mouse_)) {
                if (!fileDialogEdit_.text.empty()) answerFileDialog({fileDialogEdit_.text});
                else answerFileDialog({});
                return;
            }
            if (cancelR.contains(mouse_)) { answerFileDialog({}); return; }
        }
        if (fileDialogSheet_.input(ev)) return;
        return;
    }

    // 00c. Right-click on live CEF web content -> forward to CEF ContextMenuHandler
    if (ev.type == InputEvent::ContextMenu &&
        !activeTabIsStartPage() && !activeTabIsHistoryPage() && !tabOverviewOpen_ &&
        bar_.selected >= 0 && bar_.selected < (int)webTabs_.size() && webTabs_[bar_.selected].tab) {
        Rect cb = contentBounds();
        float ox = webFullscreen_ ? 0.0f : cb.x;
        float oy = webFullscreen_ ? 0.0f : Metrics::kToolbarHeight;
        if (ev.x >= ox && ev.y >= oy) {
            int lx = (int)std::round(ev.x - ox);
            int ly = (int)std::round(ev.y - oy);
            webTabs_[bar_.selected].tab->setFocus(true);
            webTabs_[bar_.selected].tab->sendMouseMove(lx, ly, false);
            webTabs_[bar_.selected].tab->sendMouseClick(lx, ly, 1, false, 1);
            webTabs_[bar_.selected].tab->sendMouseClick(lx, ly, 1, true, 1);
            return;
        }
    }

    // 0. Sidebar context menu intercepts input when open
    if (sidebarMenu_.isOpen()) {
        int id = sidebarMenu_.input(ev);
        if (id == 1) sidebarMode_ = SidebarMode::FavoritesFolder;
        else if (id == 2 && bar_.selected >= 0 && bar_.selected < (int)bar_.tabs.size()) {
            const auto& t = bar_.tabs[bar_.selected];
            if (!t.address.empty()) bookmarks_.insert(bookmarks_.begin(), {t.title, extractDomain(t.address), t.address});
        } else if (id == 3) {
            bookmarkSearchEdit_.setText("");
        }
        return;
    }

    // 0a. Clear History ModalSheet intercepts input while open
    if (clearHistorySheet_.isOpen()) {
        if (ev.type == InputEvent::MouseDown) {
            Rect sh = clearHistorySheet_.frame();
            for (int i = 0; i < 4; ++i) {
                Rect r = {sh.x + 24.0f, sh.y + 62.0f + i * 28.0f, sh.w - 48.0f, 24.0f};
                if (r.contains(mouse_)) { clearHistoryRangeIdx_ = i; return; }
            }
            Rect cancelR = {sh.right() - 186.0f, sh.bottom() - 38.0f, 74.0f, 24.0f};
            Rect clearR  = {sh.right() - 104.0f, sh.bottom() - 38.0f, 84.0f, 24.0f};
            if (cancelR.contains(mouse_)) { setClearHistorySheetOpen(false); return; }
            if (clearR.contains(mouse_)) {
                auto cutoff = HistoryStore::cutoffForRange(static_cast<ClearHistoryRange>(clearHistoryRangeIdx_));
                historyStore_.clearSince(cutoff);
                privacyEngine_.clearReport(cutoff);
                syncStoresToUi();
                setClearHistorySheetOpen(false);
                return;
            }
        }
        if (clearHistorySheet_.input(ev)) return;
    }

    // 0b. Settings ModalSheet intercepts input while open
    if (settingsSheet_.isOpen()) {
        if (ev.type == InputEvent::KeyDown && (ev.cmd || ev.ctrl)) {
            char sc = (ev.ch >= 1 && ev.ch <= 26)
                ? static_cast<char>('a' + ev.ch - 1)
                : static_cast<char>(std::tolower(static_cast<unsigned char>(ev.ch)));
            if (sc == ',' || sc == 'w') { setSettingsSheetOpen(false); return; }
        }
        Rect sh = settingsSheet_.frame();
        const float ctrlX = sh.x + 248.0f;
        ElementContext pctx{};
        pctx.vpW = vpW_; pctx.vpH = vpH_; pctx.time = time_; pctx.mouse = mouse_;
        pctx.darkMode = (darkMix_.value >= 0.5f); pctx.pointerDown = pointerDown_; pctx.windowActive = bar_.active();

        if (settingsTab_ == 0) {
            settingsNewWinPopup_.frame    = {ctrlX, sh.y + 114.0f, 210.0f, 24.0f};
            settingsNewTabPopup_.frame    = {ctrlX, sh.y + 148.0f, 210.0f, 24.0f};
            settingsDownloadsPopup_.frame = {ctrlX, sh.y + 258.0f, 210.0f, 24.0f};
            if (settingsNewWinPopup_.input(ev, pctx)) return;
            if (settingsNewTabPopup_.input(ev, pctx)) return;
            if (settingsDownloadsPopup_.input(ev, pctx)) return;

            if (settingsHomepageFocused_) {
                if (ev.type == InputEvent::KeyDown) {
                    auto act = settingsHomepageEdit_.handleKey(ev, time_);
                    settingsStore_.data().homepage = settingsHomepageEdit_.text;
                    settingsStore_.save();
                    if (act == TextEditAction::Submitted || act == TextEditAction::Cancelled) {
                        settingsHomepageFocused_ = false;
                    }
                    return;
                }
            }
        } else if (settingsTab_ == 1) {
            settingsSearchPopup_.frame = {ctrlX, sh.y + 116.0f, 210.0f, 24.0f};
            if (settingsSearchPopup_.input(ev, pctx)) return;
        }

        if (ev.type == InputEvent::MouseDown) {
            if (settingsHomepageFocused_) {
                settingsStore_.data().homepage = settingsHomepageEdit_.text;
                settingsStore_.save();
                settingsHomepageFocused_ = false;
            }
            float tabW = (sh.w - 48.0f) / 6.0f;
            for (int i = 0; i < 6; ++i) {
                Rect tr = {sh.x + 24.0f + i * tabW, sh.y + 44.0f, tabW - 4.0f, 44.0f};
                if (tr.contains(mouse_)) { settingsTab_ = i; return; }
            }
            Rect doneR = {sh.right() - 84.0f, sh.bottom() - 38.0f, 64.0f, 26.0f};
            if (doneR.contains(mouse_)) { setSettingsSheetOpen(false); return; }

            auto& sd = settingsStore_.data();
            if (settingsTab_ == 0) {
                Rect hpR = {ctrlX, sh.y + 184.0f, 340.0f, 26.0f};
                if (hpR.contains(mouse_)) {
                    settingsHomepageFocused_ = true;
                    settingsHomepageEdit_.handleMouseDown(mouse_.x, ev.clickCount, ev.shift, time_);
                    return;
                }
                Rect setCurR = {ctrlX, sh.y + 218.0f, 156.0f, 24.0f};
                if (setCurR.contains(mouse_)) {
                    std::string cur = (bar_.selected >= 0 && bar_.selected < (int)bar_.tabs.size() && !bar_.tabs[bar_.selected].address.empty())
                                          ? bar_.tabs[bar_.selected].address
                                          : "safarium://start";
                    sd.homepage = cur;
                    settingsHomepageEdit_.setText(cur);
                    settingsStore_.save();
                    return;
                }
                Rect c1 = {ctrlX, sh.y + 298.0f, sh.right() - ctrlX - 24.0f, 24.0f};
                Rect c2 = {ctrlX, sh.y + 328.0f, sh.right() - ctrlX - 24.0f, 24.0f};
                Rect c3 = {ctrlX, sh.y + 358.0f, sh.right() - ctrlX - 24.0f, 24.0f};
                if (c1.contains(mouse_)) { sd.restoreSessionOnLaunch = !sd.restoreSessionOnLaunch; settingsStore_.save(); return; }
                if (c2.contains(mouse_)) { sd.openSafeFiles = !sd.openSafeFiles; settingsStore_.save(); return; }
                if (c3.contains(mouse_)) { sd.showColorInCompactTabBar = !sd.showColorInCompactTabBar; settingsStore_.save(); return; }
            } else if (settingsTab_ == 1) {
                Rect r1 = {ctrlX, sh.y + 158.0f, sh.right() - ctrlX - 24.0f, 24.0f};
                Rect r2 = {ctrlX, sh.y + 190.0f, sh.right() - ctrlX - 24.0f, 24.0f};
                Rect r3 = {ctrlX, sh.y + 222.0f, sh.right() - ctrlX - 24.0f, 24.0f};
                if (r1.contains(mouse_)) { sd.includeSearchSuggestions = !sd.includeSearchSuggestions; settingsStore_.save(); return; }
                if (r2.contains(mouse_)) { sd.preloadTopHit = !sd.preloadTopHit; settingsStore_.save(); return; }
                if (r3.contains(mouse_)) { sd.quickWebsiteSearch = !sd.quickWebsiteSearch; settingsStore_.save(); return; }
            } else if (settingsTab_ == 2) {
                bool* pf[5] = {&sd.preventCrossSiteTracking, &sd.hideIPAddressFromTrackers, &sd.upgradeToHTTPS, &sd.stripTrackingParameters, &sd.blockAllCookies};
                for (int i = 0; i < 5; ++i) {
                    Rect r = {ctrlX, sh.y + 118.0f + i * 32.0f, sh.right() - ctrlX - 24.0f, 24.0f};
                    if (r.contains(mouse_)) {
                        *pf[i] = !(*pf[i]);
                        settingsStore_.save();
                        WebEngine::shared().applySettings(sd);
                        return;
                    }
                }
            } else if (settingsTab_ == 3) {
                float splitX = sh.x + 216.0f;
                // Left category list (8 categories)
                for (int i = 0; i < 8; ++i) {
                    Rect catR = {sh.x + 20.0f, sh.y + 110.0f + i * 32.0f, 184.0f, 28.0f};
                    if (catR.contains(mouse_)) { settingsWebsiteCatIdx_ = i; return; }
                }
                // Right pane: Currently Open / Configured websites rows
                auto hosts = settingsWebsiteHosts();
                float rightX = splitX + 14.0f;
                float rightW = sh.right() - rightX - 24.0f;
                for (size_t i = 0; i < hosts.size() && i < 6; ++i) {
                    float ry = sh.y + 162.0f + (float)i * 34.0f;
                    const std::string& h = hosts[i];
                    if (settingsWebsiteCatIdx_ == 0) {
                        Rect minusR = {rightX + rightW - 104.0f, ry + 3.0f, 24.0f, 22.0f};
                        Rect plusR  = {rightX + rightW - 26.0f,  ry + 3.0f, 24.0f, 22.0f};
                        if (minusR.contains(mouse_)) {
                            auto& ps = sd.perSite[h];
                            ps.pageZoom = std::max(0.5f, ps.pageZoom - 0.1f);
                            settingsStore_.save();
                            return;
                        }
                        if (plusR.contains(mouse_)) {
                            auto& ps = sd.perSite[h];
                            ps.pageZoom = std::min(3.0f, ps.pageZoom + 0.1f);
                            settingsStore_.save();
                            return;
                        }
                    } else {
                        Rect pillR = {rightX + rightW - 118.0f, ry + 3.0f, 116.0f, 22.0f};
                        if (pillR.contains(mouse_)) {
                            auto& ps = sd.perSite[h];
                            auto cycleAsk = [](std::string& v) {
                                if (v == "Ask") v = "Allow";
                                else if (v == "Allow") v = "Deny";
                                else v = "Ask";
                            };
                            if (settingsWebsiteCatIdx_ == 1) {
                                if (ps.autoplay == "Stop Media with Sound") ps.autoplay = "Allow All Auto-Play";
                                else if (ps.autoplay == "Allow All Auto-Play") ps.autoplay = "Never Auto-Play";
                                else ps.autoplay = "Stop Media with Sound";
                            }
                            else if (settingsWebsiteCatIdx_ == 2) ps.popUpBlocker = !ps.popUpBlocker;
                            else if (settingsWebsiteCatIdx_ == 3) ps.contentBlockers = !ps.contentBlockers;
                            else if (settingsWebsiteCatIdx_ == 4) cycleAsk(ps.camera);
                            else if (settingsWebsiteCatIdx_ == 5) cycleAsk(ps.microphone);
                            else if (settingsWebsiteCatIdx_ == 6) cycleAsk(ps.location);
                            else cycleAsk(ps.location);
                            settingsStore_.save();
                            WebEngine::shared().applySettings(sd);
                            return;
                        }
                    }
                }
                // Footer default zoom controls
                Rect defMinusR = {rightX + rightW - 104.0f, sh.bottom() - 82.0f, 24.0f, 22.0f};
                Rect defPlusR  = {rightX + rightW - 26.0f,  sh.bottom() - 82.0f, 24.0f, 22.0f};
                if (defMinusR.contains(mouse_)) { sd.defaultPageZoom = std::max(0.5f, sd.defaultPageZoom - 0.1f); settingsStore_.save(); return; }
                if (defPlusR.contains(mouse_))  { sd.defaultPageZoom = std::min(3.0f, sd.defaultPageZoom + 0.1f); settingsStore_.save(); return; }
            } else if (settingsTab_ == 4) {
                const auto& exts = extensionStore_.extensions();
                float listW = 224.0f;
                for (size_t i = 0; i < exts.size() && i < 8; ++i) {
                    Rect rowR = {sh.x + 20.0f, sh.y + 110.0f + (float)i * 34.0f, listW, 30.0f};
                    if (rowR.contains(mouse_)) {
                        Rect chkR = {rowR.x + 6.0f, rowR.y + 5.0f, 22.0f, 20.0f};
                        if (chkR.contains(mouse_)) {
                            extensionStore_.setEnabled(exts[i].id, !exts[i].enabled);
                            refreshExtensionButtons();
                        }
                        settingsSelectedExtIdx_ = (int)i;
                        return;
                    }
                }
                if (!exts.empty()) {
                    int sel = std::clamp(settingsSelectedExtIdx_, 0, (int)exts.size() - 1);
                    const auto& ext = exts[sel];
                    float detailX = sh.x + 260.0f;
                    float privY = extensionDetailPrivateRowY(ext.description, sh.y + 114.0f);
                    Rect privChkR = {detailX, privY, 240.0f, 24.0f};
                    if (privChkR.contains(mouse_)) {
                        extensionStore_.setAllowInPrivate(ext.id, !ext.allowInPrivate);
                        refreshExtensionButtons();
                        return;
                    }
                    Rect openPopR = {detailX, sh.bottom() - 78.0f, 114.0f, 26.0f};
                    if (ext.enabled && (!privateMode_ || ext.allowInPrivate) && !ext.popupPath.empty() && openPopR.contains(mouse_)) {
                        setSettingsSheetOpen(false);
                        for (int slot = 0; slot < (int)bar_.extensions.buttons.size(); ++slot) {
                            const auto* te = toolbarExtensionForSlot(slot);
                            if (te && te->id == ext.id) { setExtensionPopoverIdx(slot); return; }
                        }
                        return;
                    }
                }
            } else if (settingsTab_ == 5) {
                bool* af[3] = {&sd.showFullWebsiteAddress, &sd.enableJavaScript, &sd.showDevelopMenu};
                for (int i = 0; i < 3; ++i) {
                    Rect r = {ctrlX, sh.y + 118.0f + i * 32.0f, sh.right() - ctrlX - 24.0f, 24.0f};
                    if (r.contains(mouse_)) { *af[i] = !(*af[i]); settingsStore_.save(); WebEngine::shared().applySettings(sd); return; }
                }
                Rect clearBtn = {ctrlX, sh.y + 230.0f, 184.0f, 26.0f};
                if (clearBtn.contains(mouse_)) {
                    setSettingsSheetOpen(false);
                    setClearHistorySheetOpen(true);
                    return;
                }
            }
        }
        if (settingsSheet_.input(ev)) return;
    }

    // 1. Privacy Report ModalSheet intercepts all input while open
    if (privacySheet_.isOpen()) {
        if (ev.type == InputEvent::MouseDown) {
            Rect sheet = privacySheet_.frame();
            Rect segW = {sheet.x + 24.0f, sheet.y + 78.0f, 96.0f, 24.0f};
            Rect segT = {sheet.x + 124.0f, sheet.y + 78.0f, 96.0f, 24.0f};
            Rect clearR = {sheet.x + 24.0f, sheet.bottom() - 38.0f, 96.0f, 24.0f};
            Rect closeR = {sheet.right() - 78.0f, sheet.bottom() - 38.0f, 62.0f, 24.0f};
            if (segW.contains(mouse_))   { privacyTabMode_ = 0; return; }
            if (segT.contains(mouse_))   { privacyTabMode_ = 1; return; }
            if (clearR.contains(mouse_)) { privacyEngine_.clearReport(); return; }
            if (closeR.contains(mouse_)) { setPrivacySheetOpen(false); return; }
        }
        if (privacySheet_.input(ev)) return;
    }

    // 1b. Website Settings Zoom PopUpButton intercepts input while website settings is open
    if (websiteSettingsOpen_ && websiteSettingsAnim_.value > 0.2f) {
        ElementContext pctx{};
        pctx.vpW = vpW_; pctx.vpH = vpH_; pctx.time = time_; pctx.mouse = mouse_;
        pctx.darkMode = (darkMix_.value >= 0.5f); pctx.pointerDown = pointerDown_; pctx.windowActive = bar_.active();
        Rect box = websiteSettingsBoxRect();
        wsZoomPopup_.frame = {box.x + 112.0f, box.bottom() - 34.0f, box.w - 128.0f, 24.0f};
        if (wsZoomPopup_.input(ev, pctx)) return;
    }

    // Handle window focus changes cleanly (CEF focus sync + forward to toolbar to clear hover tooltips)
    if (ev.type == InputEvent::FocusLost || ev.type == InputEvent::FocusGained) {
        bool gained = (ev.type == InputEvent::FocusGained);
        if (bar_.selected >= 0 && bar_.selected < (int)webTabs_.size() && webTabs_[bar_.selected].tab) {
            bool webFocused = gained && !bar_.editing() && !findBarFocused_ && !overviewSearchFocused_ &&
                              !bookmarkSearchFocused_ && !historySearchFocused_ && !settingsSheetOpen_;
            webTabs_[bar_.selected].tab->setFocus(webFocused);
        }
        bar_.input(ev);
        return;
    }

    auto normShortcutChar = [](const InputEvent& e) -> char {
        if ((e.cmd || e.ctrl) && e.ch >= 1 && e.ch <= 26) {
            return static_cast<char>('a' + e.ch - 1);
        }
        if (e.ch != 0) return static_cast<char>(std::tolower(static_cast<unsigned char>(e.ch)));
        if (!e.text.empty() && static_cast<unsigned char>(e.text[0]) < 128) {
            return static_cast<char>(std::tolower(static_cast<unsigned char>(e.text[0])));
        }
        return 0;
    };

    // 1b. Intercept Cmd/Ctrl+Shift+L before BrowserToolbar (BrowserToolbar binds bare Cmd+L without checking !shift)
    if (ev.type == InputEvent::KeyDown && (ev.cmd || ev.ctrl) && ev.shift && normShortcutChar(ev) == 'l') {
        setSidebarOpen(!sidebarOpen_);
        return;
    }

    // 1b. Pre-toolbar global shortcuts that BrowserToolbar would otherwise consume (e.g. Cmd/Ctrl+Shift+T vs Cmd/Ctrl+T)
    if (ev.type == InputEvent::KeyDown && (ev.cmd || ev.ctrl) && !bar_.editing() &&
        !findBarFocused_ && !historySearchFocused_ && !bookmarkSearchFocused_ && !settingsHomepageFocused_) {
        char kc = normShortcutChar(ev);
        if (ev.shift && kc == 't') { reopenLastClosedTab(); return; }
        if (ev.shift && kc == 'k') { duplicateTab(bar_.selected); return; }
        if (ev.shift && kc == 'c') { copyActiveUrl(); return; }
        if (ev.shift && kc == 'r') { toggleReaderMode(); return; }
        if (kc == 'g') { findNext(!ev.shift); return; }
    }

    // 2. Forward to BrowserToolbar FIRST (handles traffic lights, tabs, drag-reorder, menus, address bar, downloads!)
    if (bar_.input(ev)) {
        if (ev.type == InputEvent::MouseDown) {
            overviewSearchFocused_ = false;
            findBarFocused_ = false;
        }
        return;
    }

    auto webOriginX = [&]() -> float { return webFullscreen_ ? 0.0f : contentBounds().x; };
    auto webOriginY = [&]() -> float { return webFullscreen_ ? 0.0f : Metrics::kToolbarHeight; };

    if (ev.type == InputEvent::MouseMove && pointerDown_) {
        bool handledTextDrag = false;
        if (overviewSearchFocused_ && overviewSearchEdit_.mouseSelecting) { overviewSearchEdit_.handleMouseDrag(ev.x, time_); handledTextDrag = true; }
        if (findBarFocused_ && findBarEdit_.mouseSelecting) { findBarEdit_.handleMouseDrag(ev.x, time_); handledTextDrag = true; }
        if (bookmarkSearchFocused_ && bookmarkSearchEdit_.mouseSelecting) { bookmarkSearchEdit_.handleMouseDrag(ev.x, time_); handledTextDrag = true; }
        if (historySearchFocused_ && historySearchEdit_.mouseSelecting) { historySearchEdit_.handleMouseDrag(ev.x, time_); handledTextDrag = true; }
        if (!handledTextDrag && !activeTabIsStartPage() && !activeTabIsHistoryPage() && !tabOverviewOpen_ &&
            bar_.selected >= 0 && bar_.selected < (int)webTabs_.size() && webTabs_[bar_.selected].tab) {
            float ox = webOriginX(), oy = webOriginY();
            // Forward drag with EVENTFLAG_LEFT_MOUSE_BUTTON (1 << 4 = 16) for text selection, scrubbing & scrollbars
            webTabs_[bar_.selected].tab->sendMouseMove(
                (int)std::round(mouse_.x - ox),
                (int)std::round(mouse_.y - oy), false, 16u);
        }
        return;
    }
    if (ev.type == InputEvent::MouseMove && !pointerDown_) {
        if (!activeTabIsStartPage() && !activeTabIsHistoryPage() && !tabOverviewOpen_ &&
            bar_.selected >= 0 && bar_.selected < (int)webTabs_.size() && webTabs_[bar_.selected].tab) {
            float ox = webOriginX(), oy = webOriginY();
            if (mouse_.x >= ox && mouse_.y >= oy) {
                webTabs_[bar_.selected].tab->sendMouseMove(
                    (int)std::round(mouse_.x - ox),
                    (int)std::round(mouse_.y - oy), false, 0u);
            }
        }
    }
    if (ev.type == InputEvent::MouseUp) {
        overviewSearchEdit_.handleMouseUp();
        findBarEdit_.handleMouseUp();
        bookmarkSearchEdit_.handleMouseUp();
        historySearchEdit_.handleMouseUp();
        if (!activeTabIsStartPage() && !activeTabIsHistoryPage() && !tabOverviewOpen_ &&
            bar_.selected >= 0 && bar_.selected < (int)webTabs_.size() && webTabs_[bar_.selected].tab) {
            float ox = webOriginX(), oy = webOriginY();
            if (mouse_.x >= ox && mouse_.y >= oy) {
                webTabs_[bar_.selected].tab->sendMouseClick(
                    (int)std::round(mouse_.x - ox),
                    (int)std::round(mouse_.y - oy), 0, true, 1);
            }
        }
        return;
    }
    if (ev.type == InputEvent::MiddleMouseDown || ev.type == InputEvent::MiddleMouseUp) {
        if (!activeTabIsStartPage() && !activeTabIsHistoryPage() && !tabOverviewOpen_ &&
            bar_.selected >= 0 && bar_.selected < (int)webTabs_.size() && webTabs_[bar_.selected].tab) {
            float ox = webOriginX(), oy = webOriginY();
            if (mouse_.x >= ox && mouse_.y >= oy) {
                bool isUp = (ev.type == InputEvent::MiddleMouseUp);
                webTabs_[bar_.selected].tab->sendMouseClick(
                    (int)std::round(mouse_.x - ox),
                    (int)std::round(mouse_.y - oy), 2, isUp, 1);
            }
        }
        return;
    }
    if (ev.type == InputEvent::Magnify) {
        if (!activeTabIsStartPage() && !activeTabIsHistoryPage() && !tabOverviewOpen_ &&
            bar_.selected >= 0 && bar_.selected < (int)webTabs_.size() && webTabs_[bar_.selected].tab) {
            if (ev.magnification > 0.02f) {
                applyZoomToActiveTab(zoomPercent_ + std::max(5, (int)std::round(ev.magnification * 100.0f)));
                return;
            }
            if (ev.magnification < -0.02f && zoomPercent_ > 100) {
                applyZoomToActiveTab(std::max(100, zoomPercent_ + (int)std::round(ev.magnification * 100.0f)));
                return;
            }
        }
        if (ev.magnification < -0.04f && !tabOverviewOpen_) setTabOverviewOpen(true);
        else if (ev.magnification > 0.04f && tabOverviewOpen_) setTabOverviewOpen(false);
        return;
    }
    if (ev.type == InputEvent::Swipe) {
        if (ev.dx > 0.5f && bar_.canGoBack && bar_.onAction) bar_.onAction(BrowserToolbar::Action::Back, bar_.selected);
        else if (ev.dx < -0.5f && bar_.canGoForward && bar_.onAction) bar_.onAction(BrowserToolbar::Action::Forward, bar_.selected);
        return;
    }
    if (ev.type == InputEvent::Scroll) {
        if (!tabOverviewOpen_ && !bar_.editing()) {
            if (activeTabIsStartPage()) {
                startScroll_.input(ev);
                scrollY_ = startScroll_.offset().y;
            } else if (activeTabIsHistoryPage()) {
                historyScroll_.input(ev);
            } else if (bar_.selected >= 0 && bar_.selected < (int)webTabs_.size() && webTabs_[bar_.selected].tab) {
                float ox = webOriginX(), oy = webOriginY();
                int lx = (int)std::round(ev.x - ox);
                int ly = (int)std::round(ev.y - oy);
                float scale = ev.precise ? 2.5f : 40.0f;
                webTabs_[bar_.selected].tab->sendMouseWheel(lx, ly, (int)std::round(ev.dx * scale), (int)std::round(ev.dy * scale));
            }
        }
        return;
    }

    if (ev.type == InputEvent::KeyDown) {
        bool mod = ev.cmd || ev.ctrl;
        if (overviewSearchFocused_) {
            auto act = overviewSearchEdit_.handleKey(ev, time_);
            if (act == TextEditAction::Submitted || act == TextEditAction::Cancelled) overviewSearchFocused_ = false;
            return;
        }
        if (findBarFocused_) {
            char fc = normShortcutChar(ev);
            if (mod && fc == 'g') { findNext(!ev.shift); return; }
            if (mod && fc == 'f') { setFindBarOpen(false); findBarFocused_ = false; return; }
            if (mod && fc == 'l') { findBarFocused_ = false; bar_.focusAddress(); return; }
            if (mod && fc == 'w') { closeTab(bar_.selected); return; }
            std::string prevQuery = findBarEdit_.text;
            auto act = findBarEdit_.handleKey(ev, time_);
            if (act == TextEditAction::Cancelled) { findBarFocused_ = false; setFindBarOpen(false); }
            else if (act == TextEditAction::Submitted) { findNext(!ev.shift); }
            else if (findBarEdit_.text != prevQuery) {
                syncWebTabsSize();
                if (bar_.selected >= 0 && bar_.selected < (int)webTabs_.size() && webTabs_[bar_.selected].tab) {
                    if (findBarEdit_.text.empty()) {
                        webTabs_[bar_.selected].findActive = 0;
                        webTabs_[bar_.selected].findTotal = 0;
                        webTabs_[bar_.selected].tab->stopFinding();
                    } else {
                        webTabs_[bar_.selected].tab->find(findBarEdit_.text, true, false, false);
                    }
                }
            }
            return;
        }
        if (bookmarkSearchFocused_) {
            auto act = bookmarkSearchEdit_.handleKey(ev, time_);
            if (act == TextEditAction::Cancelled || act == TextEditAction::Submitted) bookmarkSearchFocused_ = false;
            return;
        }
        if (historySearchFocused_) {
            auto act = historySearchEdit_.handleKey(ev, time_);
            if (act == TextEditAction::Cancelled || act == TextEditAction::Submitted) historySearchFocused_ = false;
            return;
        }
        if (ev.keyCode == KeyCode::Escape) {
            if (bar_.selected >= 0 && bar_.selected < (int)webTabs_.size() && !webTabs_[bar_.selected].pickerHost.empty()) {
                finishDistractionControl(false);
                return;
            }
            if (webFullscreen_) {
                setWebFullscreen(false);
                if (bar_.selected >= 0 && bar_.selected < (int)webTabs_.size() && webTabs_[bar_.selected].tab) {
                    webTabs_[bar_.selected].tab->executeJavaScript("if(document.fullscreenElement){document.exitFullscreen().catch(()=>{});}");
                }
                return;
            }
            if (editPopoverOpen_ || websiteSettingsOpen_ || activeExtensionPopoverIdx_ >= 0) { dismissPopovers(); return; }
            if (findBarOpen_) {
                setFindBarOpen(false);
                if (bar_.selected >= 0 && bar_.selected < (int)webTabs_.size() && webTabs_[bar_.selected].tab) {
                    webTabs_[bar_.selected].tab->stopFinding();
                }
                return;
            }
            if (tabOverviewOpen_) { setTabOverviewOpen(false); return; }
            // Otherwise fall through so Escape is delivered to the live web page (modals, menus, autocomplete)
        }
        char c = normShortcutChar(ev);
        if (mod && ev.shift && c == 'l')  { setSidebarOpen(!sidebarOpen_); return; }
        if (mod && ev.shift && c == '\\') { setTabOverviewOpen(!tabOverviewOpen_); return; }
        if (mod && c == 'n') {
            auto child = std::make_shared<SafariumApp>(ev.shift);
            child->openInitialTabs(false);
            openWindow(child, WindowKind::Independent);
            return;
        }
        if (mod && c == 'y') { openHistoryPage(); return; }
        if (mod && c == ',') { setSettingsSheetOpen(!settingsSheetOpen_); return; }
        if (mod && c == 'f') { setFindBarOpen(!findBarOpen_); if (findBarOpen_) findBarFocused_ = true; return; }
        if (mod && ev.shift && c == 't') { reopenLastClosedTab(); return; }
        if (mod && !ev.shift && c == 't') { bar_.newTab(); return; }
        if (mod && ev.shift && c == 'k') { duplicateTab(bar_.selected); return; }
        if (mod && ev.shift && c == 'c') { copyActiveUrl(); return; }
        if (mod && c == 'g') { findNext(!ev.shift); return; }
        if (mod && c == 'w') {
            closeTab(bar_.selected);
            return;
        }
        if (mod && c == 'l') { bar_.focusAddress(); return; }
        if (mod && c == 'p') { saveActivePageAsPdf(); return; }
        if (mod && c == 'm') { toggleMuteTab(bar_.selected); return; }
        if (mod && ev.shift && c == 'r') { toggleReaderMode(); return; }
        if (mod && !ev.shift && c == 'r') {
            syncWebTabsSize();
            if (bar_.selected >= 0 && bar_.selected < (int)webTabs_.size() && webTabs_[bar_.selected].tab) {
                webTabs_[bar_.selected].tab->reload(false);
            }
            return;
        }
        if (mod && c == '[') { if (bar_.onAction) bar_.onAction(BrowserToolbar::Action::Back, bar_.selected); return; }
        if (mod && c == ']') { if (bar_.onAction) bar_.onAction(BrowserToolbar::Action::Forward, bar_.selected); return; }
        if (mod && (c == '=' || c == '+')) { applyZoomToActiveTab(zoomPercent_ + 15); return; }
        if (mod && c == '-') { applyZoomToActiveTab(zoomPercent_ - 15); return; }
        if (mod && c == '0') { applyZoomToActiveTab(100); return; }
        if (mod && ev.alt && c == 'i') { openDevToolsForActiveTab(); return; }
        if (mod && ev.shift && c == 'd') {
            if (bar_.selected >= 0 && bar_.selected < (int)bar_.tabs.size() && !bar_.tabs[bar_.selected].address.empty()) {
                const auto& t = bar_.tabs[bar_.selected];
                addToReadingList(t.title, t.address);
            }
            return;
        }
        if (mod && !ev.shift && c == 'd') {
            if (bar_.selected >= 0 && bar_.selected < (int)bar_.tabs.size() && !bar_.tabs[bar_.selected].address.empty()) {
                const auto& t = bar_.tabs[bar_.selected];
                bookmarksStore_.addBookmark(t.title, t.address, "Favorites");
                bookmarks_.insert(bookmarks_.begin(), {t.title, extractDomain(t.address), t.address});
            }
            return;
        }
        if (mod && c >= '1' && c <= '9') {
            int idx = (c == '9') ? ((int)bar_.tabs.size() - 1) : (c - '1');
            if (idx >= 0 && idx < (int)bar_.tabs.size()) selectTab(idx);
            return;
        }
        if (!activeTabIsStartPage() && !activeTabIsHistoryPage() && !tabOverviewOpen_ &&
            bar_.selected >= 0 && bar_.selected < (int)webTabs_.size() && webTabs_[bar_.selected].tab) {
            auto& tab = webTabs_[bar_.selected].tab;
            if (mod && !ev.shift) {
                if (c == 'c') { tab->copySelection(); return; }
                if (c == 'v') { tab->pasteClipboard(); return; }
                if (c == 'x') { tab->executeJavaScript("try{document.execCommand('cut');}catch(e){}"); return; }
                if (c == 'a') { tab->executeJavaScript("try{document.execCommand('selectAll');}catch(e){}"); return; }
            }
            auto mapToWindowsVk = [](uint32_t kc, char ch) -> int {
                switch (kc) {
                    case KeyCode::Backspace:     return 0x08; // VK_BACK
                    case KeyCode::Tab:           return 0x09; // VK_TAB
                    case KeyCode::Return:
                    case KeyCode::KeypadEnter:   return 0x0D; // VK_RETURN
                    case KeyCode::Escape:        return 0x1B; // VK_ESCAPE
                    case 116u:                   return 0x21; // VK_PRIOR (PageUp)
                    case 121u:                   return 0x22; // VK_NEXT (PageDown)
                    case KeyCode::End:           return 0x23; // VK_END
                    case KeyCode::Home:          return 0x24; // VK_HOME
                    case KeyCode::LeftArrow:     return 0x25; // VK_LEFT
                    case KeyCode::UpArrow:       return 0x26; // VK_UP
                    case KeyCode::RightArrow:    return 0x27; // VK_RIGHT
                    case KeyCode::DownArrow:     return 0x28; // VK_DOWN
                    case KeyCode::ForwardDelete: return 0x2E; // VK_DELETE
                    default: break;
                }
                if (ch == ' ' || kc == 49u) return 0x20; // VK_SPACE
                if (ch >= 'a' && ch <= 'z') return (int)('A' + (ch - 'a'));
                if ((ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9')) return (int)(unsigned char)ch;
                if (ch != 0) return (int)(unsigned char)ch;
                return (int)kc;
            };
            uint32_t cefMods = (ev.shift ? 2u : 0u) | (ev.ctrl ? 4u : 0u) | (ev.alt ? 8u : 0u) | (ev.cmd ? 128u : 0u);
            int vk = mapToWindowsVk(ev.keyCode, ev.ch);
            auto specialKeyChar = [](uint32_t kc, char ch) -> uint32_t {
                switch (kc) {
#ifdef __APPLE__
                    case KeyCode::Backspace:     return 0x7Fu;
                    case KeyCode::UpArrow:       return 0xF700u;
                    case KeyCode::DownArrow:     return 0xF701u;
                    case KeyCode::LeftArrow:     return 0xF702u;
                    case KeyCode::RightArrow:    return 0xF703u;
                    case KeyCode::ForwardDelete: return 0xF728u;
                    case KeyCode::Home:          return 0xF729u;
                    case KeyCode::End:           return 0xF72Bu;
                    case 116u:                   return 0xF72Cu;
                    case 121u:                   return 0xF72Du;
#else
                    case KeyCode::Backspace:     return 0x08u;
#endif
                    case KeyCode::Tab:           return 0x09u;
                    case KeyCode::Return:
                    case KeyCode::KeypadEnter:   return 0x0Du;
                    case KeyCode::Escape:        return 0x1Bu;
                    default: break;
                }
                return static_cast<uint32_t>(static_cast<unsigned char>(ch));
            };
            uint32_t keyChar = specialKeyChar(ev.keyCode, ev.ch);
            tab->sendKeyEvent(vk, keyChar, true, cefMods, (int)ev.keyCode);
            if (!mod) {
                if (vk == 0x0D) {
                    // Chromium requires KEYEVENT_CHAR('\r') for <form> submit and <textarea> newline
                    tab->sendCharEvent(0x0Du, cefMods);
                } else if (!ev.text.empty()) {
                    // Decode UTF-8 (IME / dead-key composed / international characters) into CEF char events
                    const unsigned char* p = reinterpret_cast<const unsigned char*>(ev.text.data());
                    size_t n = ev.text.size(), i = 0;
                    while (i < n) {
                        uint32_t cp = 0;
                        if ((p[i] & 0x80) == 0) { cp = p[i]; i += 1; }
                        else if ((p[i] & 0xE0) == 0xC0 && i + 1 < n) { cp = ((p[i] & 0x1F) << 6) | (p[i+1] & 0x3F); i += 2; }
                        else if ((p[i] & 0xF0) == 0xE0 && i + 2 < n) { cp = ((p[i] & 0x0F) << 12) | ((p[i+1] & 0x3F) << 6) | (p[i+2] & 0x3F); i += 3; }
                        else if ((p[i] & 0xF8) == 0xF0 && i + 3 < n) { cp = ((p[i] & 0x07) << 18) | ((p[i+1] & 0x3F) << 12) | ((p[i+2] & 0x3F) << 6) | (p[i+3] & 0x3F); i += 4; }
                        else { i += 1; continue; }
                        if (cp >= 32 && cp != 127) tab->sendCharEvent(cp, cefMods);
                    }
                } else if (static_cast<unsigned char>(ev.ch) >= 32 && static_cast<unsigned char>(ev.ch) != 127) {
                    tab->sendCharEvent(static_cast<uint32_t>(static_cast<unsigned char>(ev.ch)), cefMods);
                }
            }
            tab->sendKeyEvent(vk, keyChar, false, cefMods, (int)ev.keyCode);
            return;
        }
        if (!mod && c == 'd') { setDarkMode(!darkMode_, false); return; }
        return;
    }

    if (ev.type == InputEvent::MouseDown) {
        overviewSearchFocused_ = false;
        findBarFocused_ = false;
        bookmarkSearchFocused_ = false;

        // Individual Extension Popover (header Manage… + live CEF OSR popup HTML interaction)
        if (activeExtensionPopoverIdx_ >= 0 && extensionPopoverAnim_.value > 0.2f) {
            Rect box = extensionPopoverBoxRect();
            if (box.contains(mouse_)) {
                Rect manageR = {box.right() - 80.0f, box.y + 8.0f, 68.0f, 22.0f};
                if (manageR.contains(mouse_)) {
                    setExtensionPopoverIdx(-1);
                    settingsTab_ = 4;
                    setSettingsSheetOpen(true);
                    return;
                }
                Rect webR = {box.x + 8.0f, box.y + 42.0f, box.w - 16.0f, box.h - 50.0f};
                if (webR.contains(mouse_) && extensionPopupTab_) {
                    int lx = (int)std::round(mouse_.x - webR.x);
                    int ly = (int)std::round(mouse_.y - webR.y);
                    extensionPopupTab_->setFocus(true);
                    extensionPopupTab_->sendMouseClick(lx, ly, 0, false, std::max(1, ev.clickCount));
                    extensionPopupTab_->sendMouseClick(lx, ly, 0, true, std::max(1, ev.clickCount));
                }
                return;
            }
            setExtensionPopoverIdx(-1);
        }

        // Website Settings popover
        if (websiteSettingsOpen_ && websiteSettingsAnim_.value > 0.2f) {
            Rect box = websiteSettingsBoxRect();
            if (box.contains(mouse_)) {
                bool* flags[3] = {&wsContentBlockers_, &wsReaderAuto_, &wsAllowPopups_};
                for (int i = 0; i < 3; ++i) {
                    Rect row = {box.x + 14.0f, box.y + 58.0f + i * 32.0f, box.w - 28.0f, 24.0f};
                    if (row.contains(mouse_) && bar_.selected >= 0 && bar_.selected < (int)bar_.tabs.size()) {
                        auto host = BrowserSettingsStore::normalizeHost(bar_.tabs[bar_.selected].address);
                        if (host.empty()) return;
                        *flags[i] = !(*flags[i]);
                        auto site = settingsStore_.siteSettingsForHost(host);
                        site.contentBlockers = wsContentBlockers_;
                        site.readerAuto = wsReaderAuto_;
                        site.popUpBlocker = !wsAllowPopups_;
                        settingsStore_.setSiteSettingsForHost(host, site);
                        WebEngine::shared().applySettings(settingsStore_.data());
                        return;
                    }
                }
                return;
            }
            websiteSettingsOpen_ = false;
        }

        // Start Page Edit popover (all 8 SafariShell wallpapers + section toggles persisted)
        if (editPopoverOpen_ && editPopoverAnim_.value > 0.2f) {
            Rect box = editPopoverBoxRect();
            if (box.contains(mouse_)) {
                float ys[4] = {36.0f, 62.0f, 88.0f, 126.0f};
                bool* flags[4] = {&showFavorites_, &showRecentlyViewed_, &showPrivacyReport_, &showBackgroundImg_};
                for (int i = 0; i < 4; ++i) {
                    Rect row = {box.x + 14.0f, box.y + ys[i], box.w - 28.0f, 22.0f};
                    if (row.contains(mouse_)) {
                        *flags[i] = !(*flags[i]);
                        settingsStore_.data().showRecentlyViewed = showRecentlyViewed_;
                        settingsStore_.data().showBackgroundImage = showBackgroundImg_;
                        settingsStore_.data().showFavoritesInStartPage = showFavorites_;
                        settingsStore_.data().showPrivacyReportInStartPage = showPrivacyReport_;
                        settingsStore_.save();
                        return;
                    }
                }
                constexpr float tileW = 78.0f, tileH = 58.0f, tileGap = 8.0f;
                float gridY = box.y + 158.0f;
                Rect addTile = {box.x + 16.0f, gridY, tileW, tileH};
                if (addTile.contains(mouse_)) {
                    editPopoverOpen_ = false;
                    choosingWallpaper_ = true;
                    fileDialogTabIdx_ = -1;
                    fileDialogReq_ = {"Background Image", "", false};
                    fileDialogEdit_.setText(settingsStore_.data().customWallpaperPath);
                    fileDialogInputFocused_ = true;
                    fileDialogSheet_.open();
                    return;
                }
                int maxTiles = std::min((int)wallpapers_.size(), 8);
                for (int i = 0; i < maxTiles; ++i) {
                    int slot = i + 1;
                    int r = slot / 3, c = slot % 3;
                    Rect wpR = {box.x + 16.0f + c * (tileW + tileGap), gridY + r * (tileH + tileGap), tileW, tileH};
                    if (wpR.contains(mouse_)) {
                        selectedWallpaperIdx_ = i;
                        showBackgroundImg_ = true;
                        images_.erase("customWallpaper");
                        settingsStore_.data().customWallpaperPath.clear();
                        settingsStore_.data().showBackgroundImage = true;
                        settingsStore_.data().startPageWallpaperIndex = selectedWallpaperIdx_;
                        settingsStore_.save();
                        return;
                    }
                }
                return;
            }
            editPopoverOpen_ = false;
            if (startPageEditButtonRect().contains(mouse_)) return;
        }

        // Find-on-Page bar
        if (findBarOpen_ && !findBarHiding_) {
            Rect fb = findBarRect();
            if (fb.contains(mouse_)) {
                Rect prevR = {fb.right() - 128.0f, fb.y + 7.0f, 28.0f, 24.0f};
                Rect nextR = {fb.right() - 96.0f,  fb.y + 7.0f, 28.0f, 24.0f};
                Rect doneR = {fb.right() - 62.0f,  fb.y + 7.0f, 52.0f, 24.0f};
                if (prevR.contains(mouse_)) {
                    if (bar_.selected >= 0 && bar_.selected < (int)webTabs_.size() && webTabs_[bar_.selected].tab && !findBarEdit_.text.empty()) {
                        webTabs_[bar_.selected].tab->find(findBarEdit_.text, false, false, true);
                    }
                    return;
                }
                if (nextR.contains(mouse_)) {
                    if (bar_.selected >= 0 && bar_.selected < (int)webTabs_.size() && webTabs_[bar_.selected].tab && !findBarEdit_.text.empty()) {
                        webTabs_[bar_.selected].tab->find(findBarEdit_.text, true, false, true);
                    }
                    return;
                }
                if (doneR.contains(mouse_)) { setFindBarOpen(false); return; }
                Rect searchR = {fb.x + 10.0f, fb.y + 5.0f, std::min(280.0f, fb.w * 0.42f), 28.0f};
                if (searchR.contains(mouse_)) {
                    if (findBarClearBtnRect_.w > 0 && findBarClearBtnRect_.inset(-3.0f).contains(mouse_)) {
                        findBarEdit_.setText("");
                    } else {
                        findBarFocused_ = true;
                        findBarEdit_.handleMouseDown(mouse_.x, ev.clickCount, ev.shift, time_);
                    }
                    return;
                }
                return;
            }
        }

        // Sidebar clicks via LiquidGlassCPP SidebarLayout::hitTest + activateSidebarItem
        if (currentSidebarProgress() > 0.5f && sidebarLayout_.bounds.contains(mouse_)) {
            // Check hover close buttons on live tab rows first
            if (sidebarMode_ == SidebarMode::Tabs && bar_.tabs.size() > 1) {
                for (const auto& [tabIdx, cr] : sidebarCloseBtnRects_) {
                    if (cr.inset(-3.0f).contains(mouse_) && tabIdx >= 0 && tabIdx < (int)bar_.tabs.size()) {
                        bar_.closeTab(tabIdx);
                        syncHistoriesSize();
                        syncNavState();
                        return;
                    }
                }
            }
            // Separate < Back and ... More buttons in Bookmarks / FavoritesFolder / ReadingList
            if (sidebarMode_ != SidebarMode::Tabs) {
                if (sidebarBackBtnRect_.w > 0 && sidebarBackBtnRect_.contains(mouse_)) {
                    bookmarkSearchFocused_ = false;
                    bookmarkSearchEdit_.setText("");
                    sidebarMode_ = (sidebarMode_ == SidebarMode::FavoritesFolder) ? SidebarMode::Bookmarks : SidebarMode::Tabs;
                    return;
                }
                if (sidebarMode_ == SidebarMode::Bookmarks && sidebarMoreBtnRect_.w > 0 && sidebarMoreBtnRect_.contains(mouse_)) {
                    std::vector<ContextMenu::Item> items = {
                        {"Show Favorites", 1},
                        {"Add Current Page to Bookmarks", 2},
                        {},
                        {"Clear Search", 3},
                    };

                    sidebarMenu_.open({sidebarMoreBtnRect_.x, sidebarMoreBtnRect_.bottom() + 4.0f}, std::move(items), vpW_, vpH_, false);
                    return;
                }
            }
            // Check Bookmarks interactive controls (Search Bookmarks, Topics pills, Recently Saved cards)
            if (sidebarMode_ == SidebarMode::Bookmarks) {
                if (bookmarkSearchRect_.w > 0 && bookmarkSearchRect_.contains(mouse_)) {
                    bookmarkSearchFocused_ = true;
                    bookmarkSearchEdit_.handleMouseDown(mouse_.x, ev.clickCount, ev.shift, time_);
                    return;
                }
                for (int i = 0; i < 2; ++i) {
                    if (bookmarkTopicRects_[i].w > 0 && !bookmarkTopicUrls_[i].empty() && bookmarkTopicRects_[i].contains(mouse_)) {
                        navigateActiveTab(bookmarkTopicUrls_[i], bookmarkTopicTitles_[i]);
                        return;
                    }
                }
                for (int i = 0; i < 2; ++i) {
                    if (bookmarkRecentRects_[i].w > 0 && !bookmarkRecentUrls_[i].empty() && bookmarkRecentRects_[i].contains(mouse_)) {
                        navigateActiveTab(bookmarkRecentUrls_[i], bookmarkRecentTitles_[i]);
                        return;
                    }
                }
            }
            int hitIdx = sidebarLayout_.hitTest(mouse_, sidebarItems_);
            if (hitIdx >= 0 && hitIdx < (int)sidebarItems_.size()) {
                activateSidebarItem(sidebarItems_[hitIdx]);
            }
            return;
        }

        // Tab Overview clicks
        if (tabOverviewOpen_ && overviewCardProgress_ > 0.8f) {
            Rect sr = overviewSearchRect();
            if (sr.contains(mouse_)) {
                if (overviewClearBtnRect_.w > 0 && overviewClearBtnRect_.inset(-3.0f).contains(mouse_)) {
                    overviewSearchEdit_.setText("");
                } else {
                    overviewSearchFocused_ = true;
                    overviewSearchEdit_.handleMouseDown(mouse_.x, ev.clickCount, ev.shift, time_);
                }
                return;
            }
            std::vector<int> visTabs;
            std::string ovQ = overviewSearchEdit_.text;
            for (char& ch : ovQ) ch = (char)std::tolower((unsigned char)ch);
            for (int i = 0; i < (int)bar_.tabs.size(); ++i) {
                if (ovQ.empty()) { visTabs.push_back(i); continue; }
                std::string tl = bar_.tabs[i].title, al = bar_.tabs[i].address;
                for (char& ch : tl) ch = (char)std::tolower((unsigned char)ch);
                for (char& ch : al) ch = (char)std::tolower((unsigned char)ch);
                if (tl.find(ovQ) != std::string::npos || al.find(ovQ) != std::string::npos) visTabs.push_back(i);
            }
            OverviewGridLayout g = computeOverviewGrid(contentBounds());
            for (int slot = 0; slot < (int)visTabs.size(); ++slot) {
                int i = visTabs[slot];
                Rect cardR = g.cardRect(slot);
                if (cardR.contains(mouse_)) {
                    Rect closeR = {cardR.x + 6.0f, cardR.y + 4.5f, 16.0f, 16.0f};
                    if (bar_.tabs.size() > 1 && closeR.inset(-4.0f).contains(mouse_)) {
                        bar_.closeTab(i);
                        syncHistoriesSize();
                        syncNavState();
                    } else {
                        selectTab(i);
                        setTabOverviewOpen(false);
                    }
                    return;
                }
            }
            Rect plusR = g.cardRect((int)visTabs.size());
            if (plusR.contains(mouse_)) {
                bar_.newTab();
                setTabOverviewOpen(false);
                syncHistoriesSize();
                syncNavState();
                return;
            }
            return;
        }

        // Start Page clicks (Favorites, Recently Viewed, Privacy Show More, Edit)
        if (activeTabIsStartPage()) {
            if (startPageEditButtonRect().contains(mouse_)) {
                setEditPopoverOpen(!editPopoverOpen_);
                return;
            }
            if (showPrivacyReport_ && privacyShowMoreRect().contains(mouse_)) {
                setPrivacySheetOpen(true);
                return;
            }
            Rect cb = contentBounds();
            float colW = std::min(Metrics::kStartColumnW, cb.w - 48.0f);
            float colX = cb.x + (cb.w - colW) * 0.5f;
            float y = Metrics::kStartTopOffset - scrollY_;
            if (showFavorites_) {
                if (favorites_.size() > 16) {
                    Rect showAllR = {colX + colW - 84.0f, y, 84.0f, 26.0f};
                    if (showAllR.contains(mouse_)) {
                        startShowAll_ = !startShowAll_;
                        return;
                    }
                }
                y += 26.0f + 24.0f;
                float tileScale = colW / Metrics::kStartColumnW;
                float cellW = Metrics::kFavCellW * tileScale;
                float colGap = Metrics::kFavColGap * tileScale;
                float iconSz = Metrics::kFavIconSize * tileScale;
                int count = startShowAll_ ? (int)favorites_.size() : std::min((int)favorites_.size(), 16);
                for (int i = 0; i < count; ++i) {
                    int row = i / Metrics::kFavCols, col = i % Metrics::kFavCols;
                    Rect iconRect = {colX + col * (cellW + colGap) + (cellW - iconSz) * 0.5f,
                                     y + row * (Metrics::kFavCellH + Metrics::kFavRowGap), iconSz, iconSz};
                    if (iconRect.contains(mouse_)) {
                        std::string targetUrl = favorites_[i].url.empty() ? ("https://www." + favorites_[i].domain) : favorites_[i].url;
                        navigateActiveTab(targetUrl, favorites_[i].title);
                        return;
                    }
                }
                int favRows = std::max(1, (count + Metrics::kFavCols - 1) / Metrics::kFavCols);
                y += favRows * Metrics::kFavCellH + std::max(0, favRows - 1) * Metrics::kFavRowGap + 24.0f;
            }
            if (showRecentlyViewed_ && !recents_.empty()) {
                y += 26.0f + 24.0f;
                float cardW = (colW - Metrics::kRecentCardGap * 2.0f) / 3.0f;
                for (int i = 0; i < (int)recents_.size() && i < 3; ++i) {
                    Rect cardR = {colX + i * (cardW + Metrics::kRecentCardGap), y, cardW, Metrics::kRecentCardH};
                    if (cardR.contains(mouse_)) {
                        navigateActiveTab(recents_[i].url, recents_[i].title);
                        return;
                    }
                }
            }
        } else if (activeTabIsHistoryPage() && !tabOverviewOpen_) {
            if (historySearchRect_.contains(mouse_)) {
                historySearchFocused_ = true;
                historySearchEdit_.handleMouseDown(mouse_.x, ev.clickCount, ev.shift, time_);
                return;
            }
            if (historyClearBtnRect_.contains(mouse_)) {
                setClearHistorySheetOpen(true);
                return;
            }
            for (const auto& [url, dr] : historyDeleteRects_) {
                if (dr.contains(mouse_)) {
                    historyStore_.removeUrl(url);
                    syncStoresToUi();
                    return;
                }
            }
            for (const auto& [url, rr] : historyRowRects_) {
                if (rr.contains(mouse_)) {
                    navigateActiveTab(url);
                    return;
                }
            }
        } else if (!activeTabIsStartPage() && !activeTabIsHistoryPage() && !tabOverviewOpen_ &&
                   bar_.selected >= 0 && bar_.selected < (int)webTabs_.size() && webTabs_[bar_.selected].tab) {
            float ox = webOriginX(), oy = webOriginY();
            if (mouse_.x >= ox && mouse_.y >= oy) {
                int lx = (int)std::round(mouse_.x - ox);
                int ly = (int)std::round(mouse_.y - oy);
                webTabs_[bar_.selected].tab->setFocus(true);
                webTabs_[bar_.selected].tab->sendMouseClick(lx, ly, 0, false, std::max(1, ev.clickCount));
                return;
            }
        }
    }
}

void SafariumApp::drawAddressPanelContent(const ElementContext& ctx, DrawList& out, Rect box) {
    if (!rendererRef_) return;
    float dm = darkMix_.value;
    ThemeColors tc = makeThemeColors(dm >= 0.5f);
    Vec4 boxClip = {box.x + 4.0f, box.y + 4.0f, std::max(0.0f, box.w - 8.0f), std::max(0.0f, box.h - 8.0f)};

    float sidePad = 32.0f;
    float contentW = std::max(120.0f, box.w - sidePad * 2.0f);
    float y = box.y + 22.0f;

    putTextCmd(ctx, out, "Favorites", box.x + sidePad, y + 11.0f, 20.0f, FontWeight::Bold, tc.textPrimary, 0, 2, boxClip);
    putTextCmd(ctx, out, addressPopoverShowAll_ ? "Show Less  ‹" : "Show All  ›",
               box.right() - sidePad, y + 12.0f, 13.0f, FontWeight::Regular, tc.accentBlue, 2, 2, boxClip);
    y += 32.0f;

    int cols = 6;
    float iconSz = std::min(62.0f, (contentW - 40.0f) / (float)cols);
    float iconR = iconSz * 0.22f;
    float colStep = (cols > 1) ? (contentW - iconSz) / (float)(cols - 1) : 0.0f;
    float rowStep = iconSz + 38.0f;
    float expT = addressPopoverExpand_.value;
    int visibleCount = (expT > 0.02f) ? (int)favorites_.size() : std::min(12, (int)favorites_.size());
    for (int i = 0; i < visibleCount; ++i) {
        int row = i / cols, col = i % cols;
        float rowAlpha = (row >= 2) ? expT : 1.0f;
        if (rowAlpha <= 0.01f) continue;
        Rect icoR = {box.x + sidePad + col * colStep, y + row * rowStep, iconSz, iconSz};
        drawDomainIcon(ctx, out, *rendererRef_, favorites_[i].domain, favorites_[i].monogram,
                       favorites_[i].brandColor, icoR, iconR, 2, boxClip, rowAlpha);
        Vec4 lblInk = tc.textPrimary; lblInk.w *= rowAlpha;
        putTextCmd(ctx, out, favorites_[i].title, icoR.center().x, icoR.bottom() + 13.0f,
                   11.5f, FontWeight::Regular, lblInk, 1, 2, boxClip);
        if (!favorites_[i].line2.empty()) {
            putTextCmd(ctx, out, favorites_[i].line2, icoR.center().x, icoR.bottom() + 26.0f,
                       11.5f, FontWeight::Regular, lblInk, 1, 2, boxClip);
        }
    }
    y += (2.0f + expT) * rowStep + 10.0f;

    if (y + 120.0f < box.bottom()) {
        putTextCmd(ctx, out, "Recently Viewed", box.x + sidePad, y + 11.0f, 18.0f, FontWeight::Bold, tc.textPrimary, 0, 2, boxClip);
        y += 30.0f;
        float cardGap = 12.0f;
        float cardW = (contentW - cardGap) * 0.5f;
        float cardH = 92.0f;
        Vec4 cardFill = lerpVec4(Vec4::rgba(1.0f, 1.0f, 1.0f, 0.78f), Vec4::rgba(1.0f, 1.0f, 1.0f, 0.10f), dm);
        Vec4 cardBorder = lerpVec4(Vec4::rgba(0.0f, 0.0f, 0.0f, 0.06f), Vec4::rgba(1.0f, 1.0f, 1.0f, 0.12f), dm);
        for (int i = 0; i < 2 && i < (int)recents_.size(); ++i) {
            Rect cr = {box.x + sidePad + i * (cardW + cardGap), y, cardW, cardH};
            out.uiOverlayRects.push_back(makeRectCmd(ctx, cr, 12.0f, cardFill, cardBorder, 0.5f, {}, 0.0f, 0.0f, boxClip));
            Rect icoR = {cr.x + 12.0f, cr.y + 12.0f, 28.0f, 28.0f};
            drawDomainIcon(ctx, out, *rendererRef_, recents_[i].domain, "", recents_[i].brandColor, icoR, 7.0f, 2, boxClip, 1.0f);
            putTextCmd(ctx, out, recents_[i].domain, cr.x + 12.0f, cr.y + 54.0f, 13.0f, FontWeight::Semibold, tc.textPrimary, 0, 2, boxClip);
            putTextCmd(ctx, out, recents_[i].timeAgo, cr.x + 12.0f, cr.y + 72.0f, 11.0f, FontWeight::Regular, tc.textSecondary, 0, 2, boxClip);
        }
    }
}

void SafariumApp::handleAddressPanelInput(const InputEvent& ev, Rect box) {
    if (ev.type != InputEvent::MouseDown) return;
    Vec2 p{ev.x, ev.y};
    Rect showAllR = {box.right() - 120.0f, box.y + 18.0f, 92.0f, 26.0f};
    if (showAllR.contains(p)) {
        addressPopoverShowAll_ = !addressPopoverShowAll_;
        addressPopoverExpand_.animateTo(addressPopoverShowAll_ ? 1.0f : 0.0f, 0.28f);
        bar_.addressPanelHeight = addressPopoverShowAll_ ? 556.0f : 460.0f;
        return;
    }
    float sidePad = 32.0f;
    float contentW = std::max(120.0f, box.w - sidePad * 2.0f);
    float y = box.y + 22.0f + 32.0f;
    int cols = 6;
    float iconSz = std::min(62.0f, (contentW - 40.0f) / (float)cols);
    float colStep = (cols > 1) ? (contentW - iconSz) / (float)(cols - 1) : 0.0f;
    float rowStep = iconSz + 32.0f;
    int visibleCount = addressPopoverShowAll_ ? (int)favorites_.size() : std::min(12, (int)favorites_.size());
    for (int i = 0; i < visibleCount; ++i) {
        int row = i / cols, col = i % cols;
        Rect icoR = {box.x + sidePad + col * colStep, y + row * rowStep, iconSz, iconSz};
        if (icoR.contains(p)) {
            bar_.input(InputEvent::signal(InputEvent::Cancel));
            std::string targetUrl = favorites_[i].url.empty() ? ("https://www." + favorites_[i].domain) : favorites_[i].url;
            navigateActiveTab(targetUrl, favorites_[i].title);
            return;
        }
    }
    float ry = y + (2.0f + addressPopoverExpand_.value) * rowStep + 10.0f + 30.0f;
    float cardGap = 12.0f;
    float cardW = (contentW - cardGap) * 0.5f;
    for (int i = 0; i < 2 && i < (int)recents_.size(); ++i) {
        Rect cr = {box.x + sidePad + i * (cardW + cardGap), ry, cardW, 92.0f};
        if (cr.contains(p)) {
            bar_.input(InputEvent::signal(InputEvent::Cancel));
            navigateActiveTab(recents_[i].url, recents_[i].title);
            return;
        }
    }
}

void SafariumApp::drawBackdrop(const ElementContext& ctx, DrawList& out, Renderer& renderer) {
    float dm = darkMix_.value;
    out.backdrop.viewportW = vpW_;
    out.backdrop.viewportH = vpH_;
    out.backdrop.time = time_;
    out.backdrop.scrollY = scrollY_;
    out.backdrop.darkMode = (dm >= 0.5f) ? 1u : 0u;
    out.backdrop.style = (uint32_t)BackdropStyle::PureSurface;
    out.backdrop.sidebarWidth = currentSidebarVisibleW();

    Vec4 lightBg = activeTabIsStartPage() ? Vec4::hex(0xDFDFE1) : Vec4::hex(0xFFFFFF);
    Vec4 darkBg = Vec4::hex(0x1C1C1E);
    out.backdropRects.push_back(makeRectCmd(ctx, {0.0f, 0.0f, vpW_, vpH_}, 0.0f, lerpVec4(lightBg, darkBg, dm)));

    (void)renderer;
    if (showBackgroundImg_ && activeTabIsStartPage() &&
        selectedWallpaperIdx_ >= 0 && selectedWallpaperIdx_ < (int)wallpapers_.size()) {
        const auto& wp = wallpapers_[selectedWallpaperIdx_];
        auto it = images_.find("customWallpaper");
        if (it == images_.end()) it = images_.find("wp_full:" + wp.id);
        if (it == images_.end() || !it->second) it = images_.find("wp_thumb:" + wp.id);
        if (it != images_.end() && it->second) {
            ImageStyle st;
            st.layer = ImageLayer::Backdrop;
            st.scale = ImageScale::Fill;
            st.opacity = 1.0f;
            out.drawImage(it->second, {0.0f, 0.0f, vpW_, vpH_}, st);
            Vec4 scrim = lerpVec4(Vec4::rgba(1, 1, 1, 0.10f), Vec4::rgba(0, 0, 0, 0.18f), dm);
            out.backdropRects.push_back(makeRectCmd(ctx, {0.0f, 0.0f, vpW_, vpH_}, 0.0f, scrim));
        }
    }
}

void SafariumApp::drawStartPage(const ElementContext& ctx, DrawList& out, Renderer& renderer, const ThemeColors& tc) {
    float dm = darkMix_.value;
    Rect cb = contentBounds();
    float colW = std::min(Metrics::kStartColumnW, cb.w - 48.0f);
    float colX = cb.x + (cb.w - colW) * 0.5f;
    startScroll_.frame = {cb.x, Metrics::kToolbarHeight, cb.w, std::max(1.0f, vpH_ - Metrics::kToolbarHeight)};
    float bottom = privacyCardTop() + (showPrivacyReport_ ? Metrics::kPrivacyCardH : -50.0f);
    startScroll_.contentSize = {cb.w, std::max(startScroll_.frame.h, bottom + 42 - Metrics::kToolbarHeight)};
    scrollY_ = startScroll_.offset().y;
    float y = Metrics::kStartTopOffset - scrollY_;
    Vec4 pageClip = {cb.x, Metrics::kToolbarHeight, cb.w, vpH_ - Metrics::kToolbarHeight};

    Vec4 hdrInk = lerpVec4(Vec4::rgba(0.220f, 0.239f, 0.259f, 1.0f), Vec4::rgba(1, 1, 1, 0.94f), dm);
    Vec4 primaryInk = lerpVec4(Vec4::rgba(0.133f, 0.133f, 0.133f, 1.0f), Vec4::rgba(1, 1, 1, 0.94f), dm);
    Vec4 secondaryInk = lerpVec4(Vec4::rgba(0.44f, 0.45f, 0.47f, 1.0f), Vec4::rgba(1, 1, 1, 0.62f), dm);
    Vec4 cardBg = lerpVec4(Vec4::rgba(1.0f, 1.0f, 1.0f, 0.84f), Vec4::rgba(0.16f, 0.165f, 0.18f, 0.86f), dm);
    Vec4 cardBorder = lerpVec4(Vec4::rgba(0, 0, 0, 0.06f), Vec4::rgba(1, 1, 1, 0.11f), dm);
    Vec4 tileBg = lerpVec4(Vec4::rgba(0, 0, 0, 0.035f), Vec4::rgba(1, 1, 1, 0.07f), dm);

    if (showFavorites_) {
        putTextCmd(ctx, out, "Favorites", colX, y + 13.0f, 20.0f, FontWeight::Bold, hdrInk, 0, 1, pageClip);
        if (favorites_.size() > 16) {
            putTextCmd(ctx, out, startShowAll_ ? "Show Less  ‹" : "Show All  ›", colX + colW, y + 13.0f, 13.0f, FontWeight::Regular, tc.accentBlue, 2, 1, pageClip);
        }
        y += 26.0f + 24.0f;

        float tileScale = colW / Metrics::kStartColumnW;
        float cellW = Metrics::kFavCellW * tileScale;
        float colGap = Metrics::kFavColGap * tileScale;
        float iconSz = Metrics::kFavIconSize * tileScale;
        float iconR = Metrics::kFavIconRadius * tileScale;

        int count = startShowAll_ ? (int)favorites_.size() : std::min((int)favorites_.size(), 16);
        for (int i = 0; i < count; ++i) {
            int row = i / Metrics::kFavCols;
            int col = i % Metrics::kFavCols;
            float cx = colX + col * (cellW + colGap);
            float cy = y + row * (Metrics::kFavCellH + Metrics::kFavRowGap);
            Rect iconRect = {cx + (cellW - iconSz) * 0.5f, cy, iconSz, iconSz};

            bool hov = iconRect.contains(mouse_);
            if (hov && pointerDown_) iconRect = iconRect.inset(1.5f);

            drawDomainIcon(ctx, out, renderer, favorites_[i].domain, favorites_[i].monogram,
                           favorites_[i].brandColor, iconRect, iconR, 1, pageClip, 1.0f, true);
            if (hov) {
                Vec4 hovOverlay = Vec4::rgba(0, 0, 0, pointerDown_ ? 0.14f : 0.05f);
                out.uiMainRects.push_back(makeRectCmd(ctx, iconRect, iconR, hovOverlay, {}, 0.0f, {}, 0.0f, 0.0f, pageClip));
            }

            putTextCmd(ctx, out, favorites_[i].title, cx + cellW * 0.5f, cy + iconSz + 14.0f,
                       11.5f, FontWeight::Regular, primaryInk, 1, 1, pageClip);
            if (!favorites_[i].line2.empty()) {
                putTextCmd(ctx, out, favorites_[i].line2, cx + cellW * 0.5f, cy + iconSz + 27.0f,
                           11.5f, FontWeight::Regular, primaryInk, 1, 1, pageClip);
            }
        }
        int favRows = std::max(1, (count + Metrics::kFavCols - 1) / Metrics::kFavCols);
        y += favRows * Metrics::kFavCellH + std::max(0, favRows - 1) * Metrics::kFavRowGap + 24.0f;
    }

    if (showRecentlyViewed_ && !recents_.empty()) {
        putTextCmd(ctx, out, "Recently Viewed", colX, y + 13.0f, 20.0f, FontWeight::Bold, hdrInk, 0, 1, pageClip);
        y += 26.0f + 24.0f;

        float cardGap = Metrics::kRecentCardGap;
        float cardW = (colW - cardGap * 2.0f) / 3.0f;
        for (int i = 0; i < (int)recents_.size() && i < 3; ++i) {
            Rect cardR = {colX + i * (cardW + cardGap), y, cardW, Metrics::kRecentCardH};
            out.uiMainRects.push_back(makeRectCmd(ctx, cardR, Metrics::kRecentCardRadius, cardBg, cardBorder, 0.5f,
                                                  {}, 0.0f, 0.0f, pageClip));

            Rect icoR = {cardR.x + 14.5f, cardR.y + 15.0f, Metrics::kRecentIconSize, Metrics::kRecentIconSize};
            drawDomainIcon(ctx, out, renderer, recents_[i].domain, "", recents_[i].brandColor,
                           icoR, 8.0f, 1, pageClip);

            putTextCmd(ctx, out, recents_[i].domain, cardR.x + 14.5f, cardR.y + 67.0f,
                       13.0f, FontWeight::Semibold, primaryInk, 0, 1, pageClip);
            putTextCmd(ctx, out, "sf:clock", cardR.x + 20.0f, cardR.y + 98.0f,
                       10.5f, FontWeight::Regular, secondaryInk, 1, 1, pageClip);
            putTextCmd(ctx, out, recents_[i].timeAgo, cardR.x + 30.0f, cardR.y + 98.0f,
                       10.5f, FontWeight::Regular, secondaryInk, 0, 1, pageClip);

            std::string pillTxt = std::to_string(recents_[i].tabCount) + (recents_[i].tabCount == 1 ? " Tab ›" : " Tabs ›");
            float pillW = std::min(cardR.w - 29.0f, std::max(60.0f, (float)pillTxt.size() * 6.5f + 16.0f));
            Rect pillR = {cardR.x + 14.5f, cardR.bottom() - 34.0f, pillW, 22.0f};
            Vec4 pillBg = lerpVec4(Vec4::rgba(0, 0, 0, 0.055f), Vec4::rgba(1, 1, 1, 0.10f), dm);
            out.uiMainRects.push_back(makeRectCmd(ctx, pillR, 11.0f, pillBg, {}, 0.0f, {}, 0.0f, 0.0f, pageClip));
            putTextCmd(ctx, out, pillTxt, pillR.center().x, pillR.center().y,
                       11.0f, FontWeight::Medium, primaryInk, 1, 1, pageClip);
        }
        y += Metrics::kRecentCardH + 24.0f;
    }

    if (showPrivacyReport_) {
        putTextCmd(ctx, out, "Privacy Report", colX, y + 12.0f, 20.0f, FontWeight::Bold, hdrInk, 0, 1, pageClip);
        y = privacyCardTop() - scrollY_;

        Rect privR = {colX, y, colW, Metrics::kPrivacyCardH};
        out.uiMainRects.push_back(makeRectCmd(ctx, privR, Metrics::kPrivacyCardRadius, cardBg, cardBorder, 0.5f,
                                              {}, 0.0f, 0.0f, pageClip));

        putTextCmd(ctx, out, "sf:shield.lefthalf.filled", privR.x + 40.0f, privR.y + 34.0f,
                   28.0f, FontWeight::Regular, Vec4::rgba(0.20f, 0.78f, 0.35f, 1.0f), 1, 1, pageClip);

        putTextCmd(ctx, out, "Safarium prevents trackers from", privR.x + 24.0f, privR.y + 76.0f,
                   13.0f, FontWeight::Medium, primaryInk, 0, 1, pageClip);
        putTextCmd(ctx, out, "profiling you.", privR.x + 24.0f, privR.y + 93.0f,
                   13.0f, FontWeight::Medium, primaryInk, 0, 1, pageClip);

        putTextCmd(ctx, out, "Show More", privR.x + 24.0f, privR.bottom() - 20.0f,
                   13.0f, FontWeight::Regular, tc.accentBlue, 0, 1, pageClip);

        float rx = privR.x + std::min(Metrics::kPrivacyRightColX, colW * 0.42f);
        float rw = privR.right() - rx - 20.0f;
        putTextCmd(ctx, out, "Last 30 days", rx, privR.y + 18.0f,
                   12.0f, FontWeight::Regular, secondaryInk, 0, 1, pageClip);

        float statGap = 10.0f;
        float statW = (rw - statGap) * 0.5f;
        Rect stat1 = {rx, privR.y + 30.0f, statW, Metrics::kPrivacyStatH};
        Rect stat2 = {rx + statW + statGap, privR.y + 30.0f, statW, Metrics::kPrivacyStatH};
        out.uiMainRects.push_back(makeRectCmd(ctx, stat1, 12.0f, tileBg, {}, 0.0f, {}, 0.0f, 0.0f, pageClip));
        out.uiMainRects.push_back(makeRectCmd(ctx, stat2, 12.0f, tileBg, {}, 0.0f, {}, 0.0f, 0.0f, pageClip));

        putTextCmd(ctx, out, "Trackers prevented from", stat1.x + 12.0f, stat1.y + 17.0f, 11.5f, FontWeight::Regular, secondaryInk, 0, 1, pageClip);
        putTextCmd(ctx, out, "profiling you", stat1.x + 12.0f, stat1.y + 31.0f, 11.5f, FontWeight::Regular, secondaryInk, 0, 1, pageClip);
        const auto& ps = privacyEngine_.summary();
        std::string preventedStr = std::to_string(ps.trackersPrevented);
        std::string pctStr = std::to_string(ps.websitesVisited > 0 ? ps.websitesPercent : 0) + "%";

        putTextCmd(ctx, out, preventedStr, stat1.x + 12.0f, stat1.bottom() - 20.0f, 22.0f, FontWeight::Bold, primaryInk, 0, 1, pageClip);

        putTextCmd(ctx, out, "Websites that", stat2.x + 12.0f, stat2.y + 17.0f, 11.5f, FontWeight::Regular, secondaryInk, 0, 1, pageClip);
        putTextCmd(ctx, out, "contacted trackers", stat2.x + 12.0f, stat2.y + 31.0f, 11.5f, FontWeight::Regular, secondaryInk, 0, 1, pageClip);
        putTextCmd(ctx, out, pctStr, stat2.x + 12.0f, stat2.bottom() - 20.0f, 22.0f, FontWeight::Bold, primaryInk, 0, 1, pageClip);

        Rect mostBox = {rx, stat1.bottom() + 8.0f, rw, 60.0f};
        out.uiMainRects.push_back(makeRectCmd(ctx, mostBox, 12.0f, tileBg, {}, 0.0f, {}, 0.0f, 0.0f, pageClip));
        putTextCmd(ctx, out, "Most contacted tracker", mostBox.x + 12.0f, mostBox.y + 14.0f, 11.0f, FontWeight::Regular, secondaryInk, 0, 1, pageClip);
        if (!ps.mostContactedTracker.empty() && ps.mostContactedWebsites > 0) {
            putTextCmd(ctx, out, ps.mostContactedTracker + " was prevented from profiling you across", mostBox.x + 12.0f, mostBox.y + 32.0f, 12.5f, FontWeight::Bold, primaryInk, 0, 1, pageClip);
            putTextCmd(ctx, out, std::to_string(ps.mostContactedWebsites) + " websites", mostBox.x + 12.0f, mostBox.y + 47.0f, 12.5f, FontWeight::Bold, primaryInk, 0, 1, pageClip);
        } else {
            putTextCmd(ctx, out, "No trackers encountered yet", mostBox.x + 12.0f, mostBox.y + 32.0f, 12.5f, FontWeight::Bold, primaryInk, 0, 1, pageClip);
            putTextCmd(ctx, out, "Browse websites to populate your Privacy Report.", mostBox.x + 12.0f, mostBox.y + 47.0f, 11.5f, FontWeight::Regular, secondaryInk, 0, 1, pageClip);
        }
    }

    Rect editR = startPageEditButtonRect();
    Vec4 editBg = editR.contains(mouse_)
        ? Vec4::rgba(0.38f, 0.38f, 0.41f, 0.92f)
        : Vec4::rgba(0.44f, 0.44f, 0.47f, 0.86f);
    out.uiMainRects.push_back(makeRectCmd(ctx, editR, 13.0f, editBg));
    putTextCmd(ctx, out, "Edit", editR.center().x, editR.center().y, 12.5f, FontWeight::Medium, Vec4::rgba(1, 1, 1, 1), 1, 1);
    startScroll_.draw(ctx, out);
}

void SafariumApp::drawWebView(const ElementContext& ctx, DrawList& out, const ThemeColors&) {
    Rect cb = contentBounds();
    float findExtra = (findBarOpen_ || findBarHiding_) ? std::max(0.0f, Metrics::kFindBarH + 6.0f + findBarSlideY_) : 0.0f;
    float topY = Metrics::kToolbarHeight + findExtra;
    Rect webR = webFullscreen_
        ? Rect{0.0f, 0.0f, vpW_, vpH_}
        : Rect{cb.x, topY, cb.w, std::max(1.0f, vpH_ - topY)};

    syncWebTabsSize();
    if (bar_.selected >= 0 && bar_.selected < (int)webTabs_.size()) {
        auto& slot = webTabs_[bar_.selected];
        if (!slot.tab && WebEngine::shared().isAvailable() &&
            bar_.selected < (int)bar_.tabs.size()) {
            const auto& u = bar_.tabs[bar_.selected].address;
            if (!u.empty() && u.rfind("safarium://", 0) != 0) {
                ensureWebTabFor(bar_.selected, u);
            }
        }
        if (slot.tab) {
            slot.tab->consumeFrame(slot.frame);
        }
        if (slot.frame) {
            ImageStyle st;
            st.layer = ImageLayer::Main;
            st.scale = ImageScale::Stretch;
            st.opacity = 1.0f;
            out.drawImage(slot.frame, webR, st);
            return;
        }
    }

    // Clean native page backdrop while CEF paints its first frame
    Vec4 pageBg = ctx.darkMode ? Vec4::hex(0x161618) : Vec4::hex(0xFFFFFF);
    out.uiMainRects.push_back(makeRectCmd(ctx, webR, 0.0f, pageBg));
}

void SafariumApp::drawHistoryPage(const ElementContext& ctx, DrawList& out, Renderer& renderer, const ThemeColors& tc) {
    Rect cb = contentBounds();
    float padX = std::max(36.0f, (cb.w - 780.0f) * 0.5f);
    float colW = std::min(780.0f, cb.w - 72.0f);
    float colX = cb.x + padX;
    Vec4 clip = {cb.x, Metrics::kToolbarHeight, cb.w, vpH_ - Metrics::kToolbarHeight};

    float topY = Metrics::kToolbarHeight + 28.0f;
    putTextCmd(ctx, out, "History", colX, topY + 14.0f, 26.0f, FontWeight::Bold, tc.textPrimary, 0, 1, clip);
    std::string countStr = std::to_string(historyStore_.entries().size()) + " items";
    putTextCmd(ctx, out, countStr, colX + 108.0f, topY + 16.0f, 13.0f, FontWeight::Regular, tc.textSecondary, 0, 1, clip);

    historyClearBtnRect_ = {colX + colW - 118.0f, topY, 118.0f, 28.0f};
    drawPushButton(ctx, out, historyClearBtnRect_, "Clear History…",
                   historyClearBtnRect_.contains(mouse_) ? tc.borderedClicked : tc.borderedIdle,
                   tc.textPrimary, clip, false, 7.0f);

    historySearchRect_ = {colX, topY + 42.0f, colW, 32.0f};
    Vec4 searchBg = ctx.darkMode ? Vec4::rgba(1, 1, 1, 0.08f) : Vec4::rgba(0, 0, 0, 0.055f);
    out.uiMainRects.push_back(makeRectCmd(ctx, historySearchRect_, 10.0f, searchBg, tc.separator, 0.5f, {}, 0.0f, 0.0f, clip));
    putTextCmd(ctx, out, "sf:magnifyingglass", historySearchRect_.x + 16.0f, historySearchRect_.center().y, 13.0f, FontWeight::Regular, tc.textSecondary, 1, 1, clip);
    std::string hq = historySearchEdit_.text;
    putTextCmd(ctx, out, hq.empty() ? "Search History" : hq, historySearchRect_.x + 32.0f, historySearchRect_.center().y,
               13.0f, FontWeight::Regular, hq.empty() ? tc.textSecondary : tc.textPrimary, 0, 1, clip);

    auto results = historyStore_.search(hq, 120);
    float listTop = historySearchRect_.bottom() + 14.0f;
    float rowH = 44.0f;
    Rect listView = {colX, listTop, colW, std::max(80.0f, vpH_ - listTop - 16.0f)};
    historyScroll_.frame = listView;
    historyScroll_.contentSize = {colW, (float)results.size() * rowH + 16.0f};
    float sy = historyScroll_.offset().y;
    Vec4 listClip = {listView.x, listView.y, listView.w, listView.h};

    historyRowRects_.clear();
    historyDeleteRects_.clear();
    for (size_t i = 0; i < results.size(); ++i) {
        Rect rr = {colX, listTop + (float)i * rowH - sy, colW, rowH - 4.0f};
        if (rr.bottom() < listView.y - 40.0f || rr.y > listView.bottom() + 40.0f) continue;
        bool hov = rr.contains(mouse_);
        out.uiMainRects.push_back(makeRectCmd(ctx, rr, 10.0f,
            hov ? (ctx.darkMode ? Vec4::rgba(1, 1, 1, 0.09f) : Vec4::rgba(0, 0, 0, 0.055f))
                : (ctx.darkMode ? Vec4::rgba(1, 1, 1, 0.03f) : Vec4::rgba(0, 0, 0, 0.02f)),
            {}, 0.0f, {}, 0.0f, 0.0f, listClip));

        std::string host = BrowserSettingsStore::normalizeHost(results[i].url);
        Rect icoR = {rr.x + 10.0f, rr.center().y - 11.0f, 22.0f, 22.0f};
        drawDomainIcon(ctx, out, renderer, host, host.empty() ? "W" : host.substr(0, 1), 0x007AFF, icoR, 5.0f, 1, listClip);

        std::string title = results[i].title;
        if (title.size() > 62) title = title.substr(0, 59) + "…";
        putTextCmd(ctx, out, title, rr.x + 42.0f, rr.y + 14.0f, 13.0f, FontWeight::Medium, tc.textPrimary, 0, 1, listClip);
        std::string sub = host + "  •  " + std::to_string(results[i].visitCount) + (results[i].visitCount == 1 ? " visit" : " visits");
        putTextCmd(ctx, out, sub, rr.x + 42.0f, rr.y + 30.0f, 11.0f, FontWeight::Regular, tc.textSecondary, 0, 1, listClip);

        std::string ts = HistoryStore::formatRelativeTime(results[i].lastVisitedUnix);
        putTextCmd(ctx, out, ts, rr.right() - 40.0f, rr.center().y, 11.5f, FontWeight::Regular, tc.textSecondary, 2, 1, listClip);

        Rect delR = {rr.right() - 28.0f, rr.center().y - 10.0f, 20.0f, 20.0f};
        if (hov) {
            putTextCmd(ctx, out, "sf:xmark", delR.center().x, delR.center().y, 10.0f, FontWeight::Medium, tc.textSecondary, 1, 1, listClip);
        }
        historyRowRects_.push_back({results[i].url, rr});
        historyDeleteRects_.push_back({results[i].url, delR});
    }
    historyScroll_.draw(ctx, out);
}

void SafariumApp::buildSidebarModel(const ElementContext& ctx, Renderer& renderer) {
    sidebarItems_.clear();
    sidebarCloseBtnRects_.clear();
    sidebarSelectedIdx_ = -1;
    bookmarkSearchRect_ = {};
    bookmarkTopicRects_[0] = bookmarkTopicRects_[1] = {};
    bookmarkRecentRects_[0] = bookmarkRecentRects_[1] = {};

    const bool dark = ctx.darkMode;
    ThemeColors tc = makeThemeColors(dark);
    Vec4 primaryInk   = dark ? Vec4::rgba(1, 1, 1, 0.92f) : Vec4::rgba(0, 0, 0, 1.0f);
    Vec4 secondaryInk = dark ? Vec4::rgba(1, 1, 1, 0.52f) : Vec4::rgba(0.44f, 0.44f, 0.46f, 0.92f);
    Vec4 accentBlue   = dark ? Vec4::rgba(0.04f, 0.518f, 1.0f, 1.0f) : Vec4::rgba(0.0f, 0.478f, 1.0f, 1.0f);
    Vec4 selPill      = dark ? Vec4::rgba(1, 1, 1, 0.13f) : Vec4::rgba(0, 0, 0, 0.085f);
    Vec4 hoverPill    = dark ? Vec4::rgba(1, 1, 1, 0.07f) : Vec4::rgba(0, 0, 0, 0.05f);
    Vec4 navBtnBg     = dark ? Vec4::rgba(1, 1, 1, 0.11f) : Vec4::rgba(0, 0, 0, 0.07f);

    // 1:1 SafariSidebarView.swift: unclipped 22pt centered SF Symbol slot (prevents wide symbols like sf:eyeglasses from clipping)
    auto makeSymbolLeading = [&ctx](const std::string& sfName, float ptSize, FontWeight weight, Vec4 color) -> SidebarRenderFn {
        return [&ctx, sfName, ptSize, weight, color](const SidebarCustomContext& sc) {
            Vec4 wideClip = {sc.rect.x - 6.0f, sc.rect.y, sc.rect.w + 12.0f, sc.rect.h};
            putTextCmd(ctx, sc.drawList, sfName, sc.rect.center().x, sc.rect.center().y,
                       ptSize, weight, color, 1, sc.tier, wideClip);
        };
    };

    auto makeDomainLeading = [this, &ctx, &renderer](const std::string& domain, const std::string& mono, uint32_t brand, float iconSz) -> SidebarRenderFn {
        return [this, &ctx, &renderer, domain, mono, brand, iconSz](const SidebarCustomContext& sc) {
            Rect ir = {sc.rect.center().x - iconSz * 0.5f, sc.rect.center().y - iconSz * 0.5f, iconSz, iconSz};
            drawDomainIcon(ctx, sc.drawList, renderer, domain, mono, brand, ir, 4.0f, sc.tier, sc.clip);
        };
    };

    sidebarBackBtnRect_ = {};
    sidebarMoreBtnRect_ = {};
    auto makeBackHeader = [&](const std::string& id, const std::string& title, bool showMore, std::function<void()>) {
        SidebarItem back;
        back.id = id;
        back.label = title;
        back.selectable = false; // Individual < and ... buttons handle their own hit-testing!
        back.style.height = 34.0f;
        back.style.padLeft = 2.0f;
        back.style.padRight = 2.0f;
        back.style.iconSize = 26.0f;
        back.style.iconGap = 10.0f;
        back.style.fontWeight = FontWeight::Bold;
        back.style.fontSize = 15.0f;
        back.style.labelColor = primaryInk;
        back.style.hoverFillColor = Vec4{};
        Vec4 navBtnHov = dark ? Vec4::rgba(1, 1, 1, 0.20f) : Vec4::rgba(0, 0, 0, 0.14f);
        back.customLeading = [this, &ctx, navBtnBg, navBtnHov, primaryInk](const SidebarCustomContext& sc) {
            Rect br = {sc.rect.x, sc.rect.center().y - 13.0f, 26.0f, 26.0f};
            sidebarBackBtnRect_ = br;
            sc.drawList.uiOverlayRects.push_back(makeRectCmd(ctx, br, 13.0f, br.contains(mouse_) ? navBtnHov : navBtnBg, {}, 0.0f, {}, 0.0f, 0.0f, sc.clip));
            putTextCmd(ctx, sc.drawList, "sf:chevron.backward", br.center().x - 0.5f, br.center().y,
                       12.5f, FontWeight::Semibold, primaryInk, 1, sc.tier, sc.clip);
        };
        if (showMore) {
            back.customTrailing = [this, &ctx, navBtnBg, navBtnHov, primaryInk](const SidebarCustomContext& sc) {
                Rect mr = {sc.rect.right() - 26.0f, sc.rect.center().y - 13.0f, 26.0f, 26.0f};
                sidebarMoreBtnRect_ = mr;
                sc.drawList.uiOverlayRects.push_back(makeRectCmd(ctx, mr, 13.0f, mr.contains(mouse_) ? navBtnHov : navBtnBg, {}, 0.0f, {}, 0.0f, 0.0f, sc.clip));
                putTextCmd(ctx, sc.drawList, "sf:ellipsis", mr.center().x, mr.center().y,
                           13.0f, FontWeight::Medium, primaryInk, 1, sc.tier, sc.clip);
            };
        }
        sidebarItems_.push_back(std::move(back));
    };

    if (sidebarMode_ == SidebarMode::Tabs) {
        // 1. Selected `N Tabs` row (SafariSidebarView.swift: y=52..84, 32pt tall, radius 10, iconX=19, labelX=49)
        SidebarItem hdr;
        hdr.id = "tabs_header";
        hdr.label = std::to_string(bar_.tabs.size()) + (bar_.tabs.size() == 1 ? " Tab" : " Tabs");
        hdr.customLeading = makeSymbolLeading("sf:laptopcomputer", 16.0f, FontWeight::Medium, accentBlue);
        hdr.style.height = Metrics::kSidebarRowH;
        hdr.style.cornerRadius = 10.0f;
        hdr.style.padLeft = 9.0f;
        hdr.style.iconSize = 22.0f;
        hdr.style.iconGap = 8.0f;
        hdr.style.fontSize = 13.5f;
        hdr.style.fontWeight = FontWeight::Semibold;
        hdr.style.selectedFontWeight = FontWeight::Semibold;
        hdr.style.labelColor = primaryInk;
        hdr.style.selectedLabelColor = primaryInk;
        hdr.style.selectedFillColor = selPill;
        sidebarSelectedIdx_ = (int)sidebarItems_.size();
        sidebarItems_.push_back(std::move(hdr));

        // 2. Indented live tab rows (SafariSidebarView.swift: clear at rest, subtle hover, 18x18 favicon at x=41, label at x=65, hover xmark)
        for (int i = 0; i < (int)bar_.tabs.size(); ++i) {
            SidebarItem it;
            it.id = "tab:" + std::to_string(i);
            it.label = ellipsizeLabel(bar_.tabs[i].title, 18);
            it.indentLevel = 1;
            it.style.height = Metrics::kSidebarRowH;
            it.style.cornerRadius = 8.0f;
            it.style.indentWidth = 22.0f;
            it.style.padLeft = 9.0f;
            it.style.padRight = 4.0f;
            it.style.iconSize = 18.0f;
            it.style.iconGap = 6.0f;
            it.style.fontSize = 13.5f;
            it.style.fontWeight = FontWeight::Regular;
            it.style.labelColor = primaryInk;
            it.style.hoverFillColor = hoverPill;
            if (bar_.tabs[i].address.empty()) {
                it.customLeading = makeSymbolLeading("sf:star", 14.0f, FontWeight::Regular, secondaryInk);
            } else {
                std::string dom = extractDomain(bar_.tabs[i].address);
                uint32_t brand = (dom.find("github") != std::string::npos) ? 0x24292E :
                                 (dom.find("google") != std::string::npos) ? 0x4285F4 : 0x007AFF;
                it.customLeading = makeDomainLeading(dom, "", brand, 18.0f);
            }
            if (bar_.tabs.size() > 1) {
                it.customTrailing = [this, &ctx, i, secondaryInk](const SidebarCustomContext& sc) {
                    Rect cr = {sc.rect.right() - 22.0f, sc.rect.center().y - 9.0f, 18.0f, 18.0f};
                    sidebarCloseBtnRects_.push_back({i, cr});
                    if (sc.hovered) {
                        putTextCmd(ctx, sc.drawList, "sf:xmark", cr.center().x, cr.center().y,
                                   10.0f, FontWeight::Medium, secondaryInk, 1, sc.tier, sc.clip);
                    }
                };
            }
            it.onSelect = [this, i]() {
                selectTab(i);
                setTabOverviewOpen(false);
            };
            sidebarItems_.push_back(std::move(it));
        }

        // 3. `Saved` section (13pt top gap, 12pt semibold secondary at x=17)
        SidebarItem savedHdr = SidebarItem::sectionHeader("Saved");
        savedHdr.style.height = 30.0f;
        savedHdr.style.padLeft = 7.0f;
        savedHdr.style.fontSize = 12.0f;
        savedHdr.style.fontWeight = FontWeight::Semibold;
        savedHdr.style.labelColor = secondaryInk;
        sidebarItems_.push_back(std::move(savedHdr));

        SidebarItem bm;
        bm.id = "saved:bookmarks";
        bm.label = "Bookmarks";
        bm.customLeading = makeSymbolLeading("sf:book", 16.5f, FontWeight::Regular, accentBlue);
        bm.style.height = Metrics::kSidebarRowH;
        bm.style.cornerRadius = 10.0f;
        bm.style.padLeft = 9.0f;
        bm.style.iconSize = 22.0f;
        bm.style.iconGap = 8.0f;
        bm.style.fontSize = 13.5f;
        bm.style.labelColor = primaryInk;
        bm.style.hoverFillColor = hoverPill;
        bm.onSelect = [this]() { sidebarMode_ = SidebarMode::Bookmarks; };
        sidebarItems_.push_back(std::move(bm));

        SidebarItem rl;
        rl.id = "saved:reading_list";
        rl.label = "Reading List";
        rl.customLeading = makeSymbolLeading("sf:eyeglasses", 16.5f, FontWeight::Regular, accentBlue);
        rl.style.height = Metrics::kSidebarRowH;
        rl.style.cornerRadius = 10.0f;
        rl.style.padLeft = 9.0f;
        rl.style.iconSize = 22.0f;
        rl.style.iconGap = 8.0f;
        rl.style.fontSize = 13.5f;
        rl.style.labelColor = primaryInk;
        rl.style.hoverFillColor = hoverPill;
        rl.onSelect = [this]() { sidebarMode_ = SidebarMode::ReadingList; };
        sidebarItems_.push_back(std::move(rl));

        // 4. `Tab Groups` section (shown when multiple tab groups exist)
        const auto& groups = tabGroupStore_.groups();
        if (groups.size() > 1) {
            SidebarItem grpHdr = SidebarItem::sectionHeader("Tab Groups");
            grpHdr.style.height = 30.0f;
            grpHdr.style.padLeft = 7.0f;
            grpHdr.style.fontSize = 12.0f;
            grpHdr.style.fontWeight = FontWeight::Semibold;
            grpHdr.style.labelColor = secondaryInk;
            sidebarItems_.push_back(std::move(grpHdr));

            int activeGrp = tabGroupStore_.activeIndex();
            for (int gi = 0; gi < (int)groups.size(); ++gi) {
                SidebarItem gr;
                gr.id = "tabgroup:" + std::to_string(gi);
                int cnt = (gi == activeGrp) ? (int)bar_.tabs.size() : std::max(1, (int)groups[gi].tabs.size());
                gr.label = ellipsizeLabel(groups[gi].name, 15) + " (" + std::to_string(cnt) + ")";
                gr.customLeading = makeSymbolLeading(
                    gi == activeGrp ? "sf:square.stack.fill" : "sf:square.stack",
                    15.5f, FontWeight::Medium, gi == activeGrp ? accentBlue : secondaryInk);
                gr.style.height = Metrics::kSidebarRowH;
                gr.style.cornerRadius = 10.0f;
                gr.style.padLeft = 9.0f;
                gr.style.iconSize = 22.0f;
                gr.style.iconGap = 8.0f;
                gr.style.fontSize = 13.5f;
                gr.style.fontWeight = (gi == activeGrp) ? FontWeight::Semibold : FontWeight::Regular;
                gr.style.labelColor = primaryInk;
                gr.style.hoverFillColor = hoverPill;
                if (gi == activeGrp) {
                    gr.customTrailing = [&ctx, accentBlue](const SidebarCustomContext& sc) {
                        putTextCmd(ctx, sc.drawList, "sf:checkmark", sc.rect.right() - 12.0f, sc.rect.center().y,
                                   12.0f, FontWeight::Semibold, accentBlue, 1, sc.tier, sc.clip);
                    };
                }
                gr.onSelect = [this, gi]() { switchTabGroup(gi); };
                sidebarItems_.push_back(std::move(gr));
            }
        }
    } else if (sidebarMode_ == SidebarMode::Bookmarks) {
        makeBackHeader("bm:back", "Bookmarks", true, [this]() {
            bookmarkSearchFocused_ = false;
            bookmarkSearchEdit_.setText("");
            sidebarMode_ = SidebarMode::Tabs;
        });

        // SafariSidebarView.swift Bookmarks rich block (Interactive Search Bookmarks + Topics + Recently Saved)
        SidebarItem richItem;
        richItem.id = "bm:rich_cards";
        richItem.selectable = false;
        richItem.style.height = 204.0f;
        richItem.style.padLeft = 0.0f;
        richItem.style.padRight = 0.0f;
        richItem.customContent = [this, &ctx, &renderer, tc, dark, primaryInk, secondaryInk](const SidebarCustomContext& sc) {
            Rect r = sc.rect;
            float y = r.y + 4.0f;
            Vec4 pillBg = dark ? Vec4::rgba(1, 1, 1, 0.10f) : Vec4::rgba(0, 0, 0, 0.06f);
            Rect searchPill = {r.x + 2.0f, y, r.w - 4.0f, 27.0f};
            bookmarkSearchRect_ = searchPill;
            Vec4 searchBorder = bookmarkSearchFocused_ ? tc.accentBlue : Vec4{};
            sc.drawList.uiOverlayRects.push_back(makeRectCmd(ctx, searchPill, 13.5f, pillBg, searchBorder,
                                                             bookmarkSearchFocused_ ? 1.0f : 0.0f, {}, 0.0f, 0.0f, sc.clip));
            putTextCmd(ctx, sc.drawList, "sf:magnifyingglass", searchPill.x + 14.0f, searchPill.center().y,
                       11.5f, FontWeight::Regular, secondaryInk, 1, sc.tier, sc.clip);
            std::string q = bookmarkSearchEdit_.text;
            if (q.empty()) {
                putTextCmd(ctx, sc.drawList, "Search Bookmarks", searchPill.x + 26.0f, searchPill.center().y,
                           12.5f, FontWeight::Regular, secondaryInk, 0, sc.tier, sc.clip);
            } else {
                putTextCmd(ctx, sc.drawList, q, searchPill.x + 26.0f, searchPill.center().y,
                           12.5f, FontWeight::Regular, primaryInk, 0, sc.tier, sc.clip);
            }
            y += 36.0f;

            putTextCmd(ctx, sc.drawList, "Topics  ›", r.x + 4.0f, y + 6.0f, 12.0f, FontWeight::Semibold, secondaryInk, 0, sc.tier, sc.clip);
            y += 18.0f;
            float halfW = (r.w - 10.0f) * 0.5f;
            std::vector<std::pair<std::string, std::string>> topicList;
            for (const auto& b : bookmarks_) {
                bool dup = false;
                for (const auto& t : topicList) if (t.first == b.domain) { dup = true; break; }
                if (!dup && !b.domain.empty()) topicList.push_back({b.domain, b.url});
                if (topicList.size() >= 2) break;
            }
            for (int i = 0; i < 2; ++i) {
                bookmarkTopicRects_[i] = {};
                bookmarkTopicUrls_[i].clear();
                bookmarkTopicTitles_[i].clear();
                if (i < (int)topicList.size()) {
                    Rect tp = {r.x + 2.0f + i * (halfW + 6.0f), y, halfW, 30.0f};
                    bookmarkTopicRects_[i] = tp;
                    bookmarkTopicUrls_[i] = topicList[i].second;
                    bookmarkTopicTitles_[i] = topicList[i].first;
                    sc.drawList.uiOverlayRects.push_back(makeRectCmd(ctx, tp, 15.0f, pillBg, {}, 0.0f, {}, 0.0f, 0.0f, sc.clip));
                    drawDomainIcon(ctx, sc.drawList, renderer, topicList[i].first, "", 0x007AFF, {tp.x + 6.0f, tp.center().y - 8.0f, 16.0f, 16.0f}, 4.0f, sc.tier, sc.clip);
                    putTextCmd(ctx, sc.drawList, ellipsizeLabel(topicList[i].first, 11), tp.x + 26.0f, tp.center().y, 11.5f, FontWeight::Medium, primaryInk, 0, sc.tier, sc.clip);
                }
            }
            y += 40.0f;

            putTextCmd(ctx, sc.drawList, "Recently Saved  ›", r.x + 4.0f, y + 6.0f, 12.0f, FontWeight::Semibold, secondaryInk, 0, sc.tier, sc.clip);
            y += 18.0f;
            Vec4 cardBg = dark ? Vec4::rgba(0.18f, 0.18f, 0.20f, 0.90f) : Vec4::rgba(1, 1, 1, 0.88f);
            Vec4 tints[2] = {Vec4::rgba(0.90f, 0.94f, 1.0f, 1.0f), Vec4::rgba(0.14f, 0.16f, 0.19f, 1.0f)};
            for (int i = 0; i < 2; ++i) {
                bookmarkRecentRects_[i] = {};
                bookmarkRecentUrls_[i].clear();
                bookmarkRecentTitles_[i].clear();
                if (i < (int)bookmarks_.size()) {
                    const auto& bm = bookmarks_[i];
                    Rect cr = {r.x + 2.0f + i * (halfW + 6.0f), y, halfW, 88.0f};
                    bookmarkRecentRects_[i] = cr;
                    bookmarkRecentUrls_[i] = bm.url;
                    bookmarkRecentTitles_[i] = bm.title;
                    sc.drawList.uiOverlayRects.push_back(makeRectCmd(ctx, cr, 10.0f, cardBg, tc.separator, 0.5f, {}, 0.0f, 0.0f, sc.clip));
                    sc.drawList.uiOverlayRects.push_back(makeRectCmd(ctx, {cr.x, cr.y, cr.w, 42.0f}, 10.0f, tints[i], {}, 0.0f, {}, 0.0f, 0.0f, sc.clip));
                    drawDomainIcon(ctx, sc.drawList, renderer, bm.domain, "", 0x007AFF, {cr.center().x - 11.0f, cr.y + 10.0f, 22.0f, 22.0f}, 5.0f, sc.tier, sc.clip);
                    putTextCmd(ctx, sc.drawList, ellipsizeLabel(bm.title, 12), cr.x + 8.0f, cr.y + 56.0f, 11.5f, FontWeight::Semibold, primaryInk, 0, sc.tier, sc.clip);
                    putTextCmd(ctx, sc.drawList, ellipsizeLabel(bm.domain, 14), cr.x + 8.0f, cr.y + 72.0f, 10.5f, FontWeight::Regular, secondaryInk, 0, sc.tier, sc.clip);
                }
            }
        };
        sidebarItems_.push_back(std::move(richItem));

        SidebarItem fldHdr = SidebarItem::sectionHeader("Folders");
        fldHdr.style.padLeft = 7.0f;
        fldHdr.style.fontSize = 12.0f;
        fldHdr.style.fontWeight = FontWeight::Semibold;
        fldHdr.style.labelColor = secondaryInk;
        sidebarItems_.push_back(std::move(fldHdr));

        SidebarItem fav;
        fav.id = "bm:favorites";
        fav.label = "Favorites";
        fav.customLeading = makeSymbolLeading("sf:star.fill", 15.0f, FontWeight::Medium, accentBlue);
        fav.style.height = Metrics::kSidebarRowH;
        fav.style.cornerRadius = 10.0f;
        fav.style.padLeft = 9.0f;
        fav.style.iconSize = 22.0f;
        fav.style.iconGap = 6.0f;
        fav.style.fontSize = 13.5f;
        fav.style.labelColor = primaryInk;
        fav.style.hoverFillColor = hoverPill;
        std::string favCount = std::to_string(favorites_.size()) + " ›";
        fav.customTrailing = [&ctx, favCount, secondaryInk](const SidebarCustomContext& sc) {
            putTextCmd(ctx, sc.drawList, favCount, sc.rect.right() - 4.0f, sc.rect.center().y,
                       12.5f, FontWeight::Regular, secondaryInk, 2, sc.tier, sc.clip);
        };
        fav.onSelect = [this]() { sidebarMode_ = SidebarMode::FavoritesFolder; };
        sidebarItems_.push_back(std::move(fav));

        SidebarItem bmHdr = SidebarItem::sectionHeader("Bookmarks");
        bmHdr.style.padLeft = 7.0f;
        bmHdr.style.fontSize = 12.0f;
        bmHdr.style.fontWeight = FontWeight::Semibold;
        bmHdr.style.labelColor = secondaryInk;
        sidebarItems_.push_back(std::move(bmHdr));

        std::string qLower = bookmarkSearchEdit_.text;
        for (char& ch : qLower) ch = (char)std::tolower((unsigned char)ch);

        for (size_t i = 0; i < bookmarks_.size(); ++i) {
            const auto& b = bookmarks_[i];
            if (!qLower.empty()) {
                std::string tLow = b.title, dLow = b.domain;
                for (char& ch : tLow) ch = (char)std::tolower((unsigned char)ch);
                for (char& ch : dLow) ch = (char)std::tolower((unsigned char)ch);
                if (tLow.find(qLower) == std::string::npos && dLow.find(qLower) == std::string::npos) continue;
            }
            SidebarItem it;
            it.id = "bm:" + std::to_string(i);
            it.label = ellipsizeLabel(b.title, 20);
            it.subtitle = ellipsizeLabel(b.domain, 24);
            it.style.height = 42.0f;
            it.style.iconSize = 26.0f;
            it.style.labelColor = primaryInk;
            it.style.subtitleColor = secondaryInk;
            it.style.hoverFillColor = hoverPill;
            it.customLeading = makeDomainLeading(b.domain, "", 0x007AFF, 26.0f);
            it.onSelect = [this, url = b.url, title = b.title]() {
                navigateActiveTab(url, title);
            };
            sidebarItems_.push_back(std::move(it));
        }
    } else if (sidebarMode_ == SidebarMode::FavoritesFolder) {
        makeBackHeader("fav:back", "Favorites", false, [this]() { sidebarMode_ = SidebarMode::Bookmarks; });

        for (size_t i = 0; i < favorites_.size(); ++i) {
            const auto& f = favorites_[i];
            SidebarItem it;
            it.id = "fav:" + std::to_string(i);
            it.label = ellipsizeLabel(f.title, 20);
            it.style.height = 34.0f;
            it.style.iconSize = 22.0f;
            it.style.labelColor = primaryInk;
            it.style.hoverFillColor = hoverPill;
            it.customLeading = makeDomainLeading(f.domain, f.monogram, f.brandColor, 22.0f);
            it.onSelect = [this, url = f.url, dom = f.domain, title = f.title]() {
                navigateActiveTab(url.empty() ? ("https://www." + dom) : url, title);
            };
            sidebarItems_.push_back(std::move(it));
        }
    } else if (sidebarMode_ == SidebarMode::ReadingList) {
        makeBackHeader("rl:back", "Reading List", false, [this]() { sidebarMode_ = SidebarMode::Tabs; });

        SidebarItem unHdr = SidebarItem::sectionHeader("Unread");
        unHdr.style.padLeft = 7.0f;
        unHdr.style.fontSize = 12.0f;
        unHdr.style.fontWeight = FontWeight::Semibold;
        unHdr.style.labelColor = secondaryInk;
        sidebarItems_.push_back(std::move(unHdr));

        if (readingList_.empty()) {
            SidebarItem emptyIt;
            emptyIt.id = "rl:empty";
            emptyIt.selectable = false;
            emptyIt.label = "No Reading List items";
            emptyIt.style.height = 36.0f;
            emptyIt.style.padLeft = 10.0f;
            emptyIt.style.fontSize = 12.5f;
            emptyIt.style.labelColor = secondaryInk;
            sidebarItems_.push_back(std::move(emptyIt));
        }
        for (size_t i = 0; i < readingList_.size(); ++i) {
            const auto& r = readingList_[i];
            SidebarItem it;
            it.id = "rl:" + std::to_string(i);
            it.label = ellipsizeLabel(r.title, 20);
            it.subtitle = ellipsizeLabel(r.domain, 24);
            it.style.height = 44.0f;
            it.style.iconSize = 24.0f;
            it.style.labelColor = primaryInk;
            it.style.subtitleColor = secondaryInk;
            it.style.hoverFillColor = hoverPill;
            it.customLeading = makeDomainLeading(r.domain, "", r.brandColor, 24.0f);
            std::string targetUrl = r.summary.empty() ? ("https://" + r.domain) : r.summary;
            it.onSelect = [this, targetUrl, title = r.title]() {
                navigateActiveTab(targetUrl, title);
            };
            sidebarItems_.push_back(std::move(it));
        }
    }
}

void SafariumApp::drawSidebar(const ElementContext& ctx, DrawList& out, Renderer& renderer, const ThemeColors& tc) {
    float visT = currentSidebarProgress();
    if (visT <= 0.005f) {
        sidebarLayout_ = {};
        return;
    }

    // 1:1 SafariSidebarView.swift: 240pt docked split sidebar + 0.5pt separator at x = 239.5pt
    // Backing on backdrop tier so BrowserToolbar's traffic lights & sidebar toggle sit cleanly in the top 52pt.
    float visW = Metrics::kSidebarWidth * visT;
    float sbX = -Metrics::kSidebarWidth * (1.0f - visT);
    Rect sbR = {sbX, 0.0f, Metrics::kSidebarWidth, vpH_};
    Vec4 sbClip = {0.0f, 0.0f, visW, vpH_};
    Vec4 sepCol = ctx.darkMode ? Vec4::rgba(1, 1, 1, 0.12f) : Vec4::rgba(0, 0, 0, 0.14f);
    out.backdropRects.push_back(makeRectCmd(ctx, sbR, 0.0f, tc.sidebarBg, {}, 0.0f, {}, 0.0f, 0.0f, sbClip));
    out.backdropRects.push_back(makeRectCmd(ctx, {sbR.right() - 0.5f, 0.0f, 0.5f, vpH_}, 0.0f, sepCol, {}, 0.0f, {}, 0.0f, 0.0f, sbClip));
    buildSidebarModel(ctx, renderer);

    SidebarMetrics m;
    m.floating = false;
    m.inset = 10.0f;
    m.top = Metrics::kToolbarHeight;
    m.bottom = 14.0f;
    m.spacing = 0.0f;
    m.rowHeight = Metrics::kSidebarRowH;
    sidebarLayout_ = layoutSidebar(sbR, sidebarItems_, sidebarCfg_, m);

    SidebarState st;
    st.selected = sidebarSelectedIdx_;
    drawSidebarContent(ctx, out, tc, sidebarLayout_, sidebarItems_, sidebarCfg_, st);
}

void SafariumApp::drawTabOverview(const ElementContext& ctx, DrawList& out, Renderer& renderer, const ThemeColors& tc) {
    float p = clampf(overviewCardProgress_, 0.0f, 1.0f);
    if (!tabOverviewOpen_ && !overviewAnimating_ && p <= 0.002f) return;

    float dm = darkMix_.value;
    Rect cb = contentBounds();
    OverviewGridLayout g = computeOverviewGrid(cb);

    float bgAlpha = clampf(p * 30.0f, 0.0f, 1.0f);
    Vec4 ovBg = lerpVec4(Vec4::rgba(0.894f, 0.894f, 0.894f, bgAlpha),
                         Vec4::rgba(0.110f, 0.110f, 0.118f, bgAlpha), dm);
    out.uiMainRects.push_back(makeRectCmd(ctx, {cb.x, 0.0f, cb.w, vpH_}, 0.0f, ovBg));

    float kCur = overviewAnimating_ ? overviewKCur_ : 1.0f;
    Rect anchorDoc = overviewAnimating_ ? overviewAnchorDoc_ : Rect{0, 0, 1, 1};
    Rect zoomRect = overviewAnimating_ ? overviewZoomRect_ : anchorDoc;
    auto xform = [&](const Rect& r) -> Rect {
        if (!overviewAnimating_) return r;
        return {zoomRect.x + kCur * (r.x - anchorDoc.x),
                zoomRect.y + kCur * (r.y - anchorDoc.y),
                r.w * kCur, r.h * kCur};
    };

    Vec4 ovClip = {cb.x, Metrics::kToolbarHeight, cb.w, vpH_ - Metrics::kToolbarHeight};
    float headerAlpha = clampf((p - 0.58f) / 0.42f, 0.0f, 1.0f);
    float cardRadius = 11.0f * p;

    std::vector<int> visTabs;
    std::string ovQ = overviewSearchEdit_.text;
    for (char& ch : ovQ) ch = (char)std::tolower((unsigned char)ch);
    for (int i = 0; i < (int)bar_.tabs.size(); ++i) {
        if (ovQ.empty()) { visTabs.push_back(i); continue; }
        std::string tl = bar_.tabs[i].title, al = bar_.tabs[i].address;
        for (char& ch : tl) ch = (char)std::tolower((unsigned char)ch);
        for (char& ch : al) ch = (char)std::tolower((unsigned char)ch);
        if (tl.find(ovQ) != std::string::npos || al.find(ovQ) != std::string::npos) visTabs.push_back(i);
    }
    for (int slot = 0; slot < (int)visTabs.size(); ++slot) {
        int i = visTabs[slot];
        bool isZoomCard = overviewAnimating_ && (i == bar_.selected);
        Rect cardR = xform(g.cardRect(slot));
        float hh = Metrics::kOverviewCardHeaderH * kCur;
        Rect bodyR = {cardR.x, cardR.y + hh, cardR.w, std::max(4.0f, cardR.h - hh)};
        if (isZoomCard) {
            bodyR = overviewZoomRect_;
            cardR = {bodyR.x, bodyR.y - hh, bodyR.w, hh + bodyR.h};
        }
        if (cardR.right() < cb.x - 40.0f || cardR.x > vpW_ + 40.0f ||
            cardR.bottom() < Metrics::kToolbarHeight - 40.0f || cardR.y > vpH_ + 40.0f) {
            continue;
        }
        bool hov = (!overviewAnimating_ && p > 0.95f) && cardR.contains(mouse_);
        float cardA = isZoomCard ? 1.0f : bgAlpha;

        Vec4 cardBg = lerpVec4(Vec4::rgba(1.0f, 1.0f, 1.0f, cardA),
                               Vec4::rgba(0.173f, 0.173f, 0.180f, cardA), dm);
        Vec4 shadowCol = Vec4::rgba(0, 0, 0, (hov ? 0.07f : 0.025f) * p);
        out.uiMainRects.push_back(makeRectCmd(ctx, cardR, cardRadius, cardBg, {}, 0.0f, shadowCol,
                                              hov ? 8.0f : 4.0f, 1.0f, ovClip));

        if (headerAlpha > 0.01f) {
            Vec4 titleCol = lerpVec4(Vec4::rgba(0.15f, 0.15f, 0.17f, headerAlpha),
                                     Vec4::rgba(1, 1, 1, 0.92f * headerAlpha), dm);
            putTextCmd(ctx, out, bar_.tabs[i].title, cardR.center().x, cardR.y + hh * 0.5f,
                       12.0f, FontWeight::Semibold, titleCol, 1, 1, ovClip, kCur);

            if (bar_.tabs.size() > 1) {
                Rect closeR = {cardR.x + 6.0f * kCur, cardR.y + (hh - 16.0f * kCur) * 0.5f, 16.0f * kCur, 16.0f * kCur};
                Vec4 xCol = lerpVec4(Vec4::rgba(0, 0, 0, (hov ? 1.0f : 0.62f) * headerAlpha),
                                     Vec4::rgba(1, 1, 1, (hov ? 1.0f : 0.76f) * headerAlpha), dm);
                putTextCmd(ctx, out, "sf:xmark", closeR.center().x, closeR.center().y,
                           10.0f, FontWeight::Semibold, xCol, 1, 1, ovClip, kCur);
            }
        }

        Vec4 bodyClip = {std::max(ovClip.x, bodyR.x), std::max(ovClip.y, bodyR.y),
                         std::max(0.0f, std::min(ovClip.x + ovClip.z, bodyR.right()) - std::max(ovClip.x, bodyR.x)),
                         std::max(0.0f, std::min(ovClip.y + ovClip.w, bodyR.bottom()) - std::max(ovClip.y, bodyR.y))};
        if (bar_.tabs[i].address.empty()) {
            Vec4 pageBg = lerpVec4(Vec4::rgba(0.875f, 0.875f, 0.882f, cardA),
                                   Vec4::rgba(0.110f, 0.110f, 0.118f, cardA), dm);
            out.uiMainRects.push_back(makeRectCmd(ctx, bodyR, 0.0f, pageBg, {}, 0.0f, {}, 0.0f, 0.0f, ovClip));
            float s = bodyR.w / std::max(320.0f, cb.w);
            float colW = std::min(Metrics::kStartColumnW, cb.w - 48.0f) * s;
            float colX = bodyR.x + (bodyR.w - colW) * 0.5f;
            float topY = bodyR.y + 42.0f * s;
            float favY = topY + 34.0f * s;
            float iconSz = Metrics::kFavIconSize * s;
            float colStep = (colW - iconSz) / 7.0f;
            float rowStep = (Metrics::kFavCellH + Metrics::kFavRowGap) * s;
            for (int fi = 0; fi < 16 && fi < (int)favorites_.size(); ++fi) {
                int fr = fi / 8, fc = fi % 8;
                Rect mr = {colX + fc * colStep, favY + fr * rowStep, iconSz, iconSz};
                drawDomainIcon(ctx, out, renderer, favorites_[fi].domain, favorites_[fi].monogram,
                               favorites_[fi].brandColor, mr, Metrics::kFavIconRadius * s, 1, bodyClip, cardA);
            }
        } else {
            Vec4 pageBg = lerpVec4(Vec4::rgba(0.98f, 0.98f, 0.99f, cardA),
                                   Vec4::rgba(0.11f, 0.11f, 0.12f, cardA), dm);
            out.uiMainRects.push_back(makeRectCmd(ctx, bodyR, 0.0f, pageBg, {}, 0.0f, {}, 0.0f, 0.0f, ovClip));
            if (i < (int)webTabs_.size() && webTabs_[i].frame) {
                ImageStyle st;
                st.layer = ImageLayer::Main;
                st.scale = ImageScale::Fill;
                st.opacity = cardA;
                out.drawImage(webTabs_[i].frame, bodyR, st);
            } else {
                std::string dom = extractDomain(bar_.tabs[i].address);
                float iconSz = std::clamp(bodyR.w * 0.18f, 22.0f, 44.0f);
                Rect ir = {bodyR.center().x - iconSz * 0.5f, bodyR.center().y - iconSz * 0.7f, iconSz, iconSz};
                std::string mono = dom.empty() ? "W" : dom.substr(0, 1);
                drawDomainIcon(ctx, out, renderer, dom, mono, 0x007AFF, ir, iconSz * 0.22f, 1, bodyClip, cardA);
                putTextCmd(ctx, out, dom.empty() ? bar_.tabs[i].title : dom,
                           bodyR.center().x, ir.bottom() + 14.0f, 11.5f, FontWeight::Medium, tc.textSecondary, 1, 1, bodyClip);
            }
        }
    }

    {
        Rect plusR = xform(g.cardRect((int)visTabs.size()));
        Vec4 plusBg = lerpVec4(Vec4::rgba(0.808f, 0.808f, 0.808f, bgAlpha),
                               Vec4::rgba(0.173f, 0.173f, 0.180f, bgAlpha), dm);
        Vec4 plusInk = lerpVec4(Vec4::rgba(0.365f, 0.365f, 0.380f, bgAlpha),
                                Vec4::rgba(0.596f, 0.596f, 0.616f, bgAlpha), dm);
        out.uiMainRects.push_back(makeRectCmd(ctx, plusR, cardRadius, plusBg, {}, 0.0f, {}, 0.0f, 0.0f, ovClip));
        putTextCmd(ctx, out, "sf:plus", plusR.center().x, plusR.center().y, 32.0f,
                   FontWeight::Regular, plusInk, 1, 1, ovClip, std::min(1.5f, kCur));
    }

    float searchAlpha = clampf((p - 0.82f) / 0.18f, 0.0f, 1.0f);
    if (searchAlpha > 0.02f) {
        Rect sr = overviewSearchRect();
        SearchBarConfig scfg{};
        scfg.placeholder = "Search Tabs";
        scfg.fontSize = 12.0f;
        overviewClearBtnRect_ = drawGlassSearchBar(
            ctx, out, renderer, tc, sr, overviewSearchEdit_,
            overviewSearchFocused_, overviewSearchFocusAnim_.value,
            scfg.placeholder, true, &scfg);
    }
}

void SafariumApp::drawFindBar(const ElementContext& ctx, DrawList& out, Renderer& renderer, const ThemeColors& tc) {
    if ((!findBarOpen_ && !findBarHiding_) || findBarAlpha_ <= 0.01f) return;
    Rect fb = findBarRect();
    float a = findBarAlpha_;
    GlassCmdGPU glass = makeGlassCmd(ctx, fb, 12.0f, GlassVariant::Menu);
    glass.fillColor.w *= a;
    glass.shadowAlpha *= a;
    out.glassOverlay.push_back(glass);

    Rect searchR = {fb.x + 10.0f, fb.y + 5.0f, std::min(280.0f, fb.w * 0.42f), 28.0f};
    SearchBarConfig fcfg{};
    fcfg.placeholder = "Find on Page";
    fcfg.fontSize = 12.5f;
    findBarClearBtnRect_ = drawGlassSearchBar(
        ctx, out, renderer, tc, searchR, findBarEdit_,
        findBarFocused_, findBarFocusAnim_.value, fcfg.placeholder, true, &fcfg);

    Vec4 secCol = tc.textSecondary; secCol.w *= a;
    std::string matchStr = "0 of 0";
    if (!findBarEdit_.text.empty() && bar_.selected >= 0 && bar_.selected < (int)webTabs_.size() && webTabs_[bar_.selected].tab) {
        int tot = webTabs_[bar_.selected].findTotal;
        int act = webTabs_[bar_.selected].findActive;
        if (tot > 0) {
            if (act <= 0) act = 1;
            matchStr = std::to_string(act) + " of " + std::to_string(tot);
        }
    }
    putTextCmd(ctx, out, matchStr, searchR.right() + 14.0f, fb.center().y, 12.0f, FontWeight::Regular, secCol, 0, 2);

    Rect prevR = {fb.right() - 128.0f, fb.y + 7.0f, 28.0f, 24.0f};
    Rect nextR = {fb.right() - 96.0f,  fb.y + 7.0f, 28.0f, 24.0f};
    Rect doneR = {fb.right() - 62.0f,  fb.y + 7.0f, 52.0f, 24.0f};
    Vec4 btnBg = tc.borderedIdle; btnBg.w *= a;
    Vec4 btnAct = tc.borderedClicked; btnAct.w *= a;
    Vec4 btnInk = tc.textPrimary; btnInk.w *= a;
    drawPushButton(ctx, out, prevR, "‹", prevR.contains(mouse_) ? btnAct : btnBg, btnInk, {}, true, 6.0f);
    drawPushButton(ctx, out, nextR, "›", nextR.contains(mouse_) ? btnAct : btnBg, btnInk, {}, true, 6.0f);
    drawPushButton(ctx, out, doneR, "Done", doneR.contains(mouse_) ? btnAct : btnBg, btnInk, {}, true, 6.0f);
}

void SafariumApp::drawWebsiteSettingsPopover(const ElementContext& ctx, DrawList& out, const ThemeColors& tc) {
    if (websiteSettingsAnim_.value <= 0.02f) return;
    Rect box = websiteSettingsBoxRect();
    Vec2 beak = {box.center().x, box.y - 10.0f};
    PopoverTransform xf = drawFloatingPopover(ctx, out, box, beak, websiteSettingsAnim_.value);
    Vec4 txt = xf.fade(tc.textPrimary);
    Vec4 sec = xf.fade(tc.textSecondary);

    std::string host = activeTabIsStartPage() ? "This Website" : extractDomain(bar_.tabs[bar_.selected].address);
    drawPopoverText(ctx, out, xf, "Settings for " + host, box.x + 16.0f, box.y + 22.0f, 13.5f, FontWeight::Semibold, txt, 0);
    drawPopoverRect(ctx, out, xf, {box.x + 12.0f, box.y + 42.0f, box.w - 24.0f, 0.5f}, 0.0f, xf.fade(tc.separator));

    if (websiteSettingsAnim_.value > 0.85f) {
        const char* labels[3] = {"Enable content blockers", "Use Reader when available", "Allow pop-up windows"};
        bool vals[3] = {wsContentBlockers_, wsReaderAuto_, wsAllowPopups_};
        for (int i = 0; i < 3; ++i) {
            float cy = box.y + 60.0f + i * 32.0f;
            drawCheckbox(ctx, out, tc, box.x + 16.0f, cy, vals[i], labels[i], {}, nullptr, {}, false, /*overlay=*/true);
        }
        putTextCmd(ctx, out, "Page Zoom:", box.x + 16.0f, box.bottom() - 22.0f,
                   12.5f, FontWeight::Regular, sec, 0, 2);
        wsZoomPopup_.frame = {box.x + 112.0f, box.bottom() - 34.0f, box.w - 128.0f, 24.0f};
        wsZoomPopup_.setValue(zoomPercent_);
        wsZoomPopup_.draw(ctx, out);
    }
}

void SafariumApp::drawStartPageEditPopover(const ElementContext& ctx, DrawList& out, Renderer& renderer, const ThemeColors& tc) {
    if (editPopoverAnim_.value <= 0.02f) return;
    Rect box = editPopoverBoxRect();
    Vec2 anchor = {startPageEditButtonRect().center().x, box.bottom() + 6.0f};
    PopoverTransform xf = drawFloatingPopover(ctx, out, box, anchor, editPopoverAnim_.value);
    if (!out.glassOverlay.empty() && out.glassOverlay.back().shapeCount >= 2) {
        // LiquidGlassCPP's radius=-1 primitive is sdUpArrow (points upward only).
        // Build a true downward-pointing Liquid Glass beak via 4 smin-merged tapering capsules!
        auto& g = out.glassOverlay.back();
        float sc = xf.scale;
        g.shapeCount = 5;
        g.mergeSmoothness = 4.0f * sc;
        Vec2 p1 = xf.pt(anchor.x, box.bottom() + 0.5f);
        Vec2 p2 = xf.pt(anchor.x, box.bottom() + 3.2f);
        Vec2 p3 = xf.pt(anchor.x, box.bottom() + 6.0f);
        Vec2 p4 = xf.pt(anchor.x, box.bottom() + 8.4f);
        g.shapes[1] = {p1.x, p1.y, 9.5f * sc, 2.8f * sc, 2.8f * sc, 1.0f, 1.0f, 1.0f};
        g.shapes[2] = {p2.x, p2.y, 6.4f * sc, 2.5f * sc, 2.5f * sc, 1.0f, 1.0f, 1.0f};
        g.shapes[3] = {p3.x, p3.y, 3.6f * sc, 2.2f * sc, 2.2f * sc, 1.0f, 1.0f, 1.0f};
        g.shapes[4] = {p4.x, p4.y, 1.5f * sc, 1.5f * sc, 1.5f * sc, 1.0f, 1.0f, 1.0f};
    }

    Vec4 txt = xf.fade(tc.textPrimary);
    Vec4 sec = xf.fade(tc.textSecondary);
    Vec4 sep = xf.fade(tc.separator);

    drawPopoverText(ctx, out, xf, "Sections", box.x + 16.0f, box.y + 20.0f, 12.0f, FontWeight::Semibold, sec, 0);

    if (editPopoverAnim_.value > 0.85f) {
        struct RowDef { const char* title; const char* sym; bool val; float y; };
        RowDef rows[4] = {
            {"Favorites",        "sf:star",                   showFavorites_,      36.0f},
            {"Recently Viewed",  "sf:rectangle.stack",        showRecentlyViewed_, 62.0f},
            {"Privacy Report",   "sf:shield.lefthalf.filled", showPrivacyReport_,  88.0f},
            {"Background Image", "sf:photo",                  showBackgroundImg_,  126.0f},
        };
        for (int i = 0; i < 4; ++i) {
            if (i == 3) {
                out.uiOverlayRects.push_back(makeRectCmd(ctx, {box.x + 16.0f, box.y + 116.0f, box.w - 32.0f, 0.5f}, 0.0f, sep));
            }
            float cy = box.y + rows[i].y + 1.0f;
            drawCheckbox(ctx, out, tc, box.x + 16.0f, cy, rows[i].val, "", {}, nullptr, {}, false, /*overlay=*/true);
            putTextCmd(ctx, out, rows[i].sym, box.x + 48.0f, cy + 8.0f, 12.5f, FontWeight::Regular, sec, 1, 2);
            putTextCmd(ctx, out, rows[i].title, box.x + 63.0f, cy + 8.0f, 13.0f, FontWeight::Regular, txt, 0, 2);
        }

        constexpr float tileW = 78.0f, tileH = 58.0f, tileGap = 8.0f;
        float gridY = box.y + 158.0f;
        Rect addTile = {box.x + 16.0f, gridY, tileW, tileH};
        out.uiOverlayRects.push_back(makeRectCmd(ctx, addTile, 10.0f, tc.borderedIdle));
        putTextCmd(ctx, out, "sf:plus", addTile.center().x, addTile.center().y, 18.0f, FontWeight::Regular, sec, 1, 2);

        int maxTiles = std::min((int)wallpapers_.size(), 8);
        for (int i = 0; i < maxTiles; ++i) {
            int slot = i + 1;
            int r = slot / 3, c = slot % 3;
            Rect wpR = {box.x + 16.0f + c * (tileW + tileGap), gridY + r * (tileH + tileGap), tileW, tileH};
            (void)renderer;
            auto wit = images_.find("wp_thumb:" + wallpapers_[i].id);
            if (wit == images_.end() || !wit->second) wit = images_.find("wp_full:" + wallpapers_[i].id);
            if (wit != images_.end() && wit->second) {
                ImageStyle st;
                st.layer = ImageLayer::Overlay;
                st.scale = ImageScale::Fill;
                st.radius = 10.0f;
                out.drawImage(wit->second, wpR, st);
            } else {
                out.uiOverlayRects.push_back(makeRectCmd(ctx, wpR, 10.0f, tc.borderedIdle));
            }
            if (showBackgroundImg_ && !images_.count("customWallpaper") && selectedWallpaperIdx_ == i) {
                out.uiOverlayRects.push_back(makeRectCmd(ctx, wpR.inset(-1.5f), 11.5f, Vec4::rgba(0, 0, 0, 0), tc.accentBlue, 2.5f));
            }
        }
    }
}

void SafariumApp::drawPrivacyReportSheet(const ElementContext& ctx, DrawList& out, const ThemeColors& tc) {
    if (!privacySheet_.isOpen()) return;
    privacySheet_.content = [this, tc](const ElementContext& c, DrawList& dl, Rect sheet, ControlState) {
        const auto& ps = privacyEngine_.summary();
        putTextCmd(c, dl, "Privacy Report", sheet.x + 24.0f, sheet.y + 28.0f, 18.0f, FontWeight::Bold, tc.textPrimary, 0, 2);
        std::string sub = (ps.trackersPrevented == 0)
            ? "Last 30 days  •  0 trackers prevented"
            : ("Last 30 days  •  " + std::to_string(ps.trackersPrevented) + " trackers prevented across " + std::to_string(ps.websitesWithTrackers) + " websites  •  " + std::to_string(ps.httpsUpgrades) + " HTTPS upgrades");
        putTextCmd(c, dl, sub, sheet.x + 24.0f, sheet.y + 52.0f, 12.0f, FontWeight::Regular, tc.textSecondary, 0, 2);
        dl.uiOverlayRects.push_back(makeRectCmd(c, {sheet.x + 20.0f, sheet.y + 68.0f, sheet.w - 40.0f, 0.5f}, 0.0f, tc.separator));

        Rect segW = {sheet.x + 24.0f, sheet.y + 78.0f, 96.0f, 24.0f};
        Rect segT = {sheet.x + 124.0f, sheet.y + 78.0f, 96.0f, 24.0f};
        drawPushButton(c, dl, segW, "Websites", privacyTabMode_ == 0 ? tc.accentBlue : (segW.contains(mouse_) ? tc.borderedClicked : tc.borderedIdle),
                       privacyTabMode_ == 0 ? Vec4::rgba(1, 1, 1, 1) : tc.textPrimary, {}, true, 6.0f);
        drawPushButton(c, dl, segT, "Trackers", privacyTabMode_ == 1 ? tc.accentBlue : (segT.contains(mouse_) ? tc.borderedClicked : tc.borderedIdle),
                       privacyTabMode_ == 1 ? Vec4::rgba(1, 1, 1, 1) : tc.textPrimary, {}, true, 6.0f);

        const auto& list = (privacyTabMode_ == 0) ? ps.topWebsites : ps.topTrackers;
        if (list.empty()) {
            putTextCmd(c, dl, "No Trackers Prevented Yet", sheet.center().x, sheet.center().y + 10.0f, 14.0f, FontWeight::Medium, tc.textSecondary, 1, 2);
        } else {
            for (size_t i = 0; i < list.size() && i < 6; ++i) {
                Rect row = {sheet.x + 24.0f, sheet.y + 112.0f + (float)i * 42.0f, sheet.w - 48.0f, 34.0f};
                dl.uiOverlayRects.push_back(makeRectCmd(c, row, 9.0f, row.contains(mouse_) ? tc.borderedClicked : tc.borderedIdle));
                putTextCmd(c, dl, privacyTabMode_ == 0 ? "sf:globe" : "sf:shield.lefthalf.filled",
                           row.x + 16.0f, row.center().y, 13.0f, FontWeight::Regular,
                           privacyTabMode_ == 0 ? tc.accentBlue : Vec4::rgba(0.20f, 0.78f, 0.35f, 1.0f), 1, 2);
                std::string label = list[i].host + " (" + std::to_string(list[i].count) +
                                    (privacyTabMode_ == 0 ? " trackers)" : " blocks)");
                putTextCmd(c, dl, label, row.x + 34.0f, row.center().y, 13.0f, FontWeight::Medium, tc.textPrimary, 0, 2);
            }
        }

        Rect clearR = {sheet.x + 24.0f, sheet.bottom() - 38.0f, 96.0f, 24.0f};
        drawPushButton(c, dl, clearR, "Clear Report", clearR.contains(mouse_) ? tc.borderedClicked : tc.borderedIdle, tc.textPrimary, {}, true, 6.0f);
        Rect closeR = {sheet.right() - 78.0f, sheet.bottom() - 38.0f, 62.0f, 24.0f};
        drawPushButton(c, dl, closeR, "Done", tc.accentBlue, Vec4::rgba(1, 1, 1, 1), {}, true, 6.0f);
    };
    privacySheet_.draw(ctx, out);
}

void SafariumApp::drawSettingsSheet(const ElementContext& ctx, DrawList& out, const ThemeColors& tc) {
    if (!settingsSheet_.isOpen()) return;
    settingsSheet_.content = [this, tc](const ElementContext& c, DrawList& dl, Rect sh, ControlState) {
        const float spineX = sh.x + 236.0f;
        const float ctrlX  = sh.x + 248.0f;
        const bool dm = (darkMix_.value >= 0.5f);

        // Title
        putTextCmd(c, dl, "Safarium Settings", sh.center().x, sh.y + 22.0f, 14.5f, FontWeight::Semibold, tc.textPrimary, 1, 2);

        // Safari macOS 27 Preference Toolbar (icon + label tabs with subtle glass pill selection)
        const char* tabNames[6]   = {"General", "Search", "Privacy", "Websites", "Extensions", "Advanced"};
        const char* tabSymbols[6] = {"sf:gearshape", "sf:magnifyingglass", "sf:hand.raised", "sf:globe", "sf:puzzlepiece.extension", "sf:gearshape.2"};
        float tabW = (sh.w - 48.0f) / 6.0f;
        for (int i = 0; i < 6; ++i) {
            Rect tr = {sh.x + 24.0f + i * tabW, sh.y + 44.0f, tabW - 4.0f, 44.0f};
            bool active = (settingsTab_ == i);
            bool hovered = tr.contains(mouse_);
            if (active || hovered) {
                Vec4 pillFill = active
                    ? (dm ? Vec4::rgba(1.0f, 1.0f, 1.0f, 0.14f) : Vec4::rgba(0.0f, 0.0f, 0.0f, 0.075f))
                    : (dm ? Vec4::rgba(1.0f, 1.0f, 1.0f, 0.06f) : Vec4::rgba(0.0f, 0.0f, 0.0f, 0.035f));
                dl.uiOverlayRects.push_back(makeRectCmd(c, tr, 9.0f, pillFill));
            }
            Vec4 tint = active ? tc.accentBlue : tc.textSecondary;
            putTextCmd(c, dl, tabSymbols[i], tr.center().x, tr.y + 17.0f, 16.5f, FontWeight::Regular, tint, 1, 2);
            putTextCmd(c, dl, tabNames[i], tr.center().x, tr.y + 34.0f, 10.5f,
                       active ? FontWeight::Semibold : FontWeight::Medium,
                       active ? tc.textPrimary : tc.textSecondary, 1, 2);
        }
        dl.uiOverlayRects.push_back(makeRectCmd(c, {sh.x + 16.0f, sh.y + 96.0f, sh.w - 32.0f, 0.5f}, 0.0f, tc.separator));

        // Refined Safari macOS 27 checkbox helper (crisp 14x14 rounded box, subtle glass border when off)
        auto drawSafariCheck = [&](float x, float y, const std::string& label, bool checked) {
            Rect box = {x, y + 4.0f, 14.0f, 14.0f};
            if (checked) {
                dl.uiOverlayRects.push_back(makeRectCmd(c, box, 4.0f, tc.accentBlue));
                putTextCmd(c, dl, "sf:checkmark", box.center().x, box.center().y + 0.5f, 9.0f,
                           FontWeight::Bold, Vec4::rgba(1, 1, 1, 1), 1, 2);
            } else {
                Vec4 fill = dm ? Vec4::rgba(1, 1, 1, 0.06f) : Vec4::rgba(1, 1, 1, 0.85f);
                Vec4 bdr  = dm ? Vec4::rgba(1, 1, 1, 0.24f) : Vec4::rgba(0, 0, 0, 0.22f);
                dl.uiOverlayRects.push_back(makeRectCmd(c, box, 4.0f, fill, bdr, 0.75f));
            }
            putTextCmd(c, dl, label, x + 22.0f, y + 11.0f, 13.0f, FontWeight::Regular, tc.textPrimary, 0, 2);
        };

        auto drawLabel = [&](float y, const std::string& text) {
            putTextCmd(c, dl, text, spineX, y, 13.0f, FontWeight::Regular, tc.textPrimary, 2, 2);
        };

        const auto& sd = settingsStore_.data();
        if (settingsTab_ == 0) {
            // Two-column Safari General pane matching SafariSettingsWindowController.swift
            drawLabel(sh.y + 126.0f, "New windows open with:");
            settingsNewWinPopup_.frame = {ctrlX, sh.y + 114.0f, 210.0f, 24.0f};
            settingsNewWinPopup_.draw(c, dl);

            drawLabel(sh.y + 160.0f, "New tabs open with:");
            settingsNewTabPopup_.frame = {ctrlX, sh.y + 148.0f, 210.0f, 24.0f};
            settingsNewTabPopup_.draw(c, dl);

            drawLabel(sh.y + 197.0f, "Homepage:");
            Rect hpR = {ctrlX, sh.y + 184.0f, 340.0f, 26.0f};
            Vec4 fieldBg = dm ? Vec4::rgba(0.12f, 0.12f, 0.14f, 0.9f) : Vec4::rgba(1.0f, 1.0f, 1.0f, 0.92f);
            Vec4 fieldBdr = settingsHomepageFocused_
                ? Vec4::rgba(tc.accentBlue.x, tc.accentBlue.y, tc.accentBlue.z, 0.85f)
                : (dm ? Vec4::rgba(1, 1, 1, 0.18f) : Vec4::rgba(0, 0, 0, 0.16f));
            dl.uiOverlayRects.push_back(makeRectCmd(c, hpR, 6.0f, fieldBg, fieldBdr, settingsHomepageFocused_ ? 1.5f : 0.75f));
            Vec4 hpClip = {hpR.x + 8.0f, hpR.y, hpR.w - 16.0f, hpR.h};
            std::string hpText = settingsHomepageEdit_.text;
            if (hpText.empty() && !settingsHomepageFocused_) {
                putTextCmd(c, dl, "https://example.com", hpR.x + 10.0f, hpR.center().y, 12.5f, FontWeight::Regular, tc.textTertiary, 0, 2, hpClip);
            } else {
                putTextCmd(c, dl, hpText, hpR.x + 10.0f, hpR.center().y, 12.5f, FontWeight::Regular, tc.textPrimary, 0, 2, hpClip);
                if (settingsHomepageFocused_) {
                    float cx = hpR.x + 10.0f + std::min(hpR.w - 22.0f, (float)hpText.size() * 6.8f);
                    dl.uiOverlayRects.push_back(makeRectCmd(c, {cx, hpR.y + 5.0f, 1.5f, hpR.h - 10.0f}, 0.75f, tc.accentBlue));
                }
            }

            Rect setCurR = {ctrlX, sh.y + 218.0f, 156.0f, 24.0f};
            drawPushButton(c, dl, setCurR, "Set to Current Page",
                           setCurR.contains(mouse_) ? tc.borderedClicked : tc.borderedIdle,
                           tc.textPrimary, {}, true, 6.0f);

            drawLabel(sh.y + 270.0f, "File download location:");
            settingsDownloadsPopup_.frame = {ctrlX, sh.y + 258.0f, 210.0f, 24.0f};
            settingsDownloadsPopup_.draw(c, dl);

            drawLabel(sh.y + 309.0f, "Session & Tabs:");
            drawSafariCheck(ctrlX, sh.y + 298.0f, "Restore windows and tabs from last session", sd.restoreSessionOnLaunch);
            drawSafariCheck(ctrlX, sh.y + 328.0f, "Open “safe” files after downloading", sd.openSafeFiles);
            drawSafariCheck(ctrlX, sh.y + 358.0f, "Show color in compact tab bar", sd.showColorInCompactTabBar);
        } else if (settingsTab_ == 1) {
            drawLabel(sh.y + 128.0f, "Search engine:");
            settingsSearchPopup_.frame = {ctrlX, sh.y + 116.0f, 210.0f, 24.0f};
            settingsSearchPopup_.draw(c, dl);
            drawLabel(sh.y + 169.0f, "Smart Search Field:");
            drawSafariCheck(ctrlX, sh.y + 158.0f, "Include search engine suggestions", sd.includeSearchSuggestions);
            drawSafariCheck(ctrlX, sh.y + 190.0f, "Preload Top Hit in the background", sd.preloadTopHit);
            drawSafariCheck(ctrlX, sh.y + 222.0f, "Enable Quick Website Search", sd.quickWebsiteSearch);
        } else if (settingsTab_ == 2) {
            drawLabel(sh.y + 129.0f, "Website tracking:");
            drawSafariCheck(ctrlX, sh.y + 118.0f, "Prevent cross-site tracking", sd.preventCrossSiteTracking);
            drawSafariCheck(ctrlX, sh.y + 150.0f, "Hide IP address from trackers", sd.hideIPAddressFromTrackers);
            drawLabel(sh.y + 193.0f, "Connections:");
            drawSafariCheck(ctrlX, sh.y + 182.0f, "Always upgrade connections to HTTPS", sd.upgradeToHTTPS);
            drawSafariCheck(ctrlX, sh.y + 214.0f, "Strip tracking query parameters", sd.stripTrackingParameters);
            drawLabel(sh.y + 257.0f, "Cookies and website data:");
            drawSafariCheck(ctrlX, sh.y + 246.0f, "Block all cookies", sd.blockAllCookies);
        } else if (settingsTab_ == 3) {
            struct WebCat { const char* name; const char* sym; uint32_t color; const char* subtitle; };
            static const WebCat kCats[8] = {
                {"Page Zoom",        "sf:magnifyingglass",    0x007AFF, "Configure page zoom for the websites below:"},
                {"Auto-Play",        "sf:play.circle.fill",   0xFF9500, "Configure media auto-play for the websites below:"},
                {"Pop-up Windows",   "sf:macwindow",          0xEB5761, "Configure pop-up windows for the websites below:"},
                {"Content Blockers", "sf:shield.fill",        0x34C759, "Configure content blockers for the websites below:"},
                {"Camera",           "sf:video.fill",         0x30B0C7, "Allow websites below to use your camera:"},
                {"Microphone",       "sf:mic.fill",           0xFF3B30, "Allow websites below to use your microphone:"},
                {"Location",         "sf:location.fill",      0x0A84FF, "Allow websites below to access your location:"},
                {"Notifications",    "sf:bell.fill",          0xAF52DE, "Allow websites below to send notifications:"},
            };
            float splitX = sh.x + 216.0f;
            float paneTop = sh.y + 106.0f;
            float paneH = sh.bottom() - 52.0f - paneTop;
            // Left sidebar card
            Rect leftCard = {sh.x + 16.0f, paneTop, 194.0f, paneH};
            dl.uiOverlayRects.push_back(makeRectCmd(c, leftCard, 10.0f,
                c.darkMode ? Vec4::rgba(1,1,1,0.05f) : Vec4::rgba(0,0,0,0.03f), tc.separator, 0.5f));
            for (int i = 0; i < 8; ++i) {
                Rect catR = {sh.x + 20.0f, sh.y + 110.0f + i * 32.0f, 184.0f, 28.0f};
                bool sel = (settingsWebsiteCatIdx_ == i);
                if (sel) {
                    dl.uiOverlayRects.push_back(makeRectCmd(c, catR, 7.0f, tc.accentBlue));
                } else if (catR.contains(mouse_)) {
                    dl.uiOverlayRects.push_back(makeRectCmd(c, catR, 7.0f, tc.borderedIdle));
                }
                Rect badgeR = {catR.x + 6.0f, catR.y + 5.0f, 18.0f, 18.0f};
                dl.uiOverlayRects.push_back(makeRectCmd(c, badgeR, 5.0f,
                    sel ? Vec4::rgba(1,1,1,0.22f) : Vec4::hex(kCats[i].color)));
                putTextCmd(c, dl, kCats[i].sym, badgeR.center().x, badgeR.center().y,
                           10.0f, FontWeight::Semibold, Vec4::rgba(1,1,1,1), 1, 2);
                putTextCmd(c, dl, kCats[i].name, badgeR.right() + 8.0f, catR.center().y,
                           12.5f, sel ? FontWeight::Semibold : FontWeight::Regular,
                           sel ? Vec4::rgba(1,1,1,1) : tc.textPrimary, 0, 2);
            }

            // Right detail pane
            float rightX = splitX + 14.0f;
            float rightW = sh.right() - rightX - 24.0f;
            int cat = std::clamp(settingsWebsiteCatIdx_, 0, 7);
            putTextCmd(c, dl, kCats[cat].subtitle, rightX, sh.y + 120.0f, 12.5f, FontWeight::Semibold, tc.textPrimary, 0, 2);

            auto hosts = settingsWebsiteHosts();
            putTextCmd(c, dl, "Currently Open & Configured Websites (" + std::to_string(hosts.size()) + ")",
                       rightX, sh.y + 146.0f, 11.5f, FontWeight::Semibold, tc.textSecondary, 0, 2);

            Rect listBox = {rightX, sh.y + 158.0f, rightW, std::max(80.0f, sh.bottom() - 94.0f - (sh.y + 158.0f))};
            dl.uiOverlayRects.push_back(makeRectCmd(c, listBox, 10.0f,
                c.darkMode ? Vec4::rgba(1,1,1,0.04f) : Vec4::rgba(1,1,1,0.68f), tc.separator, 0.5f));
            for (size_t i = 0; i < hosts.size() && i < 6; ++i) {
                float ry = sh.y + 162.0f + (float)i * 34.0f;
                const std::string& h = hosts[i];
                if (i > 0) {
                    dl.uiOverlayRects.push_back(makeRectCmd(c, {rightX + 10.0f, ry - 2.0f, rightW - 20.0f, 0.5f}, 0.0f, tc.separator));
                }
                if (rendererRef_) {
                    drawDomainIcon(c, dl, *rendererRef_, h, "", 0x007AFF, {rightX + 10.0f, ry + 4.0f, 20.0f, 20.0f}, 5.0f, 2, {}, 1.0f, false);
                }
                putTextCmd(c, dl, h, rightX + 38.0f, ry + 14.0f, 12.5f, FontWeight::Medium, tc.textPrimary, 0, 2);
                auto it = sd.perSite.find(h);
                SiteSettings ps = (it != sd.perSite.end()) ? it->second : SiteSettings{};
                if (cat == 0) {
                    Rect minusR = {rightX + rightW - 104.0f, ry + 3.0f, 24.0f, 22.0f};
                    Rect plusR  = {rightX + rightW - 26.0f,  ry + 3.0f, 24.0f, 22.0f};
                    drawPushButton(c, dl, minusR, "-", minusR.contains(mouse_) ? tc.borderedClicked : tc.borderedIdle, tc.textPrimary, {}, true, 5.0f);
                    putTextCmd(c, dl, std::to_string((int)std::round(ps.pageZoom * 100.0f)) + "%",
                               rightX + rightW - 53.0f, ry + 14.0f, 12.0f, FontWeight::Semibold, tc.textPrimary, 1, 2);
                    drawPushButton(c, dl, plusR, "+", plusR.contains(mouse_) ? tc.borderedClicked : tc.borderedIdle, tc.textPrimary, {}, true, 5.0f);
                } else {
                    std::string val = "Ask";
                    if (cat == 1) { val = (ps.autoplay == "Stop Media with Sound") ? "Stop Media" : (ps.autoplay == "Allow All Auto-Play" ? "Allow All" : "Never"); }
                    else if (cat == 2) { val = ps.popUpBlocker ? "Block & Notify" : "Allow"; }
                    else if (cat == 3) { val = ps.contentBlockers ? "On" : "Off"; }
                    else if (cat == 4) { val = ps.camera; }
                    else if (cat == 5) { val = ps.microphone; }
                    else { val = ps.location; }
                    Rect pillR = {rightX + rightW - 118.0f, ry + 3.0f, 116.0f, 22.0f};
                    drawPushButton(c, dl, pillR, val, pillR.contains(mouse_) ? tc.borderedClicked : tc.borderedIdle, tc.textPrimary, {}, true, 6.0f);
                }
            }

            // Bottom default bar
            putTextCmd(c, dl, "When visiting other websites:", rightX, sh.bottom() - 71.0f, 12.0f, FontWeight::Regular, tc.textSecondary, 0, 2);
            Rect defMinusR = {rightX + rightW - 104.0f, sh.bottom() - 82.0f, 24.0f, 22.0f};
            Rect defPlusR  = {rightX + rightW - 26.0f,  sh.bottom() - 82.0f, 24.0f, 22.0f};
            drawPushButton(c, dl, defMinusR, "-", defMinusR.contains(mouse_) ? tc.borderedClicked : tc.borderedIdle, tc.textPrimary, {}, true, 5.0f);
            putTextCmd(c, dl, std::to_string((int)std::round(sd.defaultPageZoom * 100.0f)) + "%",
                       rightX + rightW - 53.0f, sh.bottom() - 71.0f, 12.0f, FontWeight::Semibold, tc.textPrimary, 1, 2);
            drawPushButton(c, dl, defPlusR, "+", defPlusR.contains(mouse_) ? tc.borderedClicked : tc.borderedIdle, tc.textPrimary, {}, true, 5.0f);
        } else if (settingsTab_ == 4) {
            const auto& exts = extensionStore_.extensions();
            if (exts.empty()) {
                putTextCmd(c, dl, "No extensions installed in Safarium Profile.", sh.x + 32.0f, sh.y + 132.0f, 13.0f, FontWeight::Regular, tc.textSecondary, 0, 2);
            } else {
                float paneTop = sh.y + 106.0f;
                float paneH = sh.bottom() - 52.0f - paneTop;
                float listW = 224.0f;
                Rect leftCard = {sh.x + 16.0f, paneTop, listW + 8.0f, paneH};
                dl.uiOverlayRects.push_back(makeRectCmd(c, leftCard, 10.0f,
                    c.darkMode ? Vec4::rgba(1,1,1,0.05f) : Vec4::rgba(0,0,0,0.03f), tc.separator, 0.5f));

                int selIdx = std::clamp(settingsSelectedExtIdx_, 0, (int)exts.size() - 1);
                for (size_t i = 0; i < exts.size() && i < 8; ++i) {
                    Rect rowR = {sh.x + 20.0f, sh.y + 110.0f + (float)i * 34.0f, listW, 30.0f};
                    bool sel = ((int)i == selIdx);
                    if (sel) {
                        dl.uiOverlayRects.push_back(makeRectCmd(c, rowR, 7.0f, tc.accentBlue));
                    } else if (rowR.contains(mouse_)) {
                        dl.uiOverlayRects.push_back(makeRectCmd(c, rowR, 7.0f, tc.borderedIdle));
                    }
                    // Checkbox
                    Rect boxR = {rowR.x + 8.0f, rowR.y + 8.0f, 14.0f, 14.0f};
                    Vec4 chkBg = exts[i].enabled
                        ? (sel ? Vec4::rgba(1,1,1,0.92f) : tc.accentBlue)
                        : (c.darkMode ? Vec4::rgba(1,1,1,0.12f) : Vec4::rgba(1,1,1,0.88f));
                    dl.uiOverlayRects.push_back(makeRectCmd(c, boxR, 4.0f, chkBg,
                        exts[i].enabled ? Vec4{} : tc.separator, exts[i].enabled ? 0.0f : 1.0f));
                    if (exts[i].enabled) {
                        putTextCmd(c, dl, "sf:checkmark", boxR.center().x, boxR.center().y,
                                   9.0f, FontWeight::Bold, sel ? tc.accentBlue : Vec4::rgba(1,1,1,1), 1, 2);
                    }
                    // Real extension icon
                    Rect icoR = {boxR.right() + 7.0f, rowR.y + 5.0f, 20.0f, 20.0f};
                    auto icoIt = images_.find("ext_ico:" + exts[i].id);
                    if (icoIt != images_.end() && icoIt->second) {
                        ImageStyle ist; ist.layer = ImageLayer::Overlay; ist.scale = ImageScale::Fit; ist.radius = 4.0f;
                        dl.drawImage(icoIt->second, icoR, ist);
                    } else {
                        dl.uiOverlayRects.push_back(makeRectCmd(c, icoR, 5.0f,
                            sel ? Vec4::rgba(1,1,1,0.22f) : Vec4::hex(0x5856D6)));
                        putTextCmd(c, dl, "sf:puzzlepiece.extension.fill", icoR.center().x, icoR.center().y,
                                   10.0f, FontWeight::Medium, Vec4::rgba(1,1,1,1), 1, 2);
                    }
                    // Name cleanly ellipsized to row width
                    std::string dispName = ellipsizeLabel(exts[i].name, 20);
                    putTextCmd(c, dl, dispName, icoR.right() + 7.0f, rowR.center().y,
                               12.0f, sel ? FontWeight::Semibold : FontWeight::Regular,
                               sel ? Vec4::rgba(1,1,1,1) : tc.textPrimary, 0, 2);
                }

                // Right details & permissions pane
                const auto& ext = exts[selIdx];
                float detailX = sh.x + 260.0f;
                float detailW = sh.right() - detailX - 24.0f;
                Rect detailCard = {detailX - 10.0f, paneTop, detailW + 14.0f, paneH};
                dl.uiOverlayRects.push_back(makeRectCmd(c, detailCard, 10.0f,
                    c.darkMode ? Vec4::rgba(1,1,1,0.04f) : Vec4::rgba(1,1,1,0.68f), tc.separator, 0.5f));

                Rect bigIco = {detailX + 4.0f, paneTop + 14.0f, 44.0f, 44.0f};
                auto bigIt = images_.find("ext_ico:" + ext.id);
                if (bigIt != images_.end() && bigIt->second) {
                    ImageStyle ist; ist.layer = ImageLayer::Overlay; ist.scale = ImageScale::Fit; ist.radius = 10.0f;
                    dl.drawImage(bigIt->second, bigIco, ist);
                } else {
                    dl.uiOverlayRects.push_back(makeRectCmd(c, bigIco, 10.0f, Vec4::hex(0x5856D6)));
                    putTextCmd(c, dl, "sf:puzzlepiece.extension.fill", bigIco.center().x, bigIco.center().y,
                               20.0f, FontWeight::Medium, Vec4::rgba(1,1,1,1), 1, 2);
                }
                putTextCmd(c, dl, ext.name, bigIco.right() + 12.0f, paneTop + 28.0f,
                           15.0f, FontWeight::Bold, tc.textPrimary, 0, 2);
                std::string subMeta = (ext.author.empty() ? std::string() : ("by " + ext.author + "  •  "))
                                      + (ext.version.empty() ? "" : ("Version " + ext.version + "  •  "))
                                      + (ext.enabled ? "Enabled" : "Disabled");
                putTextCmd(c, dl, subMeta, bigIco.right() + 12.0f, paneTop + 48.0f,
                           11.5f, FontWeight::Regular, ext.enabled ? tc.accentBlue : tc.textSecondary, 0, 2);

                dl.uiOverlayRects.push_back(makeRectCmd(c, {detailX + 4.0f, paneTop + 70.0f, detailW - 8.0f, 0.5f}, 0.0f, tc.separator));

                putTextCmd(c, dl, "Extension ID: " + ext.id, detailX + 4.0f, paneTop + 88.0f,
                           11.0f, FontWeight::Regular, tc.textSecondary, 0, 2);
                const std::string& desc = ext.description;
                if (!desc.empty()) {
                    auto descLines = wrapTextLines(desc, 44, 3);
                    float descStartY = paneTop + 104.0f;
                    for (size_t li = 0; li < descLines.size(); ++li) {
                        putTextCmd(c, dl, descLines[li], detailX + 4.0f, descStartY + li * 16.0f,
                                   12.0f, FontWeight::Regular, tc.textPrimary, 0, 2);
                    }
                }

                float privY = extensionDetailPrivateRowY(desc, paneTop);
                bool privAllow = ext.allowInPrivate;
                drawSafariCheck(detailX + 4.0f, privY, "Allow in Private Browsing", privAllow);

                float permTitleY = privY + 28.0f;
                putTextCmd(c, dl, "Permissions:", detailX + 4.0f, permTitleY,
                           12.0f, FontWeight::Semibold, tc.textSecondary, 0, 2);
                float permLineY = permTitleY + 15.0f;
                for (const auto& hl : wrapTextLines(ext.permissionHeadline, 54, 2)) {
                    putTextCmd(c, dl, hl, detailX + 4.0f, permLineY, 11.0f, FontWeight::Regular, tc.textPrimary, 0, 2);
                    permLineY += 13.0f;
                }
                for (const auto& dlLine : wrapTextLines(ext.permissionDetail, 56, 2)) {
                    putTextCmd(c, dl, dlLine, detailX + 4.0f, permLineY, 10.5f, FontWeight::Regular, tc.textSecondary, 0, 2);
                    permLineY += 13.0f;
                }

                if (ext.enabled && (!privateMode_ || ext.allowInPrivate) && !ext.popupPath.empty()) {
                    Rect openPopR = {detailX + 4.0f, sh.bottom() - 78.0f, 114.0f, 26.0f};
                    drawPushButton(c, dl, openPopR, "Open Popup",
                                   openPopR.contains(mouse_) ? tc.borderedClicked : tc.borderedIdle,
                                   tc.textPrimary, {}, true, 7.0f);
                }
            }
        } else if (settingsTab_ == 5) {
            drawLabel(sh.y + 129.0f, "Smart Search Field:");
            drawSafariCheck(ctrlX, sh.y + 118.0f, "Show full website address", sd.showFullWebsiteAddress);
            drawLabel(sh.y + 161.0f, "Security & Scripts:");
            drawSafariCheck(ctrlX, sh.y + 150.0f, "Enable JavaScript", sd.enableJavaScript);
            drawSafariCheck(ctrlX, sh.y + 182.0f, "Show features for web developers", sd.showDevelopMenu);
            drawLabel(sh.y + 243.0f, "Browsing Data:");
            Rect clearBtn = {ctrlX, sh.y + 230.0f, 184.0f, 26.0f};
            drawPushButton(c, dl, clearBtn, "Clear History & Data…", clearBtn.contains(mouse_) ? tc.borderedClicked : tc.borderedIdle, tc.textPrimary, {}, true, 7.0f);
        }

        Rect doneR = {sh.right() - 84.0f, sh.bottom() - 38.0f, 64.0f, 26.0f};
        drawPushButton(c, dl, doneR, "Done", tc.accentBlue, Vec4::rgba(1, 1, 1, 1), {}, true, 7.0f);
    };
    settingsSheet_.draw(ctx, out);
}

Rect SafariumApp::extensionPopoverBoxRect() const {
    float w = 360.0f, h = 446.0f;
    float anchorX = bar_.extensions.frame.x + 20.0f;
    if (bar_.extensions.frame.w > 0 && !bar_.extensions.buttons.empty() && activeExtensionPopoverIdx_ >= 0) {
        float step = bar_.extensions.frame.w / (float)bar_.extensions.buttons.size();
        anchorX = bar_.extensions.frame.x + (activeExtensionPopoverIdx_ + 0.5f) * step;
    }
    float x = clampf(anchorX - w * 0.5f, 12.0f, std::max(12.0f, vpW_ - w - 12.0f));
    return {x, Metrics::kToolbarHeight + 8.0f, w, h};
}

void SafariumApp::drawExtensionPopover(const ElementContext& ctx, DrawList& out, const ThemeColors& tc) {
    float a = extensionPopoverAnim_.value;
    if (activeExtensionPopoverIdx_ < 0 && a <= 0.01f) return;
    int idx = std::max(0, activeExtensionPopoverIdx_);
    Rect box = extensionPopoverBoxRect();
    float anchorX = bar_.extensions.frame.x + 20.0f;
    if (bar_.extensions.frame.w > 0 && !bar_.extensions.buttons.empty()) {
        float step = bar_.extensions.frame.w / (float)bar_.extensions.buttons.size();
        anchorX = bar_.extensions.frame.x + (idx + 0.5f) * step;
    }
    Vec2 anchor = {anchorX, box.y - 4.0f};
    drawFloatingPopover(ctx, out, box, anchor, std::max(a, 0.99f));

    const InstalledExtension* ext = toolbarExtensionForSlot(idx);
    std::string title = ext ? ext->name : "Extension";
    std::string ver   = (ext && !ext->version.empty()) ? ("v" + ext->version) : "";

    // Compact native header bar ("Manage" button + clean ellipsis on long extension names)
    Rect manageR = {box.right() - 80.0f, box.y + 8.0f, 68.0f, 22.0f};
    float verRight = manageR.x - 8.0f;
    float verW = ver.empty() ? 0.0f : std::min(88.0f, (float)ver.size() * 6.0f + 6.0f);
    float availTitleW = std::max(90.0f, verRight - verW - (box.x + 16.0f));
    size_t maxTitleChars = std::max<size_t>(12, static_cast<size_t>(availTitleW / 7.2f));
    std::string displayTitle = ellipsizeLabel(title, maxTitleChars);
    putTextCmd(ctx, out, displayTitle, box.x + 14.0f, box.y + 20.0f, 13.0f, FontWeight::Semibold, tc.textPrimary, 0, 2);
    if (!ver.empty()) {
        putTextCmd(ctx, out, ver, verRight, box.y + 20.0f, 10.5f, FontWeight::Regular, tc.textSecondary, 2, 2);
    }
    drawPushButton(ctx, out, manageR, "Manage",
                   manageR.contains(mouse_) ? tc.borderedClicked : tc.borderedIdle,
                   tc.textPrimary, {}, true, 6.0f);
    out.uiOverlayRects.push_back(makeRectCmd(ctx, {box.x + 8.0f, box.y + 38.0f, box.w - 16.0f, 0.5f}, 0.0f, tc.separator));

    // Real Chromium CEF OSR Extension Popup HTML viewport
    Rect webR = {box.x + 8.0f, box.y + 42.0f, box.w - 16.0f, box.h - 50.0f};
    if (extensionPopupTab_) {
        extensionPopupTab_->consumeFrame(extensionPopupFrame_);
    }
    if (extensionPopupFrame_) {
        ImageStyle st;
        st.layer = ImageLayer::Overlay;
        st.scale = ImageScale::Stretch;
        st.radius = 12.0f;
        st.opacity = 1.0f;
        out.drawImage(extensionPopupFrame_, webR, st);
    } else {
        out.uiOverlayRects.push_back(makeRectCmd(ctx, webR, 12.0f,
            ctx.darkMode ? Vec4::hex(0x1C1C1E) : Vec4::hex(0xFFFFFF)));
        putTextCmd(ctx, out, "Loading extension popup…", webR.center().x, webR.center().y,
                   12.5f, FontWeight::Regular, tc.textSecondary, 1, 2);
    }
}

void SafariumApp::drawClearHistorySheet(const ElementContext& ctx, DrawList& out, const ThemeColors& tc) {
    if (!clearHistorySheet_.isOpen()) return;
    clearHistorySheet_.content = [this, tc](const ElementContext& c, DrawList& dl, Rect sh, ControlState) {
        putTextCmd(c, dl, "Clear History", sh.x + 24.0f, sh.y + 28.0f, 17.0f, FontWeight::Bold, tc.textPrimary, 0, 2);
        const char* opts[4] = {"The last hour", "Today", "Today and yesterday", "All history"};
        for (int i = 0; i < 4; ++i) {
            Rect r = {sh.x + 24.0f, sh.y + 62.0f + i * 28.0f, sh.w - 48.0f, 24.0f};
            bool sel = (clearHistoryRangeIdx_ == i);
            dl.uiOverlayRects.push_back(makeRectCmd(c, r, 7.0f, sel ? tc.accentBlue : (r.contains(mouse_) ? tc.borderedClicked : tc.borderedIdle)));
            putTextCmd(c, dl, opts[i], r.x + 12.0f, r.center().y, 12.5f, FontWeight::Medium, sel ? Vec4::rgba(1, 1, 1, 1) : tc.textPrimary, 0, 2);
        }
        Rect cancelR = {sh.right() - 186.0f, sh.bottom() - 38.0f, 74.0f, 24.0f};
        Rect clearR  = {sh.right() - 104.0f, sh.bottom() - 38.0f, 84.0f, 24.0f};
        drawPushButton(c, dl, cancelR, "Cancel", cancelR.contains(mouse_) ? tc.borderedClicked : tc.borderedIdle, tc.textPrimary, {}, true, 6.0f);
        drawPushButton(c, dl, clearR, "Clear", Vec4::rgba(0.92f, 0.24f, 0.24f, 1.0f), Vec4::rgba(1, 1, 1, 1), {}, true, 6.0f);
    };
    clearHistorySheet_.draw(ctx, out);
}

void SafariumApp::drawJsDialogSheet(const ElementContext& ctx, DrawList& out, const ThemeColors& tc) {
    if (!jsDialogSheet_.isOpen()) return;
    jsDialogSheet_.size = {420.0f, (jsDialogReq_.type == WebJsDialogType::Prompt) ? 186.0f : 154.0f};
    jsDialogSheet_.margin = 68.0f;
    jsDialogSheet_.content = [this, tc](const ElementContext& c, DrawList& dl, Rect sh, ControlState) {
        std::string host = extractDomain(jsDialogReq_.originUrl);
        std::string title = host.empty() ? "Page Dialog" : ("Message from " + host);
        putTextCmd(c, dl, title, sh.x + 24.0f, sh.y + 28.0f, 14.5f, FontWeight::Bold, tc.textPrimary, 0, 2);
        auto msgLines = wrapTextLines(jsDialogReq_.message, 52, 2);
        for (size_t i = 0; i < msgLines.size(); ++i) {
            putTextCmd(c, dl, msgLines[i], sh.x + 24.0f, sh.y + 56.0f + i * 16.0f,
                       12.5f, FontWeight::Regular, tc.textSecondary, 0, 2);
        }
        if (jsDialogReq_.type == WebJsDialogType::Prompt) {
            Rect inpR = {sh.x + 24.0f, sh.y + 94.0f, sh.w - 48.0f, 28.0f};
            dl.uiOverlayRects.push_back(makeRectCmd(c, inpR, 6.0f,
                c.darkMode ? Vec4::rgba(0,0,0,0.35f) : Vec4::rgba(1,1,1,0.94f),
                jsDialogInputFocused_ ? tc.accentBlue : tc.separator,
                jsDialogInputFocused_ ? 1.5f : 0.75f));
            putTextCmd(c, dl, jsDialogEdit_.text, inpR.x + 8.0f, inpR.center().y,
                       12.5f, FontWeight::Regular, tc.textPrimary, 0, 2,
                       Vec4{inpR.x + 4.0f, inpR.y, inpR.w - 8.0f, inpR.h});
        }
        if (jsDialogReq_.type != WebJsDialogType::Alert) {
            Rect cancelR = {sh.right() - 180.0f, sh.bottom() - 38.0f, 76.0f, 26.0f};
            drawPushButton(c, dl, cancelR, "Cancel",
                           cancelR.contains(mouse_) ? tc.borderedClicked : tc.borderedIdle,
                           tc.textPrimary, {}, true, 7.0f);
        }
        Rect okR = {sh.right() - 96.0f, sh.bottom() - 38.0f, 76.0f, 26.0f};
        drawPushButton(c, dl, okR, "OK", tc.accentBlue, Vec4::rgba(1, 1, 1, 1), {}, true, 7.0f);
    };
    jsDialogSheet_.draw(ctx, out);
}

void SafariumApp::drawFileDialogSheet(const ElementContext& ctx, DrawList& out, const ThemeColors& tc) {
    if (!fileDialogSheet_.isOpen()) return;
    fileDialogSheet_.size = {460.0f, 178.0f};
    fileDialogSheet_.margin = 68.0f;
    fileDialogSheet_.content = [this, tc](const ElementContext& c, DrawList& dl, Rect sh, ControlState) {
        std::string title = fileDialogReq_.title.empty() ? "Choose File to Upload" : fileDialogReq_.title;
        putTextCmd(c, dl, title, sh.x + 24.0f, sh.y + 28.0f, 14.5f, FontWeight::Bold, tc.textPrimary, 0, 2);
        putTextCmd(c, dl, choosingWallpaper_ ? "Enter the image file path:" : "Enter a file path to upload to the webpage:",
                   sh.x + 24.0f, sh.y + 56.0f, 12.0f, FontWeight::Regular, tc.textSecondary, 0, 2);
        Rect inpR = {sh.x + 24.0f, sh.y + 88.0f, sh.w - 48.0f, 28.0f};
        dl.uiOverlayRects.push_back(makeRectCmd(c, inpR, 6.0f,
            c.darkMode ? Vec4::rgba(0,0,0,0.35f) : Vec4::rgba(1,1,1,0.94f),
            fileDialogInputFocused_ ? tc.accentBlue : tc.separator,
            fileDialogInputFocused_ ? 1.5f : 0.75f));
        std::string shown = fileDialogEdit_.text;
        putTextCmd(c, dl, ellipsizeLabel(shown, 56), inpR.x + 8.0f, inpR.center().y,
                   12.0f, FontWeight::Regular,
                   fileDialogEdit_.text.empty() ? tc.textSecondary : tc.textPrimary, 0, 2);
        Rect cancelR = {sh.right() - 190.0f, sh.bottom() - 38.0f, 78.0f, 26.0f};
        drawPushButton(c, dl, cancelR, "Cancel",
                       cancelR.contains(mouse_) ? tc.borderedClicked : tc.borderedIdle,
                       tc.textPrimary, {}, true, 7.0f);
        Rect chooseR = {sh.right() - 104.0f, sh.bottom() - 38.0f, 84.0f, 26.0f};
        drawPushButton(c, dl, chooseR, "Choose", tc.accentBlue, Vec4::rgba(1, 1, 1, 1), {}, true, 7.0f);
    };
    fileDialogSheet_.draw(ctx, out);
}

void SafariumApp::buildDrawList(DrawList& out, Renderer& renderer) {
    ensureAssetsLoaded(renderer);
    out.clear();

    ThemeColors tc = makeThemeColors(darkMix_.value >= 0.5f);
    ElementContext ctx{};
    ctx.vpW = vpW_;
    ctx.vpH = vpH_;
    ctx.time = time_;
    ctx.mouse = mouse_;
    ctx.darkMode = (darkMix_.value >= 0.5f);
    ctx.pointerDown = pointerDown_;
    ctx.windowActive = bar_.active();

    if (webFullscreen_ && !activeTabIsStartPage() && !activeTabIsHistoryPage()) {
        drawWebView(ctx, out, tc);
        drawJsDialogSheet(ctx, out, tc);
        drawFileDialogSheet(ctx, out, tc);
        if (webContextMenu_.isOpen()) webContextMenu_.draw(ctx, out, &renderer);
        return;
    }

    drawBackdrop(ctx, out, renderer);

    if (overviewCardProgress_ < 0.06f || (!tabOverviewOpen_ && !overviewAnimating_)) {
        if (activeTabIsStartPage()) {
            drawStartPage(ctx, out, renderer, tc);
        } else if (activeTabIsHistoryPage()) {
            drawHistoryPage(ctx, out, renderer, tc);
        } else {
            drawWebView(ctx, out, tc);
        }
    }
    if (tabOverviewOpen_ || overviewAnimating_ || overviewCardProgress_ > 0.002f) {
        drawTabOverview(ctx, out, renderer, tc);
    }

    drawSidebar(ctx, out, renderer, tc);

    bar_.sidebarVisible = (currentSidebarProgress() > 0.005f);
    bar_.sidebarInset = currentSidebarVisibleW();
    bar_.layout(vpW_, vpH_);
    // Draw the untouched, 94-capture-verified BrowserToolbar + DownloadPopover + ContextMenus!
    bar_.draw(ctx, out, renderer);

    // Secondary Safarium overlays
    drawFindBar(ctx, out, renderer, tc);
    drawExtensionPopover(ctx, out, tc);
    drawWebsiteSettingsPopover(ctx, out, tc);
    drawStartPageEditPopover(ctx, out, renderer, tc);
    drawPrivacyReportSheet(ctx, out, tc);
    drawSettingsSheet(ctx, out, tc);
    drawClearHistorySheet(ctx, out, tc);
    drawJsDialogSheet(ctx, out, tc);
    drawFileDialogSheet(ctx, out, tc);
    if (sidebarMenu_.isOpen()) sidebarMenu_.draw(ctx, out, &renderer);
    if (webContextMenu_.isOpen()) webContextMenu_.draw(ctx, out, &renderer);
    if (shareMenu_.isOpen()) shareMenu_.draw(ctx, out, &renderer);
}

} // namespace safarium
