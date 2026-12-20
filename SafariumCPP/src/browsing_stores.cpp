#include "browsing_stores.hpp"
#include "json_lite.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <set>
#include <unordered_set>

namespace safarium {

namespace {

std::string toLower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

double nowUnix() {
    return static_cast<double>(std::time(nullptr));
}

bool containsICase(const std::string& haystack, const std::string& needle) {
    if (needle.empty()) return true;
    return toLower(haystack).find(toLower(needle)) != std::string::npos;
}

uint32_t parseHexColor(const std::string& hexStr, uint32_t fallback = 0x007AFF) {
    if (hexStr.empty()) return fallback;
    size_t start = (hexStr[0] == '#') ? 1 : 0;
    if (hexStr.size() - start < 6) return fallback;
    char* endPtr = nullptr;
    unsigned long val = std::strtoul(hexStr.c_str() + start, &endPtr, 16);
    if (endPtr == hexStr.c_str() + start) return fallback;
    return static_cast<uint32_t>(val & 0xFFFFFFu);
}

std::string formatHexColor(uint32_t rgb) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "#%06X", static_cast<unsigned>(rgb & 0xFFFFFFu));
    return buf;
}

std::string extractHostLabelFromPattern(const std::string& pattern) {
    if (pattern == "<all_urls>" || pattern.empty()) return {};
    size_t sep = pattern.find("://");
    std::string rest = (sep != std::string::npos) ? pattern.substr(sep + 3) : pattern;
    size_t slash = rest.find('/');
    std::string host = (slash != std::string::npos) ? rest.substr(0, slash) : rest;
    if (host.rfind("*.", 0) == 0) host = host.substr(2);
    if (host == "*" || host.empty()) return {};
    return host;
}

} // namespace

// ============================================================================
// HistoryStore
// ============================================================================

HistoryStore::HistoryStore() {
    filePath_ = BrowserSettingsStore::appSupportDir() + "/browsing-history.json";
    load();
}

bool HistoryStore::load() {
    entries_.clear();
    Json root;
    if (!Json::loadFile(filePath_, root) || !root.isArray()) return false;

    entries_.reserve(root.aval.size());
    for (const auto& item : root.aval) {
        if (!item.isObject()) continue;
        HistoryEntry e;
        e.url = item.get("url").asString();
        if (e.url.empty()) continue;
        e.title = item.get("title").asString();
        e.visitCount = std::max(1, item.get("visitCount").asInt(1));
        if (item.has("lastVisited") && item.get("lastVisited").isNumber()) {
            double raw = item.get("lastVisited").asDouble();
            e.lastVisitedUnix = (raw < 1200000000.0) ? (raw + kCFAbsoluteTimeEpochOffset) : raw;
        }
        if (e.title.empty()) e.title = BrowserSettingsStore::extractHost(e.url);
        entries_.push_back(std::move(e));
    }

    std::sort(entries_.begin(), entries_.end(), [](const HistoryEntry& a, const HistoryEntry& b) {
        return a.lastVisitedUnix > b.lastVisitedUnix;
    });
    return true;
}

bool HistoryStore::save() const {
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(filePath_).parent_path(), ec);

    Json arr = Json::array();
    arr.aval.reserve(entries_.size());
    for (const auto& e : entries_) {
        Json obj = Json::object();
        obj["url"] = Json(e.url);
        obj["title"] = Json(e.title);
        obj["visitCount"] = Json(e.visitCount);
        obj["lastVisited"] = Json(e.lastVisitedUnix - kCFAbsoluteTimeEpochOffset);
        arr.push(std::move(obj));
    }
    return Json::saveFile(filePath_, arr, 0);
}

void HistoryStore::recordVisit(const std::string& url, const std::string& title) {
    if (url.empty() || url.rfind("safarium:", 0) == 0 || url.rfind("about:", 0) == 0) return;
    double now = nowUnix();
    for (auto& e : entries_) {
        if (e.url == url) {
            e.visitCount += 1;
            e.lastVisitedUnix = now;
            if (!title.empty()) e.title = title;
            std::sort(entries_.begin(), entries_.end(), [](const HistoryEntry& a, const HistoryEntry& b) {
                return a.lastVisitedUnix > b.lastVisitedUnix;
            });
            save();
            return;
        }
    }
    HistoryEntry e;
    e.url = url;
    e.title = title.empty() ? BrowserSettingsStore::extractHost(url) : title;
    e.visitCount = 1;
    e.lastVisitedUnix = now;
    entries_.insert(entries_.begin(), std::move(e));
    if (entries_.size() > 5000) entries_.resize(5000);
    save();
}

