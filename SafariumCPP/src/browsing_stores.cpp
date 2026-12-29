#include "browsing_stores.hpp"
#include "store_json.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include "utf8.hpp"
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <iomanip>
#include <locale>
#include <limits>
#include <random>
#include <set>
#include <sstream>
#include <string_view>
#include <unordered_set>
#ifdef _WIN32
#include <windows.h>
#endif

namespace safarium {

namespace {

std::string toLower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string commandLabel(const std::string& command) {
    if (command == "_execute_action" || command == "_execute_browser_action" || command == "_execute_page_action")
        return "Open extension popup";
    std::string label;
    bool space = false;
    for (unsigned char ch : command) {
        if (ch == '-' || ch == '_' || ch == '.' || std::isspace(ch)) {
            space = true;
            continue;
        }
        if (!label.empty() && (space || (std::isupper(ch) && std::islower(static_cast<unsigned char>(label.back())))))
            label += ' ';
        label += label.empty() ? char(std::toupper(ch)) : char(ch);
        space = false;
    }
    return label.empty() ? "Extension command" : label;
}

double nowUnix() {
    return static_cast<double>(std::time(nullptr));
}

// Use a fixed locale for matching, independent of the user's keyboard or
// process locale. Keep the original UTF-8 strings for display and navigation.
std::wstring searchKey(const std::string& text) {
    std::wstring key(text.size(), L'\0');
    if (std::all_of(text.begin(), text.end(), [](unsigned char c) { return c < 128; })) {
        std::transform(text.begin(), text.end(), key.begin(), [](char c) {
            return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c;
        });
        return key;
    }
#ifdef _WIN32
    int length = MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), key.data(), int(key.size()));
    if (length > 0) {
        key.resize(length);
        LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, key.data(), length, key.data(), length,
                      nullptr, nullptr, 0);
        return key;
    }
#else
    static const auto locale = [] {
        for (auto name : {"C.UTF-8", "en_US.UTF-8"}) {
            try { return std::locale(name); } catch (const std::runtime_error&) {}
        }
        return std::locale::classic();
    }();
    const auto& codec = std::use_facet<std::codecvt<wchar_t, char, std::mbstate_t>>(locale);
    std::mbstate_t state{};
    const char* next;
    wchar_t* end;
    if (codec.in(state, text.data(), text.data() + text.size(), next,
                 key.data(), key.data() + key.size(), end) == std::codecvt_base::ok) {
        key.resize(end - key.data());
        std::use_facet<std::ctype<wchar_t>>(locale).tolower(key.data(), key.data() + key.size());
        return key;
    }
#endif
    auto fallback = toLower(text);
    return {fallback.begin(), fallback.end()};
}

std::string trimStoreText(const std::string& text) {
    auto first = text.find_first_not_of(" \t\r\n\f\v");
    if (first == std::string::npos) return {};
    return text.substr(first, text.find_last_not_of(" \t\r\n\f\v") - first + 1);
}

bool isWebUrl(const std::string& url) {
    auto colon = url.find(':');
    if (colon == std::string::npos) return false;
    auto scheme = toLower(url.substr(0, colon));
    return scheme == "https" || scheme == "http";
}

// AssetLoader.normalizedURLKey uses the host, non-default port, path and query.
std::string storeUrlKey(const std::string& raw) {
    auto url = trimStoreText(raw);
    auto schemeEnd = url.find("://");
    if (schemeEnd == std::string::npos) return url;
    auto start = schemeEnd + 3;
    auto end = url.find_first_of("/?#", start);
    auto authority = url.substr(start, end - start);
    auto at = authority.rfind('@');
    if (at != std::string::npos) authority.erase(0, at + 1);
    auto host = BrowserSettingsStore::extractHost(authority);
    if (host.empty()) return url;
    auto port = authority.substr(host.size());
    auto scheme = toLower(url.substr(0, schemeEnd));
    if ((scheme == "https" && port == ":443") || (scheme == "http" && port == ":80")) port.clear();
    if (host.starts_with("www.") && host.size() > 4) host.erase(0, 4);
    if (end == std::string::npos) return host + port;
    auto fragment = url.find('#', end);
    auto query = url.find('?', end);
    if (fragment != std::string::npos && query > fragment) query = std::string::npos;
    auto path = url.substr(end, std::min(query, fragment) - end);
    while (!path.empty() && path.back() == '/') path.pop_back();
    auto queryText = query == std::string::npos ? std::string{} : url.substr(query + 1, fragment - query - 1);
    return host + port + path + (queryText.empty() ? "" : "?" + queryText);
}

