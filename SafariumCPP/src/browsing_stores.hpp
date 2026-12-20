#pragma once

#include "browser_settings.hpp"
#include <cstdint>
#include <string>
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

class HistoryStore {
public:
    HistoryStore();

    bool load();
    bool save() const;

    void recordVisit(const std::string& url, const std::string& title);
    bool removeUrl(const std::string& url);
    static double cutoffForRange(ClearHistoryRange range);
    int clearSince(double cutoff);

    const std::vector<HistoryEntry>& entries() const { return entries_; }
    std::vector<HistoryEntry> search(const std::string& query, size_t maxResults = 200) const;
    static std::string formatRelativeTime(double unixSeconds);

private:
    std::string filePath_;
    std::vector<HistoryEntry> entries_;
};

struct BookmarkRecord {
    std::string title;
    std::string url;
    std::string folder; // "Favorites", "Bookmarks", "Reading List", etc.
    uint32_t colorHex = 0x007AFF;
    double addedUnix = 0.0;
};

class BookmarksStore {
public:
    BookmarksStore();

    bool load();
    bool save() const;

    void addBookmark(const std::string& title, const std::string& url, const std::string& folder = "Favorites");
    bool updateBookmark(const std::string& oldUrl, const std::string& newTitle,
                        const std::string& newUrl, const std::string& newFolder = "");
    bool removeBookmark(const std::string& url, const std::string& folder = "");
    bool isBookmarked(const std::string& url) const;
    bool isInReadingList(const std::string& url) const;

    std::vector<BookmarkRecord> inFolder(const std::string& folder) const;
    std::vector<BookmarkRecord> search(const std::string& query, const std::string& folderFilter = "") const;
    const std::vector<BookmarkRecord>& all() const { return items_; }

private:
    std::string filePath_;
    std::vector<BookmarkRecord> items_;
    void seedDefaultsIfEmpty();
};

enum class SuggestionKind {
    TopHit,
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
};

class SuggestionEngine {
public:
    static std::vector<OmniboxSuggestion> suggest(
        const std::string& query,
        const HistoryStore& history,
        const BookmarksStore& bookmarks,
        SearchEngineId engine,
        size_t maxResults = 8);
};

class DistractionControlStore {
public:
    DistractionControlStore();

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
    bool hasBroadWebAccess = false;
    std::string permissionHeadline;
    std::string permissionDetail;
    std::string shortScopeLabel;
    double installedAt = 0.0;
};

class ExtensionRegistryStore {
public:
    ExtensionRegistryStore();

    bool load();
    bool save() const;

    const std::vector<InstalledExtension>& extensions() const { return extensions_; }
    std::vector<InstalledExtension> enabledExtensions() const;
    bool setEnabled(const std::string& id, bool enabled);
    bool setAllowInPrivate(const std::string& id, bool allow);

private:
    std::string registryPath_;
    std::vector<InstalledExtension> extensions_;
};

struct NotifyMeTask {
    std::string id;
    std::string url;
    std::string prompt;
    bool active = true;
    double createdAt = 0.0;
};

class NotifyMeStore {
public:
    NotifyMeStore();

    bool load();
    bool save() const;

    const std::vector<NotifyMeTask>& tasks() const { return tasks_; }
    void addTask(const std::string& url, const std::string& prompt);
    bool removeTask(const std::string& id);

private:
    std::string filePath_;
    std::vector<NotifyMeTask> tasks_;
};

struct TabGroupTab {
    std::string title;
    std::string url;
    bool pinned = false;
};

struct TabGroupRecord {
    std::string id;
    std::string name;
    std::vector<TabGroupTab> tabs;
    int selectedIdx = 0;
};

class TabGroupStore {
public:
    TabGroupStore();

    bool load();
    bool save() const;

    const std::vector<TabGroupRecord>& groups() const { return groups_; }
    int activeIndex() const { return activeIndex_; }
    void setActiveIndex(int idx);
    int createGroup(const std::string& name, const std::vector<TabGroupTab>& initialTabs = {});
    void updateGroupTabs(int idx, const std::vector<TabGroupTab>& tabs, int selectedIdx);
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