bool HistoryStore::removeUrl(const std::string& url) {
    auto oldSize = entries_.size();
    entries_.erase(std::remove_if(entries_.begin(), entries_.end(),
                                  [&](const HistoryEntry& e) { return e.url == url; }),
                   entries_.end());
    if (entries_.size() != oldSize) {
        save();
        return true;
    }
    return false;
}

double HistoryStore::cutoffForRange(ClearHistoryRange range) {
    if (range == ClearHistoryRange::AllHistory) return 0;
    if (range == ClearHistoryRange::LastHour) return nowUnix() - 3600;
    std::time_t t = std::time(nullptr);
    std::tm local{};
#ifdef _WIN32
    localtime_s(&local, &t);
#else
    localtime_r(&t, &local);
#endif
    local.tm_hour = local.tm_min = local.tm_sec = 0;
    local.tm_isdst = -1;
    if (range == ClearHistoryRange::TodayAndYesterday) --local.tm_mday;
    return static_cast<double>(std::mktime(&local));
}

int HistoryStore::clearSince(double cutoff) {
    auto oldSize = entries_.size();
    entries_.erase(std::remove_if(entries_.begin(), entries_.end(),
                                  [&](const HistoryEntry& e) { return e.lastVisitedUnix >= cutoff; }),
                   entries_.end());
    int removed = static_cast<int>(oldSize - entries_.size());
    if (removed > 0) save();
    return removed;
}

std::vector<HistoryEntry> HistoryStore::search(const std::string& query, size_t maxResults) const {
    std::vector<HistoryEntry> out;
    out.reserve(std::min(maxResults, entries_.size()));
    for (const auto& e : entries_) {
        if (query.empty() || containsICase(e.title, query) || containsICase(e.url, query)) {
            out.push_back(e);
            if (out.size() >= maxResults) break;
        }
    }
    return out;
}

std::string HistoryStore::formatRelativeTime(double unixSeconds) {
    double diff = nowUnix() - unixSeconds;
    if (diff < 60.0) return "Just now";
    if (diff < 3600.0) return std::to_string(static_cast<int>(diff / 60.0)) + "m ago";
    if (diff < 86400.0) return std::to_string(static_cast<int>(diff / 3600.0)) + "h ago";
    int days = static_cast<int>(diff / 86400.0);
    if (days == 1) return "Yesterday";
    if (days < 7) return std::to_string(days) + "d ago";
    std::time_t t = static_cast<std::time_t>(unixSeconds);
    std::tm local{};
#ifdef _WIN32
    localtime_s(&local, &t);
#else
    localtime_r(&t, &local);
#endif
    char buf[32];
    std::strftime(buf, sizeof(buf), "%b %d", &local);
    return buf;
}

// ============================================================================
// BookmarksStore
// ============================================================================

BookmarksStore::BookmarksStore() {
    filePath_ = BrowserSettingsStore::appSupportDir() + "/bookmarks-cpp.json";
    if (!load()) {
        seedDefaultsIfEmpty();
    }
}

void BookmarksStore::seedDefaultsIfEmpty() {
    if (!items_.empty()) return;
    // Load exclusively from SafariShell/Resources/Assets/Components/bookmarks.json + AssetLoader.swift extraDefaultFavorites.
    Json root;
    const auto path = BrowserSettingsStore::componentsDir() / "bookmarks.json";
    const bool loaded = Json::loadFile(path.string(), root) && root.isObject();
    double now = nowUnix();
    std::unordered_set<std::string> seenFavUrls;
    if (loaded) {
        const Json& folders = root.get("bookmarks");
        if (folders.isArray()) {
            for (const auto& folderObj : folders.aval) {
                if (!folderObj.isObject()) continue;
                std::string folderName = folderObj.get("title").asString("Favorites");
                if (folderName.empty()) folderName = "Favorites";
                const Json& children = folderObj.get("children");
                if (!children.isArray()) continue;
                for (const auto& ch : children.aval) {
                    if (!ch.isObject()) continue;
                    BookmarkRecord r;
                    r.title = ch.get("title").asString();
                    r.url = ch.get("url").asString();
                    r.folder = folderName;
                    r.colorHex = parseHexColor(ch.get("color").asString(), 0x007AFF);
                    r.addedUnix = now;
                    if (!r.url.empty()) {
                        if (folderName == "Favorites") seenFavUrls.insert(r.url);
                        items_.push_back(std::move(r));
                    }
                }
            }
        }
    }
    // Exact AssetLoader.extraDefaultFavorites from SafariShell/Sources/Safarium/AssetLoader.swift
    struct ExtraFav { const char* title; const char* url; uint32_t color; };
    static const ExtraFav kExtraDefaultFavorites[] = {
        {"GitHub",         "https://github.com/",             0x24292F},
        {"YouTube",        "https://www.youtube.com/",        0xFF0000},
        {"Reddit",         "https://www.reddit.com/",         0xFF4500},
        {"Amazon",         "https://www.amazon.com/",         0xFF9900},
        {"Netflix",        "https://www.netflix.com/",        0xE50914},
        {"Spotify",        "https://open.spotify.com/",       0x1DB954},
        {"Discord",        "https://discord.com/",            0x5865F2},
        {"Notion",         "https://www.notion.so/",          0x191919},
        {"Stack Overflow", "https://stackoverflow.com/",      0xF48024},
        {"Hacker News",    "https://news.ycombinator.com/",   0xFF6600},
    };
    for (const auto& ef : kExtraDefaultFavorites) {
        if (seenFavUrls.insert(ef.url).second) {
            BookmarkRecord r;
            r.title = ef.title;
            r.url = ef.url;
            r.folder = "Favorites";
            r.colorHex = ef.color;
            r.addedUnix = now;
            items_.push_back(std::move(r));
        }
    }
    if (!items_.empty()) save();
}

