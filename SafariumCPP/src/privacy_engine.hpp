#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include <mutex>
#include <atomic>
#include <memory>
#include <map>
#include <set>

namespace safarium {

std::string mediaLinkReferrer(const std::string& source, const std::string& destination);

struct TrackerDetails {
    std::string host, owner, category;
    std::set<std::string> domains, websites;
    int blocked = 0;
    std::map<std::string, int> categories;
};

struct PrivacyHostSummary {
    std::string host;
    int count = 0; // Unique entities for a website, unique websites for a tracker.
    int secondaryCount = 0; // Blocked requests.
    int cookies = 0, links = 0, fingerprints = 0, upgrades = 0, bounces = 0;
    TrackerDetails tracker;
    std::vector<TrackerDetails> trackers;
};

struct PrivacySummary {
    int trackersPrevented = 0;
    int totalBlockedRequests = 0;
    int websitesVisited = 0;
    int websitesWithTrackers = 0;
    int websitesPercent = 0;
    int httpsUpgrades = 0;
    int linksCleaned = 0;
    int fingerprintsBlocked = 0;
    int cookiesBlocked = 0;
    int bounceTrackersMitigated = 0;
    std::string mostContactedTracker;
    int mostContactedWebsites = 0;
    std::vector<std::pair<std::string, int>> categories;
    std::vector<PrivacyHostSummary> topWebsites;
    std::vector<PrivacyHostSummary> topTrackers;
    std::vector<size_t> filtered(bool trackers, std::string query) const;
};

class PrivacyEngine {
public:
    void load();
    void refreshSummary();
    void refreshSummaryAsync();
    std::shared_ptr<const PrivacySummary> snapshot() const {
        std::lock_guard lock(state_->mu);
        return state_->summary;
    }
    PrivacySummary summary() const { return *snapshot(); }

    // Sanitizes a URL (HTTPS upgrade + tracking param stripping). Returns cleaned URL and increments stats if modified.
    std::string sanitizeURL(const std::string& url, bool httpsOnly, bool stripParams, bool recordEvent = true, bool isPrivate = false,
                            bool* upgraded = nullptr, int* stripped = nullptr);

    // Records a page visit or blocked tracker into the profile database.
    void recordPageVisit(const std::string& host);
    void recordEvent(const std::string& eventType, const std::string& pageHost,
                     const std::string& trackerHost, const std::string& category, const std::string& detail = "", int count = 1);
    void clearReport(double cutoff = 0);
    int blockedCountForHost(const std::string& pageHost) const;

    // Classifies known tracker domains (returns empty string if not a known tracker).
    static std::string classifyTrackerCategory(const std::string& host);

private:
    struct SharedState {
        // Serialize database access through publication. Drawing the existing
        // snapshot only takes mu, even while a background read is in progress.
        std::mutex databaseMu;
        std::string dbPath;
        std::string lastVisitedHost;
        void refreshLocked();

        std::mutex mu;
        std::shared_ptr<const PrivacySummary> summary = std::make_shared<PrivacySummary>();
        std::atomic<bool> inFlight{false};
    };
    static std::shared_ptr<PrivacySummary> computeSummary(const std::string& dbPath);
    static std::string sanitizeStoredHost(std::string_view raw, bool requireWebSchemeIfUrl = true);
    void pruneExpired();
    std::shared_ptr<SharedState> state_ = std::make_shared<SharedState>();
};

} // namespace safarium
