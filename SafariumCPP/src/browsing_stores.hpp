#pragma once

#include "browser_settings.hpp"
#include "notify_plan.hpp"
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace safarium {

// Apple CFAbsoluteTime epoch is 2001-01-01T00:00:00Z = Unix 978307200.0
inline constexpr double kCFAbsoluteTimeEpochOffset = 978307200.0;

struct HistoryEntry {
    std::string url;
    std::string title;
    int visitCount = 1;
    double lastVisitedUnix = 0.0;
};

enum class ClearHistoryRange {
    LastHour = 0,
    Today,
    TodayAndYesterday,
    AllHistory
};

class SuggestionUsageStore;

class HistoryStore {
public:
    explicit HistoryStore(const std::string& storageDir = "");

    bool load();
    bool save() const;

    void recordVisit(const std::string& url, const std::string& title);
    bool updateTitle(const std::string& url, const std::string& title);
    bool mergeImported(const std::vector<HistoryEntry>& imported);
    bool removeUrl(const std::string& url);
    bool removeURLs(const std::vector<std::string>& urls, SuggestionUsageStore* usage = nullptr);
    uint64_t revision() const { return revision_; }
    static double cutoffForRange(ClearHistoryRange range);
    // Number removed, or -1 if saving failed and the history is unchanged.
    int clearSince(double cutoff, SuggestionUsageStore* usage = nullptr);

    const std::vector<HistoryEntry>& entries() const { return entries_; }
    std::vector<HistoryEntry> search(const std::string& query, size_t maxResults = 200) const;
    struct FrequentSite {
        std::string host, url;
        int64_t visits = 0;
        double lastVisit = 0;
    };
    std::vector<FrequentSite> frequentSites(size_t limit = 6) const;
    static std::string formatRelativeTime(double unixSeconds, bool spellOut = false);

private:
    bool commitRemoval(std::vector<HistoryEntry> remaining, const std::function<bool()>& saveSuggestions);
    std::string filePath_;
    std::vector<HistoryEntry> entries_;
    uint64_t revision_ = 0;
};

struct BookmarkRecord {
    std::string title;
    std::string url;
    std::string folder; // "Favorites", "Bookmarks", "Reading List", etc.
    uint32_t colorHex = 0x007AFF;
    double addedUnix = 0.0;
    bool builtIn = false;
    std::string description;
    bool inFolder(std::string_view name) const {
        return folder == name || (folder.empty() && name == "Favorites");
    }
};

class BookmarksStore {
public:
    BookmarksStore();

    bool load();
    bool save() const;

    void addBookmark(const std::string& title, const std::string& url,
                     const std::string& folder = "Favorites", const std::string& description = "");
    bool updateBookmark(const std::string& oldUrl, const std::string& newTitle,
                        const std::string& newUrl, const std::string& newFolder = "");
    bool updateDescription(const std::string& url, const std::string& description);
    bool removeBookmark(const std::string& url, const std::string& folder = "");
    // Indices are relative to the Favorites folder displayed in this window.
    bool moveFavorite(int from, int to, const std::string& expectedUrl, std::string_view folder = "Favorites");
    bool editFavorite(int index, const std::string& expectedUrl,
                      const std::string& title, const std::string& url, std::string_view folder = "Favorites");
    bool deleteFavorite(int index, const std::string& expectedUrl, std::string_view folder = "Favorites");
    bool mergeImported(const std::vector<BookmarkRecord>& imported);
    std::string netscapeHTML() const;
    bool isBookmarked(const std::string& url) const;
    bool isInReadingList(const std::string& url) const;

    std::vector<BookmarkRecord> inFolder(const std::string& folder) const;
    std::vector<BookmarkRecord> search(const std::string& query, const std::string& folderFilter = "") const;
    const std::vector<BookmarkRecord>& all() const { return items_; }

private:
    std::string filePath_;
    std::vector<BookmarkRecord> items_;
    std::vector<size_t> favoriteIndices(std::string_view folder) const;
    void seedDefaultsIfEmpty();
};

enum class SuggestionKind {
    TopHit,
    SwitchToTab,
    Bookmark,
    History,
    Search
};

struct OmniboxSuggestion {
    SuggestionKind kind = SuggestionKind::History;
    std::string title;
    std::string subtitle;
    std::string url;
    double score = 0.0;
    uint64_t slotId = 0;
    std::string pageTitle;
    double lastVisit = 0;
};

struct OpenTabSuggestion {
    uint64_t slotId;
    std::string title, url;
    bool active;
};

class SuggestionUsageStore {
public:
    struct Entry {
        double score = 0;
        int count = 0;
        double lastSelected = 0;
        std::string displayURL, title;
    };
    struct Boost {
        double totalScore = 0;
        bool hasStrongPrefixMatch = false;
        bool isStrongDomainHabit = false;
        bool prefersSearchOverURL = false;
    };
    explicit SuggestionUsageStore(const std::string& storageDir = "");
    void recordURLSelection(const std::string& query, const std::string& url, const std::string& title, bool isPrivate, double now = -1);
    void recordSearchSelection(const std::string& query, const std::string& searchQuery, bool isPrivate, double weight = 1, double now = -1);
    void recordPassiveVisit(const std::string& url, const std::string& title, bool isPrivate, double now = -1);
    void updateStoredTitle(const std::string& url, const std::string& title, bool isPrivate);
    bool removeURLs(const std::vector<std::string>& urls, const std::vector<HistoryEntry>& remainingHistory = {});
    bool removeEntries(double cutoff);
    bool clearAll();
    Boost learnedBoost(const std::string& query, const std::string& url, double now = -1) const;
    bool prefersSearchIntent(const std::string& query, double now = -1) const;
    std::vector<Entry> learnedURLCandidates(const std::string& query, double now = -1) const;
    std::vector<std::string> learnedSearchSuggestions(const std::string& query, double now = -1) const;
    static std::string canonicalURL(const std::string& url);
    static std::string normalizeURLKey(const std::string& url);
    static std::string extractedSearchQuery(const std::string& url);
    static bool isLowQualitySuggestionURL(const std::string& url);
private:
    using Bucket = std::unordered_map<std::string, Entry>;
    using PrefixBuckets = std::unordered_map<std::string, Bucket>;
    friend class SuggestionEngine;
    std::vector<Entry> rankedSearches(const std::string& query, double now, size_t limit) const;
    struct PrefixMatches;
    bool prefersSearchPrefix(const std::string& prefix, double now) const;
    Boost learnedBoost(const PrefixMatches& matches, const std::string& url, const std::string& host, double now) const;
    struct Intent { double urlScore = 0, searchScore = 0, lastUpdated = 0; };
    std::string filePath_;
    Bucket urlStats_, domainStats_, searchStats_;
    PrefixBuckets prefixURLStats_, prefixSearchStats_;
    std::unordered_map<std::string, Intent> intentStats_;
    void load();
    bool save() const;
    bool saveRemoval(SuggestionUsageStore&& previous);
    void prune(double now);
    void bumpIntent(const std::string& prefix, bool url, double weight, double now);
    static void bump(Bucket& bucket, const std::string& key, double weight,
                     const std::string& display, const std::string& title, double now);
};

class SuggestionEngine {
public:
    static std::vector<OmniboxSuggestion> suggest(
        const std::string& query,
        const HistoryStore& history,
        const BookmarksStore& bookmarks,
        SearchEngineId engine,
        size_t maxResults = 9,
        bool isPrivate = false,
        const std::vector<OpenTabSuggestion>& openTabs = {},
        const SuggestionUsageStore* usage = nullptr, size_t learnedSearchLimit = 4);
};

class DistractionControlStore {
public:
    explicit DistractionControlStore(const std::string& storageDir = "");

    bool load();
    bool save() const;

    void addSelector(const std::string& host, const std::string& cssSelector);
    void clearHost(const std::string& host);
    std::vector<std::string> selectorsForHost(const std::string& host) const;
    std::string buildHideCssForHost(const std::string& host) const;
    size_t hiddenCountForHost(const std::string& host) const;

private:
    std::string filePath_;
    std::unordered_map<std::string, std::vector<std::string>> rules_;
};

struct ExtensionShortcut {
    std::string label;
    std::string key;
    std::string command;
};

struct InstalledExtension {
    std::string id;
    std::string name;
    std::string version;
    std::string description;
    std::string author;
    std::string path;
    std::string iconPath;
    std::string popupPath;
    bool enabled = true;
    bool allowInPrivate = false;
    bool supportsPrivate = true;
    bool hasBroadWebAccess = false;
    std::string permissionHeadline;
    std::string permissionDetail;
    std::string shortScopeLabel;
    double installedAt = 0.0;
    std::string storeID;
    std::vector<ExtensionShortcut> shortcuts;
};

class ExtensionRegistryStore {
public:
    ExtensionRegistryStore();

    bool load();
    bool save() const;

    const std::vector<InstalledExtension>& extensions() const { return extensions_; }
    std::vector<InstalledExtension> enabledExtensions() const;
    bool registerInstalled(const std::string& id, const std::string& path, const std::string& storeID = {});
    bool removeInstalled(const std::string& id);
    bool setEnabled(const std::string& id, bool enabled);
    bool setAllowInPrivate(const std::string& id, bool allow);

private:
    std::string registryPath_;
    std::vector<InstalledExtension> extensions_;
};

struct NotifyAIDestination {
    std::string provider;
    std::string endpoint;
    bool operator==(const NotifyAIDestination&) const = default;
};

struct NotifyCheckResult {
    bool notify = false;
    bool matching = false;
    std::optional<std::string> digest;
    std::optional<std::vector<std::string>> evidence;
};

bool sameNotifyPage(const std::string& a, const std::string& b);

struct NotifyMeTask {
    std::string id;
    std::string url;
    std::string prompt;
    bool active = true;
    double createdAt = 0.0;
    std::string summary;
    std::optional<NotifyTarget> target;
    std::optional<NotifyCondition> condition;
    NotifySchedule schedule;
    double scheduleStart = 0.0;
    double nextCheck = 0.0;
    std::string previousDigest;
    bool wasMatching = false;
    std::optional<NotifyAIDestination> aiDestination;
    std::optional<std::vector<std::string>> priorEvidence;
    std::optional<std::string> pendingNotice;

    bool isValid() const;
    bool sameConfiguration(const NotifyMeTask& other) const;
    std::optional<NotifyCheckResult> evaluation(const NotifySample& sample) const;
};

struct NotifyRun {
    NotifyMeTask task;
    uint64_t token = 0;
};

class NotifyMeStore {
public:
    NotifyMeStore();

    bool load();
    bool save() const;

    uint64_t revision() const { return revision_; }
    const std::vector<NotifyMeTask>& tasks() const { return tasks_; }
    const NotifyMeTask* taskForURL(const std::string& url) const;
    void addTask(const std::string& url, const std::string& prompt);
    std::optional<NotifyMeTask> saveTask(NotifyMeTask task, double now);
    bool removeTask(std::string id);
    std::optional<NotifyMeTask> nextDue(double now) const;
    std::optional<NotifyRun> beginDueCheck(double now);
    bool isCurrent(const NotifyRun& run) const;
    std::optional<NotifyCheckResult> evaluate(const NotifyRun& run, const NotifySample& sample) const;
    std::optional<std::string> noticeFor(const NotifyRun& run, const std::optional<NotifyCheckResult>& result,
                                         double now = -1) const;
    bool finishCheck(const NotifyRun& run, const std::optional<NotifyCheckResult>& result,
                     bool deliverySucceeded, double now);
    void cancelCheck();

private:
    std::string filePath_;
    std::vector<NotifyMeTask> tasks_;
    // Keep older duplicates out of the scheduler. Retain them on unrelated
    // writes only while their original page reminder still exists.
    std::unordered_map<std::string, std::vector<NotifyMeTask>> legacyDuplicates_;
    bool storageError_ = false;
    uint64_t revision_ = 0, nextToken_ = 1;
    std::optional<NotifyRun> inFlight_;
    bool persist(const std::vector<NotifyMeTask>& tasks) const;
};

struct Json;

// Parallel to the saved URL stacks. Two visits to the same URL can have
// different scroll positions, application state, or even different content.
struct HistoryPreviewKeys {
    std::vector<std::string> back, forward;
    static std::string newKey();
    void read(const Json& tab, size_t backCount, size_t forwardCount);
    void write(Json& tab, size_t backCount, size_t forwardCount) const;
};

struct TabGroupTab {
    std::string title;
    std::string url;
    bool pinned = false;
    std::vector<std::string> backUrls;
    std::vector<std::string> forwardUrls;
    HistoryPreviewKeys previews;
};

struct TabGroupRecord {
    std::string id;
    std::string name;
    std::vector<TabGroupTab> tabs;
    int selectedIdx = 0;
};

class TabGroupStore {
public:
    explicit TabGroupStore(const std::string& storageDir = "");

    bool load();
    bool save() const;

    const std::vector<TabGroupRecord>& groups() const { return groups_; }
    int activeIndex() const { return activeIndex_; }
    int indexForId(const std::string& id) const;
    bool setActiveIndex(int idx);
    int createGroup(const std::string& name, const std::vector<TabGroupTab>& initialTabs = {}, int selectedIdx = 0);
    bool updateGroupTabs(int idx, std::vector<TabGroupTab> tabs, int selectedIdx);
    bool removeGroup(int idx);

private:
    std::string filePath_;
    std::vector<TabGroupRecord> groups_;
    int activeIndex_ = 0;
};

struct DownloadRecord {
    std::string name;
    std::string detail;
    std::string fullPath;
    bool complete = true;
};

class DownloadsStore {
public:
    DownloadsStore();

    bool load();
    bool save() const;

    const std::vector<DownloadRecord>& entries() const { return entries_; }
    void recordDownload(const std::string& name, const std::string& detail,
                        const std::string& fullPath, bool complete = true);
    bool removeByPath(const std::string& fullPath);
    void clear();

private:
    std::string filePath_;
    std::vector<DownloadRecord> entries_;
};

} // namespace safarium