bool BookmarksStore::load() {
    items_.clear();
    Json root;
    if (!Json::loadFile(filePath_, root) || !root.isArray()) return false;
    for (const auto& v : root.aval) {
        if (!v.isObject()) continue;
        BookmarkRecord r;
        r.title = v.get("title").asString();
        r.url = v.get("url").asString();
        r.folder = v.get("folder").asString("Favorites");
        r.colorHex = parseHexColor(v.get("color").asString(), 0x007AFF);
        r.addedUnix = v.get("addedUnix").asDouble();
        if (!r.url.empty()) items_.push_back(std::move(r));
    }
    return true;
}

bool BookmarksStore::save() const {
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(filePath_).parent_path(), ec);
    Json arr = Json::array();
    for (const auto& r : items_) {
        Json obj = Json::object();
        obj["title"] = Json(r.title);
        obj["url"] = Json(r.url);
        obj["folder"] = Json(r.folder);
        obj["color"] = Json(formatHexColor(r.colorHex));
        obj["addedUnix"] = Json(r.addedUnix);
        arr.push(std::move(obj));
    }
    return Json::saveFile(filePath_, arr, 2);
}

void BookmarksStore::addBookmark(const std::string& title, const std::string& url, const std::string& folder) {
    if (url.empty()) return;
    for (auto& r : items_) {
        if (r.url == url && r.folder == folder) {
            if (!title.empty()) r.title = title;
            save();
            return;
        }
    }
    BookmarkRecord r;
    r.title = title.empty() ? BrowserSettingsStore::extractHost(url) : title;
    r.url = url;
    r.folder = folder.empty() ? "Favorites" : folder;
    r.addedUnix = nowUnix();
    items_.push_back(std::move(r));
    save();
}

bool BookmarksStore::updateBookmark(const std::string& oldUrl, const std::string& newTitle,
                                    const std::string& newUrl, const std::string& newFolder) {
    for (auto& b : items_) {
        if (b.url == oldUrl) {
            if (!newTitle.empty()) b.title = newTitle;
            if (!newUrl.empty()) b.url = newUrl;
            if (!newFolder.empty()) b.folder = newFolder;
            save();
            return true;
        }
    }
    return false;
}

bool BookmarksStore::removeBookmark(const std::string& url, const std::string& folder) {
    auto oldSize = items_.size();
    items_.erase(std::remove_if(items_.begin(), items_.end(), [&](const BookmarkRecord& r) {
        return r.url == url && (folder.empty() || r.folder == folder);
    }), items_.end());
    if (items_.size() != oldSize) {
        save();
        return true;
    }
    return false;
}

bool BookmarksStore::isBookmarked(const std::string& url) const {
    for (const auto& r : items_) {
        if (r.url == url && r.folder != "Reading List") return true;
    }
    return false;
}

bool BookmarksStore::isInReadingList(const std::string& url) const {
    for (const auto& r : items_) {
        if (r.url == url && r.folder == "Reading List") return true;
    }
    return false;
}

std::vector<BookmarkRecord> BookmarksStore::inFolder(const std::string& folder) const {
    std::vector<BookmarkRecord> out;
    for (const auto& r : items_) {
        if (r.folder == folder) out.push_back(r);
    }
    return out;
}

std::vector<BookmarkRecord> BookmarksStore::search(const std::string& query, const std::string& folderFilter) const {
    std::vector<BookmarkRecord> out;
    for (const auto& r : items_) {
        if (!folderFilter.empty() && r.folder != folderFilter) continue;
        if (query.empty() || containsICase(r.title, query) || containsICase(r.url, query)) {
            out.push_back(r);
        }
    }
    return out;
}

