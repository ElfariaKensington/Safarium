#include "privacy_engine.hpp"
#include "browser_settings.hpp"
#include <algorithm>
#include <chrono>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <random>
#include <sqlite3.h>
#include "SXPrivacyEngine.h"

namespace safarium {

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

void PrivacyEngine::load() {
    std::filesystem::create_directories(BrowserSettings::appSupportDir());
    dbPath_ = BrowserSettings::appSupportDir() + "/privacy-report.sqlite";
    sqlite3* db = nullptr;
    if (sqlite3_open(dbPath_.c_str(), &db) == SQLITE_OK) {
        const char* initSql =
            "CREATE TABLE IF NOT EXISTS privacy_events ("
            "  id TEXT PRIMARY KEY, event_type TEXT NOT NULL, page_host TEXT NOT NULL,"
            "  tracker_host TEXT NOT NULL, entity_domain TEXT NOT NULL, owner_name TEXT NOT NULL,"
            "  category TEXT NOT NULL, detail TEXT NOT NULL, count INTEGER NOT NULL, timestamp REAL NOT NULL);"
            "CREATE TABLE IF NOT EXISTS page_visits ("
            "  id INTEGER PRIMARY KEY AUTOINCREMENT, page_host TEXT NOT NULL, timestamp REAL NOT NULL);";
        sqlite3_exec(db, initSql, nullptr, nullptr, nullptr);
        sqlite3_close(db);
    }
    refreshSummary();
}

void PrivacyEngine::refreshSummary() {
    std::lock_guard lock(summaryMutex_);
    PrivacySummary s{};
    sqlite3* db = nullptr;
    if (sqlite3_open_v2(dbPath_.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        if (db) sqlite3_close(db);
        summary_ = s;
        return;
    }

    // Use the same event types and rolling window as PrivacyReportStore.swift.
    sqlite3_exec(db,
        "CREATE TEMP VIEW recent_events AS SELECT * FROM privacy_events "
        "WHERE timestamp >= strftime('%s','now','-30 days') + 0;"
        "CREATE TEMP VIEW blocked AS SELECT * FROM recent_events WHERE event_type IN "
        "('trackerBlocked','tracker_blocked','cookieBlocked','fingerprintBlocked','bounceTrackerMitigated');",
        nullptr, nullptr, nullptr);
    sqlite3_stmt* st = nullptr;
    auto queryInt = [&](const char* sql) -> int {
        int v = 0;
        if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) == SQLITE_OK) {
            if (sqlite3_step(st) == SQLITE_ROW) v = sqlite3_column_int(st, 0);
            sqlite3_finalize(st);
        }
        return v;
    };

    s.trackersPrevented   = queryInt("SELECT COALESCE(SUM(count), 0) FROM blocked");
    s.websitesWithTrackers= queryInt("SELECT COUNT(DISTINCT page_host) FROM blocked WHERE page_host != ''");
    s.websitesVisited = queryInt(
        "SELECT COUNT(*) FROM (SELECT page_host FROM page_visits WHERE timestamp >= strftime('%s','now','-30 days') + 0 "
        "UNION SELECT page_host FROM recent_events) WHERE page_host != ''");
    if (s.websitesVisited > 0) {
        s.websitesPercent = (int)std::round(100.0 * (double)s.websitesWithTrackers / (double)s.websitesVisited);
    }
    s.httpsUpgrades       = queryInt("SELECT COALESCE(SUM(count), 0) FROM recent_events WHERE event_type = 'httpsUpgraded'");
    s.linksCleaned        = queryInt("SELECT COALESCE(SUM(count), 0) FROM recent_events WHERE event_type IN ('trackingParamStripped','linkTrackingCleaned')");
    s.fingerprintsBlocked = queryInt("SELECT COALESCE(SUM(count), 0) FROM recent_events WHERE event_type = 'fingerprintBlocked'");

    // Top Trackers by distinct websites contacted
    const char* sqlTrackers =
        "SELECT entity_domain, COUNT(DISTINCT page_host) AS sites, COALESCE(SUM(count), 0) AS hits "
        "FROM blocked WHERE entity_domain != '' "
        "GROUP BY entity_domain ORDER BY sites DESC, hits DESC LIMIT 12";
    if (sqlite3_prepare_v2(db, sqlTrackers, -1, &st, nullptr) == SQLITE_OK) {
        while (sqlite3_step(st) == SQLITE_ROW) {
            const char* dom = reinterpret_cast<const char*>(sqlite3_column_text(st, 0));
            int sites = sqlite3_column_int(st, 1);
            int hits  = sqlite3_column_int(st, 2);
            if (dom && *dom) s.topTrackers.push_back({dom, sites, hits});
        }
        sqlite3_finalize(st);
    }
    if (!s.topTrackers.empty()) {
        s.mostContactedTracker = s.topTrackers[0].host;
        s.mostContactedWebsites = s.topTrackers[0].count;
    }

