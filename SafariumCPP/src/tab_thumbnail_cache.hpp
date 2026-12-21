#pragma once

#include "image.hpp"
#include "renderer.hpp"
#include <cstdint>
#include <deque>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace safarium {

// Rejects flat solid-color blank frames (white/black/skeleton before first real paint)
// so a blank paint never overwrites a valid thumbnail in memory or on disk.
bool isMeaningfulThumbnailFrame(const lg::Image& image);

// Produces a detached, immutable, aspect-preserving downscaled thumbnail suitable for
// Tab Overview cards and tab hover previews (<= maxWidth px wide).
lg::Image downscaleThumbnail(const lg::Image& source, int maxWidth = 560);

// Stable, collision-resistant filename key for an HTTP(S) URL (lowercased scheme+host,
// fragment stripped, exact path + query preserved).
std::string thumbnailUrlCacheKey(const std::string& url);

// Self-contained valid RGB24 PNG encoder (RFC 2083 / zlib stored blocks) decoded cleanly
// by lg::loadImageFile on macOS, Windows, and Linux with zero external dependencies.
std::vector<uint8_t> encodeThumbnailPng(const lg::Image& image);

// Truncates a Tab Overview card title at UTF-8 codepoint boundaries with a trailing
// ellipsis so centered titles never collide with the close button or clip on the right.
std::string fitOverviewCardTitle(lg::Renderer& renderer, const std::string& title, float maxWidthPt);

// Bounded memory LRU + atomic disk cache for non-private tab thumbnails.
class TabThumbnailCache {
public:
    explicit TabThumbnailCache(std::string cacheDir = {}, size_t maxMemoryEntries = 48, size_t maxDiskEntries = 120);

    void setCacheDirectory(std::string cacheDir);
    const std::string& cacheDirectory() const { return cacheDir_; }

    // Lookup in memory LRU first, then disk cache (if cacheDir_ is set).
    lg::Image get(const std::string& url);

    // Stores a downscaled immutable thumbnail in memory LRU (and atomically to disk when
    // persistToDisk is true and cacheDir_ is non-empty). Returns the stored thumbnail image,
    // or an empty image if frame is empty or blank.
    lg::Image put(const std::string& url, const lg::Image& frame, bool persistToDisk = true);

    void clearMemory();

private:
    void touchLru(const std::string& key);
    void pruneDiskIfNeeded();

    std::string cacheDir_;
    size_t maxMemoryEntries_ = 48;
    size_t maxDiskEntries_ = 120;
    size_t writesSincePrune_ = 0;
    std::unordered_map<std::string, lg::Image> memory_;
    std::deque<std::string> lru_;
};

} // namespace safarium