std::string storeDisplayTitle(const std::string& url) {
    auto host = BrowserSettingsStore::extractHost(url);
    if (host.starts_with("www.")) host.erase(0, 4);
    return host.empty() ? url : host;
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

std::string foldedBrowserText(const std::string& trimmed) {
    const auto key = searchKey(trimmed);
    std::string normalized;
    normalized.reserve(trimmed.size());
    for (size_t i = 0; i < key.size(); ++i) {
        uint32_t cp = key[i];
        if constexpr (sizeof(wchar_t) == 2) {
            if (cp >= 0xd800 && cp <= 0xdbff && i + 1 < key.size()) {
                uint32_t low = key[++i];
                if (low < 0xdc00 || low > 0xdfff) return toLower(trimmed);
                cp = 0x10000 + ((cp - 0xd800) << 10) + (low - 0xdc00);
            }
        }
        if (!appendScalar(normalized, cp)) return toLower(trimmed);
    }
    return normalized;
}

// ============================================================================
// HistoryStore
// ============================================================================

HistoryStore::HistoryStore(const std::string& storageDir) {
    const std::string dir = storageDir.empty() ? BrowserSettingsStore::appSupportDir() : storageDir;
    filePath_ = dir + "/browsing-history.json";
    load();
}

bool HistoryStore::load() {
    ++revision_;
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
        e.visitCount = static_cast<int>(std::clamp(item.get("visitCount").asDouble(1),
                                                 1.0, double(std::numeric_limits<int>::max())));
        if (item.has("lastVisited") && item.get("lastVisited").isNumber()) {
            double raw = item.get("lastVisited").asDouble();
            e.lastVisitedUnix = (raw < 1200000000.0) ? (raw + kCFAbsoluteTimeEpochOffset) : raw;
        }
        if (e.title.empty()) e.title = storeDisplayTitle(e.url);
        entries_.push_back(std::move(e));
    }

    std::stable_sort(entries_.begin(), entries_.end(), [](const HistoryEntry& a, const HistoryEntry& b) {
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
    return saveStoreJson(filePath_, arr, 0);
}

void HistoryStore::recordVisit(const std::string& url, const std::string& title) {
    if (!isWebUrl(url)) return;
    auto cleanTitle = trimStoreText(title);
    auto key = storeUrlKey(url);
    auto previous = std::find_if(entries_.begin(), entries_.end(), [&](const HistoryEntry& e) {
        return storeUrlKey(e.url) == key;
    });
    HistoryEntry entry;
    entry.url = url;
    entry.title = cleanTitle.empty() ? storeDisplayTitle(url) : cleanTitle;
    entry.lastVisitedUnix = nowUnix();
    bool repeatedVisit = previous != entries_.end();
    if (repeatedVisit) {
        if (cleanTitle.empty()) entry.title = previous->title;
        entry.visitCount = previous->visitCount;
        if (entry.visitCount < std::numeric_limits<int>::max()) ++entry.visitCount;
        entries_.erase(previous);
    }
    entries_.insert(entries_.begin(), std::move(entry));
    if (!repeatedVisit && entries_.size() > 2500) entries_.resize(2500);
    ++revision_;
    save();
}

bool HistoryStore::updateTitle(const std::string& url, const std::string& title) {
    if (!isWebUrl(url)) return false;
    auto cleanTitle = trimStoreText(title);
    if (cleanTitle.empty() || toLower(cleanTitle) == "about:blank") return false;
    auto key = storeUrlKey(url);
    for (auto& entry : entries_) {
        if (storeUrlKey(entry.url) == key && entry.title != cleanTitle) {
            entry.title = cleanTitle;
            ++revision_;
            save();
            return true;
        }
    }
    return false;
}

bool HistoryStore::mergeImported(const std::vector<HistoryEntry>& imported) {
    auto next = entries_;
    std::unordered_map<std::string, size_t> indices;
    for (size_t i = 0; i < next.size(); ++i) indices[storeUrlKey(next[i].url)] = i;
    for (auto item : imported) {
        if (!isWebUrl(item.url)) continue;
        auto key = storeUrlKey(item.url);
        if (key.empty()) continue;
        item.visitCount = std::max(1, item.visitCount);
        auto [it, inserted] = indices.emplace(key, next.size());
        if (inserted) {
            if (item.title.empty()) item.title = storeDisplayTitle(item.url);
            next.push_back(std::move(item));
        } else {
            auto& previous = next[it->second];
            previous.visitCount = std::max(previous.visitCount, item.visitCount);
            if (item.lastVisitedUnix > previous.lastVisitedUnix) {
                previous.lastVisitedUnix = item.lastVisitedUnix;
                if (!item.title.empty()) previous.title = item.title;
            }
        }
    }
    std::stable_sort(next.begin(), next.end(), [](const auto& a, const auto& b) {
        return a.lastVisitedUnix > b.lastVisitedUnix;
    });
    if (next.size() > 3000) next.resize(3000);
    entries_.swap(next);
    if (save()) { ++revision_; return true; }
    entries_.swap(next);
    return false;
}

bool HistoryStore::removeUrl(const std::string& url) {
    return removeURLs({url});
}

bool HistoryStore::commitRemoval(std::vector<HistoryEntry> remaining, const std::function<bool()>& saveSuggestions) {
    // Keep the selection and its revision valid for retry if either write fails.
    if (remaining.size() == entries_.size()) return saveSuggestions();
    entries_.swap(remaining);
    if (!save()) {
        entries_.swap(remaining);
        return false;
    }
    if (!saveSuggestions()) {
        entries_.swap(remaining);
        // The visit file has already been replaced. Restore it before showing
        // the error, retaining the in-memory visits even if storage is down.
        save();
        return false;
    }
    ++revision_;
    return true;
}

bool HistoryStore::removeURLs(const std::vector<std::string>& urls, SuggestionUsageStore* usage) {
    std::unordered_set<std::string> keys;
    for (const auto& url : urls) keys.insert(storeUrlKey(url));
    auto next = entries_;
    std::erase_if(next, [&](const HistoryEntry& entry) { return keys.contains(storeUrlKey(entry.url)); });
    if (next.size() == entries_.size()) return false;
    return commitRemoval(std::move(next), [&] { return !usage || usage->removeURLs(urls, entries_); });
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

int HistoryStore::clearSince(double cutoff, SuggestionUsageStore* usage) {
    auto next = entries_;
    const auto removed = std::erase_if(next, [&](const auto& e) {
        return cutoff == 0 || e.lastVisitedUnix >= cutoff;
    });
    if (!commitRemoval(std::move(next), [&] {
            return !usage || (cutoff <= 0 ? usage->clearAll() : usage->removeEntries(cutoff));
        })) return -1;
    return static_cast<int>(removed);
}

std::vector<HistoryStore::FrequentSite> HistoryStore::frequentSites(size_t limit) const {
    std::unordered_map<std::string, FrequentSite> sites;
    for (const auto& entry : entries_) {
        if (!isWebUrl(entry.url) || entry.visitCount <= 0) continue;
        auto host = BrowserSettingsStore::normalizeHost(entry.url);
        if (host.empty()) continue;
        auto& site = sites[host];
        site.visits += entry.visitCount;
        if (site.url.empty() || site.lastVisit < entry.lastVisitedUnix) {
            site.host = host;
            site.url = entry.url;
            site.lastVisit = entry.lastVisitedUnix;
        }
    }
    std::vector<FrequentSite> result;
    for (auto& [_, site] : sites) if (site.visits > 1) result.push_back(std::move(site));
    limit = std::min(limit, result.size());
    std::partial_sort(result.begin(), result.begin() + limit, result.end(), [](const auto& a, const auto& b) {
        if (a.visits != b.visits) return a.visits > b.visits;
        if (a.lastVisit != b.lastVisit) return a.lastVisit > b.lastVisit;
        return a.host < b.host;
    });
    result.resize(limit);
    return result;
}

std::vector<HistoryEntry> HistoryStore::search(const std::string& query, size_t maxResults) const {
    std::vector<HistoryEntry> out;
    if (!maxResults) return out;
    auto q = searchKey(query);
    out.reserve(std::min(maxResults, entries_.size()));
    for (const auto& e : entries_) {
        if (q.empty() || searchKey(e.title).find(q) != std::wstring::npos || searchKey(e.url).find(q) != std::wstring::npos) {
            out.push_back(e);
            if (out.size() >= maxResults) break;
        }
    }
    return out;
}

std::string HistoryStore::formatRelativeTime(double unixSeconds, bool spellOut) {
    double diff = nowUnix() - unixSeconds;
    if (diff < 60.0) return "Just now";
    auto elapsed = [spellOut](int count, const char* unit, const char* abbreviated) {
        auto result = std::to_string(count);
        if (spellOut) result += std::string(" ") + unit + (count == 1 ? "" : "s");
        else result += abbreviated;
        return result + " ago";
    };
    if (diff < 3600.0) return elapsed(int(diff / 60.0), "minute", "m");
    if (diff < 86400.0) return elapsed(int(diff / 3600.0), "hour", "h");
    int days = static_cast<int>(diff / 86400.0);
    if (days == 1) return "Yesterday";
    if (days < 7) return elapsed(days, "day", "d");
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
                    r.builtIn = true;
                    if (!r.url.empty()) {
                        if (folderName == "Favorites") seenFavUrls.insert(storeUrlKey(r.url));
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
        if (seenFavUrls.insert(storeUrlKey(ef.url)).second) {
            BookmarkRecord r;
            r.title = ef.title;
            r.url = ef.url;
            r.folder = "Favorites";
            r.colorHex = ef.color;
            r.addedUnix = now;
            r.builtIn = true;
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
        r.builtIn = v.get("builtIn").asBool();
        r.description = trimStoreText(v.get("description").asString());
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
        if (r.builtIn) obj["builtIn"] = Json(true);
        if (!r.description.empty()) obj["description"] = Json(r.description);
        arr.push(std::move(obj));
    }
    return saveStoreJson(filePath_, arr);
}

// AssetLoader.canonicalFavoriteHomepageKeys treats only root and locale
// paths with non-content query parameters as interchangeable homepages.
static std::vector<std::string> homepageKeys(const BookmarkRecord& item) {
    std::string host = BrowserSettingsStore::extractHost(item.url);
    if (host.empty()) return {};
    if (host.starts_with("www.")) host.erase(0,4);
    else if (host.starts_with("m.")) host.erase(0,2);
    auto url = storeUrlKey(item.url);
    // Never collapse services on different ports into one branded homepage.
    // Default ports have already been removed. IPv6 literals also use exact keys.
    if (url.find(':') < url.find_first_of("/?")) return {};
    auto q = url.find('?');
    if (q != std::string::npos) {
        static const std::set<std::string> ignored{"client","channel","source","ref","hl","gl",
            "utm_source","utm_medium","utm_campaign","utm_term","utm_content"};
        std::istringstream params(url.substr(q+1));
        std::string pair;
        while (std::getline(params,pair,'&'))
            if (!ignored.count(toLower(pair.substr(0,pair.find('='))))) return {};
        url.resize(q);
    }
    if (auto pos = url.find('/'); pos != std::string::npos) {
        auto path = url.substr(pos+1);
        auto letters = [](const std::string& s) {
            return s.size()==2 && std::isalpha((unsigned char)s[0]) && std::isalpha((unsigned char)s[1]);
        };
        if (!letters(path) && !(path.size()==5 && path[2]=='-' && letters(path.substr(0,2)) && letters(path.substr(3)))) return {};
    }
    std::vector<std::string> keys{"host:"+host};
    std::istringstream stream(host);
    std::vector<std::string> labels;
    std::string value;
    while (std::getline(stream,value,'.')) labels.push_back(value);
    auto n = labels.size();
    auto title = toLower(trimStoreText(item.title));
    if (n>=2 && !title.empty()) {
        static const std::set<std::string> second{"com","co","org","net","gov","edu"};
        auto brand = labels[n>=3 && labels.back().size()==2 && second.count(labels[n-2]) ? n-3 : n-2];
        keys.push_back("brand:"+brand+"|"+title);
    }
    return keys;
}

bool BookmarksStore::mergeImported(const std::vector<BookmarkRecord>& incoming) {
    auto next = items_;
    std::set<std::string> exact, reading;
    std::unordered_map<std::string,std::vector<size_t>> homes;
    auto index = [&](size_t i) {
        const auto& r = next[i];
        if (r.folder=="Reading List") reading.insert(storeUrlKey(r.url));
        if (!r.folder.empty() && r.folder!="Favorites") return;
        exact.insert(storeUrlKey(r.url));
        for (const auto& key : homepageKeys(r)) homes[key].push_back(i);
    };
    for (size_t i=0;i<next.size();++i) index(i);
    bool changed = false;
    for (auto item : incoming) {
        if (!isWebUrl(item.url)) continue;
        const bool read = item.folder=="Reading List";
        item.folder = read ? "Reading List" : "Favorites";
        if ((read ? reading : exact).count(storeUrlKey(item.url))) {
            if (!item.description.empty()) {
                const auto k = storeUrlKey(item.url);
                for (auto& existing : next) {
                    if (storeUrlKey(existing.url) == k && existing.description.empty()) {
                        existing.description = trimStoreText(item.description);
                        changed = true;
                    }
                }
            }
            continue;
        }
        item.addedUnix = nowUnix();
        item.builtIn = false;
        std::set<size_t> matches;
        if (!read) for (const auto& key : homepageKeys(item)) {
            if (auto it=homes.find(key); it!=homes.end())
                for (auto i:it->second) if (!next[i].url.empty()) matches.insert(i);
        }
        if (!matches.empty()) {
            if (std::any_of(matches.begin(),matches.end(),[&](auto i){return !next[i].builtIn;})) continue;
            for (auto i:matches) { exact.erase(storeUrlKey(next[i].url)); next[i].url.clear(); }
            auto i=*matches.begin();
            next[i]=std::move(item);
            index(i);
        } else {
            next.push_back(std::move(item));
            index(next.size()-1);
        }
        changed = true;
    }
    if (!changed) return true;
    std::erase_if(next,[](const auto& item){return item.url.empty();});
    next.swap(items_);
    if (save()) return true;
    next.swap(items_);
    return false;
}

std::string BookmarksStore::netscapeHTML() const {
    auto escaped = [](const std::string& value, bool href) {
        std::string result;
        for (char c : value) {
            if (c=='&') result+="&amp;";
            else if (href && c=='"') result+="&quot;";
            else if (!href && c=='<') result+="&lt;";
            else if (!href && c=='>') result+="&gt;";
            else result+=c;
        }
        return result;
    };
    std::string html=R"(<!DOCTYPE NETSCAPE-Bookmark-file-1>
<META HTTP-EQUIV="Content-Type" CONTENT="text/html; charset=UTF-8">
<TITLE>Safarium Bookmarks</TITLE>
<H1>Safarium Bookmarks</H1>
<DL><p>)";
    for (const auto& r:items_) if (r.folder.empty() || r.folder=="Favorites")
        html += "\n    <DT><A HREF=\"" + escaped(r.url,true) + "\">" + escaped(r.title,false) + "</A>";
    return html+"\n</DL><p>";
}

void BookmarksStore::addBookmark(const std::string& title, const std::string& url,
                                 const std::string& folder, const std::string& description) {
    if (!isWebUrl(url)) return;
    auto actualFolder = folder.empty() ? "Favorites" : folder;
    auto key = storeUrlKey(url);
    auto cleanDesc = trimStoreText(description);
    for (auto& r : items_) {
        if (r.inFolder(actualFolder) && storeUrlKey(r.url) == key) {
            if (!cleanDesc.empty() && r.description.empty()) {
                r.description = cleanDesc;
                save();
            }
            return;
        }
    }
    auto cleanTitle = trimStoreText(title);
    BookmarkRecord r;
    r.title = cleanTitle.empty() ? storeDisplayTitle(url) : cleanTitle;
    r.url = url;
    r.folder = actualFolder;
    r.addedUnix = nowUnix();
    r.description = std::move(cleanDesc);
    if (actualFolder == "Reading List") {
        auto first = std::find_if(items_.begin(), items_.end(), [](const BookmarkRecord& item) {
            return item.folder == "Reading List";
        });
        items_.insert(first, std::move(r));
    } else {
        items_.push_back(std::move(r));
    }
    save();
}

bool BookmarksStore::updateDescription(const std::string& url, const std::string& description) {
    auto clean = trimStoreText(description);
    if (clean.empty()) return false;
    auto key = storeUrlKey(url);
    bool changed = false;
    for (auto& b : items_) {
        if (storeUrlKey(b.url) == key && b.description != clean) {
            b.description = clean;
            changed = true;
        }
    }
    if (changed) save();
    return changed;
}

bool BookmarksStore::updateBookmark(const std::string& oldUrl, const std::string& newTitle,
                                    const std::string& newUrl, const std::string& newFolder) {
    for (auto& b : items_) {
        if (b.url == oldUrl) {
            auto title = trimStoreText(newTitle);
            auto url = trimStoreText(newUrl);
            b.builtIn = false;
            if (!title.empty()) b.title = title;
            if (!url.empty()) b.url = url;
            if (!newFolder.empty()) b.folder = newFolder;
            save();
            return true;
        }
    }
    return false;
}

bool BookmarksStore::removeBookmark(const std::string& url, const std::string& folder) {
    auto key = storeUrlKey(url);
    auto oldSize = items_.size();
    items_.erase(std::remove_if(items_.begin(), items_.end(), [&](const BookmarkRecord& r) {
        return storeUrlKey(r.url) == key && (folder.empty() || r.inFolder(folder));
    }), items_.end());
    if (items_.size() != oldSize) {
        save();
        return true;
    }
    return false;
}

std::vector<size_t> BookmarksStore::favoriteIndices(std::string_view folder) const {
    std::vector<size_t> indices;
    if (folder == "Reading List") return indices;
    for (size_t i = 0; i < items_.size(); ++i) {
        if (items_[i].inFolder(folder)) indices.push_back(i);
    }
    return indices;
}

bool BookmarksStore::moveFavorite(int from, int to, const std::string& expectedUrl, std::string_view folder) {
    const auto indices = favoriteIndices(folder);
    if (from < 0 || to < 0 || size_t(from) >= indices.size() || size_t(to) >= indices.size() ||
        items_[indices[from]].url != expectedUrl) return false;
    if (from == to) return true;

    auto previous = items_;
    const int step = from < to ? 1 : -1;
    for (int i = from; i != to; i += step) {
        std::swap(items_[indices[i]], items_[indices[i + step]]);
    }
    if (save()) return true;
    items_ = std::move(previous);
    return false;
}

bool BookmarksStore::editFavorite(int index, const std::string& expectedUrl,
                                  const std::string& title, const std::string& url, std::string_view folder) {
    const auto indices = favoriteIndices(folder);
    if (index < 0 || size_t(index) >= indices.size() || items_[indices[index]].url != expectedUrl) return false;
    auto& favorite = items_[indices[index]];
    auto cleanTitle = trimStoreText(title);
    auto cleanUrl = trimStoreText(url);
    if (!cleanUrl.empty() && cleanUrl != favorite.url) {
        if (!isWebUrl(cleanUrl)) return false;
        const auto key = storeUrlKey(cleanUrl);
        for (auto i : indices) {
            if (i != indices[index] && storeUrlKey(items_[i].url) == key) return false;
        }
    }
    auto previous = favorite;
    favorite.builtIn = false;
    if (!cleanTitle.empty()) favorite.title = std::move(cleanTitle);
    if (!cleanUrl.empty()) favorite.url = std::move(cleanUrl);
    if (save()) return true;
    favorite = std::move(previous);
    return false;
}

bool BookmarksStore::deleteFavorite(int index, const std::string& expectedUrl, std::string_view folder) {
    const auto indices = favoriteIndices(folder);
    if (index < 0 || size_t(index) >= indices.size() || items_[indices[index]].url != expectedUrl) return false;
    const auto position = items_.begin() + indices[index];
    auto previous = *position;
    items_.erase(position);
    if (save()) return true;
    items_.insert(items_.begin() + indices[index], std::move(previous));
    return false;
}

bool BookmarksStore::isBookmarked(const std::string& url) const {
    auto key = storeUrlKey(url);
    for (const auto& r : items_) {
        if (storeUrlKey(r.url) == key && r.folder != "Reading List") return true;
    }
    return false;
}

bool BookmarksStore::isInReadingList(const std::string& url) const {
    auto key = storeUrlKey(url);
    for (const auto& r : items_) {
        if (storeUrlKey(r.url) == key && r.folder == "Reading List") return true;
    }
    return false;
}

std::vector<BookmarkRecord> BookmarksStore::inFolder(const std::string& folder) const {
    std::vector<BookmarkRecord> out;
    for (const auto& r : items_) {
        if (r.inFolder(folder)) out.push_back(r);
    }
    return out;
}

std::vector<BookmarkRecord> BookmarksStore::search(const std::string& query, const std::string& folderFilter) const {
    std::vector<BookmarkRecord> out;
    auto q = searchKey(query);
    for (const auto& r : items_) {
        if (!folderFilter.empty() && !r.inFolder(folderFilter)) continue;
        if (q.empty() || searchKey(r.title).find(q) != std::wstring::npos || searchKey(r.url).find(q) != std::wstring::npos) {
            out.push_back(r);
        }
    }
    return out;
}

// ============================================================================
// SuggestionEngine
// ============================================================================

// AddressBarPopoverView.normalizedURLKey ignores the scheme and leading www,
// but distinct ports, case-sensitive paths, and queries must remain distinct.
static std::string suggestionKey(const std::string& url) {
    auto start = url.find("://");
    start = start == std::string::npos ? 0 : start + 3;
    auto end = url.find_first_of("/?#", start);
    auto host = toLower(url.substr(start, end - start));
    if (host.starts_with("www.")) host.erase(0, 4);
    if (end == std::string::npos) return host;
    auto query = url.find_first_of("?#", end);
    auto path = url.substr(end, query - end);
    while (!path.empty() && path.back() == '/') path.pop_back();
    return host + path + (query == std::string::npos ? "" : url.substr(query));
}

namespace {

double usageNow(double now) { return now < 0 ? nowUnix() : now; }
double usageDecay(double score, double last, double now) {
    return score * std::pow(0.5, std::max(0.0, now - last) / (14.0 * 86400.0));
}
std::string usageQuery(const std::string& query) {
    auto trimmed = trimStoreText(query);
    return foldedBrowserText(trimmed);
}
std::vector<std::string> usagePrefixes(const std::string& query, size_t limit) {
    std::vector<std::string> prefixes;
    for (size_t i = 1; i <= query.size() && prefixes.size() < limit; ++i) {
        if (i == query.size() || (static_cast<unsigned char>(query[i]) & 0xc0) != 0x80)
            prefixes.push_back(query.substr(0, i));
    }
    return prefixes;
}
std::string usagePrefix(const std::string& query) {
    auto prefixes = usagePrefixes(usageQuery(query), 24);
    return prefixes.empty() ? std::string{} : prefixes.back();
}
std::string decodeUsageParam(const std::string& raw) {
    std::string decoded;
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '%' && i + 2 < raw.size() && std::isxdigit(static_cast<unsigned char>(raw[i+1])) &&
            std::isxdigit(static_cast<unsigned char>(raw[i+2]))) {
            decoded += static_cast<char>(std::strtol(raw.substr(i+1, 2).c_str(), nullptr, 16));
            i += 2;
        } else decoded += raw[i] == '+' ? ' ' : raw[i];
    }
    return decoded;
}
std::vector<std::string> usageParams(const std::string& url) {
    std::vector<std::string> parts;
    auto first = url.find('?');
    auto end = url.find('#');
    if (first == std::string::npos || first > end) return parts;
    end = std::min(end, url.size());
    for (size_t pos = first + 1; pos < end;) {
        auto next = std::min(url.find('&', pos), end);
        parts.push_back(url.substr(pos, next - pos));
        pos = next + 1;
    }
    return parts;
}
std::string usagePath(const std::string& url) {
    auto scheme = url.find("://");
    if (scheme == std::string::npos) return {};
    auto first = url.find_first_of("/?#", scheme + 3);
    if (first == std::string::npos || url[first] != '/') return {};
    return toLower(url.substr(first, url.find_first_of("?#", first) - first));
}
bool googleSearchHost(std::string_view host) {
    if (host == "google.com") return true;
    if (!host.starts_with("google.")) return false;
    host.remove_prefix(7);
    if (host.starts_with("co.")) host.remove_prefix(3);
    else if (host.starts_with("com.")) host.remove_prefix(4);
    return host.size() == 2 && host.find_first_not_of("abcdefghijklmnopqrstuvwxyz") == std::string_view::npos;
}
std::string usageTitle(const std::string& title, const std::string& host) {
    auto value = trimStoreText(title);
    return toLower(value) == "about:blank" || toLower(value) == host ? std::string{} : value;
}
template<class Map, class Score>
void trimUsageMap(Map& map, size_t limit, Score score) {
    if (map.size() <= limit) return;
    std::vector<std::pair<double, std::string>> ranked;
    for (const auto& [key, value] : map) ranked.emplace_back(score(value), key);
    std::sort(ranked.begin(), ranked.end(), std::greater<>());
    for (size_t i = limit; i < ranked.size(); ++i) map.erase(ranked[i].second);
}
}

std::string SuggestionUsageStore::canonicalURL(const std::string& url) {
    static const std::unordered_set<std::string> tracking = {"fbclid", "gclid", "msclkid", "dclid", "yclid",
        "mc_cid", "mc_eid", "ref_src", "ref_url", "igshid", "si", "_hsenc", "_hsmi", "spm", "ved", "ei", "gs_lcrp", "oq", "sourceid", "sclient"};
    auto params = usageParams(url);
    if (params.empty()) return url;
    std::string query;
    bool stripped = false;
    for (const auto& part : params) {
        auto name = toLower(decodeUsageParam(part.substr(0, part.find('='))));
        if (name.starts_with("utm_") || tracking.contains(name)) { stripped = true; continue; }
        query += (query.empty() ? "?" : "&") + part;
    }
    if (!stripped) return url;
    auto fragment = url.find('#');
    return url.substr(0, url.find('?')) + query + (fragment == std::string::npos ? "" : url.substr(fragment));
}

std::string SuggestionUsageStore::normalizeURLKey(const std::string& url) {
    auto key = storeUrlKey(canonicalURL(url));
    auto query = key.find('?');
    return toLower(key.substr(0, query)) + (query == std::string::npos ? "" : key.substr(query));
}

std::string SuggestionUsageStore::extractedSearchQuery(const std::string& url) {
    if (!isWebUrl(url)) return {};
    auto host = BrowserSettingsStore::normalizeHost(url);
    auto path = usagePath(url);
    std::string parameter;
    if ((googleSearchHost(host) || host == "bing.com" || host == "search.brave.com") &&
        (path == "/search" || path == "/search/")) parameter = "q";
    else if (host == "duckduckgo.com" && (path.empty() || path == "/")) parameter = "q";
    else if (host == "startpage.com" && (path == "/do/search" || path == "/do/search/")) parameter = "q";
    else if (path == "/search" || path.starts_with("/search/")) {
        if (host == "search.yahoo.com") parameter = "p";
        else if (host == "ecosia.org" || host == "kagi.com" || host == "perplexity.ai") parameter = "q";
    }
    if (parameter.empty()) return {};
    for (const auto& part : usageParams(url)) {
        auto sep = part.find('=');
        if (sep == std::string::npos || toLower(decodeUsageParam(part.substr(0, sep))) != parameter) continue;
        auto value = trimStoreText(decodeUsageParam(part.substr(sep+1)));
        return value.size() <= 120 && !isWebUrl(value) ? value : std::string{};
    }
    return {};
}

bool SuggestionUsageStore::isLowQualitySuggestionURL(const std::string& url) {
    static const std::unordered_set<std::string> hosts = {"accounts.google.com", "accounts.youtube.com", "login.microsoftonline.com",
        "login.live.com", "appleid.apple.com", "idmsa.apple.com", "auth0.com", "t.co", "l.facebook.com", "lm.facebook.com",
        "l.instagram.com", "out.reddit.com", "click.redditmail.com", "safelinks.protection.outlook.com", "i.redd.it", "preview.redd.it",
        "v.redd.it", "external-preview.redd.it", "pbs.twimg.com", "video.twimg.com", "cdn.discordapp.com", "media.discordapp.net",
        "lh3.googleusercontent.com", "avatars.githubusercontent.com"};
    static const std::unordered_set<std::string> segments = {"oauth", "oauth2", "authorize", "signin", "sign-in", "login", "log-in",
        "logout", "signout", "sign-out", "sso", "saml", "callback", "auth-callback", "consent", "checksession", "2fa", "mfa", "challenge", "aclk", "imgres", "sorry"};
    static const std::unordered_set<std::string> extensions = {"png", "jpg", "jpeg", "gif", "webp", "svg", "ico", "bmp", "avif", "woff", "woff2",
        "ttf", "otf", "css", "js", "mjs", "map", "mp4", "m4s", "webm", "m3u8"};
    auto host = BrowserSettingsStore::normalizeHost(url);
    if (host.empty() || hosts.contains(host) || !extractedSearchQuery(url).empty()) return true;
    for (const auto* prefix : {"auth.", "sso.", "login.", "signin.", "id."}) if (host.starts_with(prefix)) return true;
    auto path = usagePath(url);
    if (googleSearchHost(host) && (path == "/url" || path.starts_with("/url/") || path == "/webhp")) return true;
    if (host == "youtube.com" && (path == "/results" || path == "/redirect")) return true;
    for (size_t pos = 0; pos < path.size();) {
        auto end = path.find('/', pos);
        if (segments.contains(path.substr(pos, end - pos))) return true;
        if (end == std::string::npos) break;
        pos = end + 1;
    }
    auto dot = path.rfind('.');
    return dot != std::string::npos && extensions.contains(path.substr(dot + 1));
}

SuggestionUsageStore::SuggestionUsageStore(const std::string& storageDir)
    : filePath_((storageDir.empty() ? BrowserSettingsStore::appSupportDir() : storageDir) + "/suggestion-usage.json") { load(); }

void SuggestionUsageStore::bump(Bucket& bucket, const std::string& key, double weight,
                                const std::string& display, const std::string& title, double now) {
    auto& entry = bucket[key];
    entry.score = usageDecay(entry.score, entry.lastSelected, now) + weight;
    if (entry.count < std::numeric_limits<int>::max()) ++entry.count;
    entry.lastSelected = std::max(entry.lastSelected, now);
    if (!display.empty()) entry.displayURL = display;
    if (!title.empty()) entry.title = title;
}
void SuggestionUsageStore::bumpIntent(const std::string& prefix, bool url, double weight, double now) {
    auto& intent = intentStats_[prefix];
    intent.urlScore = usageDecay(intent.urlScore, intent.lastUpdated, now);
    intent.searchScore = usageDecay(intent.searchScore, intent.lastUpdated, now);
    (url ? intent.urlScore : intent.searchScore) += weight;
    intent.lastUpdated = now;
}
void SuggestionUsageStore::prune(double now) {
    auto score = [now](const Entry& e) { return usageDecay(e.score, e.lastSelected, now); };
    auto best = [&](const Bucket& bucket) {
        double value = 0;
        for (const auto& [key, entry] : bucket) value = std::max(value, score(entry));
        return value;
    };
    trimUsageMap(urlStats_, 700, score);
    trimUsageMap(domainStats_, 300, score);
    trimUsageMap(searchStats_, 300, score);
    for (auto& [key, bucket] : prefixURLStats_) trimUsageMap(bucket, 8, score);
    for (auto& [key, bucket] : prefixSearchStats_) trimUsageMap(bucket, 6, score);
    trimUsageMap(prefixURLStats_, 500, best);
    trimUsageMap(prefixSearchStats_, 300, best);
    trimUsageMap(intentStats_, 400, [now](const Intent& i) { return usageDecay(i.urlScore + i.searchScore, i.lastUpdated, now); });
}
void SuggestionUsageStore::recordURLSelection(const std::string& query, const std::string& url, const std::string& title, bool isPrivate, double now) {
    if (isPrivate || !isWebUrl(url)) return;
    auto extracted = extractedSearchQuery(url);
    if (!extracted.empty()) { recordSearchSelection(query, extracted, false, 1, now); return; }
    auto prefix = usagePrefix(query);
    auto host = BrowserSettingsStore::normalizeHost(url);
    if (host.empty() || (isLowQualitySuggestionURL(url) && prefix.find(host) == std::string::npos)) return;
    now = usageNow(now);
    const auto canonical = canonicalURL(url), key = normalizeURLKey(canonical), cleanTitle = usageTitle(title, host);
    double weight = prefix.empty() ? 0.65 : 1.0;
    bump(urlStats_, key, weight, canonical, cleanTitle, now);
    bump(domainStats_, host, weight, host, "", now);
    auto prefixes = usagePrefixes(prefix, 24);
    for (size_t i = 0; i < prefixes.size(); ++i) {
        const auto& p = prefixes[i];
        bool exact = i + 1 == prefixes.size();
        auto& bucket = prefixURLStats_[p];
        for (auto& [other, e] : bucket) if (other != key) {
            e.score = usageDecay(e.score, e.lastSelected, now) * (exact ? 0.80 : 0.90);
            e.lastSelected = now;
        }
        bump(bucket, key, exact ? 1.0 : i ? 0.65 : 0.45, canonical, cleanTitle, now);
        bumpIntent(p, true, exact ? 1.0 : 0.45, now);
    }
    if (auto it = prefixSearchStats_.find(prefix); it != prefixSearchStats_.end()) for (auto& [key, e] : it->second) {
        e.score = usageDecay(e.score, e.lastSelected, now) * 0.85; e.lastSelected = now;
    }
    prune(now); save();
}
void SuggestionUsageStore::recordPassiveVisit(const std::string& url, const std::string& title, bool isPrivate, double now) {
    if (isPrivate || !isWebUrl(url)) return;
    auto extracted = extractedSearchQuery(url);
    if (!extracted.empty()) { recordSearchSelection(extracted, extracted, false, 0.70, now); return; }
    if (isLowQualitySuggestionURL(url)) return;
    now = usageNow(now);
    auto host = BrowserSettingsStore::normalizeHost(url), canonical = canonicalURL(url);
    bump(urlStats_, normalizeURLKey(canonical), 0.25, canonical, usageTitle(title, host), now);
    bump(domainStats_, host, 0.20, host, "", now);
    prune(now); save();
}
void SuggestionUsageStore::recordSearchSelection(const std::string& query, const std::string& searchQuery, bool isPrivate, double weight, double now) {
    if (isPrivate) return;
    auto display = trimStoreText(searchQuery), key = usageQuery(display);
    if (key.empty() || key.size() > 120) return;
    now = usageNow(now);
    auto prefixes = usagePrefixes(usageQuery(query).empty() ? key : usageQuery(query), 24);
    const auto& exact = prefixes.back();
    bump(searchStats_, key, weight, display, display, now);
    for (size_t i = 0; i < prefixes.size(); ++i) {
        bump(prefixSearchStats_[prefixes[i]], key, weight * (i + 1 == prefixes.size() ? 1.0 : i ? 0.55 : 0.35), display, display, now);
    }
    bumpIntent(exact, false, weight, now);
    auto searchPrefixes = usagePrefixes(key, 16);
    for (size_t i = 1; i < searchPrefixes.size(); ++i) if (std::find(prefixes.begin(), prefixes.end(), searchPrefixes[i]) == prefixes.end())
        bump(prefixSearchStats_[searchPrefixes[i]], key, weight * 0.50, display, display, now);
    if (auto it = prefixURLStats_.find(exact); it != prefixURLStats_.end()) for (auto& [key, e] : it->second) {
        e.score = usageDecay(e.score, e.lastSelected, now) * 0.85; e.lastSelected = now;
    }
    prune(now); save();
}
void SuggestionUsageStore::updateStoredTitle(const std::string& url, const std::string& title, bool isPrivate) {
    if (isPrivate || !isWebUrl(url)) return;
    auto clean = usageTitle(title, BrowserSettingsStore::normalizeHost(url));
    if (clean.empty()) return;
    auto key = normalizeURLKey(url);
    bool changed = false;
    auto update = [&](Bucket& bucket) { if (auto it = bucket.find(key); it != bucket.end() && it->second.title != clean) { it->second.title = clean; changed = true; } };
    update(urlStats_);
    for (auto& [prefix, bucket] : prefixURLStats_) update(bucket);
    if (changed) save();
}

bool SuggestionUsageStore::prefersSearchIntent(const std::string& query, double now) const {
    return prefersSearchPrefix(usagePrefix(query), now);
}

bool SuggestionUsageStore::prefersSearchPrefix(const std::string& prefix, double now) const {
    auto it = intentStats_.find(prefix);
    if (it == intentStats_.end()) return false;
    now = usageNow(now);
    double search = usageDecay(it->second.searchScore, it->second.lastUpdated, now);
    return search >= 1.35 && search > usageDecay(it->second.urlScore, it->second.lastUpdated, now) * 1.55;
}

// Index matching aliases once per query. The store owns the keys and entries.
struct SuggestionUsageStore::PrefixMatches {
    std::string prefix;
    const Bucket* exact = nullptr;
    std::unordered_multimap<std::string_view, const Entry*> longer;

    PrefixMatches(const SuggestionUsageStore* usage, const std::string& query) {
        if (!usage) return;
        prefix = usagePrefix(query);
        if (prefix.empty()) return;
        for (const auto& [p, bucket] : usage->prefixURLStats_) {
            if (p == prefix) exact = &bucket;
            else if (p.starts_with(prefix)) {
                for (const auto& [key, entry] : bucket) longer.emplace(key, &entry);
            }
        }
    }
    bool empty() const { return !exact && longer.empty(); }
};

SuggestionUsageStore::Boost SuggestionUsageStore::learnedBoost(const std::string& query, const std::string& url, double now) const {
    return learnedBoost(PrefixMatches(this, query), url, BrowserSettingsStore::normalizeHost(url), now);
}

SuggestionUsageStore::Boost SuggestionUsageStore::learnedBoost(const PrefixMatches& matches, const std::string& url,
                                                               const std::string& host, double now) const {
    Boost boost;
    now = usageNow(now);
    const auto key = normalizeURLKey(url);
    auto score = [&](const Bucket& bucket, const std::string& k) {
        auto it = bucket.find(k);
        return it == bucket.end() ? 0.0 : usageDecay(it->second.score, it->second.lastSelected, now);
    };
    boost.prefersSearchOverURL = prefersSearchPrefix(matches.prefix, now);
    if (!matches.empty()) {
        if (matches.exact && matches.exact->contains(key)) {
            double value = score(*matches.exact, key);
            if (value > 0.05) boost.totalScore += std::min(1650.0, 450 + std::log2(value + 1) * 540);
            boost.hasStrongPrefixMatch = value >= 0.70;
        } else {
            double best = 0;
            const auto [first, last] = matches.longer.equal_range(key);
            for (auto it = first; it != last; ++it)
                best = std::max(best, usageDecay(it->second->score, it->second->lastSelected, now));
            if (best > 0.15) boost.totalScore += std::min(700.0, 190 + std::log2(best + 1) * 250);
            boost.hasStrongPrefixMatch = best >= 1.35;
        }
    }
    double urlScore = score(urlStats_, key), domainScore = score(domainStats_, host);
    if (urlScore > 0.05) boost.totalScore += std::min(560.0, 110 + std::log2(urlScore + 1) * 175);
    if (domainScore > 0.05) boost.totalScore += std::min(320.0, std::log2(domainScore + 1) * 105);
    boost.isStrongDomainHabit = domainScore >= 2;
    if (boost.prefersSearchOverURL && !boost.hasStrongPrefixMatch) boost.totalScore *= 0.65;
    return boost;
}
std::vector<SuggestionUsageStore::Entry> SuggestionUsageStore::learnedURLCandidates(const std::string& query, double now) const {
    auto q = usageQuery(query), prefix = usagePrefix(query);
    if (prefix.empty()) return {};
    now = usageNow(now);
    Bucket best;
    auto consider = [&](const std::string& key, Entry e, double threshold, double weight) {
        double decayed = usageDecay(e.score, e.lastSelected, now);
        if (decayed < threshold) return;
        e.score = decayed * weight;
        if (!best.contains(key) || best.at(key).score < e.score) best[key] = std::move(e);
    };
    for (const auto& [p, bucket] : prefixURLStats_) if (p.starts_with(prefix)) {
        for (const auto& [key, e] : bucket) consider(key, e, p == prefix ? 0.18 : 0.35, p == prefix ? 2.0 : 1.15);
    }
    if (q.size() >= 2) for (const auto& [key, e] : urlStats_) {
        if (key.find(q) != std::string::npos || usageQuery(e.title).find(q) != std::string::npos) consider(key, e, 0.85, 0.75);
    }
    trimUsageMap(best, 8, [](const Entry& e) { return e.score; });
    std::vector<Entry> result;
    for (const auto& [key, e] : best) result.push_back(e);
    std::sort(result.begin(), result.end(), [](const Entry& a, const Entry& b) { return a.score == b.score ? a.displayURL < b.displayURL : a.score > b.score; });
    return result;
}
std::vector<std::string> SuggestionUsageStore::learnedSearchSuggestions(const std::string& query, double now) const {
    std::vector<std::string> result;
    for (const auto& e : rankedSearches(query, now, 4)) result.push_back(e.displayURL);
    return result;
}
std::vector<SuggestionUsageStore::Entry> SuggestionUsageStore::rankedSearches(
    const std::string& query, double now, size_t limit) const {
    auto q = usageQuery(query), prefix = usagePrefix(query);
    if (q.empty()) return {};
    now = usageNow(now);
    std::istringstream input(q);
    std::vector<std::string> tokens;
    for (std::string token; input >> token;) tokens.push_back(token);
    auto multiMatch = [&](const std::string& key) {
        return tokens.size() > 1 && std::all_of(tokens.begin(), tokens.end(), [&](const auto& token) { return key.find(token) != std::string::npos; });
    };
    Bucket best;
    auto consider = [&](const std::string& key, Entry e, double weight) {
        e.score = usageDecay(e.score, e.lastSelected, now) * weight;
        if (key == q || e.score < 0.30 || e.displayURL.empty()) return;
        if (!best.contains(key) || best.at(key).score < e.score) best[key] = std::move(e);
    };
    for (const auto& [p, bucket] : prefixSearchStats_) if (p.starts_with(prefix)) {
        for (const auto& [key, e] : bucket) if (key.starts_with(q) || multiMatch(key)) consider(key, e, p == prefix ? 1.35 : 0.80);
    }
    for (const auto& [key, e] : searchStats_) {
        if (usageDecay(e.score, e.lastSelected, now) < 0.30) continue;
        if (key.starts_with(q)) consider(key, e, 1.25);
        else if (multiMatch(key)) consider(key, e, 0.95);
        else if (tokens.size() == 1 && q.size() >= 2) {
            for (size_t pos = 1; (pos = key.find(q, pos)) != std::string::npos; ++pos) {
                if (!std::isalnum(static_cast<unsigned char>(key[pos - 1]))) { consider(key, e, 0.85); break; }
            }
        }
    }
    trimUsageMap(best, limit, [](const Entry& e) { return e.score; });
    std::vector<Entry> ranked;
    for (const auto& [key, e] : best) ranked.push_back(e);
    std::sort(ranked.begin(), ranked.end(), [](const Entry& a, const Entry& b) { return a.score == b.score ? a.displayURL < b.displayURL : a.score > b.score; });
    return ranked;
}
bool SuggestionUsageStore::removeURLs(const std::vector<std::string>& urls,
                                      const std::vector<HistoryEntry>& remainingHistory) {
    auto previous = *this;
    std::unordered_set<std::string> urlKeys, searchKeys, hosts;
    for (const auto& url : urls) {
        urlKeys.insert(normalizeURLKey(url));
        hosts.insert(BrowserSettingsStore::normalizeHost(url));
        auto query = extractedSearchQuery(url);
        if (!query.empty()) searchKeys.insert(usageQuery(query));
    }
    // Several providers or result pages can share a single learned query.
    for (const auto& entry : remainingHistory) {
        if (searchKeys.empty() && hosts.empty()) break;
        hosts.erase(BrowserSettingsStore::normalizeHost(entry.url));
        auto query = extractedSearchQuery(entry.url);
        if (!query.empty()) searchKeys.erase(usageQuery(query));
    }
    // A search visit is learned under its query, independently of its result URL.
    auto forget = [&](const auto& keys, Bucket& stats, PrefixBuckets& prefixes, bool search) {
        if (keys.empty()) return;
        auto matches = [&](const auto& item) { return keys.contains(item.first); };
        std::erase_if(stats, matches);
        for (auto& [prefix, bucket] : prefixes) {
            if (!std::erase_if(bucket, matches) || !bucket.empty()) continue;
            auto intent = intentStats_.find(prefix);
            if (intent == intentStats_.end()) continue;
            (search ? intent->second.searchScore : intent->second.urlScore) = 0;
            if (!intent->second.urlScore && !intent->second.searchScore) intentStats_.erase(intent);
        }
        std::erase_if(prefixes, [](const auto& item) { return item.second.empty(); });
    };
    forget(urlKeys, urlStats_, prefixURLStats_, false);
    forget(searchKeys, searchStats_, prefixSearchStats_, true);
    // Domain scores also expose a deleted host after the final visit is gone.
    for (const auto& [key, entry] : urlStats_) {
        if (hosts.empty()) break;
        hosts.erase(BrowserSettingsStore::normalizeHost(entry.displayURL));
    }
    for (const auto& host : hosts) domainStats_.erase(host);
    return saveRemoval(std::move(previous));
}
bool SuggestionUsageStore::removeEntries(double cutoff) {
    auto previous = *this;
    auto remove = [cutoff](Bucket& bucket) { std::erase_if(bucket, [cutoff](const auto& item) { return item.second.lastSelected >= cutoff; }); };
    for (auto* bucket : {&urlStats_, &domainStats_, &searchStats_}) remove(*bucket);
    for (auto* map : {&prefixURLStats_, &prefixSearchStats_}) {
        for (auto& [key, bucket] : *map) remove(bucket);
        std::erase_if(*map, [](const auto& item) { return item.second.empty(); });
    }
    std::erase_if(intentStats_, [cutoff](const auto& item) { return item.second.lastUpdated >= cutoff; });
    return saveRemoval(std::move(previous));
}
bool SuggestionUsageStore::clearAll() {
    auto previous = *this;
    urlStats_.clear(); domainStats_.clear(); searchStats_.clear();
    prefixURLStats_.clear(); prefixSearchStats_.clear(); intentStats_.clear();
    return saveRemoval(std::move(previous));
}
bool SuggestionUsageStore::saveRemoval(SuggestionUsageStore&& previous) {
    if (save()) return true;
    *this = std::move(previous);
    return false;
}
bool SuggestionUsageStore::save() const {
    auto writeBucket = [](const Bucket& bucket) {
        Json result = Json::object();
        for (const auto& [key, e] : bucket) {
            Json item = Json::object();
            item["score"] = e.score; item["count"] = e.count; item["lastSelected"] = e.lastSelected;
            item["displayURL"] = e.displayURL; item["title"] = e.title;
            result[key] = std::move(item);
        }
        return result;
    };
    auto writePrefixes = [&](const PrefixBuckets& prefixes) {
        Json result = Json::object();
        for (const auto& [key, bucket] : prefixes) result[key] = writeBucket(bucket);
        return result;
    };
    Json root = Json::object();
    root["version"] = 2;
    root["urlStats"] = writeBucket(urlStats_); root["domainStats"] = writeBucket(domainStats_); root["searchStats"] = writeBucket(searchStats_);
    root["prefixURLStats"] = writePrefixes(prefixURLStats_); root["prefixSearchStats"] = writePrefixes(prefixSearchStats_);
    Json intents = Json::object();
    for (const auto& [key, intent] : intentStats_) {
        Json item = Json::object();
        item["urlScore"] = intent.urlScore; item["searchScore"] = intent.searchScore; item["lastUpdated"] = intent.lastUpdated;
        intents[key] = std::move(item);
    }
    root["prefixIntentStats"] = std::move(intents);
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(filePath_).parent_path(), ec);
    return saveStoreJson(filePath_, root, -1);
}
void SuggestionUsageStore::load() {
    Json root;
    if (!Json::loadFile(filePath_, root) || !root.isObject()) return;
    auto readBucket = [](const Json& json) {
        Bucket bucket;
        for (const auto& [key, e] : json.oval) {
            double score = e.get("score").asDouble(), count = e.get("count").asDouble(), last = e.get("lastSelected").asDouble();
            if (!std::isfinite(score) || score <= 0 || !std::isfinite(count) || count < 1 || !std::isfinite(last)) continue;
            bucket[key] = {score, static_cast<int>(std::min(count, double(std::numeric_limits<int>::max()))), last,
                           e.get("displayURL").asString(), e.get("title").asString()};
        }
        return bucket;
    };
    auto readPrefixes = [&](const Json& json) {
        PrefixBuckets result;
        for (const auto& [key, bucket] : json.oval) result[key] = readBucket(bucket);
        return result;
    };
    urlStats_ = readBucket(root.get("urlStats")); domainStats_ = readBucket(root.get("domainStats")); searchStats_ = readBucket(root.get("searchStats"));
    prefixURLStats_ = readPrefixes(root.get("prefixURLStats")); prefixSearchStats_ = readPrefixes(root.get("prefixSearchStats"));
    for (const auto& [key, item] : root.get("prefixIntentStats").oval) {
        intentStats_[key] = {item.get("urlScore").asDouble(), item.get("searchScore").asDouble(), item.get("lastUpdated").asDouble()};
    }
    prune(nowUnix());
}

