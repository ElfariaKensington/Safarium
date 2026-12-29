#include "tab_thumbnail_cache.hpp"
#include "thumbnail_filter.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>

namespace safarium {
namespace {
namespace fs = std::filesystem;

uint32_t crc32Bytes(std::span<const uint8_t> data) {
    static const std::array<uint32_t, 256> table = [] {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k)
                c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            t[i] = c;
        }
        return t;
    }();
    uint32_t c = 0xFFFFFFFFu;
    for (uint8_t b : data) c = table[(c ^ b) & 0xFFu] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

uint32_t adler32Bytes(std::span<const uint8_t> data) {
    uint32_t s1 = 1u, s2 = 0u;
    for (uint8_t b : data) {
        s1 = (s1 + b) % 65521u;
        s2 = (s2 + s1) % 65521u;
    }
    return (s2 << 16) | s1;
}

void appendBE32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(uint8_t((v >> 24) & 0xFFu));
    out.push_back(uint8_t((v >> 16) & 0xFFu));
    out.push_back(uint8_t((v >> 8) & 0xFFu));
    out.push_back(uint8_t(v & 0xFFu));
}

void appendPngChunk(std::vector<uint8_t>& out, const char type[4], std::span<const uint8_t> payload) {
    appendBE32(out, uint32_t(payload.size()));
    const size_t typeStart = out.size();
    out.insert(out.end(), type, type + 4);
    out.insert(out.end(), payload.begin(), payload.end());
    const uint32_t crc = crc32Bytes(std::span<const uint8_t>(out.data() + typeStart, 4 + payload.size()));
    appendBE32(out, crc);
}
} // namespace

bool isMeaningfulThumbnailFrame(const lg::Image& image) {
    const int w = image.width();
    const int h = image.height();
    if (!image || w < 4 || h < 4) return false;
    if (image.hasNativeSurface()) return image.sampleMeaningful();
    // CEF supplies premultiplied BGRA on Windows. Sample the original
    // channels directly instead of materializing an RGBA viewport.
#ifdef LG_HAS_IMAGE_REVISION
    const bool bgra = image.hasNativeBGRAStorage();
    const auto px = bgra ? image.bgraPixels() : image.pixels();
#else
    constexpr bool bgra = false;
    const auto px = image.pixels();
#endif
    if (px.size() < size_t(w) * size_t(h) * 4u) return false;
    const int stepX = std::max(1, w / 28);
    const int stepY = std::max(1, h / 28);
    double sum = 0.0, sumSq = 0.0;
    int count = 0;
    for (int y = 0; y < h; y += stepY) {
        for (int x = 0; x < w; x += stepX) {
            const size_t off = (size_t(y) * size_t(w) + size_t(x)) * 4u;
            const double luma = 0.299 * px[off + (bgra ? 2 : 0)] + 0.587 * px[off + 1] +
                                0.114 * px[off + (bgra ? 0 : 2)];
            sum += luma;
            sumSq += luma * luma;
            ++count;
        }
    }
    if (count < 4) return false;
    const double mean = sum / count;
    const double var = std::max(0.0, (sumSq / count) - (mean * mean));
    return std::sqrt(var) > 1.8;
}

namespace {
std::atomic<NativeSurfaceDownscaler> gNativeSurfaceDownscaler{nullptr};
}

void registerNativeSurfaceDownscaler(NativeSurfaceDownscaler fn) {
    gNativeSurfaceDownscaler.store(fn, std::memory_order_release);
}

