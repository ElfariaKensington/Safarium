#include "privacy_engine.hpp"
#include "browser_settings.hpp"
#include <algorithm>
#include <chrono>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <random>
#include <thread>
#include <sqlite3.h>
#include "SXPrivacyEngine.h"

namespace safarium {

// A shell-created tab would otherwise look like a direct hotlink. Reddit
// sends those visitors back to the discussion instead of serving the image.
// Only disclose the origin to Reddit's separate preview hosts.
std::string mediaLinkReferrer(const std::string& source, const std::string& destination) {
    const auto origin = sx::privacy::ExtractOriginFromURL(source);
    if (origin.empty() || !source.starts_with(origin)) return {};
    if ((origin == "https://www.reddit.com/" || origin == "https://reddit.com/" ||
         origin == "https://old.reddit.com/") &&
        (destination.starts_with("https://preview.redd.it/") ||
         destination.starts_with("https://cf.preview.redd.it/") ||
         destination.starts_with("https://i.redd.it/"))) return origin;
    if ((origin.starts_with("https://") || origin.starts_with("http://")) &&
        destination.starts_with(origin + "media?url=")) return origin;
    return {};
}


static double nowUnixSec() {
    using namespace std::chrono;
    return duration<double>(system_clock::now().time_since_epoch()).count();
}

static std::string makeUUID() {
    static thread_local std::mt19937_64 rng{std::random_device{}()};
    uint64_t a = rng(), b = rng();
    char buf[40];
    std::snprintf(buf, sizeof(buf), "%08X-%04X-%04X-%04X-%012llX",
                  (unsigned)(a >> 32), (unsigned)((a >> 16) & 0xFFFF),
                  (unsigned)((a & 0x0FFF) | 0x4000), (unsigned)(((b >> 48) & 0x3FFF) | 0x8000),
                  (unsigned long long)(b & 0xFFFFFFFFFFFFULL));
    return buf;
}

namespace {
const std::map<std::string, std::string> categoryNames = {
    {"advertising","Advertising"}, {"analytics","Analytics"}, {"social","Social"},
    {"fingerprinting","Fingerprinting"}, {"cryptomining","Cryptomining"}, {"sessionReplay","Session Replay"},
    {"dataBroker","Data Broker"}, {"emailTracking","Email Tracking"}, {"cookie","Cookie"},
    {"linkTracking","Link Tracking"}, {"httpsUpgrade","HTTPS Upgrade"}, {"bounceTracking","Bounce Tracking"},
    {"other","Other"}
};

std::string lowercase(std::string value) {
    for (char& ch : value) ch = char(std::tolower((unsigned char)ch));
    return value;
}

std::string fallbackOwnerFromHost(std::string_view host) {
    std::string reg = sx::privacy::RegistrableDomain(host);
    if (reg.empty()) reg = std::string(host);
    std::string label = reg.substr(0, reg.find('.'));
    if (!label.empty())
        label.front() = char(std::toupper((unsigned char)label.front()));
    return label;
}

void finishTracker(TrackerDetails& tracker) {
    if (tracker.owner.empty()) {
        auto match = sx::privacy::SXPrivacyEngine::Shared().ClassifyTrackerHost(tracker.host, 1, true);
        tracker.owner = match.matched ? match.owner_name : fallbackOwnerFromHost(tracker.host);
    }
    // PrivacyReportStore.primaryCategory prefers specific categories and then raw name on ties.
    std::pair<int,bool> best{};
    for (const auto& [name,count] : tracker.categories) {
        std::pair<int,bool> rank{count, name != "cookie" && name != "other"};
        if (rank > best) { tracker.category = categoryNames.at(name); best = rank; }
    }
    tracker.categories.clear();
}
}

std::string PrivacyEngine::sanitizeStoredHost(std::string_view raw, bool requireWebSchemeIfUrl) {
    while (!raw.empty() && std::isspace((unsigned char)raw.front())) raw.remove_prefix(1);
    while (!raw.empty() && std::isspace((unsigned char)raw.back())) raw.remove_suffix(1);
    if (raw.empty()) return {};

    if (raw.size() > 5 && lowercase(std::string(raw.substr(0, 5))) == "blob:") {
        return sanitizeStoredHost(raw.substr(5), requireWebSchemeIfUrl);
    }
    if (raw.find("://") != std::string_view::npos) {
        std::string scheme = sx::privacy::ExtractSchemeFromURL(raw);
        if (requireWebSchemeIfUrl && scheme != "http" && scheme != "https") return {};
        std::string host = sx::privacy::NormalizeHost(sx::privacy::ExtractHostFromURL(raw));
        for (unsigned char ch : host)
            if (ch <= 0x20 || ch == '/' || ch == '\\' || ch == '?' || ch == '#') return {};
        return host;
    }
    if (raw.front() == '[') {
        std::string wrapped = "http://" + std::string(raw);
        return sx::privacy::NormalizeHost(sx::privacy::ExtractHostFromURL(wrapped));
    }
    const size_t slash = raw.find_first_of("/?#");
    const size_t colon = raw.find(':');
    if (colon != std::string_view::npos && (slash == std::string_view::npos || colon < slash)) {
        std::string_view after = raw.substr(colon + 1, (slash == std::string_view::npos ? raw.size() : slash) - (colon + 1));
        bool allDigits = !after.empty() && std::all_of(after.begin(), after.end(), [](unsigned char c) { return std::isdigit(c) != 0; });
        if (!allDigits) {
            // Non-numeric token after ':' before '/' is a non-hierarchical URI scheme (about:blank, safarium:start, data:, javascript:).
            return {};
        }
        raw = raw.substr(0, colon);
    } else if (slash != std::string_view::npos) {
        raw = raw.substr(0, slash);
    }
    if (const size_t at = raw.rfind('@'); at != std::string_view::npos) {
        raw.remove_prefix(at + 1);
    }
    std::string host = sx::privacy::NormalizeHost(raw);
    for (unsigned char ch : host)
        if (ch <= 0x20 || ch == '/' || ch == '\\' || ch == '?' || ch == '#' || ch == ':') return {};
    return host;
}

void PrivacyEngine::pruneExpired() {
    if (state_->dbPath.empty()) return;
    sqlite3* db = nullptr;
    if (sqlite3_open(state_->dbPath.c_str(), &db) != SQLITE_OK) {
        if (db) sqlite3_close(db);
        return;
    }
    sqlite3_busy_timeout(db, 1000);
    const double cutoff = nowUnixSec() - 30.0 * 86400.0;
    for (auto sql : {"DELETE FROM privacy_events WHERE timestamp < ?",
                     "DELETE FROM page_visits WHERE timestamp < ?"}) {
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) == SQLITE_OK) {
            sqlite3_bind_double(st, 1, cutoff);
            sqlite3_step(st);
            sqlite3_finalize(st);
        }
    }
    sqlite3_close(db);
}