std::vector<OmniboxSuggestion> SuggestionEngine::suggest(
    const std::string& rawQuery, const HistoryStore& history, const BookmarksStore& bookmarks,
    SearchEngineId engine, size_t maxResults, bool isPrivate, const std::vector<OpenTabSuggestion>& openTabs,
    const SuggestionUsageStore* usage, size_t learnedSearchLimit)
{
    auto start = rawQuery.find_first_not_of(" \t\n\r");
    if (start == std::string::npos || !maxResults) return {};
    auto query = rawQuery.substr(start, rawQuery.find_last_not_of(" \t\n\r") - start + 1);
    auto q = searchKey(query);
    if (isPrivate) usage = nullptr;
    const SuggestionUsageStore::PrefixMatches aliases(usage, query);
    const bool prefersSearch = usage && usage->prefersSearchPrefix(aliases.prefix, -1);
    std::vector<OmniboxSuggestion> matches, switches;
    OmniboxSuggestion top;
    auto consider = [&](SuggestionKind kind, const std::string& title, const std::string& url,
                        double bonus, uint64_t slotId = 0, bool active = false, double lastVisit = 0) {
        if (!url.starts_with("https://") && !url.starts_with("http://")) return;
        auto lowerTitle = searchKey(title);
        auto lowerURL = searchKey(url);
        const bool matchesText = lowerTitle.find(q) != std::wstring::npos || lowerURL.find(q) != std::wstring::npos;
        if (!matchesText && aliases.empty()) return;
        auto host = BrowserSettingsStore::normalizeHost(url);
        if (host.empty()) return;
        if (usage && !SuggestionUsageStore::extractedSearchQuery(url).empty()) return;
        if (usage && SuggestionUsageStore::isLowQualitySuggestionURL(url) &&
            kind == SuggestionKind::History && usageQuery(query).find(host) == std::string::npos) return;
        const auto learned = usage ? usage->learnedBoost(aliases, url, host, -1) : SuggestionUsageStore::Boost{};
        auto display = url.substr(url.find("://") + 3);
        if (display.starts_with("www.")) display.erase(0, 4);
        auto lowerDisplay = std::wstring_view(lowerURL).substr(lowerURL.find(L"://") + 3);
        if (lowerDisplay.starts_with(L"www.")) lowerDisplay.remove_prefix(4);
        bool prefix = lowerDisplay.starts_with(q) || lowerURL.starts_with(q) || lowerTitle.starts_with(q);
        const bool strongPrefix = learned.hasStrongPrefixMatch;
        if (!matchesText && !strongPrefix) return;
        // The native C++ match scores use a tenfold smaller scale than the Swift scorer.
        double score = (prefix ? 100.0 : strongPrefix ? 70.0 : 50.0) + bonus + learned.totalScore / 10.0;
        if ((prefix || strongPrefix) && score > top.score && (strongPrefix || query.find(' ') == std::string::npos) &&
            (!prefersSearch || strongPrefix || q == searchKey(host) || query.find('.') != std::string::npos)) {
            auto subtitle = kind == SuggestionKind::SwitchToTab || title.empty() || lowerTitle == searchKey(host) ? display : title;
            top = {SuggestionKind::TopHit, host, subtitle, url, score, 0, title};
        }
        auto label = title.empty() ? host : title;
        if (kind == SuggestionKind::SwitchToTab) {
            if (!active && switches.size() < 3)
                switches.push_back({kind, label, host + " • Opened Tab", url, score, slotId});
        } else {
            matches.push_back({kind, label, display, url, score, 0, {}, lastVisit});
        }
    };
    for (const auto& tab : openTabs)
        consider(SuggestionKind::SwitchToTab, tab.title, tab.url, 50, tab.slotId, tab.active);
    for (const auto& b : bookmarks.all()) consider(SuggestionKind::Bookmark, b.title, b.url, 20);
    if (!isPrivate) {
        for (const auto& h : history.entries())
            consider(SuggestionKind::History, h.title, h.url, std::min(30.0, std::log2(1.0 + h.visitCount) * 6.0), 0, false, h.lastVisitedUnix);
    }
    if (usage) for (const auto& candidate : usage->learnedURLCandidates(query)) {
        consider(SuggestionKind::History, candidate.title, candidate.displayURL, std::min(30.0, std::log2(1.0 + candidate.count) * 6.0));
    }
    auto search = BrowserSettingsStore::buildSearchUrl(engine, query);
    auto resolved = BrowserSettingsStore::resolveInputToUrl(engine, query);
    // An explicit address with a path must never be replaced by a longer history match.
    if (resolved != search && (query.find('.') != std::string::npos || query.find("://") != std::string::npos ||
                               BrowserSettingsStore::isLocalHostInput(query))) {
        auto domain = BrowserSettingsStore::normalizeHost(resolved);
        top = {SuggestionKind::TopHit, domain.empty() ? query : domain, resolved, resolved};
    }
    std::vector<OmniboxSuggestion> rows;
    std::unordered_set<std::string> seen;
    if (!top.url.empty() && maxResults > 1) {
        seen.insert(suggestionKey(top.url));
        rows.push_back(std::move(top));
    }
    for (auto& item : switches) {
        if (rows.size() + 1 >= maxResults) break;
        rows.push_back(std::move(item));
    }
    rows.push_back({SuggestionKind::Search, query, BrowserSettingsStore::searchEngineInfo(engine).name, search});
    if (usage) for (const auto& learned : usage->rankedSearches(query, -1, learnedSearchLimit)) {
        if (rows.size() >= maxResults) break;
        rows.push_back({SuggestionKind::Search, learned.displayURL, BrowserSettingsStore::searchEngineInfo(engine).name,
                        BrowserSettingsStore::buildSearchUrl(engine, learned.displayURL), 0, 0, {}, learned.lastSelected});
    }
    std::stable_sort(matches.begin(), matches.end(), [](const auto& a, const auto& b) { return a.score > b.score; });
    auto limit = std::min(maxResults, rows.size() + 4);
    for (auto& item : matches) {
        if (rows.size() >= limit) break;
        if (seen.insert(suggestionKey(item.url)).second) rows.push_back(std::move(item));
    }
    return rows;
}

