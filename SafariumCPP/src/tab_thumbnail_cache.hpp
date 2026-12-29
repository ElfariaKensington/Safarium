#pragma once

#include "image.hpp"
#include "renderer.hpp"
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace safarium {

// Rejects flat solid-color blank frames (white/black/skeleton before first real paint)
// so a blank paint never overwrites a valid thumbnail in memory or on disk.
bool isMeaningfulThumbnailFrame(const lg::Image& image);

// Produces a detached, immutable, aspect-preserving downscaled thumbnail suitable for
// Tab Overview cards and tab hover previews (<= maxWidth px wide).
lg::Image downscaleThumbnail(const lg::Image& source, int maxWidth = 560);

using NativeSurfaceDownscaler = bool (*)(const lg::NativeImageSurface& surface,
                                         int maxWidth,
                                         std::vector<uint8_t>& outRgba,
                                         int& outWidth,
                                         int& outHeight);
void registerNativeSurfaceDownscaler(NativeSurfaceDownscaler fn);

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
    ~TabThumbnailCache();
    TabThumbnailCache(const TabThumbnailCache&) = delete;
    TabThumbnailCache& operator=(const TabThumbnailCache&) = delete;

    void setCacheDirectory(std::string cacheDir);
    const std::string& cacheDirectory() const { return cacheDir_; }

    // Lookup in memory LRU first, then disk cache (if cacheDir_ is set).
    lg::Image get(const std::string& url);

    // Stores a downscaled immutable thumbnail in memory LRU (and atomically to disk when
    // persistToDisk is true and cacheDir_ is non-empty). Returns the stored thumbnail image,
    // or an empty image if frame is empty or blank.
    lg::Image put(const std::string& url, const lg::Image& frame, bool persistToDisk = true);

    // Session history uses immutable, visit-specific viewport captures. The
    // 560 px URL cache above is shared by overview cards and hover previews.
    void saveHistoryPreview(const std::string& visit, const std::string& url, const lg::Image& frozen,
                            std::shared_ptr<const std::vector<uint8_t>> encoded);
    lg::Image historyPreview(const std::string& visit, const std::string& url);
    void clearHistoryPreviews();

    void clearMemory();
    void flushDiskWrites();

private:
    void touchLru(const std::string& key);
    void enqueueDiskWrite(const std::string& key, const lg::Image& thumb,
                          std::shared_ptr<const std::vector<uint8_t>> encoded = {}, bool history = false);
    void waitForDiskWrites(const std::string& key);
    void diskWriterLoop();
    static void pruneDiskDir(const std::string& dir, size_t maxEntries, bool history = false);

    std::string cacheDir_;
    size_t maxMemoryEntries_ = 48;
    size_t maxDiskEntries_ = 120;
    std::unordered_map<std::string, lg::Image> memory_;
    std::deque<std::string> lru_;

    struct PendingWrite {
        std::string dir;
        std::string key;
        lg::Image image;
        size_t maxDiskEntries = 120;
        std::shared_ptr<const std::vector<uint8_t>> encoded;
        bool history = false;
    };
    std::mutex ioMu_;
    std::condition_variable ioCv_;
    std::deque<PendingWrite> ioQueue_;
    std::string ioInFlightKey_;
    bool ioStop_ = false;
    std::thread ioThread_;
};

} // namespace safarium
