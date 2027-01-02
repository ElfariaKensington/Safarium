#pragma once
#include "glass_button_style.hpp"
#include "favorite_jiggle.hpp"
#include <span>

#include "browser_settings.hpp"
#include "app_link.hpp"
#include "site_permission.hpp"
#include "browser_toolbar.hpp"
#include "site_favicon.hpp"
#include "sticky_scroll_opt.hpp"
#include "overlay_chrome.hpp"
#include "default_toolbar_reflection.hpp"
#include "separate_strip.hpp"
#include "vertical_rail.hpp"
#include "browsing_stores.hpp"
#include "bookmark_import.hpp"
#include "bookmark_sidebar.hpp"
#include "privacy_engine.hpp"
#include "page_failure.hpp"
#include "notify_page.hpp"
#include "notify_panel.hpp"
#include "notify_banner.hpp"
#include "site_data_cef.hpp"
#include "distraction_dust.hpp"
#include "fullscreen_controller.hpp"
#include "fullscreen_zoom.hpp"
#include "pip_controller.hpp"
#include "page_translate.hpp"
#include "page_pinch.hpp"
#include "described_extension.hpp"
#include "ai_settings.hpp"
#include "profile_store.hpp"
#include "profiles_settings.hpp"
#include "settings_ui_state.hpp"
#include "sheet_actions.hpp"
#include "ai_gate.hpp"
#include "elastic_scroll.hpp"
#include "wheel_glide.hpp"
#include "pull_refresh.hpp"
#include "swipe_navigation.hpp"
#include "toolbar_customization.hpp"
#include "customize_sheet.hpp"
#include "touch_fetch.hpp"
#include "safarium_metrics.hpp"
#include "download_flight.hpp"
#include "web_engine.hpp"
#ifdef __APPLE__
#include "cef_surface_mac.hpp"
#endif
#include "tab_thumbnail_cache.hpp"
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifdef SAFARIUM_HEADLESS_TESTS
#include "../tests/headless_platform.hpp"
#endif

namespace safarium {

class ExtensionImportJob;
class LocalExtensionInstall;

struct FavoriteSite {
    std::string title;
    std::string line2;
    std::string domain;
    std::string url;
    uint32_t brandColor = 0x007AFF;
    std::string monogram;
    std::string description;
    std::string fullTitle() const { return line2.empty() ? title : title + " " + line2; }
};

struct RecentVisit {
    struct Page {
        std::string title;
        std::string url;
        uint64_t slotId = 0;
        std::string timeAgo;
    };
    std::string url;
    std::string domain;
    std::string title;
    std::string timeAgo;
    uint32_t brandColor = 0x007AFF;
    std::vector<Page> pages;
};

struct ReadingItem {
    std::string title;
    std::string domain;
    std::string summary;
    uint32_t brandColor = 0x007AFF;
    std::string description;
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
    std::vector<std::string> restoredBack;
    std::vector<std::string> restoredForward;
    HistoryPreviewKeys previews;
};

struct WebTabSlot {
    struct NavigationEntry { int id; std::string url, title; };
    uint64_t slotId = 0, openerId = 0;
    std::unique_ptr<WebTab> tab;
    lg::Image frame;
    lg::Image thumbnail;
    std::string persistedThumbnailUrl;
    uint64_t thumbnailPaintRev = 0;
    uint64_t departingPaintRev = 0;
    bool thumbnailStale = false;
    PageViewport viewport;
    safarium::OverlayChromeKeeper overlayChrome;
    bool pinchMetricsPending = false;
    lg::Vec4 pageBackground{};
    bool hasDomFixedHeader = false;
    lg::Vec4 domFixedHeaderColor{};
    bool domFixedOverlay = false;
    bool hasFullWidthOpaqueStickyHeader = false;
    bool extendsTopColor = false;
    bool stickyHeaderSettled = false;
    std::chrono::steady_clock::time_point pendingSettleSnapshotAt{};
    bool hasDomEdgeColor = false;
    lg::Vec4 domEdgeColor{};
    bool darkPage = false;
    std::optional<bool> toolbarDark;
    float viewportScale = 1, scrollX = 0, maxScrollX = -1;
    int entryId = 0, backEntryId = 0, forwardEntryId = 0;
    std::vector<NavigationEntry> navigationEntries;
    int navigationIndex = -1, minLiveNavigationIndex = 0;
    uint64_t navigationRevision = 0, metricsRequest = 0;
    bool metricsRequestInFlight = false;
    bool pendingRestoredNavigation = false, pendingLiveHistoryStep = false;
    std::string pendingNavFromUrl, pendingNavFromTitle;
    lg::ToolbarArtwork pendingNavFromFavicon;
    std::string pendingNavForwardUrl;
    std::string stoppedWhileLoadingUrl;
    PageFailureState failure;
    PagePrivacy navigationPrivacy;
    std::string url, pageTitle;
    std::string privateExtensionHostId;
    SiteFavicon pageIcon;
    double lastActive = notificationTime();
    bool isLoading = false;
    float estimatedProgress = 1.f;
    bool canGoBack = false;
    bool canGoForward = false;
    bool openedFromLink = false;
    bool awaitingLinkCommit = false;
    bool muted = false;
    bool audible = false;
    bool hasPlayableVideo = false;
    bool translateAvailable = false;
    bool translateCheckInFlight = false;
    bool translateBusy = false;
    std::string detectedPageLang;
    std::string translatedTargetLang;
    uint64_t translateGeneration = 0;
    int translateBatchesSent = 0;
    double bgSnapshotDueAt = 0.0;
    double bgSnapshotRetryAt = 0.0;
    int bgSnapshotRetries = 0;
    bool bgSnapshotRequested = false;
    int findActive = 0;
    int findTotal = 0;
    int lastResizeW = 0, lastResizeH = 0;
    float lastResizeScale = 0.f;
    std::shared_ptr<class ReaderSession> reader;
    bool readerMode = false;
    bool readerDocumentLoaded = false;
    bool readerAvailable = false;
    bool readerCheckInFlight = false;
    bool readerRechecked = false;
    uint64_t readerCheckRequest = 0;
    double readerRecheckAt = 0.0;
    bool devToolsOpen = false;
    DevToolsDock devToolsDock = DevToolsDock::Bottom;
    float devToolsWidth = 420.f, devToolsHeight = 320.f;
    lg::CursorShape cursorShape = lg::CursorShape::Arrow;
    std::string pickerHost;
    std::vector<std::string> pendingSelectors;
    enum class ShellCover { none, start, history };
    ShellCover shellCover = ShellCover::none;
    bool navigationReady = false;
    bool historyHold = false;
    float nativeRevealUntil = 0.f;
    lg::Image reloadHoldFrame;
    std::optional<std::chrono::steady_clock::time_point> pendingCoverCapture;
    float reloadHoldStartedAt = 0.f;
    float reloadHoldNextCapture = 0.f;
    uint64_t reloadHoldStartNavRev = 0;
    uint64_t reloadHoldCommitPaintRev = 0;
    bool reloadHold = false;
    bool reloadHoldCommitted = false;
    bool releaseReloadOnScroll = false;
    struct RefreshCover {
        lg::Vec4 background{};
        lg::Vec4 titleBar{};
        bool video = false;
        struct Body {
            float detail = 0;
            float contrast = 0;
        } previous;
        std::optional<float> firstValidPaint;
    };
    std::optional<RefreshCover> refreshCover;
    float coverLifetime() const { return refreshCover ? 3.5f : 2.f; }
};

#ifdef __APPLE__
struct MacLookUpHit;
#endif
enum class SidebarMode {
    Tabs,
    Bookmarks,
    TopicsFolder,
    RecentlySavedFolder,
    FavoritesFolder,
    TabGroupFavoritesFolder,
    ReadingList
};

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

struct RecentlyClosedEntry {
    enum class Kind { Tab, Window, TabGroup };
    Kind kind = Kind::Tab;
    std::string groupName;
    std::vector<ClosedTab> tabs;
    int selectedIdx = 0;
};

// Windows within one running browser share the same in-memory saved pages and preferences.
class SafariumApp;
#ifdef __APPLE__
struct MacWindowPlacement;
struct MacWindowOcclusion;
#endif
class MenuDismissal;
class WelcomeScreen;
struct BrowserProfile {
    std::function<decltype(resolveAppLink)> appLinkResolver = resolveAppLink;
    std::weak_ptr<SafariumApp> settingsWindow, privacyReportWindow;
    std::string settingsCurrentPage;
    std::vector<std::string> settingsOpenHosts;
    BrowserProfile() {
        privacy.load();
        thumbnailCache.setCacheDirectory(BrowserSettingsStore::iconCacheDir() + "/TabThumbnails");
    }
    TabThumbnailCache thumbnailCache{{}, 24, 120};
    BrowserSettingsStore settings;
    PrivacyEngine privacy;
    ExtensionRegistryStore extensions;
    AIProviderStore aiProviders;
    std::shared_ptr<AIGate> aiGate=std::make_shared<AIGate>();
    bool aiGateSessionLocked=false, aiGateSleeping=false;
    ToolbarCustomizationStore toolbar, privateToolbar{true};
    uint64_t extensionsRevision = 0;
    std::unordered_set<std::string> pendingExtensionChanges;
    std::shared_ptr<LocalExtensionInstall> localExtensionInstall;
    std::string extensionManagementError;
    bool webSettingsApplied = false;
    bool wallpapersLoaded = false;
    std::vector<WallpaperEntry> wallpapers;
    std::unordered_map<std::string, lg::Image> sharedImages;
    std::unordered_map<std::string, SiteFavicon> favicons;
    std::unordered_set<std::string> sharedMissingImages;
    std::unordered_map<std::string, TouchArtwork> sharedTouchArtwork;
    std::unordered_set<std::string> sharedMissingTouchArtwork;
    NotifyService notifications;
    bool nativeLifecycle = false;
    bool terminating = false;
    std::vector<SafariumApp*> browserWindows;
    SafariumApp* activeBrowserWindow = nullptr;
    SafariumApp* activeKeyWindow = nullptr;
    HistoryStore history;
    SuggestionUsageStore suggestionUsage;
    BookmarksStore bookmarks;
    DistractionControlStore distractionControl;
    TabGroupStore tabGroups;
    DownloadsStore downloads;
    ProfileStore profiles;
    struct ProfileRuntime {
        HistoryStore history;
        SuggestionUsageStore suggestionUsage;
        std::vector<RecentlyClosedEntry> recentlyClosedEntries;
        TabGroupStore tabGroups;
        DistractionControlStore distractionControl;
        TabThumbnailCache thumbnailCache;
        explicit ProfileRuntime(const std::string& dir)
            : history(dir), suggestionUsage(dir), tabGroups(dir), distractionControl(dir),
              thumbnailCache(dir + "/Cache/TabThumbnails", 24, 120) {}
    };
    std::unordered_map<std::string, std::shared_ptr<ProfileRuntime>> profileRuntimes;
    ProfileRuntime* secondaryProfileRuntime(const std::string& id) {
        if (id.empty() || id == ProfileStore::kPersonalId) return nullptr;
        auto& slot = profileRuntimes[id];
        if (!slot) slot = std::make_shared<ProfileRuntime>(profiles.dataDirectoryFor(id));
        return slot.get();
    }
    std::vector<RecentlyClosedEntry> recentlyClosedEntries;
    uint64_t savedPagesRevision = 0;
};

#ifdef SAFARIUM_HEADLESS_TESTS
using BrowserPlatform = test::HeadlessPlatform;
#else
using BrowserPlatform = lg::PlatformApp;
#endif

class SafariumApp final : public BrowserPlatform {
public:
    explicit SafariumApp(bool privateMode = false, std::shared_ptr<BrowserProfile> profile = {},
                         const std::string& profileId = ProfileStore::kPersonalId);
    ~SafariumApp() override;
    void closeWebTabs(bool stopNotifications = true);
    void onWindowClosed() override;
    lg::AppLifecycleConfig configureNativeApplication();