// ============================================================================
// DistractionControlStore
// ============================================================================

DistractionControlStore::DistractionControlStore(const std::string& storageDir) {
    const std::string dir = storageDir.empty() ? BrowserSettingsStore::appSupportDir() : storageDir;
    filePath_ = dir + "/distraction-control.json";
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
    return saveStoreJson(filePath_, root);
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
        ext.storeID = item.get("storeID").asString();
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
            ext.supportsPrivate = mv.get("incognito").asString() != "not_allowed";
            if (!ext.supportsPrivate) ext.allowInPrivate = false;
            ext.name = mv.get("name").asString();
            ext.version = mv.get("version").asString();
            ext.description = mv.get("description").asString();
            std::string defLocale = mv.get("default_locale").asString("en");
            if (defLocale.empty()) defLocale = "en";
            // Load each catalog at most once, even for extensions with many commands.
            std::unordered_map<std::string, std::string> messages;
            bool loadedMessages = false;
            auto resolveLocaleMsg = [&](const std::string& val) -> std::string {
                if (!val.starts_with("__MSG_") || !val.ends_with("__") || val.size() <= 8) return val;
                if (!loadedMessages) {
                    loadedMessages = true;
                    auto loadCatalog = [&](const std::string& locale) {
                        if (locale.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-")
                            != std::string::npos) return;
                        Json loc;
                        if (!Json::loadFile(ext.path + "/_locales/" + locale + "/messages.json", loc)) return;
                        for (const auto& [key, entry] : loc.oval) {
                            const auto message = entry.get("message").asString();
                            if (!message.empty()) messages.try_emplace(toLower(key), message);
                        }
                    };
                    loadCatalog(defLocale);
                    if (defLocale != "en") loadCatalog("en");
                }
                auto it = messages.find(toLower(val.substr(6, val.size() - 8)));
                return it == messages.end() ? std::string{} : it->second;
            };
            ext.name = resolveLocaleMsg(ext.name);
            ext.description = resolveLocaleMsg(ext.description);
            if (mv.has("author")) {
                const Json& a = mv.get("author");
                if (a.isString()) ext.author = resolveLocaleMsg(a.asString());
                else if (a.isObject() && a.has("email")) ext.author = a.get("email").asString();
            }

            for (const auto& [command, def] : mv.get("commands").oval) {
                const auto& key = def.get("suggested_key");
#ifdef _WIN32
                auto shortcut = key.get("windows").asString();
#elif defined(__APPLE__)
                auto shortcut = key.get("mac").asString();
#else
                auto shortcut = key.get("linux").asString();
#endif
                if (shortcut.empty()) shortcut = key.get("default").asString(key.asString());
                // A command with no suggested key is still available for assignment.
                auto label = resolveLocaleMsg(def.get("description").asString());
                if (label.empty() || label.starts_with("__MSG_")) label = commandLabel(command);
                ext.shortcuts.push_back({std::move(label), std::move(shortcut), command});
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
    auto path = std::filesystem::path(std::u8string(registryPath_.begin(), registryPath_.end()));
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) return false;
    Json arr = Json::array();
    for (const auto& e : extensions_) {
        Json obj = Json::object();
        obj["path"] = Json(e.path);
        obj["extensionID"] = Json(e.id);
        if (!e.storeID.empty()) obj["storeID"] = Json(e.storeID);
        obj["enabled"] = Json(e.enabled);
        obj["allowInPrivate"] = Json(e.allowInPrivate);
        obj["installedAt"] = Json(e.installedAt);
        arr.push(std::move(obj));
    }
    auto temporary = path;
    temporary += ".tmp-" + std::to_string(std::random_device{}());
    std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
    out << arr.dump(2) << '\n';
    out.close();
    if (out) std::filesystem::rename(temporary, path, ec);
    if (!out || ec) {
        std::error_code ignored;
        std::filesystem::remove(temporary, ignored);
        return false;
    }
    return true;
}