lg::Image downscaleThumbnail(const lg::Image& source, int maxWidth) {
    const int sw = source.width();
    const int sh = source.height();
    if (!source || sw <= 0 || sh <= 0) return {};
    // Downscale directly from a locked native surface when registered, avoiding
    // lg::Image::pixels() which permanently materializes a full-res CPU copy.
    if (auto surf = source.nativeSurface()) {
        if (auto fn = gNativeSurfaceDownscaler.load(std::memory_order_acquire)) {
            std::vector<uint8_t> dst;
            int dw = 0, dh = 0;
            if (fn(*surf, maxWidth, dst, dw, dh))
                return lg::Image::fromPixels(dw, dh, dst, lg::PixelFormat::PremultipliedRGBA8);
        }
    }
#ifdef LG_HAS_IMAGE_REVISION
    const bool bgra = source.hasNativeBGRAStorage();
    const auto src = bgra ? source.bgraPixels() : source.pixels();
#else
    constexpr bool bgra = false;
    const auto src = source.pixels();
#endif
    const auto format = bgra ? lg::PixelFormat::PremultipliedBGRA8 : lg::PixelFormat::PremultipliedRGBA8;
    if (src.size() < size_t(sw) * size_t(sh) * 4u) return {};
    maxWidth = std::max(32, maxWidth);
    if (sw <= maxWidth) {
        // Return a detached immutable copy so future CEF outImage.update() calls never mutate it.
        return lg::Image::fromPixels(sw, sh, src, format);
    }
    const int dw = maxWidth;
    const int dh = std::max(1, int(std::lround(double(sh) * double(dw) / double(sw))));
    std::vector<uint8_t> dst(size_t(dw) * size_t(dh) * 4u, 255);
    downscaleThumbnailPixels(src.data(), size_t(sw) * 4u, sw, sh, dst.data(), dw, dh, false);
    return lg::Image::fromPixels(dw, dh, dst, format);
}

static std::string cacheKey(const std::string& norm) {
    uint64_t h1 = 14695981039346656037ull;
    uint64_t h2 = 1099511628211ull ^ 0x9E3779B97F4A7C15ull;
    for (unsigned char ch : norm) {
        h1 ^= ch;
        h1 *= 1099511628211ull;
        h2 = (h2 * 1315423911ull) ^ (ch + (h2 >> 17));
    }
    char buf[33];
    std::snprintf(buf, sizeof(buf), "%016llx%016llx",
                  static_cast<unsigned long long>(h1),
                  static_cast<unsigned long long>(h2));
    return std::string(buf);
}

std::string thumbnailUrlCacheKey(const std::string& url) {
    if (url.empty()) return {};
    // Strip fragment and lowercase scheme + authority while preserving exact path & query.
    std::string norm = url;
    if (size_t hash = norm.find('#'); hash != std::string::npos) norm.resize(hash);
    if (norm.empty()) return {};
    if (size_t schemeEnd = norm.find("://"); schemeEnd != std::string::npos) {
        size_t hostEnd = norm.find_first_of("/?", schemeEnd + 3);
        if (hostEnd == std::string::npos) hostEnd = norm.size();
        for (size_t i = 0; i < hostEnd; ++i)
            norm[i] = char(std::tolower(static_cast<unsigned char>(norm[i])));
        // Strip trailing slash on root URL ("https://example.com/" == "https://example.com").
        if (hostEnd + 1 == norm.size() && norm.back() == '/') norm.pop_back();
    }
    return cacheKey(norm);
}