    const lg::WindowConfig& windowConfig() const override { return windowCfg_; }
    void setViewport(float widthPt, float heightPt) override;
    void setWindowActionCallback(std::function<void(int)> cb) override;
    void onSystemPreferencesChanged(const lg::SystemPreferences& preferences) override;
    void onSystemSessionEvent(lg::SystemSessionEvent event) override;
    void onWindowFullscreenChanged(bool fullscreen) override;
    uint32_t onDragEntered(const lg::DragEvent& ev, const lg::DragData& data) override;
    uint32_t onDragUpdated(const lg::DragEvent& ev, const lg::DragData& data) override;
    void onDragExited() override;
    bool onDragPerformed(const lg::DragEvent& ev, const lg::DragData& data) override;
    void onInput(const lg::InputEvent& ev) override;
    void tick(float dt) override;
    void buildDrawList(lg::DrawList& out, lg::Renderer& renderer) override;
    void wakeDisplay();
    void updateDisplayIdleState();
    bool isEmptyTitlebar(float x, float y) const override;
    bool isMaximizeButton(float x, float y) const override;

    void beginWelcome(bool firstLaunch);
    void openInitialTabs(bool restore, std::string sourcePage = {});
    void openExternalURLs(const std::vector<std::string>& urls);
    void openDefaultPage(const std::string& choice, const std::string& sourcePage = {});
    static std::string safariumHomeDir();
    bool loadTabGroup(int groupIdx, bool saveOutgoingThumbnails = true);
    bool saveSession();
    bool hasTabThumbnail(int index) const { return static_cast<bool>(tabThumbnailImage(index)); }
    void clearThumbnailMemoryCache() { activeThumbnailCache().clearMemory(); }
    void setDarkMode(bool dark, bool snap = false);
    void setDefaultBrowserForTesting(bool isDefault) { defaultBrowser_ = isDefault; }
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
    void navigateActiveTab(const std::string& urlOrQuery, const std::string& titleHint = "", bool fromLink = false);
    BrowserToolbar& toolbar() { return bar_; }

    BrowserSettingsStore& settingsStore() { return settingsStore_; }
    PrivacyEngine& privacyEngine() { return privacyEngine_; }
    HistoryStore& historyStore() { return activeHistoryStore(); }
    BookmarksStore& bookmarksStore() { return bookmarksStore_; }
    ExtensionRegistryStore& extensionStore() { return extensionStore_; }
    AIProviderStore& aiProviderStore() { return profile_->aiProviders; }
    DownloadsStore& downloadsStore() { return downloadsStore_; }
    const std::vector<lg::SidebarItem>& sidebarItems() const { return sidebarItems_; }
    void syncDownloadsToUi();
    void syncStoresToUi();

    bool hasActiveWebFrame() const;
    bool activeTabHasNativeChildView() const {
        return bar_.selected >= 0 && bar_.selected < int(webTabs_.size()) &&
               webTabs_[bar_.selected].tab && webTabs_[bar_.selected].tab->hasNativeChildView();
    }
    void setNativeWindowHandleForTesting(uintptr_t h) { tabWindowHandle_ = h; }
    uintptr_t nativeWindowHandleForTesting() const { return tabWindowHandle_; }
#if defined(SAFARIUM_HEADLESS_TESTS) || defined(SAFARIUM_DESKTOP_TESTS)
    const WebTabSlot& activeWebSlotForTesting() const { return webTabs_.at(bar_.selected); }
    lg::Rect webBoundsForTesting() const { return webBounds(); }
#endif
#ifdef SAFARIUM_HEADLESS_TESTS
    NotifyService& notificationsForTesting() { return profile_->notifications; }
    void transferTabForTesting(int index, SafariumApp& target, int at) {
        transferTabToWindow(index, target, at, {});
    }
    void openRecentPagesInGroupForTesting(std::vector<RecentVisit::Page> pages, int group) {
        RecentDetailState detail;
        detail.pages = std::move(pages);
        openRecentDetailInTabGroup(detail, group, false);
    }
    void openDescribedDraftForTesting(DescribedExtensionDraft draft, std::string id = "test-described") {
        openDescribedDraft(std::move(draft), std::move(id), false);
    }
#ifdef __APPLE__
    void prepareMacForceLookUpAtPointForTesting(float winX, float winY, std::function<void(MacLookUpHit)> done) {
        prepareMacForceLookUpAtPoint(winX, winY, std::move(done));
    }
#endif
#endif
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
    void setSettingsTab(int tab);
    const std::string& activeProfileId() const { return activeProfileId_; }
    void setActiveProfile(const std::string& profileId);
    bool deleteProfile(std::string profileId);
    void openProfileWindow(const std::string& profileId);
    void syncProfileToolbarBadge();
    HistoryStore& activeHistoryStore();
    const HistoryStore& activeHistoryStore() const;
    TabGroupStore& activeTabGroupStore() const;
    DistractionControlStore& activeDistractionStore();
    lg::Rect settingsSheetFrame() const { return settingsSurfaceRect(); }
    bool isSettingsSheetOpen() const { return settingsSheet_.isOpen(); }
    bool isClearHistorySheetOpen() const { return clearHistorySheet_.isOpen(); }
    bool isFindBarOpen() const { return findBarOpen_; }
    bool isSidebarOpen() const { return sidebarOpen_; }
    bool isTabOverviewOpen() const { return tabOverviewOpen_; }
    bool isPrivateMode() const { return privateMode_; }
    bool isPrivateWindowLocked() const { return privateLocked_; }
    bool hasActiveFullscreenVideoSession() const;
    bool isTabInDedicatedFullscreen(uint64_t slotId) const;
    void syncWindowTitle();
    int zoomPercent() const { return zoomPercent_; }
    const std::string& bookmarkSearchQuery() const { return bookmarkSearchEdit_.text; }
    const std::string& historySearchQuery() const { return historySearchEdit_.text; }
    const std::string& findBarQuery() const { return findBarEdit_.text; }

    // Tab reorder, pinning, muting, audio indicator, fullscreen, PDF, context menu, JS & file dialogs
    void closeTab(int idx);
    bool reopenLastClosedTab();
    void clearRecentlyClosed();
    const std::shared_ptr<BrowserProfile>& browserProfile() const { return profile_; }
    static bool reopenProfileClosedEntry(const std::shared_ptr<BrowserProfile>& profile,
                                         int entryIndex,
                                         int subTabIndex = -1,
                                         SafariumApp* preferredTarget = nullptr);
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
    bool isReaderModeAvailable() const;
    std::string effectiveReaderTheme() const;
    const std::string& readerFont() const { return readerFont_; }
    void setReaderTheme(const std::string& theme);
    void setReaderFont(const std::string& font);
    void refreshReaderAvailability(int idx, bool allowAutoEnter = false);
    void resetReaderState(int idx);
    int contentBlockerHitsForHost(const std::string& host) const;
    void finishDistractionControl(bool commit);
    void finishDistractionControlForTab(int index, bool commit);
    void syncDistractionControls();