void PrivacyEngine::load() {
    std::lock_guard lock(state_->databaseMu);
    state_->lastVisitedHost.clear();
    std::filesystem::create_directories(BrowserSettings::appSupportDir());
    state_->dbPath = BrowserSettings::appSupportDir() + "/privacy-report.sqlite";
    sqlite3* db = nullptr;
    if (sqlite3_open(state_->dbPath.c_str(), &db) == SQLITE_OK) {
        sqlite3_busy_timeout(db, 1000);
        const char* initSql =
            "CREATE TABLE IF NOT EXISTS privacy_events ("
            "  id TEXT PRIMARY KEY, event_type TEXT NOT NULL, page_host TEXT NOT NULL,"
            "  tracker_host TEXT NOT NULL, entity_domain TEXT NOT NULL, owner_name TEXT NOT NULL,"
            "  category TEXT NOT NULL, detail TEXT NOT NULL, count INTEGER NOT NULL, timestamp REAL NOT NULL);"
            "CREATE INDEX IF NOT EXISTS idx_privacy_events_ts ON privacy_events(timestamp);"
            "CREATE INDEX IF NOT EXISTS idx_privacy_events_host ON privacy_events(page_host);"
            "CREATE TABLE IF NOT EXISTS page_visits ("
            "  id INTEGER PRIMARY KEY AUTOINCREMENT, page_host TEXT NOT NULL, timestamp REAL NOT NULL);"
            "CREATE INDEX IF NOT EXISTS idx_page_visits_ts ON page_visits(timestamp);";
        sqlite3_exec(db, initSql, nullptr, nullptr, nullptr);
        sqlite3_close(db);
    }
    pruneExpired();
    state_->refreshLocked();
}

