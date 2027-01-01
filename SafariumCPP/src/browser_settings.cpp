#include "browser_settings.hpp"
#include "store_json.hpp"
#include "SXPrivacyEngine.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#ifdef _WIN32
#include <windows.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

namespace safarium {

namespace {

constexpr std::array<std::string_view, start_page::Count> sectionKeys{
    "favorites", "recentlyViewed", "suggestions", "privacyReport", "readingList", "recentlyClosed"
};

std::string userHomeDir() {
#if defined(_WIN32)
    if (const char* p = std::getenv("USERPROFILE")) return p;
    if (const char* p = std::getenv("HOMEPATH")) return p;
    return ".";
#else
    if (const char* p = std::getenv("HOME")) return p;
    return ".";
#endif
}

std::string defaultDownloadsDir() {
    return userHomeDir() + "/Downloads";
}

std::string trimCopy(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

std::string toLowerCopy(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

} // namespace

std::filesystem::path BrowserSettingsStore::componentsDir() {
#ifdef _WIN32
    wchar_t path[32768];
    DWORD n = GetModuleFileNameW(nullptr, path, 32768);
    if (!n || n == 32768) throw std::runtime_error("Cannot locate Safarium executable");
    std::filesystem::path executable(path);
#elif defined(__APPLE__)
    uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::vector<char> path(size);
    _NSGetExecutablePath(path.data(), &size);
    const auto executable = std::filesystem::canonical(path.data());
    const auto bin = executable.parent_path();
    if (bin.filename() == "MacOS" && bin.parent_path().filename() == "Contents")
        return bin.parent_path() / "Resources" / "Assets" / "Components";
    if (std::filesystem::exists(bin / "Safarium.app"))
        return bin / "Safarium.app/Contents/Resources/Assets/Components";
#else
    auto executable = std::filesystem::read_symlink("/proc/self/exe");
#endif
    return executable.parent_path() / "Assets" / "Components";
}

std::string BrowserSettingsStore::appSupportDir() {
    if (const char* overrideDir = std::getenv("SAFARIUM_PROFILE_DIR"); overrideDir && *overrideDir) {
        return std::string(overrideDir);
    }
#if defined(__APPLE__)
    return userHomeDir() + "/Library/Application Support/SafariumCPP";
#elif defined(_WIN32)
    if (const char* appdata = std::getenv("APPDATA")) {
        return std::string(appdata) + "/Safarium";
    }
    return userHomeDir() + "/AppData/Roaming/Safarium";
#else
    if (const char* xdg = std::getenv("XDG_CONFIG_HOME")) {
        return std::string(xdg) + "/Safarium";
    }
    return userHomeDir() + "/.config/Safarium";
#endif
}

bool BrowserSettingsStore::isNewInstallation() {
    // Check before the profile creates any stores. A missing or unreadable
    // settings file alone does not make an existing installation new.
    const std::filesystem::path dir(appSupportDir());
    std::error_code ec;
    if (!std::filesystem::exists(dir, ec)) return !ec;
    return std::filesystem::is_directory(dir, ec) && std::filesystem::is_empty(dir, ec);
}

std::string BrowserSettingsStore::iconCacheDir() {
#if defined(__APPLE__)
    if (!std::getenv("SAFARIUM_PROFILE_DIR")) return userHomeDir() + "/Library/Caches/Safarium";
#endif
    return appSupportDir() + "/Cache";
}

std::string BrowserSettingsStore::normalizeHost(const std::string& rawHost) {
    std::string h = extractHost(rawHost);
    if (h.rfind("www.", 0) == 0 && h.size() > 4) h = h.substr(4);
    return h;
}

BrowserSettingsStore::BrowserSettingsStore() {
    filePath_ = appSupportDir() + "/settings-cpp.json";
    data_.homepage = "safarium://start";
    data_.downloadsLocation = defaultDownloadsDir();
    load();
}

const std::vector<SearchEngineInfo>& BrowserSettingsStore::searchEngines() {
    static const std::vector<SearchEngineInfo> kEngines = {
        {SearchEngineId::Google,     "Google",     "www.google.com",     "/search?q="},
        {SearchEngineId::DuckDuckGo, "DuckDuckGo", "duckduckgo.com",     "/?q="},
        {SearchEngineId::Bing,       "Bing",       "www.bing.com",       "/search?q="},
        {SearchEngineId::Yahoo,      "Yahoo",      "search.yahoo.com",   "/search?p="},
        {SearchEngineId::Ecosia,     "Ecosia",     "www.ecosia.org",     "/search?q="},
        {SearchEngineId::Perplexity, "Perplexity", "www.perplexity.ai",  "/search?q="},
        {SearchEngineId::Kagi,       "Kagi",       "kagi.com",           "/search?q="},
        {SearchEngineId::Startpage,  "Startpage",  "www.startpage.com",  "/do/search?q="},
        {SearchEngineId::Brave,      "Brave",      "search.brave.com",   "/search?q="},
    };
    return kEngines;
}

const SearchEngineInfo& BrowserSettingsStore::searchEngineInfo(SearchEngineId id) {
    const auto& all = searchEngines();
    for (const auto& e : all) {
        if (e.id == id) return e;
    }
    return all.front();
}

std::string BrowserSettingsStore::urlEncode(const std::string& text) {
    std::string out;
    out.reserve(text.size() * 2);
    for (unsigned char c : text) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            char buf[4];
            std::snprintf(buf, sizeof(buf), "%%%02X", c);
            out.append(buf);
        }
    }
    return out;
}

std::string BrowserSettingsStore::buildSearchUrl(SearchEngineId id, const std::string& query) {
    const auto& info = searchEngineInfo(id);
    return std::string("https:") + "//" + info.host + info.queryPath + urlEncode(query);
}

std::string BrowserSettingsStore::extractHost(const std::string& url) {
    std::string s = trimCopy(url);
    auto pos = s.find("://");
    if (pos != std::string::npos) s = s.substr(pos + 3);
    auto slash = s.find_first_of("/?#");
    if (slash != std::string::npos) s = s.substr(0, slash);
    auto at = s.rfind('@');
    if (at != std::string::npos) s = s.substr(at + 1);
    auto colon = s.rfind(':');
    if (colon != std::string::npos && (s.front() != '[' || s.find(']') < colon) &&
        (s.front() == '[' || s.find(':') == colon)) s.resize(colon);
    return toLowerCopy(s);
}

// Split only the authority. A port or a dot in the path must not affect host classification.
static bool validAuthority(std::string_view authority) {
    if (authority.empty() || authority.find_first_of(" \t\r\n\\") != std::string_view::npos) return false;
    if (auto at = authority.rfind('@'); at != std::string_view::npos) authority.remove_prefix(at + 1);
    if (authority.empty()) return false;
    if (authority.front() == '[') {
        auto end = authority.find(']');
        if (end == std::string_view::npos || authority.substr(1, end - 1).find(':') == std::string_view::npos)
            return false;
        authority.remove_prefix(end + 1);
        if (authority.empty()) return true;
        if (authority.front() != ':') return false;
    } else {
        auto colon = authority.find(':');
        if (colon == 0 || authority.find_first_of("[]") != std::string_view::npos) return false;
        if (colon == std::string_view::npos) return true;
        authority.remove_prefix(colon);
    }
    authority.remove_prefix(1);
    return !authority.empty() && authority.find_first_not_of("0123456789") == std::string_view::npos;
}

bool BrowserSettingsStore::isLocalHostInput(const std::string& input) {
    auto authority = input.substr(0, input.find_first_of("/?#"));
    return validAuthority(authority) && authority.find('@') == std::string::npos &&
           sx::privacy::IsIPAddressOrLocalhost(extractHost(authority));
}

std::string BrowserSettingsStore::resolveInputToUrl(SearchEngineId id, const std::string& rawInput) {
    const auto s = trimCopy(rawInput);
    if (s.empty()) return "safarium://start";
    const auto scheme = sx::privacy::ExtractSchemeFromURL(s);
    const bool explicitURL = !scheme.empty() && std::isalpha(static_cast<unsigned char>(s.front())) &&
                             s.compare(scheme.size(), 3, "://") == 0;
    if (s.find_first_of("\t\n\r") != std::string::npos || scheme == "javascript")
        return buildSearchUrl(id, s);
    if (scheme == "about" || scheme == "view-source" || scheme == "mailto" || scheme == "tel" ||
        scheme == "sms" || scheme == "facetime" || scheme == "data") return s;
    if (explicitURL) {
        auto start = scheme.size() + 3;
        auto authority = std::string_view(s).substr(start, s.find_first_of("/?#", start) - start);
        if (authority.empty() ? scheme != "https" && scheme != "http" : validAuthority(authority)) return s;
        return buildSearchUrl(id, s);
    }
    if (s.find(' ') == std::string::npos) {
        if (isLocalHostInput(s)) return "http://" + s;
        auto authority = std::string_view(s).substr(0, s.find_first_of("/?#"));
        if (authority.find('.') != std::string_view::npos && validAuthority(authority)) return "https://" + s;
    }
    return buildSearchUrl(id, s);
}

namespace {
constexpr int websiteZoomLevels[] = {50,75,85,100,115,125,150,175,200,250,300};
int permissionIndex(const std::string& value) {
    return value == "Allow" ? 2 : value == "Deny" ? 1 : 0;
}
const char* permissionValue(int index) {
    constexpr const char* values[] = {"Ask", "Deny", "Allow"};
    return values[std::clamp(index, 0, 2)];
}
}

int SiteSettings::policyIndex(WebsitePolicy policy) const {
    switch (policy) {
        case WebsitePolicy::ContentBlockers: return contentBlockers ? 0 : 1;
        case WebsitePolicy::AutoPlay: return autoplay == "Allow All Auto-Play" ? 0 : autoplay == "Never Auto-Play" ? 2 : 1;
        case WebsitePolicy::PageZoom: {
            int best = 0;
            for (int i = 1; i < int(std::size(websiteZoomLevels)); ++i)
                if (std::abs(websiteZoomLevels[i] - pageZoom * 100) < std::abs(websiteZoomLevels[best] - pageZoom * 100)) best = i;
            return best;
        }
        case WebsitePolicy::Camera: return permissionIndex(camera);
        case WebsitePolicy::Microphone: return permissionIndex(microphone);
        case WebsitePolicy::ScreenSharing: return permissionIndex(screenSharing);
        case WebsitePolicy::Location: return permissionIndex(location);
        case WebsitePolicy::Downloads: return permissionIndex(downloads);
        case WebsitePolicy::Popups: return !popUpBlocker ? 2 : notifyBlockedPopups ? 0 : 1;
        case WebsitePolicy::Notifications: return permissionIndex(notifications);
        case WebsitePolicy::Count: return 0;
    }
    return 0;
}
void SiteSettings::setPolicyIndex(WebsitePolicy policy, int index) {
    switch (policy) {
        case WebsitePolicy::ContentBlockers: contentBlockers = index == 0; break;
        case WebsitePolicy::AutoPlay: {
            constexpr const char* choices[] = {"Allow All Auto-Play", "Stop Media with Sound", "Never Auto-Play"};
            autoplay = choices[std::clamp(index, 0, 2)]; break;
        }
        case WebsitePolicy::PageZoom: pageZoom = websiteZoomLevels[std::clamp(index, 0, int(std::size(websiteZoomLevels)) - 1)] / 100.f; break;
        case WebsitePolicy::Camera: camera = permissionValue(index); break;
        case WebsitePolicy::Microphone: microphone = permissionValue(index); break;
        case WebsitePolicy::ScreenSharing: screenSharing = permissionValue(index); break;
        case WebsitePolicy::Location: location = permissionValue(index); break;
        case WebsitePolicy::Downloads: downloads = permissionValue(index); break;
        case WebsitePolicy::Popups: popUpBlocker = index != 2; notifyBlockedPopups = index == 0; break;
        case WebsitePolicy::Notifications: notifications = permissionValue(index); break;
        case WebsitePolicy::Count: break;
    }
}
void SiteSettings::copyPolicy(WebsitePolicy policy, const SiteSettings& other) {
    if (policy == WebsitePolicy::PageZoom) pageZoom = other.pageZoom;
    else setPolicyIndex(policy, other.policyIndex(policy));
}
SiteSettings BrowserSettingsData::defaultSiteSettings() const {
    auto site = defaultSite;
    site.pageZoom = defaultPageZoom;
    return site;
}
SiteSettings BrowserSettingsData::siteSettingsForHost(const std::string& host) const {
    auto result = defaultSiteSettings();
    auto found = perSite.find(BrowserSettingsStore::normalizeHost(host));
    if (found == perSite.end()) return result;
    const auto& record = found->second;
    result.readerAuto = record.readerAuto;
    result.adaptiveDarkMode = record.adaptiveDarkMode;
    result.configuredPolicies = record.configuredPolicies;
    for (unsigned i = 0; i < static_cast<unsigned>(WebsitePolicy::Count); ++i) {
        auto policy = static_cast<WebsitePolicy>(i);
        if (record.configuredPolicies & websitePolicyBit(policy)) result.copyPolicy(policy, record);
    }
    return result;
}
SiteSettings BrowserSettingsStore::siteSettingsForHost(const std::string& host) const {
    return data_.siteSettingsForHost(host);
}
void BrowserSettingsStore::setSiteSettingsForHost(const std::string& host, const SiteSettings& s) {
    const auto key = normalizeHost(host);
    if (key.empty()) return;
    auto previous = data_.siteSettingsForHost(key);
    auto& record = data_.perSite[key];
    record.readerAuto = s.readerAuto;
    record.adaptiveDarkMode = s.adaptiveDarkMode;
    for (unsigned i = 0; i < static_cast<unsigned>(WebsitePolicy::Count); ++i) {
        auto policy = static_cast<WebsitePolicy>(i);
        bool changed = policy == WebsitePolicy::PageZoom ? previous.pageZoom != s.pageZoom :
            previous.policyIndex(policy) != s.policyIndex(policy);
        if (changed) {
            record.copyPolicy(policy, s);
            record.configuredPolicies |= websitePolicyBit(policy);
        }
    }
    save();
}
void BrowserSettingsStore::setWebsitePolicy(const std::string& host, WebsitePolicy policy, int index) {
    const auto key = normalizeHost(host);
    if (key.empty() || policy == WebsitePolicy::Count) return;
    auto& record = data_.perSite[key];
    record.setPolicyIndex(policy, index);
    record.configuredPolicies |= websitePolicyBit(policy);
    save();
}
void BrowserSettingsStore::removeWebsitePolicy(const std::string& host, WebsitePolicy policy) {
    auto it = data_.perSite.find(normalizeHost(host));
    if (it == data_.perSite.end()) return;
    it->second.configuredPolicies &= ~websitePolicyBit(policy);
    if (!it->second.configuredPolicies && !it->second.readerAuto && !it->second.adaptiveDarkMode) data_.perSite.erase(it);
    save();
}
void BrowserSettingsStore::setDefaultWebsitePolicy(WebsitePolicy policy, int index) {
    data_.defaultSite.setPolicyIndex(policy, index);
    data_.defaultSite.configuredPolicies |= websitePolicyBit(policy);
    if (policy == WebsitePolicy::PageZoom) data_.defaultPageZoom = data_.defaultSite.pageZoom;
    save();
}

bool BrowserSettingsStore::load() {
    Json root;
    if (!Json::loadFile(filePath_, root) || !root.isObject()) return false;

    auto readStr = [&](const char* k, std::string& dst) {
        if (root.has(k) && root.get(k).isString()) dst = root.get(k).asString();
    };
    auto readBool = [&](const char* k, bool& dst) {
        if (root.has(k) && root.get(k).isBool()) dst = root.get(k).asBool();
    };
    auto readNum = [&](const char* k, float& dst) {
        if (root.has(k) && root.get(k).isNumber()) dst = static_cast<float>(root.get(k).asDouble());
    };

    data_.welcomePending = root.get("welcomePending").asBool(false);
    readStr("newWindowsOpenWith", data_.newWindowsOpenWith);
    readStr("newTabsOpenWith", data_.newTabsOpenWith);
    readStr("homepage", data_.homepage);
    readStr("downloadsLocation", data_.downloadsLocation);
    readBool("openSafeFiles", data_.openSafeFiles);
    readBool("restoreSessionOnLaunch", data_.restoreSessionOnLaunch);
    if (root.has("opensWith")) {
        data_.opensWith = std::clamp(root.get("opensWith").asInt(0), 0, 3);
        data_.restoreSessionOnLaunch = (data_.opensWith == 0 || data_.opensWith == 1);
    } else {
        data_.opensWith = data_.restoreSessionOnLaunch ? 0 : 2;
    }
    data_.removeHistoryItems = std::clamp(root.get("removeHistoryItems").asInt(4), 0, 5);
    data_.removeDownloadItems = std::clamp(root.get("removeDownloadItems").asInt(0), 0, 3);
    readBool("useStockSafariAppIcon", data_.useStockSafariAppIcon);
    readBool("useSafariAppName", data_.useSafariAppName);
    readBool("pullToRefresh", data_.pullToRefresh);
    readBool("dismissedDefaultBrowserBanner", data_.dismissedDefaultBrowserBanner);

    auto readEngine = [&](const char* key, SearchEngineId fallback) {
        int idx = root.get(key).asInt(static_cast<int>(fallback));
        // The first C++ profiles used 5 and 6 for Startpage and Brave.
        if (!root.has("searchEngineVersion") && (idx == 5 || idx == 6)) idx += 2;
        return idx >= 0 && idx < int(searchEngines().size()) ? static_cast<SearchEngineId>(idx) : fallback;
    };
    data_.searchEngine = readEngine("searchEngine", SearchEngineId::Google);
    data_.privateSearchEngine = readEngine("privateSearchEngine", SearchEngineId::DuckDuckGo);
    readBool("samePrivateSearch", data_.samePrivateSearch);
    readBool("includeSearchSuggestions", data_.includeSearchSuggestions);
    // Preserve the selection made before the layout was named GoldenGate.
    readBool("safariSuggestionLayout", data_.goldenGateSuggestionLayout);
    readBool("goldenGateSuggestionLayout", data_.goldenGateSuggestionLayout);
    readBool("showFavoritesInSearch", data_.showFavoritesInSearch);
    readBool("preloadTopHit", data_.preloadTopHit);
    readBool("quickWebsiteSearch", data_.quickWebsiteSearch);

    readBool("preventCrossSiteTracking", data_.preventCrossSiteTracking);
    readBool("hideIPAddressFromTrackers", data_.hideIPAddressFromTrackers);
    readBool("upgradeToHTTPS", data_.upgradeToHTTPS);
    readBool("stripTrackingParameters", data_.stripTrackingParameters);
    readBool("blockAllCookies", data_.blockAllCookies);
    readBool("fraudulentWebsiteWarning", data_.fraudulentWebsiteWarning);
    readBool("enablePrivacyReport", data_.enablePrivacyReport);
    readBool("referrerTrimming", data_.referrerTrimming);
    readBool("warnHTTP", data_.warnHTTP);
    readBool("minFontEnabled", data_.minFontEnabled);
    readBool("advancedFingerprint", data_.advancedFingerprint);
    readBool("globalPrivacyControl", data_.globalPrivacyControl);
    readBool("autofillPasswords", data_.autofillPasswords);
    readBool("autofillAddresses", data_.autofillAddresses);
    readBool("autofillCards", data_.autofillCards);
    readBool("tabHighlightsAll", data_.tabHighlightsAll);
    readBool("devAllowUnsigned", data_.devAllowUnsigned);
    readBool("devSeparateDevTools", data_.devSeparateDevTools);
    readStr("devToolsDockMode", data_.devToolsDockMode);
    readBool("devDisableCache", data_.devDisableCache);
    data_.privacyProtectionLevel = std::clamp(root.get("privacyProtectionLevel").asInt(0), 0, 1);
    data_.advancedFingerprintScope = std::clamp(root.get("advancedFingerprintScope").asInt(1), 0, 1);
    data_.minFontSize = std::clamp(root.get("minFontSize").asInt(0), 0, 7);
    readStr("customStyleSheetPath", data_.customStyleSheetPath);
    data_.defaultEncoding = std::clamp(root.get("defaultEncoding").asInt(0), 0, 4);
    readBool("aiAllowPrivate", data_.aiAllowPrivate);
    readBool("aiAllowScripts", data_.aiAllowScripts);

    auto readLayout = [&](const char* name, ExtensionToolbarLayout& layout) {
        const auto& value = root.get(name);
        layout = {};
        for (const auto& id : value.get("order").aval) if (id.isString()) layout.order.push_back(id.sval);
        for (const auto& [id, zone] : value.get("zones").oval)
            if (zone.isString()) layout.zones[id] = ExtensionToolbarLayout::standaloneZone(zone.sval);
        for (const auto& id : value.get("hidden").aval) if (id.isString()) layout.hidden.push_back(id.sval);
    };
    readLayout("extensionToolbar", data_.extensionToolbar);
    readLayout("privateExtensionToolbar", data_.privateExtensionToolbar);
    readStr("tabLayout",data_.tabLayout);
    if (data_.tabLayout != "separate" && data_.tabLayout != "vertical") data_.tabLayout = "compact";
    data_.openPagesInTabs = root.get("openPagesInTabs").asInt();
    if (data_.openPagesInTabs < 0 || data_.openPagesInTabs > 2) data_.openPagesInTabs = 0;
    data_.autoCloseTabs = root.get("autoCloseTabs").asInt();
    if (data_.autoCloseTabs < 0 || data_.autoCloseTabs > 3) data_.autoCloseTabs = 0;
    readBool("activateNewTabs",data_.activateNewTabs);
    readBool("cmdNumberSwitch",data_.cmdNumberSwitch);
    readBool("alwaysShowTabTitles",data_.alwaysShowTabTitles);
    readBool("showFavoritesBar", data_.showFavoritesBar);
    readBool("showFullWebsiteAddress", data_.showFullWebsiteAddress);
    readBool("showColorInCompactTabBar", data_.showColorInCompactTabBar);
    readBool("showRecentlyViewed", data_.showRecentlyViewed);
    data_.hiddenRecentTopics.clear();
    if (root.has("hiddenRecentTopics") && root.get("hiddenRecentTopics").isArray()) {
        for (const auto& item : root.get("hiddenRecentTopics").aval) {
            if (!item.isString()) continue;
            const auto host = normalizeHost(item.sval);
            if (!host.empty() && std::find(data_.hiddenRecentTopics.begin(), data_.hiddenRecentTopics.end(), host) == data_.hiddenRecentTopics.end())
                data_.hiddenRecentTopics.push_back(host);
        }
    }
    readBool("showBackgroundImage", data_.showBackgroundImage);
    readStr("customWallpaperPath", data_.customWallpaperPath);
    readBool("showFavoritesInStartPage", data_.showFavoritesInStartPage);
    readBool("showRecentlyClosedInStartPage", data_.showRecentlyClosedInStartPage);
    readBool("showPrivacyReportInStartPage", data_.showPrivacyReportInStartPage);
    readBool("showReadingListInStartPage", data_.showReadingListInStartPage);
    readBool("showSuggestionsInStartPage", data_.showSuggestionsInStartPage);
    readBool("showFrequentlyVisited", data_.showFrequentlyVisited);
    // Move each recognized key to the front once. Unknown and repeated keys
    // leave the remaining sections in their default order.
    auto& order = data_.startPageOrder;
    order = start_page::defaultOrder;
    auto insertion = order.begin();
    for (const auto& key : root.get("startPageOrder").aval) {
        if (!key.isString()) continue;
        auto found = std::find_if(insertion, order.end(), [&](auto id) { return sectionKeys[id] == key.sval; });
        if (found == order.end()) continue;
        std::rotate(insertion, found, found + 1);
        ++insertion;
    }
    if (root.has("startPageWallpaperIndex") && root.get("startPageWallpaperIndex").isNumber()) {
        data_.startPageWallpaperIndex = root.get("startPageWallpaperIndex").asInt();
    }

    readBool("requireTouchIDForPrivate", data_.requireTouchIDForPrivate);
    readBool("showDevelopMenu", data_.showDevelopMenu);
    readBool("enableJavaScript", data_.enableJavaScript);
    readNum("defaultPageZoom", data_.defaultPageZoom);
    const auto& defaults = root.get("websiteDefaults");
    if (defaults.isObject()) {
        for (unsigned i = 0; i < static_cast<unsigned>(WebsitePolicy::Count); ++i) {
            auto key = std::to_string(i);
            if (defaults.has(key)) {
                auto policy = static_cast<WebsitePolicy>(i);
                data_.defaultSite.setPolicyIndex(policy, defaults.get(key).asInt());
                data_.defaultSite.configuredPolicies |= websitePolicyBit(policy);
            }
        }
    }

    if (root.has("perSite") && root.get("perSite").isObject()) {
        data_.perSite.clear();
        for (const auto& [host, val] : root.get("perSite").oval) {
            if (!val.isObject()) continue;
            SiteSettings s;
            // Legacy records persisted all site fields and always overrode defaults.
            s.configuredPolicies = val.has("configuredPolicies") ?
                uint16_t(val.get("configuredPolicies").asInt()) & allWebsitePolicies : allWebsitePolicies;
            if (val.has("pageZoom")) s.pageZoom = static_cast<float>(val.get("pageZoom").asDouble(1.0));
            if (val.has("contentBlockers")) s.contentBlockers = val.get("contentBlockers").asBool(true);
            s.readerAuto = val.get("readerAuto").asBool(false);
            if (val.has("adaptiveDarkMode")) s.adaptiveDarkMode = val.get("adaptiveDarkMode").asBool(false);
            if (val.has("notifyBlockedPopups")) s.notifyBlockedPopups = val.get("notifyBlockedPopups").asBool(true);
            if (val.has("popUpBlocker")) s.popUpBlocker = val.get("popUpBlocker").asBool(true);
            if (val.has("camera")) s.camera = val.get("camera").asString("Ask");
            if (val.has("microphone")) s.microphone = val.get("microphone").asString("Ask");
            if (val.has("location")) s.location = val.get("location").asString("Ask");
            if (val.has("screenSharing")) s.screenSharing = val.get("screenSharing").asString("Ask");
            if (val.has("notifications")) s.notifications = val.get("notifications").asString("Ask");
            if (val.has("downloads")) s.downloads = val.get("downloads").asString("Ask");
            if (val.has("autoplay")) s.autoplay = val.get("autoplay").asString("Stop Media with Sound");
            data_.perSite[normalizeHost(host)] = s;
        }
    }
    return true;
}

bool BrowserSettingsStore::save() const {
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(filePath_).parent_path(), ec);