    void reorderTab(int from, int to);
    void togglePinTab(int idx);
    void toggleMuteTab(int idx);
    bool isTabMuted(int idx) const;
    void openBackgroundTab(const std::string& url, bool fromLink = true) {
        syncWebTabsSize();
        if (bar_.selected >= 0 && bar_.selected < int(webTabs_.size()))
            openLinkInTab(webTabs_[bar_.selected].slotId, url, false, fromLink);
    }
    void setTabAudioPlaying(int idx, bool playing);
    bool isTabAudioPlaying(int idx) const;
    bool isWebFullscreen() const { return webFullscreen_; }
    void setWebFullscreen(bool fs);
    void saveActivePageAsPdf(const std::string& path = "",
                             std::function<void(const std::string&, bool)> onDone = {});
    bool isWebContextMenuOpen() const { return webContextMenu_.isOpen(); }
    const WebContextMenuParams& lastWebContextMenuParams() const { return webContextParams_; }
    void triggerWebContextMenuAction(int actionId);
    bool isJsDialogOpen() const { return jsAlert_.isOpen(); }
    bool isPermissionDialogOpen() const { return activePermission_.has_value(); }
    bool hasActiveGlassOverlay() const;
    const WebJsDialogRequest& activeJsDialog() const { return jsDialogReq_; }
    void answerJsDialog(bool ok, const std::string& promptInput = "");
    bool isFileDialogOpen() const { return nativeFileDialogPending_ || fileDialogSheet_.isOpen(); }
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
    void closeDevToolsForActiveTab();
    bool closeFocusedDevTools();
    bool activeDevToolsReady() const;
    void addToReadingList(const std::string& title, const std::string& url);
    bool removeFromReadingList(const std::string& url);
    size_t readingListCount() const { return readingList_.size(); }
    TabGroupStore& tabGroupStore() { return activeTabGroupStore(); }
    int activeTabGroupIndex() const;
    int createTabGroup(const std::string& name);
    bool switchTabGroup(int groupIdx);
    bool deleteTabGroup(int groupIdx);

private:
    // Functional stores
    std::shared_ptr<BrowserProfile> profile_;
    void registerBrowserWindow();
    void unregisterBrowserWindow();
    uintptr_t ensureOwnTabWindowHandle();
    bool tabWindowHandleOwnedByOther(uintptr_t handle) const;
    uint64_t windowIdentity_ = 0;
    uintptr_t tabWindowHandle_ = 0;
#ifdef __APPLE__
    std::shared_ptr<MacWindowPlacement> windowPlacement_;
    std::shared_ptr<MacWindowOcclusion> windowOcclusion_;
    bool windowOccluded_ = false;
    std::string normalWindowFrame_;
    void trackWindowPlacement();
    void trackWindowOcclusion();
    void setWindowOccluded(bool occluded);
    void savePrimaryFrame() const;
#endif
    bool closeAfterTabDrop_ = false;
    bool singleTabPopupReady_ = false;
    bool singleTabGhosted_ = false;
    SafariumApp* hoveredDropTarget_ = nullptr;
    float singleTabFade_ = 0;
    void syncSingleTabDrag(float dt);
    void syncCrossWindowTabDrag();
    bool blocksContentDrop() const;
    int dropTabAt(lg::Vec2 point) const;
    void navigateTab(int index, const std::string& urlOrQuery, const std::string& titleHint, bool fromLink);
    void clearHoveredDropTarget(bool animateClose = true);
    void restoreSingleTabWindow();
    void dropSingleTab();
    void dropDetachedTab(int index);
    bool canTransferTabTo(const SafariumApp& target) const;
    void reparentTabChildren(uint64_t removed, uint64_t opener);
    SafariumApp* findTabDropTarget(bool pinned, int& outIndex, lg::Vec2& outLocalPoint) const;
    int singleTabDropIndex(lg::Vec2 point, bool pinned) const;
    void setExternalTabDrop(int index, bool pinned, const BrowserTab* ghostTab = nullptr, lg::Vec2 localPointer = {});
    void clearExternalTabDrop(bool animateClose = true);
    lg::Rect externalTabDropSlotRect() const;
    void transferTabToWindow(int index, SafariumApp& target, int targetIndex, lg::Vec2 localDropPoint);
    void installApplicationMenu();
    void refreshMenuAppearance();
    void applyAppAppearance();
    void cancelPullToRefresh();
    lg::Image currentAppIcon();
    void openBookmarkFileDialog(bool importing);
    void openBrowserProfileImport(const std::string& browser);
    BrowserSettingsStore& settingsStore_;
    std::unique_ptr<WelcomeScreen> welcome_;
    int welcomeTrafficPress_ = -1;
    void welcomeInput(const lg::InputEvent& event);
    void finishWelcome(bool apply, bool immediately = false);
    void releaseWelcome();
    lg::Image loadWallpaper(const std::filesystem::path& path) const;
    uint64_t savedPagesRevision_ = 0;
    PrivacyEngine& privacyEngine_;
    BrowserProfile::ProfileRuntime* activeRuntime() const;
    TabThumbnailCache& activeThumbnailCache() const;
    SuggestionUsageStore& activeSuggestionUsage();
    std::vector<RecentlyClosedEntry>& activeClosedEntries();
    BookmarksStore& bookmarksStore_;
    ExtensionRegistryStore& extensionStore_;
    uint64_t extensionsRevision_ = 0;
    uint64_t extensionActionRevision_ = 0;
    bool extensionIconsDirty_ = true;
    void syncExtensionActions();
    CustomizeSheet customizeSheet_;
    std::vector<std::string> toolbarExtIDs_;
    ExtensionToolbarLayout& extensionLayout();
    void setupCustomization();
    void toolbarAction(ToolbarItem);
    void stepZoom(bool zoomIn);
    void printActivePage();
    bool privacyPopoverOpen_ = false;
    lg::Spring1D privacyPopoverAnim_{0.0f, 0.27f, 0.56f};
    lg::Switch protectionSwitch_{};
    lg::GlassShineAnchor protectionShine_;
    lg::Vec2 privacyAnchor_{};
    float privacyScroll_ = 0;
    lg::Rect privacyPopup_{}, privacyPopupHit_{}, privacyTrackerList_{};
    lg::GlassButton privacyReportButton_{}, privacyWebsiteButton_{};
    void drawPrivacyPopover(const lg::ElementContext&, lg::DrawList&, const lg::ThemeColors&);
    bool privacyPopoverInput(const lg::InputEvent&);
    NotifyPanel notifyPanel_;
    std::shared_ptr<NotifyAIRequest> notifyAIRequest_;
    WebsiteDataSheet websiteData_;
    DistractionDustOverlay dust_;
    NotifyBanner notifyBanner_;
    uint64_t notifySlot_ = 0;
    float lastNotifyHeight_ = 0;
    void showNotifyMe();
    void updateNotifications();
    void syncNotifyBanner();
    void configureNotifications();
    lg::Rect notifyBounds() const;
    DownloadsStore& downloadsStore_;
    bool primaryWindow_ = false;
    // Named groups belong to the profile. Each window selects one independently
    // and can return to its own ungrouped tabs.
    std::string selectedGroupId_;
    TabGroupRecord windowDefault_;
    const TabGroupRecord& tabGroupAt(int index) const;
    void insertRestoredTab(int index, const TabGroupTab& tab);
    bool addTabsToGroup(int index, std::span<const TabGroupTab> tabs, bool selectFirstNew);
    TabGroupRecord captureWindowTabs(bool saveThumbnails);
    bool saveCurrentTabGroup(bool saveThumbnails = true);
    void reportStorageFailure(std::string headline);
    void reportTabGroupSaveFailure() { reportStorageFailure("Couldn’t Save Tabs"); }
    void checkpointSession();
    struct SessionCheckpoint {
        std::string profile, group;
        int selected = -1;
        bool primary = false;
        double retryAt = 0;
        struct Tab { uint64_t slot; std::string address; bool pinned; };
        std::vector<Tab> tabs;
    } checkpoint_;
    struct RestoredWindowSession {
        std::string profileId;
        std::string frame;
        TabGroupRecord current;
        TabGroupRecord ungrouped;
    };
    std::vector<RestoredWindowSession> pendingRestoredWindows_;
    bool restoringSecondaryWindows_ = false;
    double retryWindowRestoreAt_ = 0;
    bool saveSecondaryWindowsSession();
    void loadSecondaryWindowsSession();
    void restorePendingSecondaryWindows();
    bool privateMode_ = false;
    bool privateLocked_ = false, privatePasswordMode_ = false;
    bool privateLockFocused_ = true, privateLockPasswordPressed_ = false, privateLockBadgePressed_ = false;
    int privateLockTrafficPress_ = -1;
    uint64_t privateAuthGeneration_ = 0;
    std::optional<double> privateResignTime_;
    lg::DeviceAuthCapabilities privateAuthCaps_;
    std::optional<lg::DeviceAuthCapabilities> privatePreferenceCaps_;
    lg::SecureTextField privatePassword_;
    BrowserAlert privatePreferenceAlert_;
    BrowserAlert httpWarningAlert_;
    BrowserAlert formResubmitAlert_;
    BrowserAlert appLinkAlert_;
    BrowserAlert storageAlert_;
    bool browserPromptOpen() const {
        return jsAlert_.isOpen() || appLinkAlert_.isOpen() || storageAlert_.isOpen();
    }
    uint64_t appLinkSlotId_ = 0;
    bool promptForAppLink(const std::string& url, uint64_t source = 0);
    lg::Rect privateLockBadge_, privateLockAction_;
    TimedFloat privateLockEntrance_, privateLockExit_;
    float privatePasswordShake_ = 0.f;
    std::vector<lg::AccessibilityNode> privateSavedAccessibility_;
    bool privateLockEnabled() const;
    void lockPrivateWindow(bool animated);
    void unlockPrivateWindow(bool animated);
    void cancelPrivateAuthentication();
    void authenticatePrivateWindow();
    void switchPrivatePasswordMode(bool password);
    void submitPrivatePassword(std::string password);
    void tickPrivateLock(float dt);
    bool privateLockInput(const lg::InputEvent&);
    void drawPrivateLock(const lg::ElementContext&, lg::DrawList&, lg::Renderer&);
    void togglePrivateLockPreference();
    void disablePrivateLockAfterAuthentication();