// ============================================================================
// SuggestionEngine
// ============================================================================

std::vector<OmniboxSuggestion> SuggestionEngine::suggest(
    const std::string& rawQuery,
    const HistoryStore& history,
    const BookmarksStore& bookmarks,
    SearchEngineId engine,
    size_t maxResults)
{
    std::vector<OmniboxSuggestion> out;
    std::string q = toLower(rawQuery);
    if (q.empty()) {
        const auto& entries = history.entries();
        for (size_t i = 0; i < entries.size() && out.size() < maxResults; ++i) {
            OmniboxSuggestion s;
            s.kind = SuggestionKind::History;
            s.title = entries[i].title;
            s.subtitle = BrowserSettingsStore::extractHost(entries[i].url);
            s.url = entries[i].url;
            s.score = 100.0 - static_cast<double>(i);
            out.push_back(std::move(s));
        }
        return out;
    }

    std::unordered_map<std::string, OmniboxSuggestion> dedup;
    auto consider = [&](OmniboxSuggestion cand) {
        auto it = dedup.find(cand.url);
        if (it == dedup.end() || cand.score > it->second.score) {
            dedup[cand.url] = std::move(cand);
        }
    };

    for (const auto& b : bookmarks.all()) {
        std::string host = BrowserSettingsStore::extractHost(b.url);
        double score = 0.0;
        if (toLower(host).rfind(q, 0) == 0 || toLower(b.title).rfind(q, 0) == 0) score = 120.0;
        else if (containsICase(b.title, q) || containsICase(b.url, q)) score = 80.0;
        if (score > 0.0) {
            OmniboxSuggestion s;
            s.kind = (score >= 120.0) ? SuggestionKind::TopHit : SuggestionKind::Bookmark;
            s.title = b.title;
            s.subtitle = host;
            s.url = b.url;
            s.score = score;
            consider(std::move(s));
        }
    }

    for (const auto& h : history.entries()) {
        std::string host = BrowserSettingsStore::extractHost(h.url);
        double score = 0.0;
        if (toLower(host).rfind(q, 0) == 0) score = 115.0 + std::min(30.0, std::log2(1.0 + h.visitCount) * 6.0);
        else if (toLower(h.title).rfind(q, 0) == 0) score = 100.0 + std::min(25.0, std::log2(1.0 + h.visitCount) * 5.0);
        else if (containsICase(h.title, q) || containsICase(h.url, q)) score = 60.0 + std::min(20.0, std::log2(1.0 + h.visitCount) * 4.0);
        if (score > 0.0) {
            OmniboxSuggestion s;
            s.kind = (score >= 125.0) ? SuggestionKind::TopHit : SuggestionKind::History;
            s.title = h.title;
            s.subtitle = host;
            s.url = h.url;
            s.score = score;
            consider(std::move(s));
        }
    }

    for (auto& [_, v] : dedup) out.push_back(std::move(v));
    std::sort(out.begin(), out.end(), [](const OmniboxSuggestion& a, const OmniboxSuggestion& b) {
        return a.score > b.score;
    });
    if (out.size() > maxResults - 1) out.resize(maxResults - 1);

    OmniboxSuggestion searchSug;
    searchSug.kind = SuggestionKind::Search;
    searchSug.title = rawQuery;
    searchSug.subtitle = std::string("Search ") + BrowserSettingsStore::searchEngineInfo(engine).name;
    searchSug.url = BrowserSettingsStore::buildSearchUrl(engine, rawQuery);
    searchSug.score = 10.0;
    out.push_back(std::move(searchSug));
    return out;
}

// ============================================================================
// DistractionControlStore
// ============================================================================

DistractionControlStore::DistractionControlStore() {
    filePath_ = BrowserSettingsStore::appSupportDir() + "/distraction-control.json";
    load();
}

bool DistractionControlStore::load() {
    rules_.clear();
    Json root;
    if (!Json::loadFile(filePath_, root) || !root.isObject()) return false;
    for (const auto& [host, val] : root.oval) {
        if (!val.isArray()) continue;
        std::vector<std::string> sels;
        for (const auto& item : val.aval) {
            if (item.isString() && !item.asString().empty()) sels.push_back(item.asString());
        }
        if (!sels.empty()) rules_[toLower(host)] = std::move(sels);
    }
    return true;
}

bool DistractionControlStore::save() const {
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(filePath_).parent_path(), ec);
    Json root = Json::object();
    for (const auto& [host, sels] : rules_) {
        Json arr = Json::array();
        for (const auto& s : sels) arr.push(Json(s));
        root[host] = std::move(arr);
    }
    return Json::saveFile(filePath_, root, 2);
}

