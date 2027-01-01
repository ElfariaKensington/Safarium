#pragma once

#include <array>
#include <filesystem>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace safarium {

enum class SearchEngineId {
    Google = 0,
    DuckDuckGo,
    Bing,
    Yahoo,
    Ecosia,
    Perplexity,
    Kagi,
    Startpage,
    Brave
};

struct SearchEngineInfo {
    SearchEngineId id = SearchEngineId::Google;
    std::string name;
    std::string host;
    std::string queryPath;
};

enum class WebsitePolicy : unsigned {
    ContentBlockers, AutoPlay, PageZoom, Camera, Microphone, ScreenSharing, Location, Downloads, Popups, Notifications, Count
};
constexpr uint16_t websitePolicyBit(WebsitePolicy policy) {
    return uint16_t(1u << static_cast<unsigned>(policy));
}
constexpr uint16_t allWebsitePolicies = websitePolicyBit(WebsitePolicy::Count) - 1;

struct SiteSettings {
    float pageZoom = 1.0f;
    bool contentBlockers = true;
    bool readerAuto = false;
    bool adaptiveDarkMode = false;
    bool notifyBlockedPopups = true;
    bool popUpBlocker = true;
    std::string camera = "Ask";
    std::string microphone = "Ask";
    std::string location = "Ask";
    std::string screenSharing = "Ask";
    std::string notifications = "Ask";
    std::string downloads = "Ask";
    std::string autoplay = "Stop Media with Sound";
    uint16_t configuredPolicies = 0;
    int policyIndex(WebsitePolicy policy) const;
    void setPolicyIndex(WebsitePolicy policy, int index);
    void copyPolicy(WebsitePolicy policy, const SiteSettings& other);
};

struct ExtensionToolbarLayout {
    std::vector<std::string> order, hidden;
    std::unordered_map<std::string, std::string> zones;

    // Older profiles could share a capsule with a native control. Keep
    // their ordering on the same side, in the adjacent extension group.
    static std::string_view standaloneZone(std::string_view zone) {
        if (zone == "inSidebarGroup" || zone == "afterSidebar") return "afterSidebar";
        if (zone == "inRightActionsGroup" || zone == "trailing") return "trailing";
        if (zone == "rightOfAddressBar") return "rightOfAddressBar";
        return "leftOfAddressBar";
    }
};

namespace start_page {
enum Section { Favorites, RecentlyViewed, Suggestions, PrivacyReport, ReadingList, RecentlyClosed, Count };
using Order = std::array<Section, Count>;
inline constexpr Order defaultOrder{Favorites, RecentlyViewed, Suggestions, PrivacyReport, ReadingList, RecentlyClosed};
}

struct BrowserSettingsData {
    bool welcomePending = false;
    ExtensionToolbarLayout extensionToolbar, privateExtensionToolbar;
    std::string newWindowsOpenWith = "Start Page";
    std::string newTabsOpenWith = "Start Page";
    std::string homepage;
    std::string downloadsLocation;
    bool openSafeFiles = false;
    bool restoreSessionOnLaunch = true;
    int opensWith = 0; // 0=All last session, 1=Non-private last session, 2=New window, 3=New private window
    int removeHistoryItems = 4; // 0=1d, 1=1w, 2=2w, 3=1m, 4=1y, 5=Manually
    int removeDownloadItems = 0; // 0=1d, 1=On quit, 2=Upon success, 3=Manually
#ifdef __APPLE__
    bool useStockSafariAppIcon = true;
#else
    bool useStockSafariAppIcon = false;
#endif
    bool useSafariAppName = false;
    bool pullToRefresh = true;
    std::string effectiveAppName() const { return useSafariAppName ? "Safari" : "Safarium"; }

    SearchEngineId searchEngine = SearchEngineId::Google;
    bool samePrivateSearch = true;
    SearchEngineId privateSearchEngine = SearchEngineId::DuckDuckGo;
    SearchEngineId effectiveSearchEngine(bool isPrivate) const {
        return isPrivate && !samePrivateSearch ? privateSearchEngine : searchEngine;
    }
    bool includeSearchSuggestions = true;
    bool goldenGateSuggestionLayout = false;
    bool showFavoritesInSearch = true;
    bool preloadTopHit = true;
    bool quickWebsiteSearch = true;