    enum class AuxiliaryWindow { None, Settings, PrivacyReport };
    AuxiliaryWindow auxiliaryWindow_ = AuxiliaryWindow::None;
    int auxiliaryTrafficPress_ = -1;
    int displayedSettingsPane_ = -1;
    TimedFloat settingsPaneOpacity_{};
    void syncSettingsWindowPane();
    void syncSettingsWindowHeight();
    void configureAuxiliaryWindow(AuxiliaryWindow window);
    lg::Rect settingsSurfaceRect() const;
    lg::Rect privacyReportSurfaceRect() const;
    lg::WindowConfig windowCfg_{};
    lg::SidebarConfig sidebarCfg_{};
    std::vector<lg::SidebarItem> sidebarItems_;
    lg::SidebarLayout sidebarLayout_{};
    float sidebarScroll_ = 0;
    SidebarMode lastSidebarMode_ = SidebarMode::Tabs;
    uint64_t sidebarMiddleDown_ = 0;
    int sidebarSelectedIdx_ = -1;
    lg::ScrollView startScroll_{};
    lg::OutlineView historyOutline_{};
    std::unique_ptr<MenuDismissal> menuDismissal_;
    lg::ContextMenu historyMenu_;
    lg::Rect historySearchClear_{};
    lg::ModalSheet privacySheet_{};
    lg::ModalSheet settingsSheet_{};
    lg::PreferenceToolbar settingsToolbar_;
    float settingsToolbarReleaseUntil_ = 0.f;
    lg::ModalSheet clearHistorySheet_{};
    BrowserAlert jsAlert_{};
    SitePermissionDialog permissionAlert_{};
    struct SitePermissionPrompt {
        uint64_t slot = 0, id = 0;
        std::string headline, detail;
        std::function<void(bool)> respond;
    };
    std::deque<SitePermissionPrompt> pendingPermissions_;
    std::optional<SitePermissionPrompt> activePermission_;
    std::function<void()> cancelPermissionSheet_;
    void showNextPermission();
    void dismissPermission(uint64_t slot, uint64_t id);
    lg::ModalSheet fileDialogSheet_{};
    lg::ContextMenu webContextMenu_{};
    bool webMenuDark_ = false;
    lg::ContextMenu shareMenu_{};
    std::string lastSharedUrl_;
    WebContextMenuParams webContextParams_{};
    std::unordered_map<int, int> webCefMenuCommands_;
    std::unordered_map<int, std::pair<std::string, std::string>> webExtMenuCommands_;
    WebJsDialogRequest jsDialogReq_{};
    uint64_t jsDialogSlotId_ = 0;
    std::deque<std::pair<uint64_t, WebJsDialogRequest>> pendingJsDialogs_;
    void showNextJsDialog();
    void dismissJsDialog(uint64_t slotId);
    void completeJsDialog(uint64_t slotId, bool ok, const std::string& input);
    WebFileDialogRequest fileDialogReq_{};
    uint64_t fileDialogSlotId_ = 0;
    bool nativeFileDialogPending_ = false;
    void openNativeFileDialog(lg::FileDialogOptions options);
    lg::TextEditState fileDialogEdit_{};
    bool fileDialogInputFocused_ = false;
#ifdef __APPLE__
    void syncWindowButtons(bool fullscreen);
    bool windowFocused_ = true;
    lg::Image fullscreenExitFrame_;
    uint64_t fullscreenExitSlot_ = 0;
    float fullscreenExitDeadline_ = 0;
#endif
    bool webFullscreen_ = false;
    uint64_t fullscreenSlot_ = 0;
    FullscreenZoom fullscreenZoom_;
    std::unique_ptr<FullscreenHost> fullscreenHost_;
    void ensureFullscreenHost();
    std::unique_ptr<PipWindowController> pipController_;
    std::unique_ptr<WebTab> pipMirrorTab_;
    std::string pipMirrorUrl_;
    uint64_t pipTabSlotId_ = 0;
    PageTranslator translator_;
    std::vector<PreferredLanguage> translateMenuLanguages_;
    float nextTranslateDynamicCheck_ = 0.f;
    void syncTranslateControls();
    void resetTranslateState(int tabIndex);
    void refreshTranslateAvailability(int tabIndex);
    void translateTabToLanguage(uint64_t tabSlotId, const std::string& targetLang);
    void pumpNextTranslateBatch(uint64_t tabSlotId, uint64_t generation);
    void restoreOriginalTab(uint64_t tabSlotId);
    void ensurePipController();
    void startPipTaintedMirror(const std::string& srcUrl, const PipPlaybackState& state);
    void syncPipTaintedMirror(const PipPlaybackState& state);
    void stopPipTaintedMirror();
    void handlePipEvent(uint64_t tabSlotId, const std::string& type, const std::string& json);
    void handlePipFrame(uint64_t tabSlotId, const uint8_t* pixels, int width, int height, bool bgra, uint64_t seq);
    void togglePictureInPictureForActiveTab(std::optional<lg::Vec2> point = {});
    void closePictureInPicture(bool pauseVideo, bool notifyPage, bool focusSourceTab, bool animate = true);
public:
    bool isPictureInPictureActive() const { return pipTabSlotId_ != 0 && pipController_ && pipController_->isOpen(); }
    bool activeTabHasPlayableVideo() const;
    bool capturePictureInPictureToPNG(const std::string& path);
    void setPictureInPictureTuckSide(PipTuckSide side);
    PipTuckSide pictureInPictureTuckSide() const;
    void translateActiveTabTo(const std::string& targetLang);
    void restoreOriginalActiveTab();
    std::string activeTabDetectedLanguage() const;
    std::string activeTabTranslatedLanguage() const;
    bool activeTabTranslateBusy() const;
private:
    uint64_t nextTabSlotId_ = 1;
    uint64_t unvisitedChildTabChainEndId_ = 0;
    std::unordered_map<std::string, lg::Image> images_;
    std::unordered_map<std::string, SiteFavicon> privateFavicons_;
    std::unordered_map<std::string, TouchArtwork> touchArtwork_;
    std::set<std::string> requestedTouchIcons_;
    std::set<std::string> requestedFavicons_;
    std::set<std::string> requestedDescriptions_;
    std::set<std::string> requestedReadingPreviews_;
    void requestDomainFavicon(const std::string& url, const std::string& domain);
    void requestBookmarkDescription(const std::string& url);
    void requestReadingListPreview(const std::string& url);
    TouchFetcher touchFetcher_;
    bool touchIconsDirty_ = true;
    void loadFavoriteIcons();
    void acceptFavoriteIcon(const std::string& domain, const std::vector<uint8_t>& png,
                            const std::string& theme, bool fromTab);
    SiteFavicon cacheFavicon(const std::string& domain, const std::vector<uint8_t>& png, bool persist);
    SiteFavicon domainFavicon(const std::string& domain);
    SiteFavicon tabFavicon(int index);
    void buildSidebarModel(const lg::ElementContext& ctx, lg::Renderer& renderer);
    BrowserToolbar bar_;
    SeparateStrip separateStrip_;
    VerticalRail verticalRail_;
    float stripHeight_ = 0, railWidth_ = 0;
    double nextPrune_ = 0;
    int closeTabsPref_ = 0;
    lg::PopUpButton openPagesPopup_{}, autoClosePopup_{};
    void configureTabLayouts();
    void layoutAlternateTabs();
    void syncTabLayout();
    void pruneInactiveTabs(double now);
    void drawTabSettings(const lg::ElementContext&, lg::DrawList&, const lg::ThemeColors&, lg::Rect);
    bool tabSettingsInput(const lg::InputEvent&, const lg::ElementContext&, lg::Rect);
    lg::Renderer* rendererRef_ = nullptr;

    float vpW_ = Metrics::kWindowDefaultW;
    float vpH_ = Metrics::kWindowDefaultH;
    float time_ = 0.0f;
    std::chrono::steady_clock::time_point lastTickWallClock_{};
    bool idleSleepRequested_ = false;
    float scrollY_ = 0.0f;
    lg::Vec2 mouse_{0.0f, 0.0f};
    bool pointerDown_ = false;
    GlassPress glassPress_;
    uint64_t webHoverSlot_ = 0, webLeftPressSlot_ = 0, webMiddlePressSlot_ = 0;
#ifdef __APPLE__
    struct SelectionPress {
        std::chrono::steady_clock::time_point ready;
        int x = 0, y = 0;
        uint32_t modifiers = 0;
    };
    std::optional<SelectionPress> selectionPress_;
#endif
    std::string hoveredLink_;
    TimedFloat linkOpacity_;
    void setHoveredLink(const std::string& url, bool immediate = false);
    void drawLinkStatus(const lg::ElementContext&, lg::DrawList&, lg::Renderer&);
#ifdef __APPLE__
    std::shared_ptr<class LiveTextSession> liveText_;
    void updateLiveText(bool hover = false);
    void endLiveText();
    bool handleLiveTextInput(const lg::InputEvent& event);
#endif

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
    PagePinchCoordinator pinch_;
    PullRefreshController pullRefresh_;
    struct RefreshRequest {
        uint64_t slot = 0, document = 0;
        double deadline = 0;
        lg::Image image;
        bool complete = false;
    };
    std::shared_ptr<RefreshRequest> refreshRequest_;
    struct RefreshScroll {
        struct Packet { int x, y; float dx, dy; lg::ScrollPhase phase; };
        uint64_t slot, document;
        double deadline;
        std::vector<Packet> packets;
    };
    std::optional<RefreshScroll> refreshScroll_;
    bool requestPageRefresh(double now);
    void dispatchPageRefresh(double now);
    void deliverRefreshScroll(double now);
    bool replacementPainted(WebTabSlot& slot) const;
    ElasticScrollEngine elastic_;
    lg::Vec2 glidePoint_{.5f,.5f};
    uint64_t keyboardScrollSlot_ = 0;
    lg::Vec2 wheelRemainder_{};
    struct NativeWheelBurst {
        uint64_t slot = 0;
        int x = 0, y = 0;
        double end = 0;
        uint64_t navigation = 0;
        bool startPage = false, sent = false, momentum = false;
        WheelGlide glide;
        bool active() const { return slot || startPage; }
    } nativeWheel_;
    void deliverNativeWheel(lg::Vec2 delta, lg::ScrollPhase phase);
    void stepNativeWheel(double now);
    void finishNativeWheel();
#if defined(__APPLE__) || defined(_WIN32)
    bool trackpadInnerUp_ = false;
    bool trackpadInnerDown_ = false;
#endif
    void syncPageScroll(const WebTabSlot& slot, bool fresh);
    void pageScroll(const lg::InputEvent&, int x, int y, float detentsY = 0);
    void startPageScroll(const lg::InputEvent&);
    bool startKeyboardScroll(const lg::InputEvent&);
    void stepScroll();
    void loadingChanged(bool loading);
    void cancelPendingPull();
    void webGlide(int direction, bool repeat, float x, float y, bool line);
    SwipeNavigationController swipe_;
    std::optional<lg::InputEvent> deferredScroll_;
    PageOvershootSpring overshoot_;
    lg::Vec2 overshootAnchor_{};
    bool interactiveOverview_ = false;
    int pinchCard_ = -1;
    uint64_t overviewSelectionSlot_ = 0;
    std::optional<float> overviewReleaseVelocity_;
    lg::Rect overviewPageRect() const;
    void closeOverviewSelecting(int index, std::optional<float> velocity = std::nullopt);
    bool updateOverviewAnchor();
    void relayoutOverviewTransition();
    void startOverviewTransition(bool open, bool snap, std::optional<float> velocity);
    enum class NativePreview { none, start, history };
    struct PageSnapshot {
        uint64_t slot;
        int entry;
        lg::Image image;
        lg::Vec2 size;
        lg::Vec4 background{};
        std::string url;
        NativePreview native = NativePreview::none;
        std::shared_ptr<const std::vector<uint8_t>> encoded;
        std::string previewKey;
        bool saved = false;
        float cropTopFraction = 0.0f;
    };
    void appendPage(lg::DrawList&, const lg::DrawList&, lg::Rect, lg::Vec4, float) const;
    void drawNativePreview(NativePreview, lg::ElementContext, lg::DrawList&, lg::Renderer&, float startReveal = 0.f);
    std::vector<PageSnapshot> snapshots_;
    std::vector<PageSnapshot> tabPreviews_;
    PageSnapshot swipeDestination_{};
    int swipeSourceEntry_ = 0;
    float swipeNextCapture_ = 0;
    std::shared_ptr<lg::Image> swipeSourceCapture_;
    lg::Image swipeShadowImage_;
    void resetGestures(bool preserveRefresh = false);
    void configureGestures();
    void updatePageMetrics(WebTabSlot& slot);
    void updateNavigationEntries(WebTabSlot& slot);
    void rememberFrame(WebTabSlot& slot);
    void rememberTabPreview(WebTabSlot& slot);
    lg::Image returnPreview(int index) const;
    lg::Image historyImage(const PageSnapshot&) const;
    bool fitsHistoryPane(const lg::Image&) const;
    void revealSwipeIfReady(const WebTabSlot& slot);
    void pageMagnify(const lg::InputEvent&);
    bool pageSwipe(const lg::InputEvent&);
    bool drawSwipe(const lg::ElementContext&, lg::DrawList&, lg::Rect, const WebTabSlot&);
    bool tabOverviewOpen_ = false;
    bool overviewAnimating_ = false;
    bool overviewWasActive_ = false;
    bool overviewOpenedFromBlur_ = false;
    bool overviewFirstStep_ = false;
    lg::Rect lastUnderlayPunchoutRect_{};
    uint32_t lastUnderlayBackdropStyle_ = 0;
    uint32_t lastUnderlayBackdropDark_ = 0;
    uintptr_t nativePreviewWindow_ = 0;
    bool prevHadUnderlayPunchout_ = false;
    bool nativeLiveToolbarActive_ = false;
    bool nativeLiveToolbarOverlay_ = false;
    lg::Rect nativeLiveToolbarBounds_{};
    int overviewEnterUnderlayHoldFrames_ = 0;
    int overviewExitCoverFrames_ = 0;
    PageSnapshot overviewReturn_{};
    uint64_t overviewReturnSnapshotSlotId_ = 0;
    float overviewElapsed_ = 1.0f;
    float overviewDuration_ = 0.165f;
    float overviewKStart_ = 1.0f;
    float overviewKTarget_ = 1.0f;
    float overviewKCur_ = 1.0f;
    float overviewFullK_ = 1.0f;
    float overviewCardProgress_ = 0.0f;
    std::optional<bool> overviewDark_;
    lg::Rect overviewAnchorDoc_{};
    lg::Rect overviewStartRect_{};
    lg::Rect overviewTargetRect_{};
    lg::Rect overviewZoomRect_{};
    lg::TextEditState overviewSearchEdit_{};
    float overviewScrollY_ = 0;
    bool overviewSearchFocused_ = false;
    lg::Spring1D overviewSearchFocusAnim_{0.0f, 0.22f, 0.85f};
    lg::Rect overviewClearBtnRect_{};
    struct OverviewClosingGhost {
        BrowserTab tab;
        lg::Image thumbnail;
        lg::Rect rect{};
        float scrollAtCapture = 0.0f;
        float elapsed = 0.0f;
        float duration = 0.18f;
    };
    struct OverviewCardReflow {
        lg::Rect fromRect{};
        float scrollAtCapture = 0.0f;
    };
    std::vector<OverviewClosingGhost> overviewClosingGhosts_;
    std::unordered_map<uint64_t, OverviewCardReflow> overviewReflowBySlot_;
    std::optional<OverviewCardReflow> overviewPlusReflow_;
    float overviewReflowElapsed_ = 1.0f;
    float overviewReflowDuration_ = 0.24f;
    uint64_t overviewMiddleDownSlot_ = 0;
    bool keepOverviewOnSelect_ = false;
    struct OverviewGridLayout;
    lg::Rect overviewVisualCardRect(int slot, int tabIdx, const OverviewGridLayout& g) const;
    lg::Rect overviewVisualPlusRect(int plusSlot, const OverviewGridLayout& g) const;
    struct OverviewHit {
        int index = -1;
        bool close = false, add = false;
    };
    OverviewHit hitOverviewCardAt(lg::Vec2 pt) const;
    OverviewHit hitOverviewCardAt(lg::Vec2 pt, const std::vector<int>& visible, const OverviewGridLayout& grid) const;
    void clearOverviewCloseAnimations();

