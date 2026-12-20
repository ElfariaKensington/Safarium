#pragma once

#include "browser_settings.hpp"
#include "browser_toolbar.hpp"
#include "browsing_stores.hpp"
#include "privacy_engine.hpp"
#include "safarium_metrics.hpp"
#include "web_engine.hpp"
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace safarium {

struct FavoriteSite {
    std::string title;
    std::string line2;
    std::string domain;
    std::string url;
    uint32_t brandColor = 0x007AFF;
    std::string monogram;
};

struct RecentVisit {
    std::string url;
    std::string domain;
    std::string title;
    std::string timeAgo;
    int tabCount = 1;
    uint32_t brandColor = 0x007AFF;
};

struct ReadingItem {
    std::string title;
    std::string domain;
    std::string summary;
    uint32_t brandColor = 0x007AFF;
};

struct BookmarkEntry {
    std::string title;
    std::string domain;
    std::string url;
};

struct WallpaperEntry {
    std::string id;
    std::string name;
    std::string file;
    std::string thumb;
};

struct TabHistory {
    std::vector<std::string> stack;
    int cursor = -1;
};

struct WebTabSlot {
    uint64_t slotId = 0, openerId = 0;
    std::unique_ptr<WebTab> tab;
    lg::Image frame;
    std::string url;
    bool isLoading = false;
    bool canGoBack = false;
    bool canGoForward = false;
    bool muted = false;
    bool audible = false;
    int findActive = 0;
    int findTotal = 0;
    bool readerMode = false;
    std::string pickerHost;
    std::vector<std::string> pendingSelectors;
};

enum class SidebarMode { Tabs, Bookmarks, FavoritesFolder, ReadingList };

struct TimedFloat {
    float value = 0.0f;
    float start = 0.0f;
    float target = 0.0f;
    float elapsed = 1.0f;
    float duration = 0.25f;
    bool initialized = false;

    void snap(float v) {
        value = start = target = v;
        elapsed = duration;
        initialized = true;
    }

    void animateTo(float t, float dur) {
        if (!initialized) { snap(t); return; }
        if (std::fabs(t - target) < 0.01f && elapsed < duration) return;
        start = value;
        target = t;
        elapsed = 0.0f;
        duration = std::max(0.001f, dur);
    }

    template <typename EaseFn>
    void step(float dt, EaseFn ease) {
        if (!initialized) return;
        if (elapsed < duration) {
            elapsed = std::min(duration, elapsed + dt);
            float u = elapsed / duration;
            value = start + (target - start) * ease(u);
        } else {
            value = target;
        }
    }
};

class SafariumApp final : public lg::PlatformApp {
public:
    explicit SafariumApp(bool privateMode = false);
    ~SafariumApp() override;
    void closeWebTabs();
    void onWindowClosed() override { if (primaryWindow_) saveSession(); }

    const lg::WindowConfig& windowConfig() const override { return windowCfg_; }
    void setViewport(float widthPt, float heightPt) override;
    void setWindowActionCallback(std::function<void(int)> cb) override;
    void onInput(const lg::InputEvent& ev) override;
    void tick(float dt) override;
    void buildDrawList(lg::DrawList& out, lg::Renderer& renderer) override;
    bool isEmptyTitlebar(float x, float y) const override;

    void openInitialTabs(bool restore);
    void openDefaultPage(const std::string& choice);
    bool loadTabGroup(int groupIdx);
    void saveSession();
    void setDarkMode(bool dark, bool snap = false);
    void setSidebarOpen(bool open, bool snap = false);
    void setSidebarMode(SidebarMode mode) { sidebarMode_ = mode; }
    void setTabOverviewOpen(bool open, bool snap = false);
    void setFindBarOpen(bool open, bool snap = false);
    void setEditPopoverOpen(bool open, bool snap = false);
    void setPrivacySheetOpen(bool open, bool snap = false);
    void setWebsiteSettingsOpen(bool open, bool snap = false);
    void setDownloadsPopoverOpen(bool open, bool snap = false);
    void setSettingsSheetOpen(bool open, bool snap = false);
    void setClearHistorySheetOpen(bool open, bool snap = false);
    void openHistoryPage();
    void selectTab(int index);
    void navigateActiveTab(const std::string& urlOrQuery, const std::string& titleHint = "");
    lg::BrowserToolbar& toolbar() { return bar_; }

    BrowserSettingsStore& settingsStore() { return settingsStore_; }
    PrivacyEngine& privacyEngine() { return privacyEngine_; }
    HistoryStore& historyStore() { return historyStore_; }
    BookmarksStore& bookmarksStore() { return bookmarksStore_; }
    ExtensionRegistryStore& extensionStore() { return extensionStore_; }
    DownloadsStore& downloadsStore() { return downloadsStore_; }
    const std::vector<lg::SidebarItem>& sidebarItems() const { return sidebarItems_; }
    void syncDownloadsToUi();
    void syncStoresToUi();

    bool hasActiveWebFrame() const;
    bool isActiveWebLoading() const;
    int activeWebFrameWidth() const;
    int activeWebFrameHeight() const;
    float activeWebFrameStdDev() const;
    bool sampleActiveWebHeadingContrast(float& meanLum, float& maxLum, float& minLum) const;
    int activeExtensionPopoverIdx() const { return activeExtensionPopoverIdx_; }
    bool hasExtensionPopupFrame() const { return static_cast<bool>(extensionPopupFrame_); }
    bool isExtensionPopupLoading() const { return extensionPopupLoading_; }
    std::string activeExtensionPopupName() const;
    void executeActiveTabJs(const std::string& js);
    void startDownloadOnActiveTab(const std::string& url);
    std::vector<std::string> settingsWebsiteHosts() const;
    const InstalledExtension* toolbarExtensionForSlot(int slot) const;
    void setExtensionPopoverIdx(int idx);
    int settingsTab() const { return settingsTab_; }
    void setSettingsTab(int tab) { settingsTab_ = std::clamp(tab, 0, 5); }
    lg::Rect settingsSheetFrame() const { return settingsSheet_.frame(); }
    bool isSettingsSheetOpen() const { return settingsSheet_.isOpen(); }
    bool isClearHistorySheetOpen() const { return clearHistorySheet_.isOpen(); }
    bool isFindBarOpen() const { return findBarOpen_; }
    bool isSidebarOpen() const { return sidebarOpen_; }
    bool isTabOverviewOpen() const { return tabOverviewOpen_; }
    bool isPrivateMode() const { return privateMode_; }
    int zoomPercent() const { return zoomPercent_; }
    const std::string& bookmarkSearchQuery() const { return bookmarkSearchEdit_.text; }
    const std::string& historySearchQuery() const { return historySearchEdit_.text; }
    const std::string& findBarQuery() const { return findBarEdit_.text; }

    // Tab reorder, pinning, muting, audio indicator, fullscreen, PDF, context menu, JS & file dialogs
    void closeTab(int idx);
    bool reopenLastClosedTab();
    int duplicateTab(int idx);
    bool moveTabToGroup(int tabIdx, int targetGroupIdx);
    void openShareMenu();
    void triggerShareMenuAction(int actionId);
    bool isShareMenuOpen() const { return shareMenu_.isOpen(); }
    const std::string& lastSharedUrl() const { return lastSharedUrl_; }
    void copyActiveUrl();
    void restoreZoomForActiveTab();
    void applyZoomToActiveTab(int percent);
    void findNext(bool forward);
    bool toggleReaderMode();
    bool isReaderModeActive() const;
    int contentBlockerHitsForHost(const std::string& host) const;
    void finishDistractionControl(bool commit);

    void reorderTab(int from, int to);
    void togglePinTab(int idx);
    void toggleMuteTab(int idx);
    bool isTabMuted(int idx) const;
    void setTabAudioPlaying(int idx, bool playing);
    bool isTabAudioPlaying(int idx) const;
    bool isWebFullscreen() const { return webFullscreen_; }
    void setWebFullscreen(bool fs);
    void saveActivePageAsPdf(const std::string& path = "",
                             std::function<void(const std::string&, bool)> onDone = {});
    bool isWebContextMenuOpen() const { return webContextMenu_.isOpen(); }
    const WebContextMenuParams& lastWebContextMenuParams() const { return webContextParams_; }
    void triggerWebContextMenuAction(int actionId);
    bool isJsDialogOpen() const { return jsDialogSheet_.isOpen(); }
    const WebJsDialogRequest& activeJsDialog() const { return jsDialogReq_; }
    void answerJsDialog(bool ok, const std::string& promptInput = "");
    bool isFileDialogOpen() const { return fileDialogSheet_.isOpen(); }
    const WebFileDialogRequest& activeFileDialog() const { return fileDialogReq_; }
    void answerFileDialog(const std::vector<std::string>& paths);

    // Extension detail selection & layout audit
    void setSettingsSelectedExtIdx(int idx);
    int settingsSelectedExtIdx() const { return settingsSelectedExtIdx_; }
    struct ExtDetailMetrics {
        int descLines = 0;
        float descBottomY = 0.0f;
        float privRowY = 0.0f;
        float permBottomY = 0.0f;
        float openPopupTopY = 0.0f;
    };
    ExtDetailMetrics measureExtensionDetailLayout(int extIdx) const;

    // Real DevTools inspector tab, Reading List persistence, Tab Groups switching & persistence
    bool openDevToolsForActiveTab(int inspectX = 0, int inspectY = 0);
    void addToReadingList(const std::string& title, const std::string& url);
    bool removeFromReadingList(const std::string& url);
    size_t readingListCount() const { return readingList_.size(); }
    TabGroupStore& tabGroupStore() { return tabGroupStore_; }
    int activeTabGroupIndex() const { return tabGroupStore_.activeIndex(); }
    int createTabGroup(const std::string& name);
    bool switchTabGroup(int groupIdx);
    bool deleteTabGroup(int groupIdx);

private:
    // Functional stores
    BrowserSettingsStore settingsStore_{};
    PrivacyEngine privacyEngine_{};
    HistoryStore historyStore_{};
    BookmarksStore bookmarksStore_{};
    DistractionControlStore distractionStore_{};
    ExtensionRegistryStore extensionStore_{};
    NotifyMeStore notifyMeStore_{};
    TabGroupStore tabGroupStore_{};
    DownloadsStore downloadsStore_{};
    bool primaryWindow_ = false;
    bool privateMode_ = false;

    lg::WindowConfig windowCfg_{};
    lg::SidebarConfig sidebarCfg_{};
    std::vector<lg::SidebarItem> sidebarItems_;
    lg::SidebarLayout sidebarLayout_{};
    float sidebarScroll_ = 0;
    SidebarMode lastSidebarMode_ = SidebarMode::Tabs;
    uint64_t sidebarMiddleDown_ = 0;
    int sidebarSelectedIdx_ = -1;
    lg::ScrollView startScroll_{};
    lg::ScrollView historyScroll_{};
    lg::ModalSheet privacySheet_{};
    lg::ModalSheet settingsSheet_{};
    lg::ModalSheet clearHistorySheet_{};
    lg::ModalSheet jsDialogSheet_{};
    lg::ModalSheet fileDialogSheet_{};
    lg::ContextMenu webContextMenu_{};
    lg::ContextMenu shareMenu_{};
    std::string lastSharedUrl_;
    WebContextMenuParams webContextParams_{};
    WebJsDialogRequest jsDialogReq_{};
    int jsDialogTabIdx_ = -1;
    lg::TextEditState jsDialogEdit_{};
    bool jsDialogInputFocused_ = false;
    WebFileDialogRequest fileDialogReq_{};
    int fileDialogTabIdx_ = -1;
    lg::TextEditState fileDialogEdit_{};
    bool fileDialogInputFocused_ = false;
    bool webFullscreen_ = false;
    uint64_t nextTabSlotId_ = 1;
    std::unordered_map<std::string, lg::Image> images_;
    void buildSidebarModel(const lg::ElementContext& ctx, lg::Renderer& renderer);
    lg::BrowserToolbar bar_;
    lg::Renderer* rendererRef_ = nullptr;

    float vpW_ = Metrics::kWindowDefaultW;
    float vpH_ = Metrics::kWindowDefaultH;
    float time_ = 0.0f;
    float scrollY_ = 0.0f;
    lg::Vec2 mouse_{0.0f, 0.0f};
    bool pointerDown_ = false;

    // Theme
    bool darkMode_ = false;
    TimedFloat darkMix_{};

    // Sidebar (0.35s critically damped spring, omega=20.5)
    bool sidebarOpen_ = false;
    SidebarMode sidebarMode_ = SidebarMode::Tabs;
    float sidebarProgress_ = 0.0f;
    float sidebarAnimStart_ = 0.0f;
    float sidebarAnimTarget_ = 0.0f;
    float sidebarAnimElapsed_ = 0.35f;

    // Tab Overview 120Hz GPU-camera zoom (0.165s open / 0.180s close, kExp=3.8)
    bool tabOverviewOpen_ = false;
    bool overviewAnimating_ = false;
    float overviewElapsed_ = 1.0f;
    float overviewDuration_ = 0.165f;
    float overviewKStart_ = 1.0f;
    float overviewKTarget_ = 1.0f;
    float overviewKCur_ = 1.0f;
    float overviewFullK_ = 1.0f;
    float overviewCardProgress_ = 0.0f;
    lg::Rect overviewAnchorDoc_{};
    lg::Rect overviewStartRect_{};
    lg::Rect overviewTargetRect_{};
    lg::Rect overviewZoomRect_{};
    lg::TextEditState overviewSearchEdit_{};
    bool overviewSearchFocused_ = false;
    lg::Spring1D overviewSearchFocusAnim_{0.0f, 0.22f, 0.85f};
    lg::Rect overviewClearBtnRect_{};

    // Find-on-Page Bar
    bool findBarOpen_ = false;
    bool findBarHiding_ = false;
    float findBarElapsed_ = 1.0f;
    float findBarSlideY_ = -Metrics::kFindBarH;
    float findBarAlpha_ = 0.0f;
    lg::TextEditState findBarEdit_{};
    lg::TextEditState bookmarkSearchEdit_{};
    bool bookmarkSearchFocused_ = false;
    lg::Rect bookmarkSearchRect_{};
    lg::Rect bookmarkTopicRects_[2]{};
    lg::Rect bookmarkRecentRects_[2]{};
    std::string bookmarkTopicUrls_[2]{};
    std::string bookmarkTopicTitles_[2]{};
    std::string bookmarkRecentUrls_[2]{};
    std::string bookmarkRecentTitles_[2]{};
    std::vector<std::pair<int, lg::Rect>> sidebarCloseBtnRects_;
    lg::Rect sidebarBackBtnRect_{};
    lg::Rect sidebarMoreBtnRect_{};
    lg::ContextMenu sidebarMenu_{};
    lg::PopUpButton wsZoomPopup_{};
    lg::PopUpButton settingsSearchPopup_{};
    lg::PopUpButton settingsNewWinPopup_{};
    lg::PopUpButton settingsNewTabPopup_{};
    lg::PopUpButton settingsDownloadsPopup_{};
    lg::TextEditState settingsHomepageEdit_{};
    bool settingsHomepageFocused_ = false;
    int activeExtensionPopoverIdx_ = -1;
    std::unique_ptr<WebTab> extensionPopupTab_;
    lg::Image extensionPopupFrame_;
    std::string extensionPopupUrl_;
    lg::Spring1D extensionPopoverAnim_{0.0f, 0.27f, 0.56f};
    bool startShowAll_ = false;
    int privacyTabMode_ = 0; // 0 = Websites, 1 = Trackers
    bool findBarFocused_ = false;
    lg::Spring1D findBarFocusAnim_{0.0f, 0.22f, 0.85f};
    lg::Rect findBarClearBtnRect_{};

    // History Page & Clear History Sheet
    lg::TextEditState historySearchEdit_{};
    bool historySearchFocused_ = false;
    lg::Rect historySearchRect_{};
    lg::Rect historyClearBtnRect_{};
    std::vector<std::pair<std::string, lg::Rect>> historyRowRects_;
    std::vector<std::pair<std::string, lg::Rect>> historyDeleteRects_;
    bool clearHistorySheetOpen_ = false;
    int clearHistoryRangeIdx_ = 3; // 0=LastHour, 1=Today, 2=TodayAndYesterday, 3=AllHistory

    // Settings Sheet (6 tabs: General, Search, Privacy, Websites, Extensions, Advanced)
    bool settingsSheetOpen_ = false;
    int settingsTab_ = 0;
    int settingsWebsiteCatIdx_ = 0;
    int settingsSelectedExtIdx_ = 0;
    bool extensionPopupLoading_ = false;

    // Popovers & Sheets on top of BrowserToolbar
    bool editPopoverOpen_ = false;
    bool privacySheetOpen_ = false;
    bool websiteSettingsOpen_ = false;
    lg::Spring1D editPopoverAnim_{0.0f, 0.27f, 0.56f};
    lg::Spring1D privacySheetAnim_{0.0f, 0.28f, 0.72f};
    lg::Spring1D websiteSettingsAnim_{0.0f, 0.27f, 0.56f};

    // Start Page section toggles & wallpaper
    bool showFavorites_ = true;
    bool showRecentlyViewed_ = true;
    bool showPrivacyReport_ = true;
    bool choosingWallpaper_ = false;
    bool showBackgroundImg_ = false;
    int selectedWallpaperIdx_ = 0;
    bool addressPopoverShowAll_ = false;
    TimedFloat addressPopoverExpand_{};

    // Website Settings & Zoom state
    int zoomPercent_ = 100;
    bool wsContentBlockers_ = true;
    bool wsReaderAuto_ = false;
    bool wsAllowPopups_ = false;

    // Per-tab navigation history & live CEF OSR web tabs (parallel to bar_.tabs)
    std::vector<TabHistory> histories_;
    std::vector<WebTabSlot> webTabs_;
    std::mutex pendingNewTabMu_;
    std::vector<std::pair<uint64_t, std::string>> pendingNewTabUrls_;
    std::unordered_map<uint32_t, int> cefDownloadIdx_;

    // Content datasets
    std::vector<FavoriteSite> favorites_;
    std::vector<RecentVisit> recents_;
    std::vector<ReadingItem> readingList_;
    std::vector<BookmarkEntry> bookmarks_;
    std::vector<WallpaperEntry> wallpapers_;
    bool assetsLoaded_ = false;

    // Helpers
    void refreshExtensionButtons();
    void setupToolbar();
    void ensureAssetsLoaded(lg::Renderer& renderer);
    void syncNavState();
    void syncHistoriesSize();
    void syncWebTabsSize();
    bool reopenClosedTab(int index);
    int findTabIndexBySlotId(uint64_t slotId) const;
    void updateTabAudioIndicator(int idx);
    void openWebContextMenu(const WebContextMenuParams& params);
    void ensureWebTabFor(int index, const std::string& url);
    lg::ToolbarArtwork makeDomainArtwork(const std::string& domain);
    static std::string extractDomain(const std::string& url);
    bool activeTabIsStartPage() const;
    bool activeTabIsHistoryPage() const;

    float currentSidebarProgress() const;
    float currentSidebarVisibleW() const;
    lg::Rect contentBounds() const;
    lg::Rect startPageEditButtonRect() const;
    lg::Rect editPopoverBoxRect() const;
    lg::Rect websiteSettingsBoxRect() const;
    lg::Rect overviewSearchRect() const;
    lg::Rect findBarRect() const;
    float privacyCardTop() const;
    lg::Rect privacyShowMoreRect() const;

    struct OverviewGridLayout {
        int cols = 4;
        float startX = 0.0f;
        float topY = 0.0f;
        float cardW = 300.0f;
        float cardH = 220.0f;
        float colGap = 20.0f;
        float rowGap = 45.0f;
        lg::Rect cardRect(int idx) const {
            int r = idx / cols;
            int c = idx % cols;
            return {startX + c * (cardW + colGap), topY + r * (cardH + rowGap), cardW, cardH};
        }
    };
    OverviewGridLayout computeOverviewGrid(const lg::Rect& cb) const;

    void dismissPopovers();
    void drawDomainIcon(const lg::ElementContext& ctx, lg::DrawList& out, lg::Renderer& renderer,
                        const std::string& domain, const std::string& fallbackLabel, uint32_t brandHex,
                        const lg::Rect& r, float radius, int tier = 1, lg::Vec4 clip = {},
                        float alpha = 1.0f, bool castShadow = false);
    void drawBackdrop(const lg::ElementContext& ctx, lg::DrawList& out, lg::Renderer& renderer);
    void drawStartPage(const lg::ElementContext& ctx, lg::DrawList& out, lg::Renderer& renderer, const lg::ThemeColors& tc);
    void drawHistoryPage(const lg::ElementContext& ctx, lg::DrawList& out, lg::Renderer& renderer, const lg::ThemeColors& tc);
    void drawWebView(const lg::ElementContext& ctx, lg::DrawList& out, const lg::ThemeColors& tc);
    void drawSidebar(const lg::ElementContext& ctx, lg::DrawList& out, lg::Renderer& renderer, const lg::ThemeColors& tc);
    void drawTabOverview(const lg::ElementContext& ctx, lg::DrawList& out, lg::Renderer& renderer, const lg::ThemeColors& tc);
    void drawFindBar(const lg::ElementContext& ctx, lg::DrawList& out, lg::Renderer& renderer, const lg::ThemeColors& tc);
    void drawWebsiteSettingsPopover(const lg::ElementContext& ctx, lg::DrawList& out, const lg::ThemeColors& tc);
    void drawStartPageEditPopover(const lg::ElementContext& ctx, lg::DrawList& out, lg::Renderer& renderer, const lg::ThemeColors& tc);
    void drawPrivacyReportSheet(const lg::ElementContext& ctx, lg::DrawList& out, const lg::ThemeColors& tc);
    void drawSettingsSheet(const lg::ElementContext& ctx, lg::DrawList& out, const lg::ThemeColors& tc);
    void drawClearHistorySheet(const lg::ElementContext& ctx, lg::DrawList& out, const lg::ThemeColors& tc);
    void drawJsDialogSheet(const lg::ElementContext& ctx, lg::DrawList& out, const lg::ThemeColors& tc);
    void drawFileDialogSheet(const lg::ElementContext& ctx, lg::DrawList& out, const lg::ThemeColors& tc);
    void drawExtensionPopover(const lg::ElementContext& ctx, lg::DrawList& out, const lg::ThemeColors& tc);
    lg::Rect extensionPopoverBoxRect() const;
    void drawAddressPanelContent(const lg::ElementContext& ctx, lg::DrawList& out, lg::Rect box);
    void handleAddressPanelInput(const lg::InputEvent& ev, lg::Rect box);
};

} // namespace safarium