void DistractionControlStore::addSelector(const std::string& host, const std::string& cssSelector) {
    if (host.empty() || cssSelector.empty()) return;
    auto& vec = rules_[toLower(host)];
    if (std::find(vec.begin(), vec.end(), cssSelector) == vec.end()) {
        vec.push_back(cssSelector);
        save();
    }
}

void DistractionControlStore::clearHost(const std::string& host) {
    if (rules_.erase(toLower(host)) > 0) save();
}

std::vector<std::string> DistractionControlStore::selectorsForHost(const std::string& host) const {
    auto it = rules_.find(toLower(host));
    return (it != rules_.end()) ? it->second : std::vector<std::string>{};
}

std::string DistractionControlStore::buildHideCssForHost(const std::string& host) const {
    auto sels = selectorsForHost(host);
    if (sels.empty()) return {};
    std::string css;
    for (size_t i = 0; i < sels.size(); ++i) {
        if (i > 0) css += ", ";
        css += sels[i];
    }
    css += " { display: none !important; visibility: hidden !important; }";
    return css;
}

size_t DistractionControlStore::hiddenCountForHost(const std::string& host) const {
    auto it = rules_.find(toLower(host));
    return (it != rules_.end()) ? it->second.size() : 0;
}

// ============================================================================
// ExtensionRegistryStore
// ============================================================================

ExtensionRegistryStore::ExtensionRegistryStore() {
    registryPath_ = BrowserSettingsStore::appSupportDir() + "/Profile/SafariumExtensions/registry.json";
    load();
}