    Json root = Json::object();
    if (data_.welcomePending) root["welcomePending"] = true;
    root["newWindowsOpenWith"] = Json(data_.newWindowsOpenWith);
    root["newTabsOpenWith"] = Json(data_.newTabsOpenWith);
    root["homepage"] = Json(data_.homepage);
    root["downloadsLocation"] = Json(data_.downloadsLocation);
    root["openSafeFiles"] = Json(data_.openSafeFiles);
    root["restoreSessionOnLaunch"] = Json(data_.restoreSessionOnLaunch);
    root["opensWith"] = Json(data_.opensWith);
    root["removeHistoryItems"] = Json(data_.removeHistoryItems);
    root["removeDownloadItems"] = Json(data_.removeDownloadItems);
    root["useStockSafariAppIcon"] = Json(data_.useStockSafariAppIcon);
    root["useSafariAppName"] = Json(data_.useSafariAppName);
    root["pullToRefresh"] = Json(data_.pullToRefresh);
    if (data_.dismissedDefaultBrowserBanner) root["dismissedDefaultBrowserBanner"] = Json(true);

    root["searchEngineVersion"] = Json(2);
    root["samePrivateSearch"] = Json(data_.samePrivateSearch);
    root["privateSearchEngine"] = Json(static_cast<int>(data_.privateSearchEngine));
    root["searchEngine"] = Json(static_cast<int>(data_.searchEngine));
    root["includeSearchSuggestions"] = Json(data_.includeSearchSuggestions);
    root["goldenGateSuggestionLayout"] = Json(data_.goldenGateSuggestionLayout);
    root["showFavoritesInSearch"] = Json(data_.showFavoritesInSearch);
    root["preloadTopHit"] = Json(data_.preloadTopHit);
    root["quickWebsiteSearch"] = Json(data_.quickWebsiteSearch);