std::vector<InstalledExtension> ExtensionRegistryStore::enabledExtensions() const {
    std::vector<InstalledExtension> out;
    for (const auto& e : extensions_) {
        if (e.enabled) out.push_back(e);
    }
    return out;
}

bool ExtensionRegistryStore::registerInstalled(const std::string& id, const std::string& path, const std::string& storeID) {
    if (id.empty() || path.empty()) return false;
    auto previous = extensions_;
    auto it = std::find_if(extensions_.begin(), extensions_.end(), [&](const auto& entry) { return entry.id == id; });
    if (it == extensions_.end()) {
        InstalledExtension record; record.id = id; record.storeID = storeID; record.path = path; record.installedAt = nowUnix();
        extensions_.push_back(std::move(record));
    } else { it->path = path; it->enabled = true; if (!storeID.empty()) it->storeID = storeID; }
    if (!save()) { extensions_ = std::move(previous); return false; }
    load();
    return true;
}

bool ExtensionRegistryStore::removeInstalled(const std::string& id) {
    auto previous = extensions_;
    std::erase_if(extensions_, [&](const auto& entry) { return entry.id == id; });
    if (extensions_.size() == previous.size()) return false;
    if (!save()) { extensions_ = std::move(previous); return false; }
    return true;
}

bool ExtensionRegistryStore::setEnabled(const std::string& id, bool enabled) {
    for (auto& e : extensions_) {
        if (e.id == id) {
            bool old = e.enabled;
            e.enabled = enabled;
            if (save()) return true;
            e.enabled = old;
            return false;
        }
    }
    return false;
}

