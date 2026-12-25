#pragma once
#include "math_types.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <string>
#include <string_view>
#include <vector>

namespace safarium {

struct BookmarkEntry {
    std::string title, domain, url;
    double saved = 0;
    bool builtIn = false;
    unsigned color = 0x007AFF;
    std::string description;
};

// The two shelves keep their own horizontal positions, hover-revealed edge
// scroll arrows, and smooth click-step easing. Only links that actually
// intersect the row's clip can be pressed.
struct BookmarkShelf {
    std::vector<int> entries;
    struct Link { lg::Rect bounds; int entry; };
    std::vector<Link> links;
    lg::Rect frame{};
    lg::Rect leftArrowRect{}, rightArrowRect{};
    float offset = 0, limit = 0;
    float targetOffset = 0;
    float hoverAlpha = 0;
    float stepSize = 143.f;
    bool scrolling = false;

    bool canScrollLeft() const { return limit > 0.5f && offset > 1.f; }
    bool canScrollRight() const { return limit > 0.5f && offset < limit - 1.f; }
    bool animating() const {
        return scrolling || (hoverAlpha > 0.002f && hoverAlpha < 0.998f);
    }

    void layout(lg::Rect bounds, float width, float gap) {
        frame = bounds;
        stepSize = width + gap;
        limit = std::max(0.f, entries.size() * (width + gap) - gap - bounds.w);
        offset = std::clamp(offset, 0.f, limit);
        targetOffset = std::clamp(scrolling ? targetOffset : offset, 0.f, limit);
        if (limit <= 0.5f) scrolling = false;
        constexpr float arrowW = 20.f, arrowH = 32.f;
        const float arrowY = bounds.center().y - arrowH * 0.5f;
        leftArrowRect = {bounds.x + 2.f, arrowY, arrowW, arrowH};
        rightArrowRect = {std::max(bounds.x, bounds.right() - arrowW - 6.f), arrowY, arrowW, arrowH};
        links.clear();
        float x = frame.x - offset;
        for (int index : entries) {
            if (x >= frame.right()) break;
            if (x + width > frame.x) links.push_back({{x, frame.y, width, frame.h}, index});
            x += width + gap;
        }
    }

    int hitArrow(lg::Vec2 point) const {
        if (hoverAlpha <= 0.05f || frame.w <= 0 || !frame.contains(point)) return 0;
        if (canScrollLeft() && leftArrowRect.inset(-3.f).contains(point)) return -1;
        if (canScrollRight() && rightArrowRect.inset(-3.f).contains(point)) return 1;
        return 0;
    }

    void stepBy(float delta) {
        if (limit <= 0.5f) return;
        targetOffset = std::clamp((scrolling ? targetOffset : offset) + delta, 0.f, limit);
        scrolling = std::fabs(targetOffset - offset) > 0.35f;
    }

    void scrollImmediate(float delta) {
        offset = std::clamp(offset + delta, 0.f, limit);
        targetOffset = offset;
        scrolling = false;
    }

    bool tick(float dt, bool hovered, bool reducedMotion) {
        const float targetHover = (hovered && limit > 0.5f) ? 1.f : 0.f;
        if (reducedMotion) {
            hoverAlpha = targetHover;
        } else {
            const float step = dt / 0.14f;
            if (hoverAlpha < targetHover) hoverAlpha = std::min(targetHover, hoverAlpha + step);
            else if (hoverAlpha > targetHover) hoverAlpha = std::max(targetHover, hoverAlpha - step);
        }
        if (scrolling) {
            if (reducedMotion || std::fabs(targetOffset - offset) <= 0.4f) {
                offset = targetOffset;
                scrolling = false;
            } else {
                const float k = 1.f - std::exp(-16.f * std::max(0.f, dt));
                offset += (targetOffset - offset) * k;
                if (std::fabs(targetOffset - offset) <= 0.4f) {
                    offset = targetOffset;
                    scrolling = false;
                }
            }
        }
        return animating();
    }

    int hit(lg::Vec2 point) const {
        if (frame.w > 0 && frame.contains(point))
            for (const auto& link : links)
                if (link.bounds.contains(point)) return link.entry;
        return -1;
    }
};

inline std::string_view siteSnippet(std::string_view domain) {
    if (domain == "apple.com") return "Discover the innovative world of Apple and shop everything iPhone, iPad, Apple Watch, Mac, and more.";
    if (domain == "icloud.com") return "Sign in to iCloud to access your photos, mail, notes, documents, and more.";
    if (domain == "google.com") return "Search the world's information, including webpages, images, videos and more.";
    if (domain == "facebook.com") return "Create an account or log into Facebook. Connect with friends, family and other people you know.";
    if (domain == "bing.com") return "Search with Microsoft Bing and use the power of AI to find information, explore webpages, and more.";
    if (domain == "wikipedia.org") return "Wikipedia is a free online encyclopedia, created and edited by volunteers around the world.";
    if (domain == "yahoo.com") return "News, email and search are just the beginning. Discover more every day.";
    if (domain == "github.com") return "Build and ship software on a single, collaborative platform.";
    if (domain == "reddit.com") return "Dive into anything — communities, discussions, and news.";
    if (domain == "news.ycombinator.com") return "Social news focusing on computer science and entrepreneurship.";
    if (domain == "linkedin.com") return "Manage your professional identity. Build and engage with your professional network.";
    if (domain == "twitter.com" || domain == "x.com") return "From breaking news and entertainment to sports and politics, get the full story with all the live commentary.";
    if (domain == "youtube.com") return "Enjoy the videos and music you love, upload original content, and share it all with friends, family, and the world on YouTube.";
    if (domain == "amazon.com") return "Free shipping on millions of items. Get the best of Shopping and Entertainment with Prime.";
    if (domain == "netflix.com") return "Watch Netflix movies & TV shows online or stream right to your smart TV, game console, PC, Mac, mobile, tablet and more.";
    if (domain == "spotify.com" || domain == "open.spotify.com") return "Spotify is a digital music service that gives you access to millions of songs, podcasts, and audiobooks.";
    if (domain == "discord.com") return "Discord is great for playing games and chilling with friends, or even building a worldwide community.";
    if (domain == "notion.so") return "A new tool that blends your everyday work apps into one. It's the all-in-one workspace for you and your team.";
    if (domain == "stackoverflow.com") return "Stack Overflow is the largest, most trusted online community for developers to learn, share their programming knowledge, and build their careers.";
    if (domain == "weather.com") return "Today's and tonight's professional weather forecast, radar and current conditions.";
    if (domain == "yelp.com") return "User reviews and recommendations of best restaurants, shopping, nightlife, and more.";
    if (domain == "tripadvisor.com") return "Plan your trip with reviews, comparisons, and bookings for hotels, flights, and restaurants.";
    return {};
}

inline bool isRootBookmarkUrl(std::string_view url) {
    const auto scheme = url.find("://");
    if (scheme == std::string_view::npos) return true;
    const auto pathStart = url.find('/', scheme + 3);
    if (pathStart == std::string_view::npos) return true;
    auto rest = url.substr(pathStart + 1);
    const auto cut = rest.find_first_of("?#");
    if (cut != std::string_view::npos) rest = rest.substr(0, cut);
    return rest.empty();
}

inline std::string_view bookmarkSnippet(const BookmarkEntry& b) {
    if (!b.description.empty()) return b.description;
    if (b.builtIn || isRootBookmarkUrl(b.url)) return siteSnippet(b.domain);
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