bool ExtensionRegistryStore::load() {
    extensions_.clear();
    Json root;
    if (!Json::loadFile(registryPath_, root) || !root.isArray()) return false;

    for (const auto& item : root.aval) {
        if (!item.isObject()) continue;
        InstalledExtension ext;
        ext.path = item.get("path").asString();
        ext.id = item.get("extensionID").asString();
        ext.enabled = item.get("enabled").asBool(true);
        ext.allowInPrivate = item.get("allowInPrivate").asBool(false);
        ext.installedAt = item.get("installedAt").asDouble();
        if (ext.path.empty()) continue;

        // Default fallback matches SafariSettingsWindowController.swift ExtensionManifestMetadata
        ext.hasBroadWebAccess = false;
        ext.permissionHeadline = "This extension has limited webpage access.";
        ext.permissionDetail = "It only interacts with webpages when you click its toolbar icon.";
        ext.shortScopeLabel = "When clicked";

        Json mv;
        if (Json::loadFile(ext.path + "/manifest.json", mv) && mv.isObject()) {
            ext.name = mv.get("name").asString();
            ext.version = mv.get("version").asString();
            ext.description = mv.get("description").asString();
            std::string defLocale = mv.get("default_locale").asString("en");
            if (defLocale.empty()) defLocale = "en";
            auto resolveLocaleMsg = [&](const std::string& val) -> std::string {
                if (val.size() > 8 && val.rfind("__MSG_", 0) == 0 && val.substr(val.size() - 2) == "__") {
                    std::string keyLow = toLower(val.substr(6, val.size() - 8));
                    for (const std::string& locName : {defLocale, std::string("en")}) {
                        Json loc;
                        if (Json::loadFile(ext.path + "/_locales/" + locName + "/messages.json", loc) && loc.isObject()) {
                            for (const auto& [k, v] : loc.oval) {
                                if (toLower(k) == keyLow && v.isObject() && v.has("message")) {
                                    return v.get("message").asString();
                                }
                            }
                        }
                    }
                }
                return val;
            };
            ext.name = resolveLocaleMsg(ext.name);
            ext.description = resolveLocaleMsg(ext.description);
            if (mv.has("author")) {
                const Json& a = mv.get("author");
                if (a.isString()) ext.author = resolveLocaleMsg(a.asString());
                else if (a.isObject() && a.has("email")) ext.author = a.get("email").asString();
            }

            // Parse real host_permissions, content_scripts[].matches, permissions (SafariSettingsWindowController.swift)
            std::vector<std::string> hosts;
            if (mv.has("host_permissions") && mv.get("host_permissions").isArray()) {
                for (const auto& h : mv.get("host_permissions").aval) {
                    if (h.isString()) hosts.push_back(h.asString());
                }
            }
            if (mv.has("content_scripts") && mv.get("content_scripts").isArray()) {
                for (const auto& cs : mv.get("content_scripts").aval) {
                    if (cs.isObject() && cs.has("matches") && cs.get("matches").isArray()) {
                        for (const auto& m : cs.get("matches").aval) {
                            if (m.isString()) hosts.push_back(m.asString());
                        }
                    }
                }
            }
            std::unordered_set<std::string> perms;
            if (mv.has("permissions") && mv.get("permissions").isArray()) {
                for (const auto& p : mv.get("permissions").aval) {
                    if (!p.isString()) continue;
                    std::string ps = p.asString();
                    perms.insert(ps);
                    if (ps.find("://") != std::string::npos || ps == "<all_urls>") {
                        hosts.push_back(ps);
                    }
                }
            }
            bool hasAllUrls = false;
            for (const auto& h : hosts) {
                if (h == "<all_urls>" || h.find("*://*/*") != std::string::npos ||
                    h.find("http://*/*") != std::string::npos || h.find("https://*/*") != std::string::npos) {
                    hasAllUrls = true;
                    break;
                }
            }
            bool hasTabsOrHistory = perms.count("tabs") || perms.count("history") ||
                                    perms.count("webNavigation") || perms.count("webRequest");
            if (hasAllUrls) {
                ext.hasBroadWebAccess = true;
                ext.permissionHeadline = "This extension can read and alter webpages you visit and see your browsing history on all websites.";
                ext.permissionDetail = "This includes sensitive information from webpages, including passwords, phone numbers, and credit cards.";
                ext.shortScopeLabel = "All Websites (Allow)";
            } else if (!hosts.empty()) {
                ext.hasBroadWebAccess = true;
                std::set<std::string> uniqueDomains;
                for (const auto& h : hosts) {
                    std::string d = extractHostLabelFromPattern(h);
                    if (!d.empty()) uniqueDomains.insert(d);
                }
                std::string preview;
                int countShown = 0;
                for (const auto& d : uniqueDomains) {
                    if (countShown >= 3) break;
                    if (countShown > 0) preview += ", ";
                    preview += d;
                    ++countShown;
                }
                std::string suffix = (uniqueDomains.size() > 3)
                    ? (" and " + std::to_string(uniqueDomains.size() - 3) + " more") : "";
                ext.permissionHeadline = "This extension can read and alter webpages on " +
                    (preview.empty() ? std::string("selected websites") : (preview + suffix)) + ".";
                ext.permissionDetail = "This includes sensitive information from those webpages, including passwords, phone numbers, and credit cards.";
                ext.shortScopeLabel = uniqueDomains.empty() ? "Selected Websites" : (std::to_string(uniqueDomains.size()) + " Website(s)");
            } else if (hasTabsOrHistory || perms.count("scripting")) {
                ext.hasBroadWebAccess = true;
                ext.permissionHeadline = "This extension can see your open tabs and interact with webpages you visit.";
                ext.permissionDetail = "This may include page titles, URLs, and content on the active tab when invoked.";
                ext.shortScopeLabel = "Active Tab";
            } else {
                ext.hasBroadWebAccess = false;
                ext.permissionHeadline = "This extension does not require broad access to your webpages.";
                ext.permissionDetail = "It only runs when you explicitly activate it from the Safarium toolbar.";
                ext.shortScopeLabel = "When Clicked";
            }

            if (mv.has("action") && mv.get("action").isObject()) {
                std::string pop = mv.get("action").get("default_popup").asString();
                if (!pop.empty()) ext.popupPath = ext.path + "/" + pop;
            } else if (mv.has("browser_action") && mv.get("browser_action").isObject()) {
                std::string pop = mv.get("browser_action").get("default_popup").asString();
                if (!pop.empty()) ext.popupPath = ext.path + "/" + pop;
            }
            if (mv.has("icons") && mv.get("icons").isObject()) {
                const auto& icons = mv.get("icons");
                for (const char* sz : {"128", "64", "48", "32", "16"}) {
                    if (icons.has(sz) && icons.get(sz).isString()) {
                        ext.iconPath = ext.path + "/" + icons.get(sz).asString();
                        break;
                    }
                }
            }
        }
        if (ext.name.empty() || ext.name.rfind("__MSG_", 0) == 0) {
            ext.name = std::filesystem::path(ext.path).filename().string();
        }
        if (ext.id.empty()) ext.id = ext.name;
        extensions_.push_back(std::move(ext));
    }
    return true;
}

bool ExtensionRegistryStore::save() const {
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(registryPath_).parent_path(), ec);
    Json arr = Json::array();
    for (const auto& e : extensions_) {
        Json obj = Json::object();
        obj["path"] = Json(e.path);
        obj["extensionID"] = Json(e.id);
        obj["enabled"] = Json(e.enabled);
        obj["allowInPrivate"] = Json(e.allowInPrivate);
        obj["installedAt"] = Json(e.installedAt);
        arr.push(std::move(obj));
    }
    return Json::saveFile(registryPath_, arr, 2);
}

