#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <map>
#include <vector>

namespace safarium {

// Real CEF scanlines, keyed by document pixel, not by wheel event. Reading
// backwards never consumes a row. A jump can leave holes between painted
// ranges, but cannot splice the two ranges together.
class ToolbarRows {
    struct Row {
        int x;
        std::vector<uint8_t> pixels;
    };
    std::map<int, Row> rows_;
    mutable std::vector<uint8_t> scratch_;
    size_t used_ = 0;
    int width_ = 0;
    static constexpr size_t budget = 32u << 20;
    static constexpr int group = 8;

    // A bit marks each group of eight identical RGBA pixels. Keep textured
    // groups verbatim, including alpha. The last short group is always raw.
    static size_t pack(const uint8_t* src, int width, uint8_t* bytes) {
        const int groups = width / group;
        const int mask = (groups + 7) / 8;
        std::memset(bytes, 0, mask);
        auto* dst = bytes + mask;
        for (int i = 0; i < groups; ++i) {
            uint32_t px[group];
            std::memcpy(px, src, sizeof(px));
            const uint32_t p0 = px[0];
            const uint32_t diff = (px[1] ^ p0) | (px[2] ^ p0) | (px[3] ^ p0) |
                                  (px[4] ^ p0) | (px[5] ^ p0) | (px[6] ^ p0) | (px[7] ^ p0);
            if (diff == 0) {
                bytes[i >> 3] |= uint8_t(1u << (i & 7));
                std::memcpy(dst, &p0, 4);
                dst += 4;
            } else {
                std::memcpy(dst, px, sizeof(px));
                dst += sizeof(px);
            }
            src += sizeof(px);
        }
        const int tail = (width % group) * 4;
        if (tail) std::memcpy(dst, src, tail);
        return size_t(dst - bytes) + tail;
    }

    static void unpack(const Row& row, int width, uint8_t* dst) {
        const int groups = width / group;
        const auto* mask = row.pixels.data();
        const auto* src = mask + (groups + 7) / 8;
        for (int i = 0; i < groups; ++i) {
            if (mask[i >> 3] & uint8_t(1u << (i & 7))) {
                uint32_t p0;
                std::memcpy(&p0, src, 4);
                uint32_t px[group] = {p0, p0, p0, p0, p0, p0, p0, p0};
                std::memcpy(dst, px, sizeof(px));
                src += 4;
            } else {
                std::memcpy(dst, src, group * 4);
                src += group * 4;
            }
            dst += group * 4;
        }
        const int tail = (width % group) * 4;
        if (tail) std::memcpy(dst, src, tail);
    }

public:
    void store(int y, int x, int width, const uint8_t* src, int count) {
        if (width != width_) {
            rows_.clear();
            used_ = 0;
            width_ = width;
        }
        const size_t need = size_t(width) * 4 + size_t((width / group + 7) / 8);
        if (scratch_.size() < need) scratch_.resize(need);
        auto hint = rows_.lower_bound(y);
        for (int i = 0; i < count; ++i, src += size_t(width) * 4) {
            const auto size = pack(src, width, scratch_.data());
            const int key = y + i;
            if (hint == rows_.end() || hint->first != key) {
                hint = rows_.emplace_hint(hint, key, Row{});
            }
            auto& row = hint->second;
            used_ -= row.pixels.capacity();
            row.x = x;
            row.pixels.assign(scratch_.data(), scratch_.data() + size);
            used_ += row.pixels.capacity();
            ++hint;
        }
        // Evict the most distant rows first, including map overhead in the
        // bound so a flat page cannot grow the index indefinitely.
        while (used_ + rows_.size() * (sizeof(Row) + 48) > budget) {
            auto victim = rows_.begin();
            auto last = std::prev(rows_.end());
            if (last->first - (y + count) > y - victim->first) victim = last;
            used_ -= victim->second.pixels.capacity();
            rows_.erase(victim);
        }
    }