    // Top Websites by distinct trackers prevented
    const char* sqlSites =
        "SELECT page_host, COUNT(DISTINCT entity_domain) AS trackers, COALESCE(SUM(count), 0) AS hits "
        "FROM blocked WHERE page_host != '' "
        "GROUP BY page_host ORDER BY trackers DESC, hits DESC LIMIT 12";
    if (sqlite3_prepare_v2(db, sqlSites, -1, &st, nullptr) == SQLITE_OK) {
        while (sqlite3_step(st) == SQLITE_ROW) {
            const char* dom = reinterpret_cast<const char*>(sqlite3_column_text(st, 0));
            int tr = sqlite3_column_int(st, 1);
            int hits = sqlite3_column_int(st, 2);
            if (dom && *dom) s.topWebsites.push_back({dom, tr, hits});
        }
        sqlite3_finalize(st);
    }

    sqlite3_close(db);
    summary_ = std::move(s);
}

void PrivacyEngine::recordPageVisit(const std::string& host) {
    std::string h = BrowserSettings::normalizeHost(host);
    if (h.empty()) return;
    sqlite3* db = nullptr;
    if (sqlite3_open(dbPath_.c_str(), &db) != SQLITE_OK) {
        if (db) sqlite3_close(db);
        return;
    }
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db, "INSERT INTO page_visits (page_host, timestamp) VALUES (?, ?)", -1, &st, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, h.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_double(st, 2, nowUnixSec());
        sqlite3_step(st);
        sqlite3_finalize(st);
    }
    sqlite3_close(db);
}

void PrivacyEngine::recordEvent(const std::string& eventType, const std::string& pageHost,
                                const std::string& trackerHost, const std::string& category, const std::string& detail) {
    std::string ph = BrowserSettings::normalizeHost(pageHost);
    std::string th = BrowserSettings::normalizeHost(trackerHost);
    sqlite3* db = nullptr;
    if (sqlite3_open(dbPath_.c_str(), &db) != SQLITE_OK) {
        if (db) sqlite3_close(db);
        return;
    }
    sqlite3_stmt* st = nullptr;
    const char* sql =
        "INSERT INTO privacy_events (id, event_type, page_host, tracker_host, entity_domain, owner_name, category, detail, count, timestamp) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, 1, ?)";
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) == SQLITE_OK) {
        std::string uuid = makeUUID();
        sqlite3_bind_text(st, 1, uuid.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 2, eventType.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 3, ph.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 4, th.c_str(), -1, SQLITE_TRANSIENT);
        auto match = sx::privacy::SXPrivacyEngine::Shared().ClassifyTrackerHost(th, 0, false);
        sqlite3_bind_text(st, 5, match.matched ? match.entity_domain.c_str() : th.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 6, match.matched ? match.owner_name.c_str() : th.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 7, category.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 8, detail.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_double(st, 9, nowUnixSec());
        sqlite3_step(st);
        sqlite3_finalize(st);
    }
    sqlite3_close(db);
    refreshSummary();
}

int PrivacyEngine::blockedCountForHost(const std::string& pageHost) const {
    std::string ph = BrowserSettings::normalizeHost(pageHost);
    if (ph.empty() || dbPath_.empty()) return 0;
    sqlite3* db = nullptr;
    if (sqlite3_open(dbPath_.c_str(), &db) != SQLITE_OK) {
        if (db) sqlite3_close(db);
        return 0;
    }
    int total = 0;
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT COALESCE(SUM(count), 0) FROM privacy_events WHERE page_host = ? "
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
    sqlite3* db = nullptr;
    if (sqlite3_open(dbPath_.c_str(), &db) == SQLITE_OK) {
        sqlite3_exec(db, "BEGIN", nullptr, nullptr, nullptr);
        bool ok = true;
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
    refreshSummary();
}

std::string PrivacyEngine::sanitizeURL(const std::string& rawUrl, bool httpsOnly, bool stripParams,
                                       bool recordEv, bool isPrivate) {
    using namespace sx::privacy;
    auto& engine = SXPrivacyEngine::Shared();
    std::string url = rawUrl;
    const auto host = NormalizeHost(ExtractHostFromURL(url));
    PolicySnapshot policy;
    policy.https_only_mode = httpsOnly;
    if (engine.ShouldUpgradeMainFrameToHTTPS(url, host, policy, isPrivate)) {
        url = UpgradeURLSchemeToHTTPS(url);
        if (recordEv && !isPrivate) recordEvent("httpsUpgraded", host, host, "security", "http->https");
    }
    if (stripParams) {
        auto result = engine.StripTrackingParamsFromURL(url);
        if (result.modified) {
            url = std::move(result.cleaned_url);
            if (recordEv && !isPrivate) recordEvent("trackingParamStripped", host, host, "tracking", "query-params");
        }
    }
    return url;
}

std::string PrivacyEngine::classifyTrackerCategory(const std::string& host) {
    return sx::privacy::SXPrivacyEngine::Shared().ClassifyTrackerHost(host, 0, false).category;
}

} // namespace safarium