std::vector<uint8_t> encodeThumbnailPng(const lg::Image& image) {
    const int w = image.width();
    const int h = image.height();
    // Never populate a shared image's lazy RGBA buffer on the writer thread.
    const bool bgra = image.hasNativeBGRAStorage();
    const auto px = bgra ? image.bgraPixels() : image.pixels();
    if (!image || w <= 0 || h <= 0 || px.size() < size_t(w) * size_t(h) * 4u) return {};

    // Build raw filtered RGB24 scanlines (filter type 0 = None).
    const size_t stride = 1u + size_t(w) * 3u;
    std::vector<uint8_t> raw(stride * size_t(h));
    for (int y = 0; y < h; ++y) {
        uint8_t* dst = raw.data() + size_t(y) * stride;
        dst[0] = 0u;
        const uint8_t* src = px.data() + size_t(y) * size_t(w) * 4u;
        for (int x = 0; x < w; ++x) {
            // Unpremultiply safely onto opaque RGB (tab pages are opaque).
            const uint8_t a = src[x * 4 + 3];
            if (a == 255 || a == 0) {
                dst[1 + x * 3 + 0] = src[x * 4 + (bgra ? 2 : 0)];
                dst[1 + x * 3 + 1] = src[x * 4 + 1];
                dst[1 + x * 3 + 2] = src[x * 4 + (bgra ? 0 : 2)];
            } else {
                dst[1 + x * 3 + 0] = uint8_t(std::min<int>(255, int(src[x * 4 + (bgra ? 2 : 0)]) * 255 / a));
                dst[1 + x * 3 + 1] = uint8_t(std::min<int>(255, int(src[x * 4 + 1]) * 255 / a));
                dst[1 + x * 3 + 2] = uint8_t(std::min<int>(255, int(src[x * 4 + (bgra ? 0 : 2)]) * 255 / a));
            }
        }
    }

    // Wrap raw scanlines in a valid zlib stream using uncompressed stored blocks (<= 65535 bytes each).
    std::vector<uint8_t> zstream;
    zstream.reserve(raw.size() + (raw.size() / 65535u + 2u) * 5u + 8u);
    zstream.push_back(0x78u);
    zstream.push_back(0x01u);
    size_t pos = 0;
    while (pos < raw.size()) {
        const size_t chunk = std::min<size_t>(65535u, raw.size() - pos);
        const bool last = (pos + chunk >= raw.size());
        zstream.push_back(last ? 0x01u : 0x00u);
        const uint16_t len = uint16_t(chunk);
        const uint16_t nlen = uint16_t(~len);
        zstream.push_back(uint8_t(len & 0xFFu));
        zstream.push_back(uint8_t((len >> 8) & 0xFFu));
        zstream.push_back(uint8_t(nlen & 0xFFu));
        zstream.push_back(uint8_t((nlen >> 8) & 0xFFu));
        zstream.insert(zstream.end(), raw.begin() + std::ptrdiff_t(pos), raw.begin() + std::ptrdiff_t(pos + chunk));
        pos += chunk;
    }
    appendBE32(zstream, adler32Bytes(raw));

    std::vector<uint8_t> png;
    png.reserve(zstream.size() + 64u);
    static constexpr uint8_t kSig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    png.insert(png.end(), kSig, kSig + 8);

    std::vector<uint8_t> ihdr;
    appendBE32(ihdr, uint32_t(w));
    appendBE32(ihdr, uint32_t(h));
    ihdr.push_back(8u); // bit depth
    ihdr.push_back(2u); // RGB24
    ihdr.push_back(0u); // deflate
    ihdr.push_back(0u); // adaptive filter
    ihdr.push_back(0u); // no interlace
    appendPngChunk(png, "IHDR", ihdr);
    appendPngChunk(png, "IDAT", zstream);
    appendPngChunk(png, "IEND", {});
    return png;
}

std::string fitOverviewCardTitle(lg::Renderer& renderer, const std::string& title, float maxWidthPt) {
    if (title.empty() || maxWidthPt <= 0.f) return {};
    constexpr float kSize = 12.0f;
    constexpr lg::FontWeight kWeight = lg::FontWeight::Semibold;
    auto measure = [&](const std::string& value) {
        const float width = renderer.measureTextWidth(value, kSize, kWeight);
        if (width > 0.f || value.empty()) return width;
        // A renderer without initialized fonts can report zero in headless builds.
        const auto count = std::count_if(value.begin(), value.end(), [](unsigned char ch) {
            return (ch & 0xC0u) != 0x80u;
        });
        return static_cast<float>(count) * kSize * .52f;
    };
    if (measure(title) <= maxWidthPt) return title;
    const std::string ell = "\xE2\x80\xA6"; // U+2026 ellipsis
    const float ellW = measure(ell);
    if (ellW >= maxWidthPt) return ell;
    // Binary search on UTF-8 codepoint boundaries for fast exact fitting.
    std::vector<size_t> cuts;
    cuts.reserve(title.size() + 1);
    for (size_t i = 0; i < title.size(); ++i) {
        if ((static_cast<unsigned char>(title[i]) & 0xC0u) != 0x80u) cuts.push_back(i);
    }
    cuts.push_back(title.size());
    size_t lo = 0, hi = cuts.size() - 1;
    while (lo + 1 < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (measure(title.substr(0, cuts[mid])) + ellW <= maxWidthPt)
            lo = mid;
        else
            hi = mid;
    }
    size_t end = cuts[lo];
    while (end > 0 && std::isspace(static_cast<unsigned char>(title[end - 1]))) --end;
    return title.substr(0, end) + ell;
}

TabThumbnailCache::TabThumbnailCache(std::string cacheDir, size_t maxMemoryEntries, size_t maxDiskEntries)
    : cacheDir_(std::move(cacheDir)),
      maxMemoryEntries_(std::max<size_t>(4, maxMemoryEntries)),
      maxDiskEntries_(std::max<size_t>(8, maxDiskEntries)) {}