    root["preventCrossSiteTracking"] = Json(data_.preventCrossSiteTracking);
    root["hideIPAddressFromTrackers"] = Json(data_.hideIPAddressFromTrackers);
    root["upgradeToHTTPS"] = Json(data_.upgradeToHTTPS);
    root["stripTrackingParameters"] = Json(data_.stripTrackingParameters);
    root["blockAllCookies"] = Json(data_.blockAllCookies);
    root["fraudulentWebsiteWarning"] = Json(data_.fraudulentWebsiteWarning);
    root["enablePrivacyReport"] = Json(data_.enablePrivacyReport);
    root["referrerTrimming"] = Json(data_.referrerTrimming);
    root["warnHTTP"] = Json(data_.warnHTTP);
    root["minFontEnabled"] = Json(data_.minFontEnabled);
    root["advancedFingerprint"] = Json(data_.advancedFingerprint);
    root["globalPrivacyControl"] = Json(data_.globalPrivacyControl);
    root["autofillPasswords"] = Json(data_.autofillPasswords);
    root["autofillAddresses"] = Json(data_.autofillAddresses);
    root["autofillCards"] = Json(data_.autofillCards);
    root["tabHighlightsAll"] = Json(data_.tabHighlightsAll);
    root["devAllowUnsigned"] = Json(data_.devAllowUnsigned);
    root["devSeparateDevTools"] = Json(data_.devSeparateDevTools);
    root["devToolsDockMode"] = Json(data_.devToolsDockMode);
    root["devDisableCache"] = Json(data_.devDisableCache);
    root["privacyProtectionLevel"] = Json(data_.privacyProtectionLevel);
    root["advancedFingerprintScope"] = Json(data_.advancedFingerprintScope);
    root["minFontSize"] = Json(data_.minFontSize);
    root["customStyleSheetPath"] = Json(data_.customStyleSheetPath);
    root["defaultEncoding"] = Json(data_.defaultEncoding);
    root["aiAllowPrivate"] = Json(data_.aiAllowPrivate);
    root["aiAllowScripts"] = Json(data_.aiAllowScripts);