    // On a discontinuous return, a reflow or late image load may have
    // replaced content at the old coordinates. Check the overlap if present.
    bool agrees(int y, int x, int width, const uint8_t* page, int height, int left, int right) const {
        if (width != width_ || rows_.empty()) return true;
        const size_t rowBytes = size_t(width) * 4;
        if (scratch_.size() < rowBytes) scratch_.resize(rowBytes);
        for (int i = 0; i < std::min(height, 32); i += 4) {
            auto it = rows_.find(y + i);
            if (it == rows_.end() || it->second.x != x) continue;
            unpack(it->second, width, scratch_.data());
            if (std::memcmp(scratch_.data() + left * 4, page + (i * width + left) * 4,
                            (width - left - right) * 4)) return false;
        }
        return true;
    }

    // Only restore the contiguous suffix directly touching the web view.
    // A fixed rail and newly exposed columns after a pan use the live edge.
    int restore(int y, int x, int width, int depth, uint8_t* strip,
                const uint8_t* edge, int left, int right) const {
        if (width_ != width) return 0;
        auto it = rows_.lower_bound(y);
        int count = 0;
        while (count < depth && it != rows_.begin()) {
            --it;
            if (it->first != y - count - 1) break;
            const int dx = x - it->second.x;
            if (dx >= width || dx <= -width) break;
            ++count;
            auto* dst = strip + size_t(depth - count) * width * 4;
            unpack(it->second, width, dst);
            if (dx > 0) std::memmove(dst, dst + dx * 4, (width - dx) * 4);
            if (dx < 0) std::memmove(dst - dx * 4, dst, (width + dx) * 4);
            const int start = std::max(left, -dx);
            const int end = width - std::max(right, dx);
            std::memcpy(dst, edge, start * 4);
            std::memcpy(dst + end * 4, edge + end * 4, (width - end) * 4);
        }
        return count;
    }
};

// Preserves the underlying page's toolbar color whenever a full-viewport
// modal/lightbox overlay (including zoom inside that overlay) covers the page,
// while guarding against an OSR OnPaint frame arriving 1-2 frames ahead of the
// renderer's sx.telemetry(viewportOverlay=true) IPC message.
struct OverlayChromeKeeper {
    struct Color {
        float r = 1.f, g = 1.f, b = 1.f, a = 1.f;
    };

    uint64_t navigation = 0;
    bool hasSaved = false;
    Color saved{};
    float savedScrollY = 0.f;

    bool hasPending = false;
    Color pending{};
    double pendingSince = 0.0;

    void reset() { *this = {}; }

    static float channelJump(const Color& a, const Color& b) {
        return std::max({std::abs(a.r - b.r), std::abs(a.g - b.g), std::abs(a.b - b.b)});
    }

    Color resolve(Color live, uint64_t navRevision, float scrollY, bool overlayActive, double nowSeconds,
                  Color fallbackBg = {0.f, 0.f, 0.f, 0.f}) {
        if (!hasSaved || navigation != navRevision) {
            navigation = navRevision;
            if (overlayActive && fallbackBg.a > 0.5f) {
                saved = fallbackBg;
                savedScrollY = scrollY;
                hasSaved = true;
                hasPending = false;
                return saved;
            }
            saved = live;
            savedScrollY = scrollY;
            hasSaved = true;
            hasPending = false;
            return live;
        }
        if (overlayActive) {
            hasPending = false;
            return saved;
        }
        const bool scrolled = std::abs(scrollY - savedScrollY) > 1.f;
        const float jump = channelJump(live, saved);
        // Commit immediately on scroll or gradual change; hold sudden zero-scroll
        // jumps briefly (120ms) before overwriting `saved` so an early OnPaint
        // of a newly opened lightbox cannot overwrite the pre-overlay color
        // before sx.telemetry arrives, while still displaying `live` immediately
        // when no overlay is open (e.g. an intentional theme toggle).
        if (scrolled || jump < 0.14f) {
            saved = live;
            savedScrollY = scrollY;
            hasPending = false;
        } else {
            if (!hasPending || channelJump(live, pending) > 0.05f) {
                pending = live;
                pendingSince = nowSeconds;
                hasPending = true;
            } else if (nowSeconds - pendingSince >= 0.12) {
                saved = live;
                savedScrollY = scrollY;
                hasPending = false;
            }
        }
        return live;
    }
};

} // namespace safarium