bool ExtensionRegistryStore::setAllowInPrivate(const std::string& id, bool allow) {
    for (auto& e : extensions_) {
        if (e.id == id) {
            if (allow && !e.supportsPrivate) return false;
            bool old = e.allowInPrivate;
            e.allowInPrivate = allow;
            if (save()) return true;
            e.allowInPrivate = old;
            return false;
        }
    }
    return false;
}

// ============================================================================
// NotifyMeStore
// ============================================================================

namespace {

constexpr const char* notifyFrequencies[] = {"Minutes", "Hours", "Days", "Weeks", "Months"};
constexpr const char* notifyOperations[] = {"changes", "contains", "doesNotContain", "equals", "above", "atLeast", "below", "atMost", "clockAtLeast", "clockAtMost"};

std::string storeUUID() {
    std::array<unsigned char, 16> bytes{};
    std::random_device random;
    for (auto& byte : bytes) byte = static_cast<unsigned char>(random());
    bytes[6] = static_cast<unsigned char>((bytes[6] & 0x0F) | 0x40);
    bytes[8] = static_cast<unsigned char>((bytes[8] & 0x3F) | 0x80);
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string result;
    for (size_t i = 0; i < bytes.size(); ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10) result += '-';
        result += hex[bytes[i] >> 4];
        result += hex[bytes[i] & 15];
    }
    return result;
}

bool notifyFrequencyValid(NotifyFrequency unit) {
    return int(unit) >= 0 && int(unit) < int(std::size(notifyFrequencies));
}

bool notifyOperationValid(NotifyOperation operation) {
    return int(operation) >= 0 && int(operation) < int(std::size(notifyOperations));
}

bool notifyProviderValid(const std::string& provider) {
    static const std::set<std::string> providers = {"antigravity", "claudeCode", "codex", "openAI",
                                                   "claude", "gemini", "compatible", "local"};
    return providers.contains(provider);
}

bool notifyNumber(const Json& obj, const char* key, double& result) {
    const auto& value = obj.get(key);
    if (!value.isNumber() || !std::isfinite(value.asDouble())) return false;
    result = value.asDouble();
    return true;
}

// Foundation's default JSON date representation is seconds from 2001-01-01.
bool notifyDate(const Json& obj, const char* key, double& result) {
    if (!notifyNumber(obj, key, result)) return false;
    result += kCFAbsoluteTimeEpochOffset;
    return std::isfinite(result);
}

bool notifyInteger(const Json& obj, const char* key, int& result) {
    double value = 0;
    if (!notifyNumber(obj, key, value) || value != std::trunc(value) ||
        value < std::numeric_limits<int>::min() || value > std::numeric_limits<int>::max()) return false;
    result = static_cast<int>(value);
    return true;
}

Json encodeNotifyTask(const NotifyMeTask& task) {
    Json obj = Json::object();
    obj["id"] = task.id;
    obj["url"] = task.url;
    obj["prompt"] = task.prompt;
    obj["active"] = task.active;
    obj["createdAt"] = task.createdAt;
    if (!task.isValid()) return obj; // Preserve a legacy unscheduled draft.

    obj["summary"] = task.summary;
    Json schedule = Json::object();
    schedule["interval"] = task.schedule.interval;
    schedule["unit"] = notifyFrequencies[int(task.schedule.unit)];
    schedule["hour"] = task.schedule.hour;
    schedule["minute"] = task.schedule.minute;
    if (task.schedule.onceAt) schedule["onceAt"] = *task.schedule.onceAt - kCFAbsoluteTimeEpochOffset;
    obj["schedule"] = std::move(schedule);
    obj["scheduleStart"] = task.scheduleStart - kCFAbsoluteTimeEpochOffset;
    obj["nextCheck"] = task.nextCheck - kCFAbsoluteTimeEpochOffset;
    obj["previousDigest"] = task.previousDigest;
    obj["wasMatching"] = task.wasMatching;
    if (task.target) {
        Json target = Json::object();
        target["selector"] = task.target->selector;
        target["tag"] = task.target->tag;
        target["context"] = task.target->context;
        obj["target"] = std::move(target);
    }
    if (task.condition) {
        Json condition = Json::object();
        condition["operation"] = notifyOperations[int(task.condition->operation)];
        if (task.condition->text) condition["text"] = *task.condition->text;
        if (task.condition->number) condition["number"] = *task.condition->number;
        obj["condition"] = std::move(condition);
    }
    if (task.aiDestination) {
        Json destination = Json::object();
        destination["provider"] = task.aiDestination->provider;
        destination["endpoint"] = task.aiDestination->endpoint;
        obj["aiDestination"] = std::move(destination);
    }
    if (task.priorEvidence) {
        Json evidence = Json::array();
        for (const auto& item : *task.priorEvidence) evidence.push(item);
        obj["priorEvidence"] = std::move(evidence);
    }
    if (task.pendingNotice) obj["pendingNotice"] = *task.pendingNotice;
    return obj;
}

void writeNotifyJson(std::ostream& file, const Json& value) {
    // Preserve fractional schedule timestamps and numeric conditions at full precision.
    if (value.isNumber()) {
        file << std::setprecision(std::numeric_limits<double>::max_digits10) << value.nval;
    } else if (value.isArray()) {
        file << '[';
        bool first = true;
        for (const auto& item : value.aval) {
            if (!first) file << ',';
            first = false;
            writeNotifyJson(file, item);
        }
        file << ']';
    } else if (value.isObject()) {
        file << '{';
        bool first = true;
        for (const auto& [key, item] : value.oval) {
            if (!first) file << ',';
            first = false;
            file << Json::escape(key) << ':';
            writeNotifyJson(file, item);
        }
        file << '}';
    } else {
        file << value.dump(-1);
    }
}