std::vector<size_t> PrivacySummary::filtered(bool trackers, std::string query) const {
    const auto& rows = trackers ? topTrackers : topWebsites;
    std::vector<size_t> result;
    query.erase(0, query.find_first_not_of(" \r\t\n"));
    if (!query.empty()) query.erase(query.find_last_not_of(" \r\t\n") + 1);
    query = lowercase(query);
    auto contains = [&](const std::string& text) { return lowercase(text).find(query) != std::string::npos; };
    auto matches = [&](const TrackerDetails& t) {
        return contains(t.host) || contains(t.owner) || std::any_of(t.domains.begin(), t.domains.end(), contains);
    };
    for (size_t i = 0; i < rows.size(); ++i) {
        const auto& row = rows[i];
        const auto& t = row.tracker;
        if (query.empty() || contains(row.host) ||
            (trackers ? matches(t) || contains(t.category) || std::any_of(t.websites.begin(), t.websites.end(), contains)
                      : std::any_of(row.trackers.begin(), row.trackers.end(), matches)))
            result.push_back(i);
    }
    return result;
}

std::shared_ptr<PrivacySummary> PrivacyEngine::computeSummary(const std::string& dbPath) {
    auto result = std::make_shared<PrivacySummary>();
    auto& s = *result;
    sqlite3* db = nullptr;
    if (sqlite3_open_v2(dbPath.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        if (db) sqlite3_close(db);
        return nullptr;
    }
    sqlite3_busy_timeout(db, 1000);
    // Read visits and events in one consistent snapshot. Keep the previous result on a busy/error return.
    const char* sql =
        "SELECT event_type,page_host,tracker_host,entity_domain,owner_name,category,MAX(1,count) "
        "FROM privacy_events WHERE timestamp >= strftime('%s','now','-30 days') + 0 "
        "AND event_type IN ('trackerBlocked','tracker_blocked','cookieBlocked','fingerprintBlocked',"
        "'bounceTrackerMitigated','trackingParamStripped','linkTrackingCleaned','httpsUpgraded','pageVisited') "
        "UNION ALL SELECT 'pageVisited',page_host,'','','','',1 FROM page_visits "
        "WHERE timestamp >= strftime('%s','now','-30 days') + 0";
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) { sqlite3_close(db); return nullptr; }
    std::set<std::string> visited;
    std::map<std::string,PrivacyHostSummary> websites;
    std::map<std::string,TrackerDetails> trackers;
    std::map<std::string,std::map<std::string,TrackerDetails>> bySite;
    std::map<std::string,int> categories;
    auto field = [&](int i) -> std::string {
        const auto* value = reinterpret_cast<const char*>(sqlite3_column_text(st, i));
        return value ? value : "";
    };
    int status;
    while ((status = sqlite3_step(st)) == SQLITE_ROW) {
        auto type = field(0), host = field(1);
        if (!host.empty()) visited.insert(host);
        if (type == "pageVisited") continue;
        int n = sqlite3_column_int(st, 6);
        auto* site = host.empty() ? nullptr : &websites[host];
        if (type == "httpsUpgraded") {
            s.httpsUpgrades += n;
            if (site) site->upgrades += n;
            continue;
        }
        if (type == "trackingParamStripped" || type == "linkTrackingCleaned") {
            s.linksCleaned += n;
            if (site) site->links += n;
            continue;
        }
        s.totalBlockedRequests += n;
        if (site) site->secondaryCount += n;
        if (type == "cookieBlocked") { s.cookiesBlocked += n; if (site) site->cookies += n; }
        if (type == "fingerprintBlocked") { s.fingerprintsBlocked += n; if (site) site->fingerprints += n; }
        if (type == "bounceTrackerMitigated") { s.bounceTrackersMitigated += n; if (site) site->bounces += n; }
        auto domain = field(2), entity = field(3), category = field(5);
        if (!categoryNames.count(category)) category = "other";
        categories[categoryNames.at(category)] += n;
        if (entity.empty() && !domain.empty()) entity = sx::privacy::RegistrableDomain(domain);
        if (entity.empty()) continue;
        auto update = [&](TrackerDetails& t) {
            t.host = entity;
            if (t.owner.empty()) t.owner = field(4);
            t.categories[category] += n;
            if (!domain.empty()) t.domains.insert(domain);
            t.blocked += n;
        };
        auto& tracker = trackers[entity];
        update(tracker);
        if (site) {
            tracker.websites.insert(host);
            update(bySite[host][entity]);
        }
    }
    sqlite3_finalize(st);
    sqlite3_close(db);
    if (status != SQLITE_DONE) return nullptr;
    s.categories.assign(categories.begin(),categories.end());
    std::sort(s.categories.begin(),s.categories.end(),[](const auto& a, const auto& b) {
        return a.second != b.second ? a.second > b.second : a.first < b.first;
    });
    for (auto& [host,site] : websites) {
        site.host = host;
        if (site.secondaryCount) ++s.websitesWithTrackers;
        for (auto& [_,tracker] : bySite[host]) {
            finishTracker(tracker);
            site.trackers.push_back(std::move(tracker));
        }
        std::sort(site.trackers.begin(),site.trackers.end(),[](const auto& a, const auto& b) {
            return a.blocked != b.blocked ? a.blocked > b.blocked : a.host < b.host;
        });
        site.count = int(site.trackers.size());
        s.topWebsites.push_back(std::move(site));
    }
    for (auto& [host,t] : trackers) {
        finishTracker(t);
        auto& row = s.topTrackers.emplace_back();
        row.host = host;
        row.count = int(t.websites.size());
        row.secondaryCount = t.blocked;
        row.tracker = std::move(t);
    }
    auto ranked = [](const auto& a, const auto& b) {
        if (a.count != b.count) return a.count > b.count;
        if (a.secondaryCount != b.secondaryCount) return a.secondaryCount > b.secondaryCount;
        return a.host < b.host;
    };
    std::sort(s.topTrackers.begin(), s.topTrackers.end(), ranked);
    std::sort(s.topWebsites.begin(), s.topWebsites.end(), ranked);
    s.trackersPrevented = int(trackers.size());
    s.websitesVisited = int(visited.size());
    if (s.websitesVisited) s.websitesPercent = int(std::round(100.0 * s.websitesWithTrackers / s.websitesVisited));
    if (!s.topTrackers.empty()) {
        s.mostContactedTracker = s.topTrackers.front().host;
        s.mostContactedWebsites = s.topTrackers.front().count;
    }
    return result;
}