std::vector<InstalledExtension> ExtensionRegistryStore::enabledExtensions() const {
    std::vector<InstalledExtension> out;
    for (const auto& e : extensions_) {
        if (e.enabled) out.push_back(e);
    }
    return out;
}

bool ExtensionRegistryStore::setEnabled(const std::string& id, bool enabled) {
    for (auto& e : extensions_) {
        if (e.id == id) {
            e.enabled = enabled;
            save();
            return true;
        }
    }
    return false;
}

bool ExtensionRegistryStore::setAllowInPrivate(const std::string& id, bool allow) {
    for (auto& e : extensions_) {
        if (e.id == id) {
            e.allowInPrivate = allow;
            save();
            return true;
        }
    }
    return false;
}

// ============================================================================
// NotifyMeStore
// ============================================================================

NotifyMeStore::NotifyMeStore() {
    filePath_ = BrowserSettingsStore::appSupportDir() + "/NotifyMe.json";
    load();
}

bool NotifyMeStore::load() {
    tasks_.clear();
    Json root;
    if (!Json::loadFile(filePath_, root) || !root.isArray()) return false;
    for (const auto& item : root.aval) {
        if (!item.isObject()) continue;
        NotifyMeTask t;
        t.id = item.get("id").asString();
        t.url = item.get("url").asString();
        t.prompt = item.get("prompt").asString();
        t.active = item.get("active").asBool(true);
        t.createdAt = item.get("createdAt").asDouble();
        if (!t.url.empty()) tasks_.push_back(std::move(t));
    }
    return true;
}

bool NotifyMeStore::save() const {
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(filePath_).parent_path(), ec);
    Json arr = Json::array();
    for (const auto& t : tasks_) {
        Json obj = Json::object();
        obj["id"] = Json(t.id);
        obj["url"] = Json(t.url);
        obj["prompt"] = Json(t.prompt);
        obj["active"] = Json(t.active);
        obj["createdAt"] = Json(t.createdAt);
        arr.push(std::move(obj));
    }
    return Json::saveFile(filePath_, arr, 2);
}

void NotifyMeStore::addTask(const std::string& url, const std::string& prompt) {
    NotifyMeTask t;
    t.id = "nm_" + std::to_string(static_cast<long long>(nowUnix())) + "_" + std::to_string(tasks_.size());
    t.url = url;
    t.prompt = prompt;
    t.active = true;
    t.createdAt = nowUnix();
    tasks_.push_back(std::move(t));
    save();
}

bool NotifyMeStore::removeTask(const std::string& id) {
    auto old = tasks_.size();
    tasks_.erase(std::remove_if(tasks_.begin(), tasks_.end(), [&](const NotifyMeTask& t) { return t.id == id; }), tasks_.end());
    if (tasks_.size() != old) {
        save();
        return true;
    }
    return false;
}

TabGroupStore::TabGroupStore() {
    filePath_ = BrowserSettingsStore::appSupportDir() + "/tab-groups-cpp.json";
    load();
    if (groups_.empty()) {
        groups_.push_back({"default", "Default", {}, 0});
        activeIndex_ = 0;
    }
}

bool TabGroupStore::load() {
    std::ifstream in(filePath_);
    if (!in) return false;
    std::string raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    Json root;
    if (!Json::parse(raw, root) || !root.isObject()) return false;
    groups_.clear();
    if (root.has("activeIndex")) activeIndex_ = root["activeIndex"].asInt(0);
    if (root.has("groups") && root["groups"].isArray()) {
        for (auto& g : root["groups"].aval) {
            if (!g.isObject()) continue;
            TabGroupRecord rec;
            rec.id = g.has("id") ? g["id"].asString() : "";
            rec.name = g.has("name") ? g["name"].asString("Group") : "Group";
            rec.selectedIdx = g.has("selectedIdx") ? g["selectedIdx"].asInt(0) : 0;
            if (g.has("tabs") && g["tabs"].isArray()) {
                for (auto& t : g["tabs"].aval) {
                    if (!t.isObject()) continue;
                    TabGroupTab tt;
                    tt.title = t.has("title") ? t["title"].asString("Start Page") : "Start Page";
                    tt.url = t.has("url") ? t["url"].asString("") : "";
                    tt.pinned = t.has("pinned") ? t["pinned"].asBool(false) : false;
                    rec.tabs.push_back(std::move(tt));
                }
            }
            if (!rec.id.empty()) groups_.push_back(std::move(rec));
        }
    }
    if (groups_.empty()) {
        groups_.push_back({"default", "Default", {}, 0});
        activeIndex_ = 0;
    } else if (activeIndex_ < 0 || activeIndex_ >= (int)groups_.size()) {
        activeIndex_ = 0;
    }
    return true;
}