bool decodeNotifyTask(const Json& obj, NotifyMeTask& task) {
    if (!obj.isObject() || !obj.get("url").isString() || !obj.get("prompt").isString()) return false;
    task.id = obj.get("id").asString();
    task.url = obj.get("url").asString();
    task.prompt = obj.get("prompt").asString();
    task.active = obj.get("active").asBool(true);
    task.createdAt = obj.get("createdAt").asDouble();
    if (task.url.empty() || !std::isfinite(task.createdAt)) return false;
    if (!obj.has("schedule")) {
        if (task.id.empty()) task.id = storeUUID();
        return true; // Previous C++ format had only the above five fields.
    }

    const auto& schedule = obj.get("schedule");
    if (!schedule.isObject() || !notifyInteger(schedule, "interval", task.schedule.interval) ||
        !notifyInteger(schedule, "hour", task.schedule.hour) ||
        !notifyInteger(schedule, "minute", task.schedule.minute)) return false;
    auto frequency = toLower(schedule.get("unit").asString());
    bool foundFrequency = false;
    for (int i = 0; i < int(std::size(notifyFrequencies)); ++i) {
        if (frequency == toLower(notifyFrequencies[i])) {
            task.schedule.unit = static_cast<NotifyFrequency>(i);
            foundFrequency = true;
            break;
        }
    }
    if (!foundFrequency) return false;
    if (!schedule.get("onceAt").isNull()) {
        double once = 0;
        if (!notifyDate(schedule, "onceAt", once)) return false;
        task.schedule.onceAt = once;
    }
    if (!notifyDate(obj, "scheduleStart", task.scheduleStart) ||
        !notifyDate(obj, "nextCheck", task.nextCheck) ||
        !obj.get("summary").isString() || !obj.get("previousDigest").isString() ||
        !obj.get("wasMatching").isBool() || task.id.empty()) return false;
    if (!obj.has("createdAt")) task.createdAt = task.scheduleStart;
    task.summary = obj.get("summary").asString();
    task.previousDigest = obj.get("previousDigest").asString();
    task.wasMatching = obj.get("wasMatching").asBool();

    const auto& target = obj.get("target");
    if (!target.isNull()) {
        if (!target.isObject() || !target.get("selector").isString() ||
            !target.get("tag").isString() || !target.get("context").isString()) return false;
        task.target = NotifyTarget{target.get("selector").asString(), target.get("tag").asString(), target.get("context").asString()};
    }
    const auto& condition = obj.get("condition");
    if (!condition.isNull()) {
        if (!condition.isObject()) return false;
        NotifyCondition rule;
        const auto operation = condition.get("operation").asString();
        bool found = false;
        for (int i = 0; i < int(std::size(notifyOperations)); ++i) {
            if (operation == notifyOperations[i]) {
                rule.operation = static_cast<NotifyOperation>(i);
                found = true;
                break;
            }
        }
        if (!found) return false;
        if (!condition.get("text").isNull()) {
            if (!condition.get("text").isString()) return false;
            rule.text = condition.get("text").asString();
        }
        if (!condition.get("number").isNull()) {
            double number = 0;
            if (!notifyNumber(condition, "number", number)) return false;
            rule.number = number;
        }
        task.condition = rule;
    }

    const auto& destination = obj.get("aiDestination");
    if (!destination.isNull()) {
        if (!destination.isObject() || !destination.get("provider").isString() ||
            !destination.get("endpoint").isString()) return false;
        task.aiDestination = NotifyAIDestination{destination.get("provider").asString(), destination.get("endpoint").asString()};
    }
    const auto& evidence = obj.get("priorEvidence");
    if (!evidence.isNull()) {
        if (!evidence.isArray()) return false;
        task.priorEvidence.emplace();
        for (const auto& item : evidence.aval) {
            if (!item.isString()) return false;
            task.priorEvidence->push_back(item.asString());
        }
    }
    if (!obj.get("pendingNotice").isNull()) {
        if (!obj.get("pendingNotice").isString()) return false;
        task.pendingNotice = obj.get("pendingNotice").asString();
    }
    return task.isValid();
}

std::string notifyNotMetMessage(const NotifyMeTask& task, double now) {
    if (now < 0) now = nowUnix();
    const std::time_t time = static_cast<std::time_t>(now);
    std::tm local{};
#ifdef _WIN32
    localtime_s(&local, &time);
#else
    localtime_r(&time, &local);
#endif
    char label[8] = {};
    std::strftime(label, sizeof(label), "%H:%M", &local);
    return "Checked at " + std::string(label) + " — not met: " + task.summary;
}

// Keep checks for a minute on the displayed clock near the start of the
// minute, even if the alert was created just before the clock rolled over.
bool checkOnMinute(const NotifyMeTask& task) {
    return !task.schedule.isOneOff() && task.schedule.unit == NotifyFrequency::minutes &&
           task.schedule.interval == 1 && task.condition && task.condition->isMinuteClock();
}

double nextNotifyCheck(const NotifyMeTask& task, double now) {
    if (checkOnMinute(task)) return (std::floor(now / 60) + 1) * 60;
    return task.schedule.nextCheck(now, task.scheduleStart);
}

std::vector<std::string> notifyQuery(const std::string& url, bool googleSearch) {
    // Search result links carry per-visit and viewport metadata. Keep the
    // actual query, result mode, filters, pagination and unknown parameters.
    static const std::unordered_set<std::string> googleMetadata = {
        "client", "channel", "sca_esv", "sxsrf", "source", "sourceid", "ei", "sei", "iflsig",
        "uact", "oq", "gs_lp", "gs_lcp", "gs_lcrp", "sclient", "fbs", "ved", "ictx", "biw", "bih", "dpr"
    };
    auto params = usageParams(url);
    std::erase_if(params, [googleSearch](const auto& part) {
        auto name = decodeUsageParam(part.substr(0, part.find('=')));
        return name.starts_with("utm_") || name == "gclid" || name == "fbclid" || name == "msclkid" ||
               (googleSearch && googleMetadata.contains(name));
    });
    for (auto& part : params)
        if (googleSearch && part.starts_with("q=")) part = "q=" + decodeUsageParam(part.substr(2));
    std::stable_sort(params.begin(), params.end(), [](std::string_view a, std::string_view b) {
        return a.substr(0, a.find('=')) < b.substr(0, b.find('='));
    });
    return params;
}

} // namespace

bool sameNotifyPage(const std::string& a, const std::string& b) {
    if (a == b) return true;
    auto base = [](const std::string& url) {
        auto path = std::string_view(url).substr(0, url.find_first_of("?#"));
        if (path.ends_with('/')) path.remove_suffix(1);
        return path;
    };
    auto fragment = [](const std::string& url) {
        return std::string_view(url).substr(std::min(url.size(), url.find('#')));
    };
    if (base(a) != base(b) || fragment(a) != fragment(b)) return false;
    const bool googleSearch = BrowserSettingsStore::normalizeHost(a) == "google.com" && base(a).ends_with("/search");
    return notifyQuery(a, googleSearch) == notifyQuery(b, googleSearch);
}

bool NotifyMeTask::isValid() const {
    if (!notifyFrequencyValid(schedule.unit) || !schedule.isValid() || !isNotifyPageURL(url) ||
        !std::isfinite(scheduleStart) || !std::isfinite(nextCheck)) return false;
    if (pendingNotice && !schedule.isOneOff()) return false;
    if (aiDestination) return notifyProviderValid(aiDestination->provider) && !target && !condition && priorEvidence.has_value();
    return target && condition && notifyOperationValid(condition->operation) && condition->isValid() &&
           (!condition->number || std::isfinite(*condition->number));
}

bool NotifyMeTask::sameConfiguration(const NotifyMeTask& other) const {
    // Only user edits invalidate an open editor. A scheduled check can advance
    // the cadence and replace its evidence while the sheet is on screen.
    return id == other.id && sameNotifyPage(url, other.url) && active == other.active &&
           prompt == other.prompt && summary == other.summary && target == other.target &&
           condition == other.condition && schedule == other.schedule && aiDestination == other.aiDestination;
}

std::optional<NotifyCheckResult> NotifyMeTask::evaluation(const NotifySample& sample) const {
    if (!condition || !target || !isValid()) return std::nullopt;
    auto result = evaluateNotify(*condition, sample, previousDigest, wasMatching, schedule.isOneOff());
    if (!result) return std::nullopt;
    return NotifyCheckResult{result->notify, result->matching, sample.digest(), {}};
}

NotifyMeStore::NotifyMeStore() {
    filePath_ = BrowserSettingsStore::appSupportDir() + "/NotifyMe.json";
    load();
}

bool NotifyMeStore::load() {
    cancelCheck();
    ++revision_;
    std::error_code ec;
    if (!std::filesystem::exists(filePath_, ec) && !ec) {
        tasks_.clear();
        legacyDuplicates_.clear();
        storageError_ = false;
        return false;
    }
    std::string bytes;
    if (!Json::readFile(filePath_, bytes)) { storageError_ = true; return false; }
    Json root;
    Json::Parser parser{bytes, 0};
    if (!parser.parseValue(root, 0) || !root.isArray()) {
        storageError_ = true;
        return false;
    }
    parser.skipWs();
    if (parser.i != bytes.size()) { storageError_ = true; return false; }
    std::set<std::string> seen;
    std::vector<NotifyMeTask> loaded;
    std::vector<std::pair<size_t, NotifyMeTask>> duplicates;
    for (const auto& item : root.aval) {
        NotifyMeTask task;
        if (!decodeNotifyTask(item, task) || !seen.insert(task.id).second) {
            storageError_ = true;
            return false;
        }
        // Earlier builds read "12:13 or above" as a numeric threshold of 13.
        // Discard the unrelated numeric selector and reselect a clock at check time.
        if (task.condition && task.condition->number && !task.pendingNotice && !task.aiDestination &&
            task.prompt.find(':') != std::string::npos) {
            if (auto plan = NotifyPlan::make(task.prompt, {}); plan && plan->condition.isClockThreshold() &&
                plan->condition.isValid()) {
                task.condition = plan->condition;
                task.summary = plan->summary;
                task.target = NotifyPlan::pageTarget;
                task.wasMatching = false;
                task.previousDigest.clear();
            }
        }
        // Bring older alerts anchored at the second of creation onto the same cadence.
        if (checkOnMinute(task)) task.nextCheck = std::floor(task.nextCheck / 60) * 60;
        // The page menu historically opened the first alert. Prefer a working
        // reminder to an older draft and never schedule hidden duplicates.
        auto first = std::find_if(loaded.begin(), loaded.end(), [&](const auto& row) {
            return sameNotifyPage(row.url, task.url);
        });
        if (first == loaded.end()) {
            loaded.push_back(std::move(task));
        } else {
            if ((!first->active || !first->isValid()) && task.active && task.isValid())
                std::swap(*first, task);
            task.active = false;
            duplicates.emplace_back(size_t(first - loaded.begin()), std::move(task));
        }
    }
    legacyDuplicates_.clear();
    for (auto& [index, extra] : duplicates)
        legacyDuplicates_[loaded[index].id].push_back(std::move(extra));
    tasks_ = std::move(loaded);
    storageError_ = false;
    return true;
}

