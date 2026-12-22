#pragma once
#include "math_types.hpp"
#include <algorithm>
#include <array>
#include <string>
#include <string_view>
#include <vector>

namespace safarium {

struct BookmarkEntry {
    std::string title, domain, url;
    double saved = 0;
    bool builtIn = false;
    unsigned color = 0x007AFF;
};

// The two shelves keep their own horizontal positions. Only links that
// actually intersect the row's clip can be pressed.
struct BookmarkShelf {
    std::vector<int> entries;
    struct Link { lg::Rect bounds; int entry; };
    std::vector<Link> links;
    lg::Rect frame{};
    float offset = 0, limit = 0;

    void layout(lg::Rect bounds, float width, float gap) {
        frame = bounds;
        limit = std::max(0.f, entries.size() * (width + gap) - gap - bounds.w);
        offset = std::clamp(offset, 0.f, limit);
        links.clear();
        float x = frame.x - offset;
        for (int index : entries) {
            if (x >= frame.right()) break;
            if (x + width > frame.x) links.push_back({{x, frame.y, width, frame.h}, index});
            x += width + gap;
        }
    }
    int hit(lg::Vec2 point) const {
        if (frame.w > 0 && frame.contains(point))
            for (const auto& link : links)
                if (link.bounds.contains(point)) return link.entry;
        return -1;
    }
};

inline std::string_view bookmarkSnippet(const BookmarkEntry& b) {
    if (!b.builtIn) return {};
    if (b.domain == "apple.com") return "Discover the innovative world of Apple and shop everything iPhone, iPad, Apple Watch, Mac, and more.";
    if (b.domain == "github.com") return "Build and ship software on a single, collaborative platform.";
    if (b.domain == "wikipedia.org") return "The Free Encyclopedia that anyone can edit.";
    if (b.domain == "reddit.com") return "Dive into anything — communities, discussions, and news.";
    if (b.domain == "news.ycombinator.com") return "Social news focusing on computer science and entrepreneurship.";
    return {};
}

// The default topic groups mirror the native sidebar. Index only saved
// destinations, so removing a bookmark cannot leave a stale shortcut.
inline constexpr std::array<std::array<std::string_view, 3>, 4> bookmarkTopics{{
    {"reddit.com", "youtube.com", "news.ycombinator.com"},
    {"github.com", "stackoverflow.com", "notion.so"},
    {"apple.com", "icloud.com", ""},
    {"wikipedia.org", "google.com", ""}
}};

inline void indexBookmarkShelves(const std::vector<BookmarkEntry>& bookmarks,
                                 BookmarkShelf& topics, BookmarkShelf& recent) {
    topics = {};
    recent = {};
    std::vector<int> saved;
    for (int i = 0; i < int(bookmarks.size()); ++i)
        if (!bookmarks[i].builtIn) saved.push_back(i);
    std::stable_sort(saved.begin(), saved.end(), [&](int a, int b) {
        return bookmarks[a].saved > bookmarks[b].saved;
    });
    for (const auto& group : bookmarkTopics) {
        auto found = std::find_if(bookmarks.begin(), bookmarks.end(),
            [&](const auto& b) { return b.domain == group[0]; });
        if (found != bookmarks.end()) topics.entries.push_back(int(found - bookmarks.begin()));
    }
    for (int i : saved) {
        if (topics.entries.size() >= 12) break;
        if (!bookmarks[i].domain.empty() && std::none_of(topics.entries.begin(), topics.entries.end(),
                [&](int j) { return bookmarks[i].domain == bookmarks[j].domain; }))
            topics.entries.push_back(i);
    }
    if (saved.size() > 12) saved.resize(12);
    recent.entries = std::move(saved);
    if (recent.entries.empty()) recent.entries = topics.entries;
}
} // namespace safarium