    auto writeLayout = [&](const char* name, const ExtensionToolbarLayout& layout) {
        Json value = Json::object();
        value["order"] = Json::array();
        value["hidden"] = Json::array();
        for (const auto& id : layout.order) value["order"].push(Json(id));
        value["zones"] = Json::object();
        for (const auto& [id, zone] : layout.zones)
            value["zones"][id] = Json(std::string(ExtensionToolbarLayout::standaloneZone(zone)));
        for (const auto& id : layout.hidden) value["hidden"].push(Json(id));
        root[name] = std::move(value);
    };
    writeLayout("extensionToolbar", data_.extensionToolbar);
    writeLayout("privateExtensionToolbar", data_.privateExtensionToolbar);
    root["tabLayout"] = data_.tabLayout;
    root["openPagesInTabs"] = data_.openPagesInTabs;
    root["autoCloseTabs"] = data_.autoCloseTabs;
    root["activateNewTabs"] = data_.activateNewTabs;
    root["cmdNumberSwitch"] = data_.cmdNumberSwitch;
    root["alwaysShowTabTitles"] = data_.alwaysShowTabTitles;
    root["showFavoritesBar"] = Json(data_.showFavoritesBar);
    root["showFullWebsiteAddress"] = Json(data_.showFullWebsiteAddress);
    root["showColorInCompactTabBar"] = Json(data_.showColorInCompactTabBar);
    root["showRecentlyViewed"] = Json(data_.showRecentlyViewed);
    root["hiddenRecentTopics"] = Json::array();
    for (const auto& host : data_.hiddenRecentTopics) root["hiddenRecentTopics"].push(Json(host));
    root["showBackgroundImage"] = Json(data_.showBackgroundImage);
    root["customWallpaperPath"] = Json(data_.customWallpaperPath);
    root["showFavoritesInStartPage"] = Json(data_.showFavoritesInStartPage);
    root["showRecentlyClosedInStartPage"] = Json(data_.showRecentlyClosedInStartPage);
    root["showPrivacyReportInStartPage"] = Json(data_.showPrivacyReportInStartPage);
    root["showReadingListInStartPage"] = Json(data_.showReadingListInStartPage);
    root["showSuggestionsInStartPage"] = Json(data_.showSuggestionsInStartPage);
    root["showFrequentlyVisited"] = data_.showFrequentlyVisited;
    root["startPageOrder"] = Json::array();
    for (auto section : data_.startPageOrder) root["startPageOrder"].push(Json(std::string(sectionKeys[section])));
    root["startPageWallpaperIndex"] = Json(data_.startPageWallpaperIndex);

