#include "browser_settings.hpp"
#include "json_lite.hpp"

#include <algorithm>
#include <cctype>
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
    std::filesystem::path executable(path.data());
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
        } else if (c == ' ') {
            out.push_back('+');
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
    if (colon != std::string::npos) s = s.substr(0, colon);
    return toLowerCopy(s);
}

std::string BrowserSettingsStore::resolveInputToUrl(SearchEngineId id, const std::string& rawInput) {
    std::string s = trimCopy(rawInput);
    if (s.empty()) return "safarium://start";

    std::string lower = toLowerCopy(s);
    if (lower == "start" || lower == "start page" || lower == "safarium://start") {
        return "safarium://start";
    }
    if (lower == "history" || lower == "safarium://history") {
        return "safarium://history";
    }
    if (lower.rfind("http:", 0) == 0 || lower.rfind("https:", 0) == 0 ||
        lower.rfind("file:", 0) == 0 || lower.rfind("safarium:", 0) == 0 ||
        lower.rfind("about:", 0) == 0 || lower.rfind("data:", 0) == 0) {
        return s;
    }

    bool hasSpace = (s.find(' ') != std::string::npos);
    bool looksLikeLocalhost = (lower == "localhost" || lower.rfind("localhost:", 0) == 0 ||
                               lower.rfind("127.0.0.1", 0) == 0);
    bool hasDot = (s.find('.') != std::string::npos && s.front() != '.' && s.back() != '.');
    if (!hasSpace && (looksLikeLocalhost || hasDot)) {
        return std::string(looksLikeLocalhost ? "http:" : "https:") + "//" + s;
    }
    return buildSearchUrl(id, s);
}

SiteSettings BrowserSettingsStore::siteSettingsForHost(const std::string& host) const {
    std::string key = normalizeHost(host);
    auto it = data_.perSite.find(key);
    if (it != data_.perSite.end()) return it->second;
    SiteSettings s;
    s.pageZoom = data_.defaultPageZoom;
    return s;
}