void PrivacyEngine::SharedState::refreshLocked() {
    if (auto result = computeSummary(dbPath)) {
        std::lock_guard lock(mu);
        summary = std::move(result);
    }
}

void PrivacyEngine::refreshSummary() {
    std::lock_guard lock(state_->databaseMu);
    state_->refreshLocked();
}

void PrivacyEngine::refreshSummaryAsync() {
    bool expected = false;
    if (!state_->inFlight.compare_exchange_strong(expected, true)) return;
    std::thread([state = state_] {
        std::lock_guard lock(state->databaseMu);
        state->refreshLocked();
        state->inFlight.store(false);
    }).detach();
}

void PrivacyEngine::recordPageVisit(const std::string& host) {
    std::string h = sanitizeStoredHost(host, true);
    if (h.empty()) return;
    std::lock_guard lock(state_->databaseMu);
    if (state_->dbPath.empty() || h == state_->lastVisitedHost) return;
    state_->lastVisitedHost = h;
    sqlite3* db = nullptr;
    if (sqlite3_open(state_->dbPath.c_str(), &db) != SQLITE_OK) {
        if (db) sqlite3_close(db);
        return;
    }
    sqlite3_busy_timeout(db, 1000);
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db, "INSERT INTO page_visits (page_host, timestamp) VALUES (?, ?)", -1, &st, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, h.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_double(st, 2, nowUnixSec());
        sqlite3_step(st);
        sqlite3_finalize(st);
    }
    sqlite3_close(db);
    state_->refreshLocked();
}

void PrivacyEngine::recordEvent(const std::string& eventType, const std::string& pageHost,
                                const std::string& trackerHost, const std::string& category, const std::string& detail, int count) {
    std::string ph = sanitizeStoredHost(pageHost, true);
    std::string th = sanitizeStoredHost(trackerHost, false);
    if (ph.empty() && th.empty()) return;
    std::lock_guard lock(state_->databaseMu);
    if (state_->dbPath.empty()) return;
    sqlite3* db = nullptr;
    if (sqlite3_open(state_->dbPath.c_str(), &db) != SQLITE_OK) {
        if (db) sqlite3_close(db);
        return;
    }
    sqlite3_busy_timeout(db, 1000);
    sqlite3_stmt* st = nullptr;
    const char* sql =
        "INSERT INTO privacy_events (id, event_type, page_host, tracker_host, entity_domain, owner_name, category, detail, count, timestamp) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?)";
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) == SQLITE_OK) {
        std::string uuid = makeUUID();
        sqlite3_bind_text(st, 1, uuid.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 2, eventType.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 3, ph.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 4, th.c_str(), -1, SQLITE_TRANSIENT);
        auto match = sx::privacy::SXPrivacyEngine::Shared().ClassifyTrackerHost(th, 1, true);
        const auto entity = match.matched ? match.entity_domain : sx::privacy::RegistrableDomain(th);
        const std::string owner = match.matched ? match.owner_name : fallbackOwnerFromHost(entity);
        sqlite3_bind_text(st, 5, entity.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 6, owner.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 7, category.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 8, detail.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(st, 9, std::max(1, count));
        sqlite3_bind_double(st, 10, nowUnixSec());
        sqlite3_step(st);
        sqlite3_finalize(st);
    }
    sqlite3_close(db);
    state_->refreshLocked();
}