    // Safari-style per-website Download Permission Dialog
    struct DownloadPermissionPrompt {
        uint64_t slot = 0;
        std::string host;
        std::function<void(bool)> respond;
    };
    std::vector<DownloadPermissionPrompt> pendingDownloadPrompts_;
    std::unordered_set<std::string> sessionAllowedDownloadHosts_;
    lg::Rect downloadPromptCancelRect_{};
    lg::Rect downloadPromptAllowRect_{};
    uint64_t downloadPromptPressSlot_ = 0;
    int downloadPromptPress_ = 0;
    auto downloadPrompt() {
        if (bar_.selected < 0 || bar_.selected >= int(webTabs_.size())) return pendingDownloadPrompts_.end();
        const auto id = webTabs_[bar_.selected].slotId;
        return std::find_if(pendingDownloadPrompts_.begin(), pendingDownloadPrompts_.end(),
                            [id](const auto& prompt) { return prompt.slot == id; });
    }
    bool isDownloadPromptOpen() { return downloadPrompt() != pendingDownloadPrompts_.end(); }
    void cancelDownloadPrompts(uint64_t slot);
    void requestDownloadPermission(uint64_t slot, const std::string& host, std::function<void(bool)> respond);
    void resolveDownloadPermission(bool allow);
    bool handleDownloadPromptInput(const lg::InputEvent& ev);
    void drawDownloadPermissionDialog(const lg::ElementContext& ctx, lg::DrawList& out, lg::Renderer& renderer);

    // Find-on-Page Bar
    bool findBarOpen_ = false;
    bool findBarHiding_ = false;
    float findBarElapsed_ = 1.0f;
    float findBarSlideY_ = -Metrics::kFindBarH;
    float findBarAlpha_ = 0.0f;
    float findSlideFrom_ = -Metrics::kFindBarH, findAlphaFrom_ = 0.f;
    lg::PopUpButton findMatchPopup_{};
    lg::TextEditState findBarEdit_{};
    lg::TextEditState bookmarkSearchEdit_{};
    bool bookmarkSearchFocused_ = false;
    lg::Rect bookmarkSearchRect_{};
    BookmarkShelf bookmarkTopics_, bookmarkRecent_;
    struct SidebarTopicCardHit { lg::Rect bounds; int entry = -1; };
    std::vector<SidebarTopicCardHit> sidebarTopicCards_;
    bool isBookmarkSidebarMode() const {
        return sidebarMode_ == SidebarMode::Bookmarks ||
               sidebarMode_ == SidebarMode::TopicsFolder ||
               sidebarMode_ == SidebarMode::RecentlySavedFolder ||
               sidebarMode_ == SidebarMode::FavoritesFolder ||
               sidebarMode_ == SidebarMode::TabGroupFavoritesFolder;
    }
    std::vector<std::pair<int, lg::Rect>> sidebarCloseBtnRects_;
    std::vector<std::pair<int, lg::Rect>> sidebarAudioBtnRects_;
    lg::Rect sidebarBackBtnRect_{};
    lg::Rect sidebarMoreBtnRect_{};
    int sidebarHeaderPress_ = 0;
    lg::ContextMenu sidebarMenu_{};
    lg::ContextMenu favoritesMenu_{};
    lg::Rect favoritesGrid_{}, favoritesOverflow_{};
    std::vector<lg::Rect> favoriteButtons_;
    enum class FavoriteTarget { None, Grid, Item, Overflow };
    FavoriteTarget pressedFavorite_ = FavoriteTarget::None;
    std::string pressedFavoriteURL_;
    void bookmarkCurrentPage();
    void savedPagesChanged();
    void openFavorite(std::string url, bool newTab);
    void drawFavoritesBar(const lg::ElementContext&, lg::DrawList&, lg::Renderer&);
    bool handleFavoritesInput(const lg::InputEvent&);
    lg::PopUpButton wsZoomPopup_{};
    std::array<lg::PopUpButton, 6> wsPolicyPopups_{};
    std::string websiteSettingsHost_;
    void layoutWebsiteSettingsPopups(lg::Rect box, const lg::PopoverTransform& transform = {});
    lg::PopUpButton protectionLevel_{}, minFont_{}, trackingScope_{};
    lg::PopUpButton settingsStartupPopup_{};
    lg::PopUpButton settingsSearchPopup_{};
    lg::PopUpButton settingsPrivateSearchPopup_{};
    lg::PopUpButton settingsNewWinPopup_{};
    lg::PopUpButton settingsNewTabPopup_{};
    lg::PopUpButton settingsDownloadsPopup_{};
    lg::TextField settingsHomepage_{};
    SettingsUIState settingsUI_{};
    float settingsPaneHeightFor(int pane) const;
    float tabsSettingsContentHeight() const;
    void tickSettingsAnimations(float dt);
    void configureSettingsForms();
    void layoutSettingsForms(lg::Rect sheet);
    bool settingsFormsInput(const lg::InputEvent&, const lg::ElementContext&, lg::Rect sheet);
    void drawSettingsForms(const lg::ElementContext&, lg::DrawList&, const lg::ThemeColors&, lg::Rect sheet);
    size_t addressFavoriteCount() const;
    int activeExtensionPopoverIdx_ = -1;
    struct ExtensionPopoverSnapshot {
        lg::Rect box;
        lg::Vec2 anchor;
        std::string title, version;
    };
    std::optional<ExtensionPopoverSnapshot> closingExtensionPopover_;
    std::unique_ptr<WebTab> extensionPopupTab_;
    lg::Image extensionPopupFrame_;
    std::string extensionPopupUrl_;
    lg::Spring1D extensionPopoverAnim_{0.0f, 0.27f, 0.56f};
    bool startShowAll_ = false;
    TimedFloat startFavoritesExpansion_{};
    bool privacyReportInput(const lg::InputEvent&);
    int privacyTabMode_ = 0; // 0 = Websites, 1 = Trackers
    lg::TextEditState reportFilter_;
    lg::Rect reportClear_, reportList_, reportDetail_;
    std::string selectedReportHost_[2];
    bool reportFocused_ = false;
    float reportListScroll_ = 0, reportDetailScroll_ = 0, reportListMax_ = 0, reportDetailMax_ = 0;
    std::vector<std::pair<lg::Rect,std::string>> reportRows_;
    bool findBarFocused_ = false;
    lg::Spring1D findBarFocusAnim_{0.0f, 0.22f, 0.85f};