TabThumbnailCache::~TabThumbnailCache() {
    flushDiskWrites();
    {
        std::lock_guard<std::mutex> lk(ioMu_);
        ioStop_ = true;
    }
    ioCv_.notify_all();
    if (ioThread_.joinable()) ioThread_.join();
}

void TabThumbnailCache::setCacheDirectory(std::string cacheDir) {
    if (cacheDir == cacheDir_) return;
    clearMemory();
    cacheDir_ = std::move(cacheDir);
}

void TabThumbnailCache::touchLru(const std::string& key) {
    std::erase(lru_, key);
    lru_.push_back(key);
    while (lru_.size() > maxMemoryEntries_) {
        memory_.erase(lru_.front());
        lru_.pop_front();
    }
}

static constexpr size_t historyBudget = 64 * 1024 * 1024;

void TabThumbnailCache::enqueueDiskWrite(const std::string& key, const lg::Image& thumb,
                                         std::shared_ptr<const std::vector<uint8_t>> encoded, bool history) {
    if (cacheDir_.empty() || key.empty() || (!thumb && !encoded)) return;
    std::lock_guard<std::mutex> lk(ioMu_);
    if (!ioThread_.joinable()) {
        ioStop_ = false;
        ioThread_ = std::thread([this] { diskWriterLoop(); });
    }
    PendingWrite job{cacheDir_, key, thumb, history ? 48 : maxDiskEntries_, std::move(encoded), history};
    for (auto& pending : ioQueue_) {
        if (pending.dir == cacheDir_ && pending.key == key && pending.history == history) {
            pending = std::move(job);
            ioCv_.notify_one();
            return;
        }
    }
    if (history) {
        auto bytes = [](const PendingWrite& w) {
            return w.encoded ? w.encoded->size() : size_t(w.image.width()) * w.image.height() * 4;
        };
        size_t total = bytes(job);
        for (const auto& w : ioQueue_) if (w.history) total += bytes(w);
        if (total > historyBudget || ioQueue_.size() >= 32) return;
    }
    if (ioQueue_.size() >= 32) ioQueue_.pop_front();
    ioQueue_.push_back(std::move(job));
    ioCv_.notify_one();
}

void TabThumbnailCache::flushDiskWrites() {
    waitForDiskWrites({});
}

void TabThumbnailCache::waitForDiskWrites(const std::string& key) {
    std::unique_lock<std::mutex> lk(ioMu_);
    if (!ioThread_.joinable()) return;
    ioCv_.wait(lk, [&] {
        if (key.empty()) return ioQueue_.empty() && ioInFlightKey_.empty();
        // An older file may still exist while its replacement is queued.
        // A swipe shouldn't have to wait for unrelated captures to finish.
        return ioInFlightKey_ != key && std::none_of(ioQueue_.begin(), ioQueue_.end(),
            [&](const PendingWrite& job) { return job.key == key; });
    });
}

void TabThumbnailCache::diskWriterLoop() {
    for (;;) {
        PendingWrite job;
        {
            std::unique_lock<std::mutex> lk(ioMu_);
            ioCv_.wait(lk, [&] { return ioStop_ || !ioQueue_.empty(); });
            if (ioQueue_.empty()) {
                if (ioStop_) break;
                continue;
            }
            job = std::move(ioQueue_.front());
            ioQueue_.pop_front();
            ioInFlightKey_ = job.key;
        }
        const auto png = job.encoded ? std::vector<uint8_t>{} : encodeThumbnailPng(job.image);
        const auto& data = job.encoded ? *job.encoded : png;
        if (!data.empty() && !job.dir.empty()) {
            std::error_code ec;
            fs::create_directories(job.dir, ec);
            if (!ec) {
                const fs::path target = fs::path(job.dir) / (job.key + (job.history ? ".preview" : ".png"));
                auto tmp = target;
                tmp += ".tmp";
                std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
                out.write(reinterpret_cast<const char*>(data.data()), std::streamsize(data.size()));
                out.close();
                if (out) {
                    fs::rename(tmp, target, ec);
                    if (ec) fs::remove(tmp, ec);
                    else pruneDiskDir(job.dir, job.maxDiskEntries, job.history);
                } else {
                    fs::remove(tmp, ec);
                }
            }
        }
        {
            std::lock_guard<std::mutex> lk(ioMu_);
            ioInFlightKey_.clear();
        }
        ioCv_.notify_all();
    }
}

