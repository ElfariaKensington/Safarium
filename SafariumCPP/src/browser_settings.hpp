#pragma once

#include <filesystem>
#include <string>
#include <unordered_map>
#include <vector>

namespace safarium {

enum class SearchEngineId {
    Google = 0,
    DuckDuckGo,
    Bing,
    Yahoo,
    Ecosia,
    Startpage,
    Brave
};

struct SearchEngineInfo {
    SearchEngineId id = SearchEngineId::Google;
    std::string name;
    std::string host;
    std::string queryPath;
};

struct SiteSettings {
    float pageZoom = 1.0f;
    bool contentBlockers = true;
    bool readerAuto = false;
    bool popUpBlocker = true;
    std::string camera = "Ask";
    std::string microphone = "Ask";
    std::string location = "Ask";
    std::string autoplay = "Stop Media with Sound";
};

struct BrowserSettingsData {
    std::string newWindowsOpenWith = "Start Page";
    std::string newTabsOpenWith = "Start Page";
    std::string homepage;
    std::string downloadsLocation;
    bool openSafeFiles = false;
    bool restoreSessionOnLaunch = true;

    SearchEngineId searchEngine = SearchEngineId::Google;
    bool includeSearchSuggestions = true;
    bool preloadTopHit = true;
    bool quickWebsiteSearch = true;

    bool preventCrossSiteTracking = true;
    bool hideIPAddressFromTrackers = true;
    bool upgradeToHTTPS = true;
    bool stripTrackingParameters = true;
    bool blockAllCookies = false;
    bool fraudulentWebsiteWarning = true;
    bool enablePrivacyReport = true;

    bool showFullWebsiteAddress = false;
    bool showColorInCompactTabBar = true;
    bool showRecentlyViewed = true;
    bool showBackgroundImage = false;
    std::string customWallpaperPath;
    bool showFavoritesInStartPage = true;
    bool showPrivacyReportInStartPage = true;
    bool showReadingListInStartPage = true;
    bool showSuggestionsInStartPage = true;
    int startPageWallpaperIndex = 0;

    bool showDevelopMenu = false;
    bool enableJavaScript = true;
    float defaultPageZoom = 1.0f;

    std::unordered_map<std::string, SiteSettings> perSite;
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

    static std::string appSupportDir();
    static std::filesystem::path componentsDir();
    static std::string normalizeHost(const std::string& rawHost);
    static const std::vector<SearchEngineInfo>& searchEngines();
    static const SearchEngineInfo& searchEngineInfo(SearchEngineId id);
    static std::string buildSearchUrl(SearchEngineId id, const std::string& query);
    static std::string resolveInputToUrl(SearchEngineId id, const std::string& input);
    static std::string extractHost(const std::string& url);
    static std::string urlEncode(const std::string& text);

private:
    std::string filePath_;
    BrowserSettingsData data_;
};

using BrowserSettings = BrowserSettingsStore;

} // namespace safarium