bool NotifyMeStore::persist(const std::vector<NotifyMeTask>& tasks) const {
    if (storageError_) return false;
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path destination(filePath_);
    fs::create_directories(destination.parent_path(), ec);
    if (ec) return false;
    Json arr = Json::array();
    for (const auto& task : tasks) {
        arr.push(encodeNotifyTask(task));
        if (auto it = legacyDuplicates_.find(task.id); it != legacyDuplicates_.end())
            for (const auto& extra : it->second) arr.push(encodeNotifyTask(extra));
    }
    auto temporary = destination;
    temporary += ".tmp-" + storeUUID();
    std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
    file.imbue(std::locale::classic());
    writeNotifyJson(file, arr);
    file << '\n';
    file.close();
    if (!file) {
        fs::remove(temporary, ec);
        return false;
    }
#ifdef _WIN32
    const bool success = MoveFileExW(temporary.c_str(), destination.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
    fs::rename(temporary, destination, ec);
    const bool success = !ec;
#endif
    if (!success) fs::remove(temporary, ec);
    return success;
}

bool NotifyMeStore::save() const {
    return persist(tasks_);
}

const NotifyMeTask* NotifyMeStore::taskForURL(const std::string& url) const {
    if (!isNotifyPageURL(url)) return nullptr;
    for (const auto& task : tasks_) if (sameNotifyPage(task.url, url)) return &task;
    return nullptr;
}

void NotifyMeStore::addTask(const std::string& url, const std::string& prompt) {
    if (!isNotifyPageURL(url) || taskForURL(url)) return;
    NotifyMeTask task;
    task.id = storeUUID();
    task.url = url;
    task.prompt = prompt;
    task.createdAt = nowUnix();
    auto updated = tasks_;
    updated.push_back(std::move(task));
    if (!persist(updated)) return;
    tasks_ = std::move(updated);
    ++revision_;
}

std::optional<NotifyMeTask> NotifyMeStore::saveTask(NotifyMeTask task, double now) {
    if (!std::isfinite(now)) return std::nullopt;
    auto updated = tasks_;
    auto current = std::find_if(updated.begin(), updated.end(), [&](const auto& entry) { return entry.id == task.id; });
    const bool editing = !task.id.empty();
    // Another window can save while this one is analyzing a new alert.
    if (editing ? current == updated.end() || !sameNotifyPage(current->url, task.url)
                : taskForURL(task.url) != nullptr) return std::nullopt;

    const bool samePrompt = editing && current->isValid() && current->prompt == task.prompt;
    const bool sameSchedule = editing && current->isValid() && current->schedule == task.schedule;
    if (task.schedule.onceAt && *task.schedule.onceAt <= now + 30 && !sameSchedule) return std::nullopt;
    // A different method can produce a different rule for an unchanged prompt.
    if (samePrompt && task.condition == current->condition && task.target == current->target &&
        task.aiDestination == current->aiDestination) {
        task.previousDigest = current->previousDigest;
        task.wasMatching = current->wasMatching;
        task.priorEvidence = current->priorEvidence;
    }
    task.pendingNotice.reset();
    task.createdAt = editing ? current->createdAt : now;
    task.scheduleStart = sameSchedule ? current->scheduleStart : now;
    task.nextCheck = sameSchedule && checkOnMinute(task) == checkOnMinute(*current)
        ? current->nextCheck : nextNotifyCheck(task, now);
    if (!task.isValid()) return std::nullopt;
    if (editing) {
        *current = task;
    } else {
        task.id = storeUUID();
        updated.push_back(task);
    }
    if (!persist(updated)) return std::nullopt;
    tasks_ = std::move(updated);
    ++revision_;
    if (inFlight_ && inFlight_->task.id == task.id) cancelCheck();
    return task;
}

bool NotifyMeStore::removeTask(std::string id) {
    auto updated = tasks_;
    if (!std::erase_if(updated, [&](const NotifyMeTask& task) { return task.id == id; })) return false;
    if (!persist(updated)) return false;
    legacyDuplicates_.erase(id);
    tasks_ = std::move(updated);
    ++revision_;
    if (inFlight_ && inFlight_->task.id == id) cancelCheck();
    return true;
}

std::optional<NotifyMeTask> NotifyMeStore::nextDue(double now) const {
    const NotifyMeTask* earliest = nullptr;
    if (!std::isfinite(now) || storageError_) return std::nullopt;
    for (const auto& task : tasks_) {
        if (!task.active || !task.isValid() || task.nextCheck > now) continue;
        if (!earliest || task.nextCheck < earliest->nextCheck) earliest = &task;
    }
    return earliest ? std::optional<NotifyMeTask>(*earliest) : std::nullopt;
}

std::optional<NotifyRun> NotifyMeStore::beginDueCheck(double now) {
    if (inFlight_) return std::nullopt;
    auto task = nextDue(now);
    if (!task) return std::nullopt;
    inFlight_ = NotifyRun{*task, nextToken_++};
    return inFlight_;
}

bool NotifyMeStore::isCurrent(const NotifyRun& run) const {
    return inFlight_ && inFlight_->token == run.token && inFlight_->task.id == run.task.id;
}

std::optional<NotifyCheckResult> NotifyMeStore::evaluate(const NotifyRun& run, const NotifySample& sample) const {
    if (!isCurrent(run) || inFlight_->task.pendingNotice) return std::nullopt;
    return inFlight_->task.evaluation(sample);
}

std::optional<std::string> NotifyMeStore::noticeFor(const NotifyRun& run, const std::optional<NotifyCheckResult>& result,
                                                   double now) const {
    if (!isCurrent(run)) return {};
    const auto& task = inFlight_->task;
    if (task.pendingNotice) return task.pendingNotice;
    if (!result) return {};
    if (result->notify) return task.summary;
    if (task.schedule.isOneOff()) return notifyNotMetMessage(task, now);
    return {};
}

bool NotifyMeStore::finishCheck(const NotifyRun& run, const std::optional<NotifyCheckResult>& result,
                                bool deliverySucceeded, double now) {
    if (!isCurrent(run) || !std::isfinite(now)) return false;
    const auto task = inFlight_->task;
    auto all = tasks_;
    auto index = std::find_if(all.begin(), all.end(), [&](const auto& entry) { return entry.id == task.id; });
    if (index == all.end()) { cancelCheck(); return false; }
    auto& updated = *index;
    const bool expired = task.schedule.onceAt && now > *task.schedule.onceAt + 6 * 3600;
    if (task.pendingNotice) {
        if (deliverySucceeded || expired || !task.schedule.isOneOff()) all.erase(index);
        else updated.nextCheck = now + 60;
    } else {
        bool delivered = false;
        if (result) {
            const auto notice = noticeFor(run, result, now);
            delivered = !notice || deliverySucceeded;
            if (!delivered && task.schedule.isOneOff()) updated.pendingNotice = notice;
            if (delivered) {
                updated.wasMatching = result->matching;
                if (result->digest) updated.previousDigest = *result->digest;
                if (result->evidence) updated.priorEvidence = *result->evidence;
            }
        }
        if (task.schedule.isOneOff()) {
            if ((result && delivered) || expired) all.erase(index);
            else updated.nextCheck = now + (result ? 60 : 300);
        } else {
            updated.nextCheck = nextNotifyCheck(task, now);
        }
    }
    const bool saved = persist(all);
    if (all.size() < tasks_.size()) legacyDuplicates_.erase(task.id);
    // Match the service: retain completed run state in memory even if storage fails,
    // so a failed write cannot immediately repeat a delivered notification.
    tasks_ = std::move(all);
    ++revision_;
    cancelCheck();
    return saved;
}

void NotifyMeStore::cancelCheck() {
    inFlight_.reset();
}

TabGroupStore::TabGroupStore(const std::string& storageDir) {
    const std::string dir = storageDir.empty() ? BrowserSettingsStore::appSupportDir() : storageDir;
    filePath_ = dir + "/tab-groups-cpp.json";
    load();
    if (groups_.empty()) {
        groups_.push_back({"default", "Default", {}, 0});
        activeIndex_ = 0;
    }
}

std::string HistoryPreviewKeys::newKey() { return storeUUID(); }

void HistoryPreviewKeys::read(const Json& tab, size_t backCount, size_t forwardCount) {
    auto readKeys = [&](const char* name, size_t count, auto& keys) {
        keys.clear();
        const auto& items = tab.get(name).aval;
        if (count > 50 || items.size() != count) return;
        for (const auto& item : items)
            keys.push_back(item.sval.size() == 36 ? item.sval : std::string{});
    };
    readKeys("backPreviews", backCount, back);
    readKeys("forwardPreviews", forwardCount, forward);
}

void HistoryPreviewKeys::write(Json& tab, size_t backCount, size_t forwardCount) const {
    auto writeKeys = [&](const char* name, size_t count, const auto& keys) {
        if (keys.size() != count || std::none_of(keys.begin(), keys.end(), [](const auto& k) { return !k.empty(); })) return;
        Json items = Json::array();
        for (const auto& key : keys) items.push(Json(key));
        tab[name] = std::move(items);
    };
    writeKeys("backPreviews", backCount, back);
    writeKeys("forwardPreviews", forwardCount, forward);
}

bool TabGroupStore::load() {
    Json root;
    if (!Json::loadFile(filePath_, root) || !root.isObject()) return false;
    groups_.clear();
    if (root.has("activeIndex")) activeIndex_ = root["activeIndex"].asInt(0);
    if (root.has("groups") && root["groups"].isArray()) {
        std::set<std::string> ids;
        for (auto& g : root["groups"].aval) {
            if (!g.isObject()) continue;
            TabGroupRecord rec;
            rec.id = g.has("id") ? g["id"].asString() : "";
            // The old size-and-second IDs could repeat after a quick delete/create.
            if (!rec.id.empty() && !ids.insert(rec.id).second) rec.id = "grp-" + storeUUID();
            rec.name = g.has("name") ? g["name"].asString("Group") : "Group";
            rec.selectedIdx = g.has("selectedIdx") ? g["selectedIdx"].asInt(0) : 0;
            if (g.has("tabs") && g["tabs"].isArray()) {
                auto readHistoryUrls = [](Json& obj, const char* primaryKey, const char* fallbackKey) {
                    std::vector<std::string> urls;
                    const Json* arr = nullptr;
                    if (obj.has(primaryKey) && obj[primaryKey].isArray()) arr = &obj[primaryKey];
                    else if (obj.has(fallbackKey) && obj[fallbackKey].isArray()) arr = &obj[fallbackKey];
                    if (!arr) return urls;
                    for (const auto& item : arr->aval) {
                        std::string u = item.asString("");
                        if (u.empty() || u == "about:blank") continue;
                        urls.push_back(std::move(u));
                    }
                    if (urls.size() > 50) urls.erase(urls.begin(), urls.end() - 50);
                    return urls;
                };
                for (auto& t : g["tabs"].aval) {
                    if (!t.isObject()) continue;
                    TabGroupTab tt;
                    tt.title = t.has("title") ? t["title"].asString("Start Page") : "Start Page";
                    tt.url = t.has("url") ? t["url"].asString("") : "";
                    tt.pinned = t.has("pinned") ? t["pinned"].asBool(false) : false;
                    tt.backUrls = readHistoryUrls(t, "backURLs", "backUrls");
                    tt.forwardUrls = readHistoryUrls(t, "forwardURLs", "forwardUrls");
                    tt.previews.read(t, tt.backUrls.size(), tt.forwardUrls.size());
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
    auto writeHistoryUrls = [](const std::vector<std::string>& urls) {
        std::vector<std::string> filtered;
        filtered.reserve(urls.size());
        for (const auto& u : urls) {
            if (u.empty() || u == "about:blank") continue;
            filtered.push_back(u);
        }
        const size_t start = filtered.size() > 50 ? filtered.size() - 50 : 0;
        Json arr = Json::array();
        for (size_t i = start; i < filtered.size(); ++i) arr.push(filtered[i]);
        return arr;
    };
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
            Json backArr = writeHistoryUrls(t.backUrls);
            Json fwdArr = writeHistoryUrls(t.forwardUrls);
            t.previews.write(to, backArr.aval.size(), fwdArr.aval.size());
            if (!backArr.aval.empty()) to["backURLs"] = std::move(backArr);
            if (!fwdArr.aval.empty()) to["forwardURLs"] = std::move(fwdArr);
            tarr.push(std::move(to));
        }
        go["tabs"] = std::move(tarr);
        arr.push(std::move(go));
    }
    root["groups"] = std::move(arr);
    return saveStoreJson(filePath_, root);
}

int TabGroupStore::indexForId(const std::string& id) const {
    auto it = std::find_if(groups_.begin(), groups_.end(), [&](const auto& group) { return group.id == id; });
    return it == groups_.end() ? -1 : int(it - groups_.begin());
}

bool TabGroupStore::setActiveIndex(int idx) {
    if (idx < 0 || idx >= int(groups_.size())) return false;
    if (activeIndex_ == idx) return true;
    std::swap(activeIndex_, idx);
    if (save()) return true;
    activeIndex_ = idx;
    return false;
}

int TabGroupStore::createGroup(const std::string& name, const std::vector<TabGroupTab>& initialTabs, int selectedIdx) {
    TabGroupRecord rec;
    rec.id = "grp-" + storeUUID();
    rec.name = name.empty() ? "Untitled Group" : name;
    rec.tabs = initialTabs;
    rec.selectedIdx = std::clamp(selectedIdx, 0, std::max(0, int(initialTabs.size()) - 1));
    groups_.push_back(std::move(rec));
    if (!save()) {
        groups_.pop_back();
        return -1;
    }
    return (int)groups_.size() - 1;
}

bool TabGroupStore::updateGroupTabs(int idx, std::vector<TabGroupTab> tabs, int selectedIdx) {
    if (idx < 0 || idx >= int(groups_.size())) return false;
    auto& group = groups_[idx];
    group.tabs.swap(tabs);
    std::swap(group.selectedIdx, selectedIdx);
    if (save()) return true;
    group.tabs.swap(tabs);
    group.selectedIdx = selectedIdx;
    return false;
}

bool TabGroupStore::removeGroup(int idx) {
    if (idx <= 0 || idx >= (int)groups_.size() || groups_.size() <= 1) return false;
    const int previous = activeIndex_;
    auto removed = std::move(groups_[idx]);
    if (idx < activeIndex_) --activeIndex_;
    else if (idx == activeIndex_) activeIndex_ = 0;
    groups_.erase(groups_.begin() + idx);
    if (save()) return true;
    groups_.insert(groups_.begin() + idx, std::move(removed));
    activeIndex_ = previous;
    return false;
}

DownloadsStore::DownloadsStore() {
    filePath_ = BrowserSettingsStore::appSupportDir() + "/downloads-cpp.json";
    load();
}

bool DownloadsStore::load() {
    Json root;
    if (!Json::loadFile(filePath_, root) || !root.isArray()) return false;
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
    return saveStoreJson(filePath_, arr);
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