int PrivacyEngine::blockedCountForHost(const std::string& pageHost) const {
    std::string ph = sanitizeStoredHost(pageHost, true);
    std::lock_guard lock(state_->databaseMu);
    if (ph.empty() || state_->dbPath.empty()) return 0;
    sqlite3* db = nullptr;
    if (sqlite3_open(state_->dbPath.c_str(), &db) != SQLITE_OK) {
        if (db) sqlite3_close(db);
        return 0;
    }
    sqlite3_busy_timeout(db, 1000);
    int total = 0;
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT COALESCE(SUM(MAX(1, count)), 0) FROM privacy_events WHERE page_host = ? "
        "AND timestamp >= strftime('%s','now','-30 days') + 0 AND event_type IN "
        "('trackerBlocked','tracker_blocked','cookieBlocked','fingerprintBlocked','bounceTrackerMitigated')", -1, &st, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, ph.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(st) == SQLITE_ROW) total = sqlite3_column_int(st, 0);
        sqlite3_finalize(st);
    }
    sqlite3_close(db);
    return total;
}

void PrivacyEngine::clearReport(double cutoff) {
    std::lock_guard lock(state_->databaseMu);
    state_->lastVisitedHost.clear();
    if (state_->dbPath.empty()) return;
    sqlite3* db = nullptr;
    if (sqlite3_open(state_->dbPath.c_str(), &db) == SQLITE_OK) {
        sqlite3_busy_timeout(db, 1000);
        bool ok = sqlite3_exec(db, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) == SQLITE_OK;
        for (auto sql : {"DELETE FROM privacy_events WHERE timestamp >= ?",
                         "DELETE FROM page_visits WHERE timestamp >= ?"}) {
            sqlite3_stmt* statement = nullptr;
            ok = ok && sqlite3_prepare_v2(db, sql, -1, &statement, nullptr) == SQLITE_OK &&
                 sqlite3_bind_double(statement, 1, cutoff) == SQLITE_OK && sqlite3_step(statement) == SQLITE_DONE;
            sqlite3_finalize(statement);
        }
        sqlite3_exec(db, ok ? "COMMIT" : "ROLLBACK", nullptr, nullptr, nullptr);
        sqlite3_close(db);
    }
    state_->refreshLocked();
}

std::string PrivacyEngine::sanitizeURL(const std::string& rawUrl, bool httpsOnly, bool stripParams,
                                       bool recordEv, bool isPrivate, bool* upgraded, int* stripped) {
    if (upgraded) *upgraded = false;
    if (stripped) *stripped = 0;
    using namespace sx::privacy;
    auto& engine = SXPrivacyEngine::Shared();
    std::string url = rawUrl;
    const auto host = NormalizeHost(ExtractHostFromURL(url));
    auto baseSnap = engine.Snapshot();
    PolicySnapshot policy = baseSnap ? *baseSnap : PolicySnapshot{};
    policy.https_only_mode = httpsOnly;
    if (engine.ShouldUpgradeMainFrameToHTTPS(url, host, policy, isPrivate)) {
        url = UpgradeURLSchemeToHTTPS(url);
        if (upgraded) *upgraded = true;
        if (recordEv && !isPrivate) recordEvent("httpsUpgraded", host, "", "httpsUpgrade", "http->https");
    }
    if (stripParams && policy.IsSiteProtectionEnabled(host)) {
        auto result = engine.StripTrackingParamsFromURL(url);
        if (result.modified) {
            url = std::move(result.cleaned_url);
            if (stripped) *stripped = int(result.stripped_params.size());
            std::string detail;
            for (size_t i = 0; i < result.stripped_params.size(); ++i) {
                if (i > 0) detail.push_back(',');
                detail.append(result.stripped_params[i]);
            }
            if (recordEv && !isPrivate) recordEvent("trackingParamStripped", host, "", "linkTracking", detail,
                static_cast<int>(result.stripped_params.size()));
        }
    }
    return url;
}

std::string PrivacyEngine::classifyTrackerCategory(const std::string& host) {
    return sx::privacy::SXPrivacyEngine::Shared().ClassifyTrackerHost(host, 1, true).category;
}

} // namespace safarium
