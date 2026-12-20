#include "browser_settings.hpp"
#include "browsing_stores.hpp"
#include "privacy_engine.hpp"
#include "SXPrivacyEngine.h"
#include <sqlite3.h>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <random>

using namespace safarium;
namespace fs = std::filesystem;

int main() {
    auto dir = fs::temp_directory_path() / ("Safarium-" + std::to_string(std::random_device{}()));
    if (!fs::create_directory(dir)) return 1;
#ifdef _WIN32
    if (_putenv_s("SAFARIUM_PROFILE_DIR", dir.string().c_str())) return 1;
#else
    if (setenv("SAFARIUM_PROFILE_DIR", dir.string().c_str(), 1)) return 1;
#endif
    int failed = 0;
    auto check = [&](bool ok, const char* label) {
        if (!ok) { std::cerr << label << '\n'; ++failed; }
    };

    BrowserSettingsStore settings;
    SiteSettings site;
    site.contentBlockers = false;
    site.popUpBlocker = false;
    site.readerAuto = true;
    settings.data().showRecentlyViewed = false;
    settings.data().showBackgroundImage = true;
    settings.setSiteSettingsForHost("www.example.org", site);
    auto saved = BrowserSettingsStore().siteSettingsForHost("https://example.org/path");
    check(!saved.contentBlockers && !saved.popUpBlocker && saved.readerAuto, "Site settings");
    check(BrowserSettingsStore().siteSettingsForHost("example.net").contentBlockers, "Site isolation");

    BrowserSettingsStore reopened;
    check(!reopened.data().showRecentlyViewed && reopened.data().showBackgroundImage, "Start Page preferences");

    TabGroupStore tabs;
    tabs.updateGroupTabs(0, {{"Start Page", "", false}, {"Example", "https://example.org/", true}}, 1);
    TabGroupStore restored;
    const auto& group = restored.groups().at(0);
    check(group.selectedIdx == 1 && group.tabs.size() == 2 && group.tabs[1].pinned, "Tab restoration");

    DownloadsStore downloads;
    downloads.recordDownload("file.pdf", "PDF Saved", "file.pdf", true);
    check(DownloadsStore().entries().size() == 1, "Download persistence");
    downloads.removeByPath("file.pdf");
    check(DownloadsStore().entries().empty(), "Download removal");

    PrivacyEngine report;
    report.load();
    check(report.sanitizeURL("http://127.0.0.1:8000/", true, true) == "http://127.0.0.1:8000/", "Local HTTP");
    check(report.sanitizeURL("http://example.org:80/?utm_source=x&v=1#top", true, true)
          == "https://example.org/?v=1#top", "BrowserCore URL cleanup");
    check(report.summary().trackersPrevented == 0 && report.summary().linksCleaned == 1 &&
          report.summary().httpsUpgrades == 1, "Security events excluded from tracker count");
    report.sanitizeURL("http://example.net/?utm_source=x", true, true, true, true);
    check(report.summary().httpsUpgrades == 1 && report.summary().linksCleaned == 1, "Private report isolation");
    report.recordEvent("trackerBlocked", "example.org", "doubleclick.net", "advertising");
    auto summary = report.summary();
    check(summary.trackersPrevented == 1 && summary.mostContactedTracker == "google.com", "Tracker entity");
    check(report.blockedCountForHost("example.org") == 1, "Site blocker count");
    sqlite3* db = nullptr;
    if (sqlite3_open((dir / "privacy-report.sqlite").string().c_str(), &db) != SQLITE_OK) return 1;
    check(sqlite3_exec(db, "UPDATE privacy_events SET timestamp = 0", nullptr, nullptr, nullptr) == SQLITE_OK, "Date fixture");
    sqlite3_close(db);
    report.refreshSummary();
    check(report.summary().trackersPrevented == 0 && report.summary().topTrackers.empty() &&
          report.blockedCountForHost("example.org") == 0, "30-day cutoff");

    report.recordEvent("trackerBlocked", "example.org", "doubleclick.net", "advertising");
    report.clearReport(HistoryStore::cutoffForRange(ClearHistoryRange::LastHour));
    check(report.summary().trackersPrevented == 0, "Clear recent privacy events");

    fs::remove_all(dir);
    std::cout << "Store tests: " << failed << " failures\n";
    return failed ? 1 : 0;
}