bool TabGroupStore::save() const {
    Json root = Json::object();
    root["activeIndex"] = activeIndex_;
    Json arr = Json::array();
    for (const auto& g : groups_) {
        Json go = Json::object();
        go["id"] = g.id;
        go["name"] = g.name;
        go["selectedIdx"] = g.selectedIdx;
        Json tarr = Json::array();
        for (const auto& t : g.tabs) {
            Json to = Json::object();
            to["title"] = t.title;
            to["url"] = t.url;
            to["pinned"] = t.pinned;
            tarr.push(std::move(to));
        }
        go["tabs"] = std::move(tarr);
        arr.push(std::move(go));
    }
    root["groups"] = std::move(arr);
    std::ofstream out(filePath_);
    if (!out) return false;
    out << root.dump(2);
    return true;
}

void TabGroupStore::setActiveIndex(int idx) {
    if (idx < 0 || idx >= (int)groups_.size()) return;
    activeIndex_ = idx;
    save();
}

int TabGroupStore::createGroup(const std::string& name, const std::vector<TabGroupTab>& initialTabs) {
    TabGroupRecord rec;
    rec.id = "grp-" + std::to_string(groups_.size() + 1) + "-" + std::to_string((long long)std::time(nullptr));
    rec.name = name.empty() ? "Untitled Group" : name;
    rec.tabs = initialTabs;
    rec.selectedIdx = 0;
    groups_.push_back(std::move(rec));
    save();
    return (int)groups_.size() - 1;
}

void TabGroupStore::updateGroupTabs(int idx, const std::vector<TabGroupTab>& tabs, int selectedIdx) {
    if (idx < 0 || idx >= (int)groups_.size()) return;
    groups_[idx].tabs = tabs;
    groups_[idx].selectedIdx = selectedIdx;
    save();
}

bool TabGroupStore::removeGroup(int idx) {
    if (idx <= 0 || idx >= (int)groups_.size() || groups_.size() <= 1) return false;
    groups_.erase(groups_.begin() + idx);
    if (activeIndex_ >= (int)groups_.size()) activeIndex_ = (int)groups_.size() - 1;
    save();
    return true;
}

DownloadsStore::DownloadsStore() {
    filePath_ = BrowserSettingsStore::appSupportDir() + "/downloads-cpp.json";
    load();
}

bool DownloadsStore::load() {
    std::ifstream in(filePath_);
    if (!in) return false;
    std::string raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    Json root;
    if (!Json::parse(raw, root) || !root.isArray()) return false;
    entries_.clear();
    for (auto& item : root.aval) {
        if (!item.isObject()) continue;
        DownloadRecord r;
        r.name = item.has("name") ? item["name"].asString() : "";
        r.detail = item.has("detail") ? item["detail"].asString() : "";
        r.fullPath = item.has("fullPath") ? item["fullPath"].asString() : "";
        r.complete = item.has("complete") ? item["complete"].asBool(true) : true;
        if (!r.name.empty()) entries_.push_back(std::move(r));
    }
    return true;
}

bool DownloadsStore::save() const {
    Json arr = Json::array();
    for (const auto& e : entries_) {
        Json o = Json::object();
        o["name"] = e.name;
        o["detail"] = e.detail;
        o["fullPath"] = e.fullPath;
        o["complete"] = e.complete;
        arr.push(std::move(o));
    }
    std::ofstream out(filePath_);
    if (!out) return false;
    out << arr.dump(2);
    return true;
}

void DownloadsStore::recordDownload(const std::string& name, const std::string& detail,
                                    const std::string& fullPath, bool complete) {
    if (name.empty()) return;
    entries_.erase(std::remove_if(entries_.begin(), entries_.end(), [&](const DownloadRecord& r) {
        return (!fullPath.empty() && r.fullPath == fullPath) || (fullPath.empty() && r.name == name);
    }), entries_.end());
    entries_.insert(entries_.begin(), {name, detail, fullPath, complete});
    if (entries_.size() > 50) entries_.resize(50);
    save();
}

bool DownloadsStore::removeByPath(const std::string& fullPath) {
    auto oldSz = entries_.size();
    entries_.erase(std::remove_if(entries_.begin(), entries_.end(), [&](const DownloadRecord& r) {
        return r.fullPath == fullPath;
    }), entries_.end());
    if (entries_.size() != oldSz) {
        save();
        return true;
    }
    return false;
}

void DownloadsStore::clear() {
    entries_.clear();
    save();
}

} // namespace safarium
