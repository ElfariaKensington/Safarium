#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include <mutex>

namespace safarium {

struct PrivacyHostSummary {
    std::string host;
    int count = 0;
    int secondaryCount = 0;
};

struct PrivacySummary {
    int trackersPrevented = 0;
    int websitesVisited = 0;
    int websitesWithTrackers = 0;
    int websitesPercent = 0;
    int httpsUpgrades = 0;
    int linksCleaned = 0;
    int fingerprintsBlocked = 0;
    std::string mostContactedTracker;
    int mostContactedWebsites = 0;
    std::vector<PrivacyHostSummary> topWebsites;
    std::vector<PrivacyHostSummary> topTrackers;
};

class PrivacyEngine {
public:
    void load();
    void refreshSummary();
    PrivacySummary summary() const { std::lock_guard lock(summaryMutex_); return summary_; }

    // Sanitizes a URL (HTTPS upgrade + tracking param stripping). Returns cleaned URL and increments stats if modified.
    std::string sanitizeURL(const std::string& url, bool httpsOnly, bool stripParams, bool recordEvent = true, bool isPrivate = false);

    // Records a page visit or blocked tracker into SQLite (~/Library/Application Support/Safarium/privacy-report.sqlite).
    void recordPageVisit(const std::string& host);
    void recordEvent(const std::string& eventType, const std::string& pageHost,
                     const std::string& trackerHost, const std::string& category, const std::string& detail = "");
    void clearReport(double cutoff = 0);
    int blockedCountForHost(const std::string& pageHost) const;

    // Classifies known tracker domains (returns empty string if not a known tracker).
    static std::string classifyTrackerCategory(const std::string& host);

private:
    std::string dbPath_;
    mutable std::mutex summaryMutex_;
    PrivacySummary summary_{};
};

} // namespace safarium