    // History Page & Clear History Sheet
    lg::TextEditState historySearchEdit_{};
    bool historySearchFocused_ = false;
    lg::Rect historySearchRect_{};
    lg::Rect historyClearBtnRect_{};
    uint64_t historyOutlineRevision_ = uint64_t(-1);
    std::string historyOutlineQuery_, historyOutlineDay_;
    std::string historyContextId_;
    bool historyInitializedExpansion_ = false;
    bool historyActivateNewTab_ = false, historyClearPressed_ = false;
    float historyOutlineWidth_ = 0;
    void configureHistoryPage();
    void syncHistoryOutline();
    bool historyPageInput(const lg::InputEvent&);
    void openHistorySelection(const std::vector<std::string>& ids, bool newTab);
    void removeHistorySelection(const std::vector<std::string>& ids);
    void openHistoryContextMenu(const std::string& id, lg::Vec2 point);
    bool clearHistorySheetOpen_ = false;
    std::string clearHistoryProfileId_;
    int clearHistoryRangeIdx_ = 0;
    lg::PopUpButton clearHistoryRangePopup_;
    BrowserAlert clearHistoryHelpAlert_;
    SheetActions historyActions_{"?", "Clear History"};
    SheetActions importActions_{"Open System Settings", "Import"};
    bool clearHistoryInput(const lg::InputEvent&);
    void confirmClearHistory();

    // Settings Sheet (6 tabs: General, Search, Privacy, Websites, Extensions, Advanced)
    bool settingsSheetOpen_ = false;
    int settingsTab_ = 0;
    AISettingsPane aiSettingsPane_;
    ProfilesSettingsPane profilesSettingsPane_;
    std::string activeProfileId_ = ProfileStore::kPersonalId;
    uint64_t profilesRevision_ = 0;
    BrowserAlert aiGateAlert_;
    void tickAIGate();
    int settingsWebsiteCatIdx_ = 1;
    std::string settingsWebsiteSelection_;
    lg::ScrollView settingsWebsiteScroll_;
    lg::Rect settingsWebsiteRemove_;
    lg::PopUpButton settingsWebsiteDefault_;
    std::unordered_map<std::string, lg::PopUpButton> settingsWebsitePopups_;
    std::vector<std::pair<std::string, lg::Rect>> settingsWebsiteRows_;
    void drawWebsiteSettingsPane(const lg::ElementContext&, lg::DrawList&, const lg::ThemeColors&, lg::Rect);
    bool websiteSettingsPaneInput(const lg::InputEvent&, const lg::ElementContext&, lg::Rect);
    void applyWebsitePolicyChange(WebsitePolicy policy);
    void resetWebsitePolicyControls();
    std::shared_ptr<ExtensionDetailState> extensionDetailsFor(const std::string& id);
    void updateExtensionAccess(const std::string& host, bool allow);
    int settingsSelectedExtIdx_ = 0;
    std::string settingsSelectedExtID_;
    lg::ScrollView extensionSettingsScroll_, extensionDetailScroll_;
    struct AIGenerationResult {
        bool done=false;
        std::string result,error;
    };
    struct DescribedPreview {
        DescribedExtensionDraft draft;
        std::optional<std::string> installedID;
    };
    lg::ModalSheet describeSheet_;
    lg::ScrollView describeDetailScroll_;
    PromptField describePrompt_;
    lg::TextArea describedChange_;
    std::array<PromptField,4> describeExampleFields_;
    std::array<lg::Rect,4> describeCategoryRects_,describeExampleRects_;
    lg::Rect describeNext_,describeCancel_,describeBack_,describeSettingsButton_;
    lg::GlassButton describeCancelBtn_{}, describeNextBtn_{};
    std::vector<std::string> describeExamples_;
    int describeCategory_=-1;
    int describeTransitionCategory_=-1;
    int describeDetailTarget_=-1; // -1 none, 0..3 suggested prompt, 4 custom field
    lg::Spring1D describeScreenAnim_{0.f, 0.32f, 0.88f}; // 0=Home, 1=Category Detail
    std::array<float,4> describeHomeHover_{};
    std::array<float,5> describePillRing_{};
    std::array<float,4> describePillDim_{};
    std::array<float,5> describePillHover_{};
    bool describeRevealField_ = false;
    float describeHomeFocus_ = 0.f;
    float describeSubmittedFocus_ = 0.f;
    float describeNextReady_ = 0.f;
    float describeBackHover_ = 0.f;
    float describeBuildAnim_ = 0.f;
    bool describeSubmitted_=false,describedEditingPreview_=false;
    std::shared_ptr<AICompletion> describedGeneration_;
    std::shared_ptr<AIGenerationResult> describedResult_,describedInstallResult_,describedEditorSaveResult_;
    std::optional<DescribedPreview> describedPreview_;
    std::string describeError_,describedInstallError_;
    bool describedGeneratingEdit_=false,describedEditorDeleting_=false;
    lg::Rect describedBannerSave_,describedBannerEdit_;
    void openDescribePanel();
    bool describePanelInput(const lg::InputEvent&);
    void tickDescribePanel(float dt);
    bool describePanelAnimating() const;
    void drawDescribePanel(const lg::ElementContext&,lg::DrawList&,lg::Renderer&);
    void beginDescribedGeneration(std::string, bool edit);
    void tickDescribedGeneration();
    void openDescribedDraft(DescribedExtensionDraft,std::string,bool preview);
    void previewDescribed(DescribedExtensionDraft,std::optional<std::string>);
    void saveDescribedPreview();
    bool describedBannerInput(const lg::InputEvent&);
    void drawDescribedBanner(const lg::ElementContext&,lg::DrawList&,const lg::ThemeColors&);
    lg::Rect describedBannerBounds() const;
    lg::ModalSheet describedEditorSheet_;
    std::optional<DescribedExtensionDraft> describedEditorDraft_,describedEditorOriginal_;
    std::string describedEditorID_;
    lg::TextEditState describedName_;
    bool describedNameFocused_ = false;
    lg::Rect describedNameRect_, describedSaveRect_, describedCancelRect_, describedDeleteRect_;
    lg::ScrollView describedEditorScroll_;
    std::vector<lg::PopUpButton> describedSiteControls_;
    void openDescribedEditor(const InstalledExtension&);
    bool describedEditorInput(const lg::InputEvent&);
    void drawDescribedEditor(const lg::ElementContext&,lg::DrawList&,lg::Renderer&,const lg::ThemeColors&);
    lg::ContextMenu addExtensionsMenu_;
    BrowserAlert extensionManagementAlert_;
    lg::Rect extensionAddRow_;
    std::vector<std::pair<std::string, lg::Rect>> extensionSettingsRows_;
    bool extensionAddPressed_ = false;
    void promptLocalExtension(bool archive);
    void openChromeWebStore();
    void tickExtensionInstall();
    void confirmExtensionAction(const InstalledExtension&, bool clearStorage);
    bool extensionSettingsInput(const lg::InputEvent&);
#ifdef __APPLE__
    bool handleExtensionShortcut(const lg::InputEvent&);
    bool showNativeExtensionPanel(const InstalledExtension&, lg::Rect cell);
#endif
    void drawExtensionSettingsPane(const lg::ElementContext&, lg::DrawList&, const lg::ThemeColors&, lg::Rect);
    bool extensionPopupLoading_ = false;
    bool closeExtensionRequested_ = false;
    int popupWidth_ = 344, popupHeight_ = 396;
    void sendBrowserKey(WebTab* tab, const lg::InputEvent& ev);

    // Pointer-capture press targets (all push buttons / checkboxes / cards trigger on MouseUp inside bounds)
    uint64_t webDragSlot_ = 0;
    bool draggingAddressText_ = false;
    bool canDropAddressText(const lg::DragEvent&, const lg::DragData&) const;
    struct DropNavigation {
        uint64_t slot = 0;
        std::string url;
        std::chrono::steady_clock::time_point expires{};
    } pendingDrop_;
    int uiPressKind_ = 0;      // Main-window button press target (FindBar, Sidebar, Overview, StartPage)
    int uiPressIndex_ = -1;
    int popoverPressKind_ = 0; // Transient popover press target (WebsiteSettings, ExtensionPopover, EditPopover)
    int popoverPressIndex_ = -1;
    bool extensionPopupPointerDown_ = false;
    int fileDialogPressKind_ = 0;
    int fileDialogPressIndex_ = -1;
    int addressPressKind_ = 0;
    int addressPressIndex_ = -1;
    std::string addressPressedRecentUrl_;
    int favoriteDialogPress_ = 0;
    int describeBannerPress_ = 0;
    int describePanelPressKind_ = 0;
    int describePanelPressIndex_ = -1;
    bool historySearchClearPressed_ = false;
    void clearUiPressState();

    // Popovers & Sheets on top of BrowserToolbar
    bool editPopoverOpen_ = false;
    bool privacySheetOpen_ = false;
    bool websiteSettingsOpen_ = false;
    std::optional<lg::InputEvent::Type> popoverRelease_;
    bool transientPopoverInput(const lg::InputEvent&);
    lg::Spring1D editPopoverAnim_{0.0f, 0.27f, 0.56f};
    lg::Spring1D privacySheetAnim_{0.0f, 0.28f, 0.72f};
    lg::Spring1D websiteSettingsAnim_{0.0f, 0.27f, 0.56f};