void BrowserSettingsStore::setSiteSettingsForHost(const std::string& host, const SiteSettings& s) {
    if (host.empty()) return;
    data_.perSite[normalizeHost(host)] = s;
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

    readStr("newWindowsOpenWith", data_.newWindowsOpenWith);
    readStr("newTabsOpenWith", data_.newTabsOpenWith);
    readStr("homepage", data_.homepage);
    readStr("downloadsLocation", data_.downloadsLocation);
    readBool("openSafeFiles", data_.openSafeFiles);
    readBool("restoreSessionOnLaunch", data_.restoreSessionOnLaunch);

    if (root.has("searchEngine") && root.get("searchEngine").isNumber()) {
        int idx = root.get("searchEngine").asInt();
        if (idx >= 0 && idx <= static_cast<int>(SearchEngineId::Brave)) {
            data_.searchEngine = static_cast<SearchEngineId>(idx);
        }
    }
    readBool("includeSearchSuggestions", data_.includeSearchSuggestions);
    readBool("preloadTopHit", data_.preloadTopHit);
    readBool("quickWebsiteSearch", data_.quickWebsiteSearch);

    readBool("preventCrossSiteTracking", data_.preventCrossSiteTracking);
    readBool("hideIPAddressFromTrackers", data_.hideIPAddressFromTrackers);
    readBool("upgradeToHTTPS", data_.upgradeToHTTPS);
    readBool("stripTrackingParameters", data_.stripTrackingParameters);
    readBool("blockAllCookies", data_.blockAllCookies);
    readBool("fraudulentWebsiteWarning", data_.fraudulentWebsiteWarning);
    readBool("enablePrivacyReport", data_.enablePrivacyReport);

    readBool("showFullWebsiteAddress", data_.showFullWebsiteAddress);
    readBool("showColorInCompactTabBar", data_.showColorInCompactTabBar);
    readBool("showRecentlyViewed", data_.showRecentlyViewed);
    readBool("showBackgroundImage", data_.showBackgroundImage);
    readStr("customWallpaperPath", data_.customWallpaperPath);
    readBool("showFavoritesInStartPage", data_.showFavoritesInStartPage);
    readBool("showPrivacyReportInStartPage", data_.showPrivacyReportInStartPage);
    readBool("showReadingListInStartPage", data_.showReadingListInStartPage);
    readBool("showSuggestionsInStartPage", data_.showSuggestionsInStartPage);
    if (root.has("startPageWallpaperIndex") && root.get("startPageWallpaperIndex").isNumber()) {
        data_.startPageWallpaperIndex = root.get("startPageWallpaperIndex").asInt();
    }

    readBool("showDevelopMenu", data_.showDevelopMenu);
    readBool("enableJavaScript", data_.enableJavaScript);
    readNum("defaultPageZoom", data_.defaultPageZoom);

    if (root.has("perSite") && root.get("perSite").isObject()) {
        data_.perSite.clear();
        for (const auto& [host, val] : root.get("perSite").oval) {
            if (!val.isObject()) continue;
            SiteSettings s;
            if (val.has("pageZoom")) s.pageZoom = static_cast<float>(val.get("pageZoom").asDouble(1.0));
            if (val.has("contentBlockers")) s.contentBlockers = val.get("contentBlockers").asBool(true);
            s.readerAuto = val.get("readerAuto").asBool(false);
            if (val.has("popUpBlocker")) s.popUpBlocker = val.get("popUpBlocker").asBool(true);
            if (val.has("camera")) s.camera = val.get("camera").asString("Ask");
            if (val.has("microphone")) s.microphone = val.get("microphone").asString("Ask");
            if (val.has("location")) s.location = val.get("location").asString("Ask");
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
    root["newWindowsOpenWith"] = Json(data_.newWindowsOpenWith);
    root["newTabsOpenWith"] = Json(data_.newTabsOpenWith);
    root["homepage"] = Json(data_.homepage);
    root["downloadsLocation"] = Json(data_.downloadsLocation);
    root["openSafeFiles"] = Json(data_.openSafeFiles);
    root["restoreSessionOnLaunch"] = Json(data_.restoreSessionOnLaunch);

    root["searchEngine"] = Json(static_cast<int>(data_.searchEngine));
    root["includeSearchSuggestions"] = Json(data_.includeSearchSuggestions);
    root["preloadTopHit"] = Json(data_.preloadTopHit);
    root["quickWebsiteSearch"] = Json(data_.quickWebsiteSearch);

    root["preventCrossSiteTracking"] = Json(data_.preventCrossSiteTracking);
    root["hideIPAddressFromTrackers"] = Json(data_.hideIPAddressFromTrackers);
    root["upgradeToHTTPS"] = Json(data_.upgradeToHTTPS);
    root["stripTrackingParameters"] = Json(data_.stripTrackingParameters);
    root["blockAllCookies"] = Json(data_.blockAllCookies);
    root["fraudulentWebsiteWarning"] = Json(data_.fraudulentWebsiteWarning);
    root["enablePrivacyReport"] = Json(data_.enablePrivacyReport);

    root["showFullWebsiteAddress"] = Json(data_.showFullWebsiteAddress);
    root["showColorInCompactTabBar"] = Json(data_.showColorInCompactTabBar);
    root["showRecentlyViewed"] = Json(data_.showRecentlyViewed);
    root["showBackgroundImage"] = Json(data_.showBackgroundImage);
    root["customWallpaperPath"] = Json(data_.customWallpaperPath);
    root["showFavoritesInStartPage"] = Json(data_.showFavoritesInStartPage);
    root["showPrivacyReportInStartPage"] = Json(data_.showPrivacyReportInStartPage);
    root["showReadingListInStartPage"] = Json(data_.showReadingListInStartPage);
    root["showSuggestionsInStartPage"] = Json(data_.showSuggestionsInStartPage);
    root["startPageWallpaperIndex"] = Json(data_.startPageWallpaperIndex);

    root["showDevelopMenu"] = Json(data_.showDevelopMenu);
    root["enableJavaScript"] = Json(data_.enableJavaScript);
    root["defaultPageZoom"] = Json(static_cast<double>(data_.defaultPageZoom));

    Json perSite = Json::object();
    for (const auto& [host, s] : data_.perSite) {
        Json obj = Json::object();
        obj["pageZoom"] = Json(static_cast<double>(s.pageZoom));
        obj["contentBlockers"] = Json(s.contentBlockers);
        obj["readerAuto"] = Json(s.readerAuto);
        obj["popUpBlocker"] = Json(s.popUpBlocker);
        obj["camera"] = Json(s.camera);
        obj["microphone"] = Json(s.microphone);
        obj["location"] = Json(s.location);
        obj["autoplay"] = Json(s.autoplay);
        perSite[host] = std::move(obj);
    }
    root["perSite"] = std::move(perSite);

    return Json::saveFile(filePath_, root, 2);
}

} // namespace safarium