lg::Image TabThumbnailCache::get(const std::string& url) {
    const std::string key = thumbnailUrlCacheKey(url);
    if (key.empty()) return {};
    if (auto it = memory_.find(key); it != memory_.end() && it->second) {
        touchLru(key);
        return it->second;
    }
    if (cacheDir_.empty()) return {};
    waitForDiskWrites(key);
    std::error_code ec;
    const fs::path path = fs::path(cacheDir_) / (key + ".png");
    if (!fs::exists(path, ec)) return {};
    lg::Image loaded = lg::loadImageFile(path);
    if (!loaded) return {};
    memory_[key] = loaded;
    touchLru(key);
    return loaded;
}

lg::Image TabThumbnailCache::put(const std::string& url, const lg::Image& frame, bool persistToDisk) {
    const std::string key = thumbnailUrlCacheKey(url);
    if (key.empty() || !isMeaningfulThumbnailFrame(frame)) return {};
    lg::Image thumb = downscaleThumbnail(frame, 560);
    if (!thumb) return {};
    memory_[key] = thumb;
    touchLru(key);
    if (persistToDisk && !cacheDir_.empty()) {
        enqueueDiskWrite(key, thumb);
    }
    return thumb;
}

void TabThumbnailCache::clearMemory() {
    flushDiskWrites();
    memory_.clear();
    lru_.clear();
}

void TabThumbnailCache::saveHistoryPreview(const std::string& visit, const std::string& url, const lg::Image& frozen,
                                           std::shared_ptr<const std::vector<uint8_t>> encoded) {
    if (visit.empty() || url.empty() || cacheDir_.empty()) return;
    // Keep native captures byte-for-byte. Other backends use full-size PNG.
    const auto key = cacheKey(visit + '\n' + url);
    if (encoded && !encoded->empty()) enqueueDiskWrite(key, {}, std::move(encoded), true);
    else if (frozen && !frozen.hasNativeSurface()) enqueueDiskWrite(key, frozen, {}, true);
}

lg::Image TabThumbnailCache::historyPreview(const std::string& visit, const std::string& url) {
    if (visit.empty() || url.empty() || cacheDir_.empty()) return {};
    const auto key = cacheKey(visit + '\n' + url);
    waitForDiskWrites(key);
    return lg::loadImageFile(fs::path(cacheDir_) / (key + ".preview"));
}

void TabThumbnailCache::clearHistoryPreviews() {
    flushDiskWrites();
    pruneDiskDir(cacheDir_, 0, true);
}

void TabThumbnailCache::pruneDiskDir(const std::string& dir, size_t maxEntries, bool history) {
    if (dir.empty()) return;
    std::error_code ec;
    struct Entry { fs::path path; fs::file_time_type mtime; uintmax_t bytes; };
    std::vector<Entry> files;
    uintmax_t total = 0;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const auto& de = *it;
        if (de.path().extension() != (history ? ".preview" : ".png")) continue;
        // Only cacheKey() filenames belong to this cache.
        const auto stem = de.path().stem().native();
        if (stem.size() != 32 || !std::all_of(stem.begin(), stem.end(), [](auto ch) {
                return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
            })) continue;
        std::error_code fileError;
        if (!fs::is_regular_file(de.symlink_status(fileError))) continue;
        const auto bytes = history ? de.file_size(fileError) : 0;
        if (fileError) continue;
        const auto modified = de.last_write_time(fileError);
        if (fileError) continue;
        total += bytes;
        files.push_back({de.path(), modified, bytes});
    }
    if (files.size() <= maxEntries && total <= historyBudget) return;
    std::sort(files.begin(), files.end(), [](const Entry& a, const Entry& b) { return a.mtime < b.mtime; });
    for (size_t i = 0; i < files.size() && (files.size() - i > maxEntries || total > historyBudget); ++i) {
        fs::remove(files[i].path, ec);
        total -= files[i].bytes;
    }
}

} // namespace safarium