    root["requireTouchIDForPrivate"] = Json(data_.requireTouchIDForPrivate);
    root["showDevelopMenu"] = Json(data_.showDevelopMenu);
    root["enableJavaScript"] = Json(data_.enableJavaScript);
    root["defaultPageZoom"] = Json(static_cast<double>(data_.defaultPageZoom));
    Json defaults = Json::object();
    for (unsigned i = 0; i < static_cast<unsigned>(WebsitePolicy::Count); ++i) {
        auto policy = static_cast<WebsitePolicy>(i);
        if (data_.defaultSite.configuredPolicies & websitePolicyBit(policy))
            defaults[std::to_string(i)] = Json(data_.defaultSiteSettings().policyIndex(policy));
    }
    root["websiteDefaults"] = std::move(defaults);

    Json perSite = Json::object();
    for (const auto& [host, s] : data_.perSite) {
        Json obj = Json::object();
        obj["configuredPolicies"] = Json(int(s.configuredPolicies));
        obj["pageZoom"] = Json(static_cast<double>(s.pageZoom));
        obj["contentBlockers"] = Json(s.contentBlockers);
        obj["readerAuto"] = Json(s.readerAuto);
        obj["adaptiveDarkMode"] = Json(s.adaptiveDarkMode);
        obj["notifyBlockedPopups"] = Json(s.notifyBlockedPopups);
        obj["popUpBlocker"] = Json(s.popUpBlocker);
        obj["camera"] = Json(s.camera);
        obj["microphone"] = Json(s.microphone);
        obj["location"] = Json(s.location);
        obj["screenSharing"] = Json(s.screenSharing);
        obj["notifications"] = Json(s.notifications);
        obj["downloads"] = Json(s.downloads);
        obj["autoplay"] = Json(s.autoplay);
        perSite[host] = std::move(obj);
    }
    root["perSite"] = std::move(perSite);

    return saveStoreJson(filePath_, root);
}

} // namespace safarium