    // Start Page section toggles & wallpaper
    bool choosingWallpaper_ = false;
    enum class BookmarkFile { None, Import, Export };
    BookmarkFile bookmarkFile_ = BookmarkFile::None;
    std::string bookmarkFileError_;
    std::vector<BrowserImportProfile> importProfiles_;
    std::vector<BrowserImportProfile> selectedBrowserProfiles_;
    lg::PopUpButton importProfilePopup_;
    std::optional<BrowserImportScan> importScan_;
    std::future<BrowserImportScan> importScanFuture_;
    std::shared_ptr<ExtensionImportJob> importJob_;
    bool importScanning_ = false;
    bool importSelection_[4] = {};
    float importCheckAnim_[4] = {};
    struct StartSection {
        const char* title;
        const char* sym;
        bool BrowserSettingsData::*preference;
        bool visible;
        float y = 0;
    };
    static constexpr int frequentRow = start_page::Count;
    static constexpr int backgroundRow = frequentRow + 1;
    static constexpr int startSectionCount = backgroundRow + 1;
    static constexpr float startRowPitch = 26.f;
    struct StartReorder {
        lg::Vec2 down{};
        float grab = 0;
        int source = -1;
        start_page::Order preview{};
    } startReorder_;
    std::array<TimedFloat, start_page::Count> startRowY_{};
    std::array<TimedFloat, start_page::Count> startRowLift_{};
    void moveStartSection(lg::Vec2 local, lg::Rect box);
    void finishStartReorder(bool commit);
    void stepStartRows(float dt, bool snap = false);
    std::array<StartSection, startSectionCount> startSections() const;
    float editCheckAnim_[startSectionCount]{};
    void beginReloadHold(WebTabSlot& slot, const lg::Image* preview = nullptr);
    bool reloadWebTab(WebTabSlot& slot, bool ignoreCache = false, const lg::Image* refreshFrame = nullptr);
    void releaseNavigationCoverForInput(WebTabSlot& slot);
    void coverNativeReturn(WebTabSlot& slot, const lg::Image& preview);
    void clearReloadHold(WebTabSlot& slot);
    void beginProfileImport(const std::filesystem::path& path);
    void finishProfileImport();
    void openImportAccessSettings();
    void refreshImportProfiles(std::string browser, std::filesystem::path previous = {});
    std::filesystem::path importDirectory_;
    bool importNeedsAccess() const;
    bool hasImportData() const;
    size_t importItemCount(int index) const;
    bool showBackgroundImg_ = false;
    int selectedWallpaperIdx_ = 0;
    float wallpaperOffset_ = 0;
    mutable float privateMessageWidth_ = 0;
    mutable std::vector<std::string> privateMessageLines_;
    bool defaultBrowser_ = true;
    bool defaultBrowserPending_ = false;
    mutable float defaultBannerTextWidth_ = 0;
    mutable std::string defaultBannerAppName_;
    mutable std::vector<std::string> defaultBannerLines_;
    bool showsDefaultBrowserBanner() const;
    void refreshDefaultBrowserStatus();
    void requestSetDefaultBrowserFromStartPage();
    void dismissDefaultBrowserBanner();
    struct StartLayout {
        lg::Rect privateBanner{};
        lg::Rect defaultBrowserBanner{}, defaultBrowserClose{}, defaultBrowserBtn{};
        float x = 0, width = 0, top = 0, favoritesY = 0, recentY = 0, closedY = 0, privacyY = 0;
        float favoritesBottom = 0, readingY = 0, suggestionsY = 0, bottom = 0;
        int suggestionCount = 0;
        int count = 0, closedCount = 0, readingCount = 0;
        bool recent = false, closed = false, privacy = false;
        lg::Rect tile(int index) const;
        lg::Rect card(int index) const;
        lg::Rect linkPill(float y, int index) const;
        lg::Rect closedPill(int index) const { return linkPill(closedY, index); }
        lg::Rect suggestionPill(int index) const { return linkPill(suggestionsY, index); }
        lg::Rect clearClosedBtn() const;
        lg::Rect readingCard(int index) const;
        lg::Rect showReadingList() const { return {x + width - 96, readingY, 96, 26}; }
    };
    struct StartPress {
        int source = -1, target = -1;
        bool recent = false, closedTab = false, reading = false, suggestion = false, middle = false, badge = false, dragging = false, pill = false;
        lg::Vec2 down{}, grab{};
        std::string url;
    } startPress_;
    struct TileMotion {
        TimedFloat x, y, lift;
        bool raised() const { return lift.initialized && lift.value > .004f; }
        lg::Rect presented(lg::Rect slot, lg::Vec2 origin, lg::Vec2 unit) const {
            if (x.initialized) slot.x = origin.x + x.value * unit.x;
            if (y.initialized) slot.y = origin.y + y.value * unit.y;
            return slot;
        }
    };
    // The bookmark order changes on release, before the icons reach their
    // new slots. Hit-test in reverse paint order, starting with lifted tiles.
    static int hitFavorite(std::span<const TileMotion> motions, int count, const auto& contains) {
        for (bool raised : {true, false}) {
            for (int i = count - 1; i >= 0; --i) {
                if ((i < int(motions.size()) && motions[i].raised()) == raised && contains(i)) return i;
            }
        }
        return -1;
    }
    struct FavoriteExit {
        FavoriteSite site;
        TileMotion motion;
        FavoritePose pose;
        int index, previousCount;
        lg::Animated<float> opacity{1.f};
        lg::PopoverTransform transform(lg::Vec2 center) const {
            return {center, .68f + .32f * opacity.value(), opacity.value()};
        }
    };
    std::vector<FavoriteExit> startFavoriteExits_, addressFavoriteExits_;
    void removeFavorite(int index, const std::string& url, bool panel);
    std::vector<TileMotion> tileMotion_;
    FavoriteJiggle favoriteJiggle_;
    bool drewFavorites_ = false;
    bool startOption_ = false;
    void setFavoriteOption(bool held);
    uint64_t overlayBackdropSlotId_ = 0;
    lg::ContextMenu startMenu_;
    lg::ModalSheet favoriteSheet_;
    lg::TextEditState favoriteEdit_;
    lg::Rect favoriteClear_{};
    std::string menuUrl_, menuTitle_;
    std::vector<RecentVisit::Page> recentPillMenuPages_;
    struct RecentDetailState {
        bool open = false;
        bool historyLoaded = false;
        std::string domain;
        std::string title;
        uint32_t brandColor = 0x007AFF;
        std::vector<RecentVisit::Page> pages;
        lg::Spring1D progress{0.f, 0.28f, 0.90f};
        float savedOverviewScrollY = 0.f;
        float closingScrollY = 0.f;
        int pressedPart = 0; // 1=back, 2=openAll, 3=more, 4=card
        int pressedIndex = -1;
        bool pressedMiddle = false;
        void cancelPress() { pressedPart = 0; pressedIndex = -1; pressedMiddle = false; }
        bool active() const { return open || progress.value > 0.002f || progress.moving(); }
    };
    RecentDetailState startRecentDetail_{};
    RecentDetailState addressRecentDetail_{};
    bool recentDetailMenuOpen_ = false;
    bool recentDetailMenuFromAddress_ = false;
    std::vector<std::string> recentDetailMenuGroupIds_;
    std::string recentDetailMenuDomain_;
    void openRecentDetail(const RecentVisit& visit, bool inAddressPopover);
    void closeRecentDetail(bool inAddressPopover, bool instant = false);
    void refreshRecentDetailPages(RecentDetailState& detail) const;
    void openRecentDetailMoreMenu(const RecentDetailState& detail, lg::Rect moreBtn, bool inAddressPopover);
    void openAllRecentDetailPages(const RecentDetailState& detail, bool inAddressPopover);
    void openRecentDetailInTabGroup(const RecentDetailState& detail, int targetGroupIdx, bool inAddressPopover);
    void hideRecentTopic(const std::string& domain, bool inAddressPopover);
    float startRecentDetailContentHeight(float colW) const;
    float addressRecentDetailHeight() const;
    void drawRecentDetailView(const lg::ElementContext& ctx, lg::DrawList& out, lg::Renderer& renderer,
                              const RecentDetailState& detail, lg::Rect area, lg::Vec4 clip,
                              bool inAddressPopover, bool dark, float darkMix, float startReveal,
                              const lg::ThemeColors& tc, float alpha, float dx, float scale,
                              lg::Vec2 scaleOrigin);
    bool handleRecentDetailInput(const lg::InputEvent& ev, RecentDetailState& detail, lg::Rect area,
                                 bool inAddressPopover);
    void transformStartOrPanelLayer(lg::DrawList& out, bool overlay, size_t rectStart, size_t imgStart,
                                    size_t textStart, float alpha, float dx, float dy, float scale,
                                    lg::Vec2 origin, lg::Vec4 clip) const;
    int menuIndex_ = -1;
    bool editingAddress_ = false;
    StartLayout startLayout(float offsetY) const;
    float startOverviewContentHeight(const StartLayout& layout) const;
    float startPageVisualScrollY() const;
    int recentTabs(const RecentVisit& visit, std::vector<RecentVisit::Page>* pages = nullptr) const;
    std::string recentPillLabel(const RecentVisit& visit) const;
    lg::Rect recentPill(lg::Rect card, const std::string& label) const;
    void openRecentMenu(const RecentVisit& visit, lg::Rect pill);
    bool startInput(const lg::InputEvent&);
    bool favoriteDialogInput(const lg::InputEvent&);
    void drawFavoriteDialog(const lg::ElementContext&, lg::DrawList&, lg::Renderer&, const lg::ThemeColors&);
    void drawStartTiles(const lg::ElementContext&, lg::DrawList&, lg::Renderer&, const StartLayout&, lg::Vec4 clip);
    lg::Image startWallpaper() const;
    struct AddressRow {
        OmniboxSuggestion item;
        std::string header;
        float y, height;
    };
    std::vector<AddressRow> addressRows_;
    int addressSelected_ = 0;
    int addressHovered_ = -1;
    std::string addressQuery_;
    std::string addressUserTyped_;
    bool addressSuppressAutoTopHit_ = false;
    lg::Vec2 addressLastPointer_{};
    void updateAddressSuggestions(const std::string& text);
    void applyAddressSuggestionAutoFill(int index, bool explicitMove);
    std::vector<ReadingItem> addressReadingList() const;
    void drawReadingCard(const lg::ElementContext&, lg::DrawList&, const ReadingItem&, lg::Rect, int tier,
                         lg::Vec4 clip, lg::Vec4 fill, lg::Vec4 border, lg::Vec4 title, lg::Vec4 subtitle);
    float addressFavoritesRows() const;
    void updateAddressFavoritesHeight();
    bool handleAddressKey(const lg::InputEvent& ev);
    void commitAddressRow(int index);
    bool addressPopoverShowAll_ = false;
    TimedFloat addressPopoverExpand_{};
    struct AddressFavPress {
        int source = -1, target = -1;
        bool middle = false, badge = false, dragging = false;
        lg::Vec2 down{}, grab{};
        std::string url;
    } addressFavPress_;
    std::vector<TileMotion> addressTileMotion_;

    // Website Settings & Zoom state
    int zoomPercent_ = 100;
    bool wsContentBlockers_ = true;
    bool wsAdaptiveDark_ = false;
    float wsCheckAnim_[2] = {1.f, 0.f};
    bool hasActiveCheckboxAnimations() const;