    bool preventCrossSiteTracking = true;
    bool hideIPAddressFromTrackers = true;
    bool upgradeToHTTPS = true;
    bool stripTrackingParameters = true;
    bool blockAllCookies = false;
    bool fraudulentWebsiteWarning = true;
    bool enablePrivacyReport = true;
    bool requireTouchIDForPrivate = true;
    bool referrerTrimming = true;
    bool warnHTTP = false;
    bool minFontEnabled = false;
    bool advancedFingerprint = true;
    bool globalPrivacyControl = false;
    bool autofillPasswords = false;
    bool autofillAddresses = false;
    bool autofillCards = false;
    bool tabHighlightsAll = false;
    bool devAllowUnsigned = true;
    bool devSeparateDevTools = false;
    std::string devToolsDockMode = "bottom";
    bool devDisableCache = false;
    int privacyProtectionLevel = 0;
    int advancedFingerprintScope = 1;
    int minFontSize = 0;
    std::string customStyleSheetPath;
    int defaultEncoding = 0; // 0=UTF-8, 1=ISO Latin 1, 2=Win Latin 1, 3=ISO Latin 2, 4=Shift JIS
    bool aiAllowPrivate = false;
    bool aiAllowScripts = true;
    static constexpr int fontSizes[] = {9,10,11,12,14,16,18,24};
    bool stripLinks(bool privateMode) const {
        return stripTrackingParameters || (advancedFingerprint && (advancedFingerprintScope == 1 || privateMode));
    }

    std::string tabLayout = "compact";
    int openPagesInTabs = 0, autoCloseTabs = 0;
    bool activateNewTabs = false, cmdNumberSwitch = true, alwaysShowTabTitles = false;
    bool refractiveGlassToolbar = false;
    float refractiveGlassFrost = 0.0f;
    bool disableToolbarGlassHDR = false;
    int autoCloseSeconds() const {
        switch (autoCloseTabs) {
        case 1: return 86400;
        case 2: return 7*86400;
        case 3: return 30*86400;
        default: return 0;
        }
    }
    bool showFavoritesBar = false;
    bool showFullWebsiteAddress = false;
    bool showColorInCompactTabBar = true;
    bool showRecentlyViewed = true;
    std::vector<std::string> hiddenRecentTopics;
    bool showBackgroundImage = false;
    std::string customWallpaperPath;
    bool showFavoritesInStartPage = true;
    bool showRecentlyClosedInStartPage = true;
    bool showPrivacyReportInStartPage = true;
    bool showReadingListInStartPage = true;
    bool showSuggestionsInStartPage = true;
    bool showFrequentlyVisited = false;
    bool dismissedDefaultBrowserBanner = false;
    start_page::Order startPageOrder = start_page::defaultOrder;
    int startPageWallpaperIndex = 0;

    bool showDevelopMenu = false;
    bool enableJavaScript = true;
    float defaultPageZoom = 1.0f;

    SiteSettings defaultSite;
    std::unordered_map<std::string, SiteSettings> perSite;
    SiteSettings defaultSiteSettings() const;
    SiteSettings siteSettingsForHost(const std::string& host) const;
};

class BrowserSettingsStore {
public:
    BrowserSettingsStore();

    bool load();
    bool save() const;

    BrowserSettingsData& data() { return data_; }
    const BrowserSettingsData& data() const { return data_; }

    SiteSettings siteSettingsForHost(const std::string& host) const;
    void setSiteSettingsForHost(const std::string& host, const SiteSettings& s);
    void setWebsitePolicy(const std::string& host, WebsitePolicy policy, int index);
    void removeWebsitePolicy(const std::string& host, WebsitePolicy policy);
    void setDefaultWebsitePolicy(WebsitePolicy policy, int index);

    static std::string appSupportDir();
    static bool isNewInstallation();
    static std::string iconCacheDir();
    static std::filesystem::path componentsDir();
    static std::string normalizeHost(const std::string& rawHost);
    static const std::vector<SearchEngineInfo>& searchEngines();
    static const SearchEngineInfo& searchEngineInfo(SearchEngineId id);
    static std::string buildSearchUrl(SearchEngineId id, const std::string& query);
    static bool isLocalHostInput(const std::string& input);
    static std::string resolveInputToUrl(SearchEngineId id, const std::string& input);
    static std::string extractHost(const std::string& url);
    static std::string urlEncode(const std::string& text);

private:
    std::string filePath_;
    BrowserSettingsData data_;
};

using BrowserSettings = BrowserSettingsStore;

} // namespace safarium