    // Per-tab navigation history & live CEF OSR web tabs (parallel to bar_.tabs)
    std::vector<TabHistory> histories_;
    std::vector<WebTabSlot> webTabs_;
    struct ToolbarEdgeColor {
        uint64_t slot = 0, navigation = 0;
        lg::Vec4 displayed{};
        lg::Vec4 sampledOrigin{};
        std::chrono::steady_clock::time_point acceptOriginAfter{};
        bool displaced = false;
        uint64_t lastDisplacedPaint = 0;
        float refreshDeadline = 0;
    } toolbarEdge_;
    void settleToolbarOrigin(WebTabSlot& slot);
    DefaultToolbarReflection toolbarReflection_;
    std::mutex pendingNewTabMu_;
    struct PageOpen { uint64_t opener; std::string url; OpenDisposition disposition; };
    std::vector<PageOpen> pendingNewTabUrls_;
    std::mutex pendingPrivateExtNavMu_;
    std::vector<std::pair<uint64_t, std::string>> pendingPrivateExtNavs_;
    std::string allowedPrivateExtensionId(const std::string& url) const;
    std::vector<uint64_t> pendingDownloadTabClosures_;
    std::unordered_map<uint64_t, std::unique_ptr<WebTab>> downloadBrowsers_;
    bool hasActiveDownloads(uint64_t slotId) const;
    void closeOrKeepDownloading(WebTabSlot& slot);
    void processDownloadTabs();
    void transferTabDownloads(uint64_t slot, SafariumApp& target, uint64_t targetSlot);
    void transferWindowDownloads();
    WebTabCallbacks downloadCallbacks(uint64_t slot);
    SafariumApp* downloadOwner(uint64_t sourceWindow);
    bool sharesDownloadsWith(const SafariumApp& other) const;
    void bindDownloadActions(DownloadPopover::Entry& entry);
    void shareDownload(const DownloadPopover::Entry& entry, uint32_t retryOf = 0);
    void removeDownload(const DownloadPopover::Entry& entry);
    struct DownloadTrack {
        uint64_t sourceSlot = 0;
        int64_t lastBytes = 0;
        double lastSampleTime = 0.0;
        double speedBps = 0.0;
        bool confirmed = false;
        bool recorded = false;
        bool suppressed = false;
    };
    std::unordered_map<uint32_t, DownloadTrack> cefDownloadTracks_;
    DownloadButtonFlight downloadFlight_;
    lg::Vec2 lastDownloadClickOrigin_{-1.f, -1.f};

    // Content datasets
    std::string favoritesFolder_ = "Favorites";
    std::vector<FavoriteSite> favorites_;
    std::vector<RecentVisit> recents_;
    std::vector<HistoryStore::FrequentSite> frequentSites_;
    std::vector<ReadingItem> readingList_;
    std::vector<BookmarkEntry> bookmarks_;
    std::vector<WallpaperEntry> wallpapers_;
    bool assetsLoaded_ = false;

    // Helpers
    void refreshExtensionButtons();
    void layoutExtensionButtons(const ExtensionToolbarLayout&, const std::string& placeholder = {});
    void setupToolbar();
    void ensureAssetsLoaded(lg::Renderer& renderer);
    void syncNavState();
    void syncActiveLoadingProgress();
    bool canTabGoBack(int index) const;
    bool canTabGoForward(int index) const;
    std::pair<std::vector<std::string>, std::vector<std::string>> persistedTabHistory(int index, HistoryPreviewKeys* previews = nullptr);
    void applyRestoredDestination(int index, const std::string& targetAddr);
    void jumpToRestoredHistory(int index, bool forward, int restoredIndex);
    void stepHistory(bool forward, bool fromSwipe = false);
    void confirmFormResubmission(std::function<void()> onSend);
#ifdef __APPLE__
    bool suppressWebPointerForLookUp_ = false;
    void performMacLookUpSelection(const std::string& text, float fallbackX, float fallbackY);
    void performMacLookUpAtPoint(float winX, float winY);
    void prepareMacForceLookUpAtPoint(float winX, float winY, std::function<void(MacLookUpHit)> done);
#endif
    void stepShellHistory(bool forward);
    void prepareHistoryMenu(bool forward, bool alternate, std::vector<lg::ContextMenu::Item>& items);
    void syncHistoriesSize();
    void syncWebTabsSize();
    bool reopenClosedTab(int index);
    bool recordedOnClose_ = false;
    void syncRecentlyClosedFromProfile();
    void broadcastRecentlyClosedChanged();
    void pushRecentlyClosedEntry(RecentlyClosedEntry entry);
    void recordWindowClosedEntries();
    WebTabCallbacks callbacksForTab(uint64_t sid);
    void moveTabsToWindow(const std::set<int>& indices, bool placeAtCursor = false,
                          std::optional<lg::Rect> dropPreviewRelative = std::nullopt);
    void removeTab(int idx, bool remember);
    void openBackgroundLinks(uint64_t opener, std::span<const std::string> urls,
                             std::optional<lg::Vec2> drop = {}, bool fromLink = true);
    void insertLinkTab(uint64_t opener, int at, const std::string& url, bool activate, bool fromLink = true);
    void openLinkInTab(uint64_t opener, const std::string& url, bool activate = true, bool fromLink = true);
    void reloadTabs(bool ignoreCache = false);
    int findTabIndexBySlotId(uint64_t slotId) const;
    bool canSwipeBackToClose(const WebTabSlot& slot) const;
    int swipeBackCloseDestinationTab(int idx) const;
    void updateTabAudioIndicator(int idx);
    void showWebMenu(std::vector<lg::ContextMenu::Item> items, lg::Vec2 point);
    void openWebContextMenu(const WebContextMenuParams& params);
    bool buildNativeWebContextMenu(const WebContextMenuParams& params,
                                   const std::vector<WebCustomMenuItem>& chromiumItems,
                                   std::vector<WebCustomMenuItem>& outItems);
    void ensureWebTabFor(int index, const std::string& url, bool browserInitiated = true);
    const lg::Image& tabThumbnailImage(int index) const;
    const lg::Image& resolveOverviewReturnImage(int index);
    void clearOverviewReturnCache();
    void requestOverviewReturnSnapshotIfNeeded(int index);
    void resizeForSnapshot(WebTabSlot& slot);
    void hydrateThumbnailFromCache(int index);
    void updateAndPersistThumbnail(int index, bool forceDisk = false);
    void releaseBackgroundTabFrame(int index);
    void requestSlotBackgroundSnapshot(int index, bool force = false);
    void ensureOverviewThumbnailsReady();
    lg::ToolbarArtwork makeDomainArtwork(const std::string& domain, SiteFavicon pageIcon = {});
    static std::string extractDomain(const std::string& url);
    bool activeTabIsStartPage() const;
    bool activeTabIsHistoryPage() const;

    float currentSidebarProgress() const;
    float currentSidebarVisibleW() const;
    lg::Rect contentBounds() const;
    float applicationMenuBarTop() const override;
    float chromeBottom() const;
    float pageTop() const;
    float toolbarBackdropBottom() const;
    lg::Rect webBounds(bool targetLayout = false) const;
    lg::Rect fullWebBounds(bool targetLayout = false) const;
    lg::Rect devToolsBounds(const WebTabSlot&, lg::Rect) const;
    lg::Rect devToolsDivider() const;
    void syncDevToolsWindows();
    bool handleDevToolsDivider(const lg::InputEvent&);
    void handleDevToolsAction(uint64_t slotId, const std::string& action);
    std::vector<std::pair<uint64_t, std::string>> pendingDevToolsActions_;
    bool devToolsDividerDragging_ = false;
    lg::Rect pageBannerBounds() const;
    float lastBannerHeight_ = 0;
    lg::Vec4 readerSurround() const;
    bool readerDocumentEligible(int idx) const;
    std::string readerTheme_;
    std::string readerFont_ = "sf";
    float webDeviceScale() const;
    void resizeWebTabs();
    void updateFindQuery();
    uint64_t findTabId_ = 0;
    lg::Rect startPageEditButtonRect() const;
    lg::Rect editPopoverBoxRect() const;
    lg::Rect websiteSettingsBoxRect() const;
    lg::PopoverTransform websiteSettingsTransform(lg::Rect box) const;
    lg::Rect overviewSearchRect() const;
    lg::Rect findBarRect() const;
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
    std::vector<int> overviewVisibleTabs() const;

    void dismissPopovers();
    void drawDomainIcon(const lg::ElementContext& ctx, lg::DrawList& out, lg::Renderer& renderer,
                        const std::string& domain, const std::string& fallbackLabel, uint32_t brandHex,
                        const lg::Rect& r, float radius, int tier = 1, lg::Vec4 clip = {},
                        float alpha = 1.0f, bool useTouchArtwork = false, float angle = 0);
    void drawBackdrop(const lg::ElementContext& ctx, lg::DrawList& out, lg::Renderer& renderer);
    void drawStartPage(const lg::ElementContext& ctx, lg::DrawList& out, lg::Renderer& renderer, const lg::ThemeColors& tc, float startReveal);
    void drawHistoryPage(const lg::ElementContext& ctx, lg::DrawList& out, lg::Renderer& renderer, const lg::ThemeColors& tc);
    lg::Vec4 systemAccentColor() const;
    safarium::ToolbarTintDecision resolveWebToolbarTint(const WebTabSlot& slot, lg::Vec4 fallbackBg) const;
    std::optional<bool> fixedToolbarAppearance(const WebTabSlot& slot) const;
    void drawWebView(const lg::ElementContext& ctx, lg::DrawList& out, std::optional<lg::Vec4>& topColor);
    void drawSidebar(const lg::ElementContext& ctx, lg::DrawList& out, lg::Renderer& renderer, const lg::ThemeColors& tc);
    void drawTabOverview(const lg::ElementContext& ctx, lg::DrawList& out, lg::Renderer& renderer, const lg::ThemeColors& tc);
    void drawFindBar(const lg::ElementContext& ctx, lg::DrawList& out, lg::Renderer& renderer, const lg::ThemeColors& tc);
    void drawWebsiteSettingsPopover(const lg::ElementContext& ctx, lg::DrawList& out, const lg::ThemeColors& tc);
    void drawStartPageEditPopover(const lg::ElementContext& ctx, lg::DrawList& out, lg::Renderer& renderer, const lg::ThemeColors& tc);
    void drawPrivacyReportSheet(const lg::ElementContext& ctx, lg::DrawList& out, const lg::ThemeColors& tc);
    void syncSettingsToolbar(lg::Rect sheet);
    void drawSettingsSheet(const lg::ElementContext& ctx, lg::DrawList& out, const lg::ThemeColors& tc);
    void drawClearHistorySheet(const lg::ElementContext& ctx, lg::DrawList& out, const lg::ThemeColors& tc);
    void drawJsDialogSheet(const lg::ElementContext& ctx, lg::DrawList& out, const lg::ThemeColors& tc);
    void drawFileDialogSheet(const lg::ElementContext& ctx, lg::DrawList& out, const lg::ThemeColors& tc);
    void drawExtensionPopover(const lg::ElementContext& ctx, lg::DrawList& out, const lg::ThemeColors& tc);
    lg::Rect extensionPopoverBoxRect() const;
    float extensionPopoverAnchorX() const;
    void drawAddressPanelContent(const lg::ElementContext& ctx, lg::DrawList& out, lg::Rect box);
    void handleAddressPanelInput(const lg::InputEvent& ev, lg::Rect box);
};

} // namespace safarium
