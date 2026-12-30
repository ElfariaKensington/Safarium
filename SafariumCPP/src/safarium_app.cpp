#include "swift_bridge.hpp"
#include "store_json.hpp"
#include "distraction_scripts.hpp"
#include "reader_mode.hpp"
#include "reader_session.hpp"
#include "safarium_app.hpp"
#include "welcome.hpp"
#include "scroll_units.hpp"
#include "system_wheel.hpp"
#include "browser_backdrop.hpp"
#include "SXPrivacyEngine.h"
#include "browser_ui_fonts.hpp"
#include "toolbar_menu_style.hpp"
#include "menu_dismissal.hpp"
#include "bookmark_import.hpp"
#include "extension_import_job.hpp"
#ifdef __APPLE__
#include "platform_macos.hpp"
#include "external_open_mac.hpp"
#include "extension_runtime_mac.hpp"
#include "site_permission_mac.hpp"
#include "web_scroller_mac.hpp"
#include "cef_surface_mac.hpp"
extern "C" void SafariumExtensionPopupSize(const char*, int*, int*, bool);
#endif
#include "tab_drop_window.hpp"
#include "download_dock.hpp"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <random>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#include "window_shadow_win.hpp"
#endif

namespace safarium {

using namespace lg;
using A = BrowserToolbar::Action;

namespace {

Vec4 sidebarClip(Rect bounds, Vec4 parent) {
    if (parent.z <= 0 || parent.w <= 0) return {bounds.x, bounds.y, std::max(0.f, bounds.w), std::max(0.f, bounds.h)};
    const float left = std::max(bounds.x, parent.x);
    const float top = std::max(bounds.y, parent.y);
    return {left, top, std::max(0.f, std::min(parent.x + parent.z, bounds.right()) - left),
                       std::max(0.f, std::min(parent.y + parent.w, bounds.bottom()) - top)};
}

// The Windows Swift bridge is loaded from the application directory. Keep the
// module alive for the lifetime of the process, since its runtime owns state.
std::string resolveShellInput(SearchEngineId engine, const std::string& input) {
#if defined(_WIN32) && defined(SAFARIUM_SWIFT_BRIDGE)
    using Normalize = int32_t (__cdecl *)(const char*, char*, int32_t, int32_t);
    static const auto normalize = reinterpret_cast<Normalize>(swiftBridgeSymbol("safarium_normalize_url"));
    if (normalize && input.find('\0') == std::string::npos && input.size() < 1024 * 1024) {
        std::vector<char> output(input.size() * 4 + 256);
        int32_t size = normalize(input.c_str(), output.data(), static_cast<int32_t>(output.size()), static_cast<int32_t>(engine));
        if (size > 0 && static_cast<size_t>(size) < output.size()) {
            std::string result(output.data(), size);
            // Script URLs typed into the address bar must remain search queries.
            auto colon = result.find(':');
            std::string scheme = result.substr(0, colon);
            std::transform(scheme.begin(), scheme.end(), scheme.begin(),
                [](unsigned char c) { return char(std::tolower(c)); });
            if (scheme != "javascript") return result;
        }
    }
#endif
    return BrowserSettingsStore::resolveInputToUrl(engine, input);
}

// The Swift application icon is an ICNS containing the original PNG artwork.
// Decode its 128pt representation on every platform without a drawn substitute.
Image loadAppIconArtwork(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    auto length = file.tellg();
    if (length < 8 || length > 16 * 1024 * 1024) return {};
    std::vector<uint8_t> bytes(size_t(length), 0);
    if (!file.seekg(0).read(reinterpret_cast<char*>(bytes.data()), length) ||
        std::string_view(reinterpret_cast<const char*>(bytes.data()), 4) != "icns") return {};
    for (size_t offset = 8; offset + 8 <= bytes.size();) {
        const auto type = std::string_view(reinterpret_cast<const char*>(bytes.data() + offset), 4);
        size_t size = (size_t(bytes[offset+4]) << 24) | (size_t(bytes[offset+5]) << 16) |
                      (size_t(bytes[offset+6]) << 8) | bytes[offset+7];
        if (size < 8 || size > bytes.size() - offset) break;
        if (type == "ic07") return loadImage(std::span(bytes).subspan(offset + 8, size - 8));
        offset += size;
    }
    return {};
}

std::string selectorJson(const DistractionControlStore& store, const std::string& host) {
    std::string selectors = "[";
    for (const auto& selector : store.selectorsForHost(host)) {
        if (selectors.size() > 1) selectors.push_back(',');
        selectors += Json::escape(selector, true);
    }
    return selectors + "]";
}

float evalCubicBezier(float t, float x1, float y1, float x2, float y2) {
    t = clampf(t, 0.0f, 1.0f);
    float u = t;
    for (int i = 0; i < 8; ++i) {
        float inv = 1.0f - u;
        float x = 3.0f * inv * inv * u * x1 + 3.0f * inv * u * u * x2 + u * u * u;
        float dx = 3.0f * inv * inv * x1 + 6.0f * inv * u * (x2 - x1) + 3.0f * u * u * (1.0f - x2);
        if (std::fabs(dx) < 1e-6f) break;
        u = clampf(u - (x - t) / dx, 0.0f, 1.0f);
    }
    float inv = 1.0f - u;
    return 3.0f * inv * inv * u * y1 + 3.0f * inv * u * u * y2 + u * u * u;
}

float easeFocusRing(float t) { return evalCubicBezier(t, 0.22f, 1.00f, 0.36f, 1.00f); }
float easeFindHide(float t)  { return evalCubicBezier(t, 0.40f, 0.00f, 0.20f, 1.00f); }
float easeTint(float t)      { return evalCubicBezier(t, 0.25f, 0.10f, 0.25f, 1.00f); }
float easeOut(float t)       { return evalCubicBezier(t, 0.00f, 0.00f, 0.58f, 1.00f); }
float easeIn(float t)        { return evalCubicBezier(t, 0.42f, 0.00f, 1.00f, 1.00f); }

float criticallyDampedProgress(float elapsed, float duration = 0.35f, float omega = 20.5f) {
    if (duration <= 0.0f) return 1.0f;
    float t = clampf(elapsed, 0.0f, duration);
    float wt = omega * t;
    float wD = omega * duration;
    float num = 1.0f - (1.0f + wt) * std::exp(-wt);
    float den = 1.0f - (1.0f + wD) * std::exp(-wD);
    if (den < 1e-6f) return 1.0f;
    return clampf(num / den, 0.0f, 1.0f);
}

float easeOverviewExp(float u) {
    u = clampf(u, 0.0f, 1.0f);
    constexpr float kExp = 3.8f;
    float raw = 1.0f - std::exp(-kExp * u);
    float norm = 1.0f - std::exp(-kExp);
    return clampf(raw / norm, 0.0f, 1.0f);
}

Vec4 lerpVec4(const Vec4& a, const Vec4& b, float t) {
    return {lerpf(a.x, b.x, t), lerpf(a.y, b.y, t), lerpf(a.z, b.z, t), lerpf(a.w, b.w, t)};
}

// Pulling the document down exposes its canvas behind the glass. Ease
// from the header sample over the first 24 points of displacement. Derive
// the mix from position so reversing a gesture retraces the same colors.
constexpr float toolbarRevealDistance = 24.f;
uint64_t paintRevision(const Image& frame) {
#ifdef LG_HAS_IMAGE_REVISION
    return frame.revision();
#else
    return 0; // Older LiquidGlass builds must always read the current pixels.
#endif
}

uint64_t slotTopEdgeKey(const SafariumApp* app, uint64_t slotId, uint64_t navRevision) {
    return (reinterpret_cast<uintptr_t>(app) * 11400714819323198485ull) ^ (slotId << 16) ^ (navRevision & 0xFFFFull);
}

// Sample below the first few points where pages draw thin loading strips.
constexpr int toolbarSampleInset = 8;
Vec4 webTopEdgeColor(const Image& frame, Vec4 background, float pull = 0.f,
                     int dirtyMinY = 0, uint64_t slotKey = 0,
                     bool allowCachedDuringGesture = false,
                     std::span<const uint8_t> preReadRgba = {}) {
    if (pull >= toolbarRevealDistance) return background;
    if (!frame || frame.width() <= 0 || frame.height() <= 0) return background;
    const int width = frame.width();
    const int height = std::min(frame.height(), 12);
    const size_t neededBytes = size_t(width) * size_t(height) * 4u;
    static thread_local uint64_t cachedColorRevision = 0;
    static thread_local uint64_t cachedColorSlotKey = 0;
    static thread_local int cachedColorW = 0, cachedColorH = 0;
    static thread_local Vec4 cachedColorBg{};
    static thread_local Vec4 cachedSampledColor{};
    const auto frameRev = paintRevision(frame);
    const bool bgSame = std::fabs(background.x - cachedColorBg.x) < 0.001f &&
                        std::fabs(background.y - cachedColorBg.y) < 0.001f &&
                        std::fabs(background.z - cachedColorBg.z) < 0.001f &&
                        std::fabs(background.w - cachedColorBg.w) < 0.001f;
    if (preReadRgba.empty() && frameRev != 0 && slotKey != 0 &&
        frameRev == cachedColorRevision && slotKey == cachedColorSlotKey &&
        width == cachedColorW && height == cachedColorH && bgSame &&
        (allowCachedDuringGesture || dirtyMinY >= height || !frame.hasNativeSurface() || frameRev == cachedColorRevision)) {
        const float t = clampf(pull / toolbarRevealDistance, 0.f, 1.f);
        const float reveal = t * t * (3.f - 2.f * t);
        return lerpVec4(cachedSampledColor, background, reveal);
    }
    static thread_local std::vector<uint8_t> topRows;
    std::span<const uint8_t> pixels;
    if (preReadRgba.size() >= neededBytes) {
        pixels = preReadRgba;
    } else if (frame.hasNativeSurface() || frame.hasNativeBGRAStorage()) {
        static thread_local uint64_t sampledRevision = 0;
        static thread_local uint64_t sampledSlotKey = 0;
        static thread_local int sampledWidth = 0;
        static thread_local int sampledHeight = 0;
        const auto revision = paintRevision(frame);
        const bool sameSlotAndSize = slotKey != 0 && slotKey == sampledSlotKey &&
                                     width == sampledWidth && height == sampledHeight &&
                                     topRows.size() >= size_t(width) * size_t(height) * 4u;
        const bool topClean = sameSlotAndSize && sampledRevision != 0 && dirtyMinY >= height;
        if (allowCachedDuringGesture && sameSlotAndSize && sampledRevision != 0) {
            pixels = topRows;
        } else if (!sameSlotAndSize || !revision || (revision != sampledRevision && !topClean)) {
            sampledRevision = 0;
            if (!frame.readTopRowsRGBA(height, topRows)) return background;
            sampledRevision = revision;
            sampledSlotKey = slotKey;
            sampledWidth = width;
            sampledHeight = height;
            pixels = topRows;
        } else {
            if (topClean) sampledRevision = revision;
            pixels = topRows;
        }
    } else {
        pixels = frame.pixels();
    }
    if (pixels.size() < size_t(width) * size_t(height) * 4u) return background;
    constexpr int columns = 64;
    constexpr int rows = 4;
    float sR[columns * rows], sG[columns * rows], sB[columns * rows];
    int count = 0;
    Vec4 allSum{};
    float allChromaSq = 0.f;
    const int firstRow = height >= toolbarSampleInset + rows ? toolbarSampleInset : 0;
    for (int y = 0; y < rows; ++y) {
        const int row = firstRow + (2 * y + 1) * (height - firstRow) / (2 * rows);
        for (int x = 0; x < columns; ++x) {
            const int column = std::min((2 * x + 1) * width / (2 * columns), width - 1);
            const size_t i = (size_t(row) * size_t(width) + size_t(column)) * 4u;
            const float a = pixels[i + 3] / 255.f;
            if (a <= .05f) continue;
            const float red = clampf((pixels[i] / 255.f) / a, 0.f, 1.f);
            const float green = clampf((pixels[i + 1] / 255.f) / a, 0.f, 1.f);
            const float blue = clampf((pixels[i + 2] / 255.f) / a, 0.f, 1.f);
            sR[count] = red;
            sG[count] = green;
            sB[count] = blue;
            ++count;
            allSum.x += red;
            allSum.y += green;
            allSum.z += blue;
            allChromaSq += (red - green) * (red - green) + (green - blue) * (green - blue);
            allSum.w += 1.f;
        }
    }
    if (count < 1) return background;
    // Reject minority foreground text/glyph pixels crossing the top seam (especially while zoomed)
    // by blending toward the median cluster as its share grows. A binary
    // majority cut would flash when video pixels move through that boundary.
    float mR[columns * rows], mG[columns * rows], mB[columns * rows];
    std::memcpy(mR, sR, size_t(count) * sizeof(float));
    std::memcpy(mG, sG, size_t(count) * sizeof(float));
    std::memcpy(mB, sB, size_t(count) * sizeof(float));
    const int mid = count / 2;
    std::nth_element(mR, mR + mid, mR + count);
    std::nth_element(mG, mG + mid, mG + count);
    std::nth_element(mB, mB + mid, mB + count);
    const float medR = mR[mid], medG = mG[mid], medB = mB[mid];

    Vec4 inSum{};
    float inChromaSq = 0.f;
    int inCount = 0;
    for (int k = 0; k < count; ++k) {
        const float dist = std::fabs(sR[k] - medR) + std::fabs(sG[k] - medG) + std::fabs(sB[k] - medB);
        if (dist <= 0.36f) {
            inSum.x += sR[k];
            inSum.y += sG[k];
            inSum.z += sB[k];
            inChromaSq += (sR[k] - sG[k]) * (sR[k] - sG[k]) + (sG[k] - sB[k]) * (sG[k] - sB[k]);
            ++inCount;
        }
    }
    auto tintSample = [&](Vec4 sum, float chromaSquared, float limit) {
        const Vec4 color{sum.x / sum.w, sum.y / sum.w, sum.z / sum.w, 1.f};
        // Multicolored artwork belongs in local blur, not the whole tint.
        const float rg = color.x - color.y, gb = color.y - color.z;
        const float variance = std::max(0.f, chromaSquared / sum.w - rg * rg - gb * gb);
        return lerpVec4(color, background, clampf(variance / limit, 0.f, 1.f));
    };
    Vec4 sampled = tintSample(allSum, allChromaSq, .012f);
    const float majority = clampf((float(inCount) / count - .48f) / .16f, 0.f, 1.f);
    if (majority > 0.f) {
        inSum.w = float(inCount);
        sampled = lerpVec4(sampled, tintSample(inSum, inChromaSq, .030f),
                          majority * majority * (3.f - 2.f * majority));
    }
    if (preReadRgba.empty() && frameRev != 0 && slotKey != 0) {
        cachedColorRevision = frameRev;
        cachedColorSlotKey = slotKey;
        cachedColorW = width;
        cachedColorH = height;
        cachedColorBg = background;
        cachedSampledColor = sampled;
    }
    const float t = clampf(pull / toolbarRevealDistance, 0.f, 1.f);
    const float reveal = t * t * (3.f - 2.f * t);
    return lerpVec4(sampled, background, reveal);
}

// At the document origin, sample below thin loading strips but above the
// header's navigation labels and search fields.
// Keep a small color profile instead of extending individual glyph pixels.
Vec4 documentTopColors(const uint8_t* page, int width, int rows, Vec4 canvas,
                       float pull, Image& colors) {
    constexpr int columns = 96, levels = 4;
    const float t = clampf(pull / toolbarRevealDistance, 0.f, 1.f);
    const float reveal = t * t * (3.f - 2.f * t);
    Vec4 samples[columns]{};
    Vec4 sum{};
    for (int x = 0; x < columns; ++x) {
        // The median of five samples rejects narrow strokes and borders.
        uint8_t channels[3][5];
        for (int i = 0; i < 5; ++i) {
            const int sx = ((10*x + 2*i + 1) * width) / (10 * columns);
            const int sy = std::min(rows - 1, toolbarSampleInset + i);
            const auto* pixel = page + (size_t(sy) * width + sx) * 4;
            const float a = pixel[3] / 255.f;
            const float base[3] = {canvas.x * 255.f, canvas.y * 255.f, canvas.z * 255.f};
            for (int c = 0; c < 3; ++c) {
                const float comp = pixel[c] + base[c] * (1.f - a);
                channels[c][i] = uint8_t(std::clamp(comp + .5f, 0.f, 255.f));
            }
        }
        for (auto& channel : channels) std::sort(channel, channel + 5);
        const Vec4 color = Vec4::rgba(channels[0][2]/255.f, channels[1][2]/255.f, channels[2][2]/255.f, 1.f);
        samples[x] = lerpVec4(color, canvas, reveal);
        sum.x += samples[x].x;
        sum.y += samples[x].y;
        sum.z += samples[x].z;
    }
    // Diffuse horizontally towards the top of the glass. The last level
    // stays aligned with the page. Linear sampling fills the space between.
    uint8_t rgba[levels * columns * 4];
    for (int y = 0; y < levels; ++y) {
        const int radius = levels - y - 1;
        for (int x = 0; x < columns; ++x) {
            Vec4 local{};
            for (int i = -radius; i <= radius; ++i) {
                const auto& v = samples[std::clamp(x+i, 0, columns-1)];
                local.x += v.x;
                local.y += v.y;
                local.z += v.z;
            }
            const float scale = 255.f / (2*radius + 1);
            auto* dst = rgba + (y*columns + x)*4;
            dst[0] = uint8_t(local.x * scale + .5f);
            dst[1] = uint8_t(local.y * scale + .5f);
            dst[2] = uint8_t(local.z * scale + .5f);
            dst[3] = 255;
        }
    }
    if (!colors) colors = Image::fromPixels(columns, levels, rgba, PixelFormat::PremultipliedRGBA8);
    else if (std::memcmp(colors.pixels().data(), rgba, sizeof rgba) != 0)
        colors.update(rgba, PixelFormat::PremultipliedRGBA8);
    return Vec4::rgba(sum.x / columns, sum.y / columns, sum.z / columns, 1.f);
}

// Scroll telemetry may lead or trail the corresponding paint. A flat
// background or a repaint is not evidence of motion.
std::optional<int> paintedScrollDelta(const uint8_t* previous, const uint8_t* current,
                                      int width, int ahead, int left, int right,
                                      int offset, int reported, bool jpeg) {
    const size_t stride = size_t(width) * 4;
    const size_t bytes = size_t(width - left - right) * 4;
    auto matches = [&](int dy) {
        const int overlap = ahead - std::abs(dy);
        if (dy == 0 || dy < -offset || overlap < 48) return false;
        const auto* a = previous + std::max(0, dy) * stride + left * 4;
        const auto* b = current + std::max(0, -dy) * stride + left * 4;
        bool varied = false;
        for (int i = 0; i < 8; ++i) {
            const size_t row = ((2*i + 1) * overlap / 16) * stride;
            if (std::memcmp(a + row, b + row, bytes)) return false;
            if (!varied && std::memcmp(a, a + row, bytes)) varied = true;
        }
        if (!varied) return false;
        if (!left && !right) return !std::memcmp(a, b, overlap * stride);
        for (int i = 0; i < overlap; ++i)
            if (std::memcmp(a + i * stride, b + i * stride, bytes)) return false;
        return true;
    };
    // Prefer the position supplied by Chromium on repeating patterns.
    if (matches(reported)) return reported;
    for (int d = 1; d <= ahead / 2; ++d) {
        if (matches(reported - d)) return reported - d;
        if (matches(reported + d)) return reported + d;
    }
    // A native JPEG can be captured a few frames after the request. The
    // same rows in two different compression blocks rarely match byte for
    // byte. Check a bounded grid for vertically varied, near-identical rows.
    if (!jpeg || !reported) return std::nullopt;
    constexpr int cols = 8, rows = 16;
    int best = 3 * rows * cols;
    std::optional<int> result;
    auto distance = [](const uint8_t* a, const uint8_t* b) {
        return std::max({std::abs(a[0] - b[0]), std::abs(a[1] - b[1]), std::abs(a[2] - b[2])});
    };
    auto compare = [&](int dy) {
        const int overlap = ahead - std::abs(dy);
        if (!dy || dy < -offset || overlap < 96) return;
        const auto* a = previous + std::max(0, dy) * stride;
        const auto* b = current + std::max(0, -dy) * stride;
        int error = 0, varied = 0;
        for (int i = 0; i < rows; ++i) {
            const size_t row = ((2 * i + 1) * overlap / (2 * rows)) * stride;
            for (int j = 0; j < cols; ++j) {
                const int x = (left + (2 * j + 1) * (width - left - right) / (2 * cols)) * 4;
                error += distance(a + row + x, b + row + x);
                if (error >= best) return;
                if (distance(a + row + x, a + x) > 20) ++varied;
            }
        }
        if (varied < rows * cols / 4) return;
        result = dy;
        best = error;
    };
    compare(reported);
    for (int d = 1; best && d <= ahead / 4; ++d) {
        compare(reported - d);
        compare(reported + d);
    }
    return result;
}

// The CEF frame includes fixed and sticky site navigation. A vertical edge
// that stays at the same screen position while the document moves belongs
// to that header. Plain matching background rows alone are inconclusive.
bool hasStationaryHeader(const uint8_t* previous, const uint8_t* current, int width,
                         int rows, int left, int right) {
    const size_t stride = size_t(width) * 4;
    const int step = std::max(1, width / 256);
    auto contrast = [](const uint8_t* a, const uint8_t* b) {
        return std::max({std::abs(a[0] - b[0]), std::abs(a[1] - b[1]), std::abs(a[2] - b[2])});
    };
    // Compare two-point bands, ignoring the already identified side rails.
    for (int y = 4; y < rows; y += 4) {
        int stationary = 0, moving = 0;
        for (int x = left + step / 2; x < width - right; x += step) {
            const size_t i = y * stride + x * 4;
            const size_t above = i - 4 * stride;
            if (contrast(previous + i, current + i) > 12) ++moving;
            else if (contrast(previous + above, previous + i) > 24 &&
                     contrast(previous + above, current + above) <= 12) ++stationary;
        }
        if (moving >= 4 && moving > stationary) return false;
        if (stationary >= 4) return true;
    }
    return false;
}

// CEF can skip the space above a jump entirely. Fill just the missing
// part of the display strip. This result never enters the document cache.
void extendToolbarEdge(uint8_t* strip, int width, int depth, int count,
                       const uint8_t* page, int left, int right, Vec4 canvas, bool refractive) {
    const int gap = depth - count;
    const size_t stride = size_t(width) * 4;
    auto* edge = strip + gap * stride;
    auto sample = [&](int y) {
        return y < count ? edge + y * stride : page + (y - count) * stride;
    };
    // A card starting below a continuous gutter must not bleed back up
    // through it. Follow flat runs at the seam and check for support in
    // the page below. An isolated horizontal rule has no such support.
    const auto* seam = sample(0);
    const int samples = std::min(24, gap);
    const auto* below = sample(samples - 1);
    constexpr int minRun = 2 * 16; // Ignore strokes narrower than 16 points.
    std::vector<uint8_t> gutter(width);
    for (int x = 0; x < width;) {
        const int start = x;
        int support = 0;
        do {
            if (!std::memcmp(seam + 4*x, below + 4*x, 4)) ++support;
            ++x;
        } while (x < width && !std::memcmp(seam + 4*start, seam + 4*x, 4));
        if (x - start < minRun) continue;
        // A full-width image can leave no side margins to sample.
        const auto* p = seam + 4*start;
        const bool onCanvas = canvas.w > 0 && std::abs(p[0] - canvas.x * 255) <= 1 &&
                              std::abs(p[1] - canvas.y * 255) <= 1 && std::abs(p[2] - canvas.z * 255) <= 1;
        if (onCanvas || support >= minRun)
            std::fill(gutter.begin() + start, gutter.begin() + x, 1);
    }
    if (refractive) {
        // Use the live edge as a short curved reflection. Do not bake any
        // blur into Liquid Glass: the shader already applies the user's frost.
        // Keep the reflection inside artwork crossing the seam. Flat gutters,
        // fixed rails and isolated strokes should not reflect labels or icons.
        std::vector<uint8_t> base(seam, seam + stride);
        std::fill_n(gutter.begin(), left, 1);
        std::fill_n(gutter.end() - right, right, 1);
        // A label has a common background around its strokes, even when
        // the first scanline intersects the text. Look on both sides and
        // below it. A photo usually has no such dominant color.
        constexpr int block = 16;
        for (int start = left; start < width - right; start += block) {
            const int end = std::min(start + block, width - right);
            const int center = (start + end) / 2;
            const uint8_t* patches[35];
            int n = 0;
            for (int y : {3, 7, 13, 23, 37}) {
                const auto* row = sample(std::min(y, depth - 1));
                for (int i = -3; i <= 3; ++i)
                    patches[n++] = row + 4 * std::clamp(center + 10*i, left, width - right - 1);
            }
            auto same = [](const uint8_t* a, const uint8_t* b) {
                return std::abs(a[0]-b[0]) <= 5 && std::abs(a[1]-b[1]) <= 5 && std::abs(a[2]-b[2]) <= 5;
            };
            const uint8_t* background = nullptr;
            int support = 0;
            for (auto* candidate : patches) {
                int votes = 0;
                for (auto* p : patches) votes += same(p, candidate);
                if (votes > support) {
                    background = candidate;
                    support = votes;
                }
                if (support > n / 2) break;
            }
            if (support < n / 3) continue;
            for (int x = start; x < end; ++x) {
                if (!gutter[x]) std::memcpy(base.data() + 4*x, background, 4);
                gutter[x] = 1;
            }
        }
        for (int y = 0; y < gap; ++y) {
            auto* dst = edge - (y + 1) * stride;
            const auto* reflected = sample(y * 36 / (36 + y));
            for (int x = 0; x < width; ++x)
                std::memcpy(dst + 4*x, (gutter[x] ? base.data() : reflected) + 4*x, 4);
        }
        return;
    }
    std::memcpy(edge - stride, seam, stride);
    for (int y = 1; y < gap; ++y) {
        auto* dst = edge - (y + 1) * stride;
        const auto* src = dst + stride;
        // Soften detail that actually crosses the edge as it recedes into
        // the glass. Keep the kernel local even with a tall favorites bar.
        const size_t step = std::min(width / 2, 1 + y % 3) * 4;
        std::memcpy(dst, src, step);
        std::memcpy(dst + stride - step, src + stride - step, step);
        for (size_t i = step; i < stride - step; ++i)
            dst[i] = uint8_t((src[i-step] + 2*src[i] + src[i+step] + 1 + (y & 1)) / 4);
        if (y < samples) {
            const auto* next = sample(y);
            const int weight = std::min(y + 1, 8);
            // A glyph crossing the seam has background on both sides.
            // Reject those narrow peaks while preserving an image boundary
            // (where the center already agrees with one of its neighbors).
            const size_t reach = 4 * std::min(width / 2, y);
            for (size_t i = left * 4; i < stride - right * 4; ++i) {
                if (gutter[i / 4]) continue;
                const auto a = next[i < reach ? i : i - reach];
                const auto b = next[i + reach < stride ? i + reach : i];
                const int color = std::clamp(next[i], std::min(a,b), std::max(a,b));
                dst[i] = uint8_t(((weight - 1) * dst[i] + color + weight / 2) / weight);
            }
        }
    }
}

Rect lerpRect(const Rect& a, const Rect& b, float t) {
    return {lerpf(a.x, b.x, t), lerpf(a.y, b.y, t), lerpf(a.w, b.w, t), lerpf(a.h, b.h, t)};
}

} // namespace

std::string SafariumApp::safariumHomeDir() {
#ifdef _WIN32
    if (const char* u = std::getenv("USERPROFILE"); u && *u) return u;
    const char* d = std::getenv("HOMEDRIVE");
    const char* p = std::getenv("HOMEPATH");
    if (d && p) return std::string(d) + p;
    return ".";
#else
    if (const char* h = std::getenv("HOME"); h && *h) return h;
    return ".";
#endif
}

namespace {

std::string ellipsizeLabel(const std::string& s, size_t maxChars) {
    if (s.size() <= maxChars) return s;
    if (maxChars <= 3) return s.substr(0, maxChars);
    return s.substr(0, maxChars - 1) + "…";
}

static std::vector<std::string> wrapTextLines(const std::string& text, size_t maxChars, size_t maxLines) {
    std::vector<std::string> lines;
    if (text.empty() || maxChars < 4 || maxLines == 0) return lines;
    size_t pos = 0;
    while (pos < text.size() && lines.size() < maxLines) {
        while (pos < text.size() && text[pos] == ' ') ++pos;
        if (pos >= text.size()) break;
        if (text.size() - pos <= maxChars) {
            lines.push_back(text.substr(pos));
            pos = text.size();
            break;
        }
        if (lines.size() + 1 == maxLines) {
            lines.push_back(ellipsizeLabel(text.substr(pos), maxChars));
            break;
        }
        size_t end = pos + maxChars;
        size_t sp = text.rfind(' ', end);
        if (sp != std::string::npos && sp > pos) {
            lines.push_back(text.substr(pos, sp - pos));
            pos = sp + 1;
        } else {
            lines.push_back(text.substr(pos, maxChars));
            pos = end;
        }
    }
    return lines;
}

static float extensionDetailPrivateRowY(const std::string& desc, float paneTop) {
    auto lines = wrapTextLines(desc, 44, 3);
    float descStartY = paneTop + 104.0f;
    float descLineH = 16.0f;
    return descStartY + (float)std::max<size_t>(1, lines.size()) * descLineH + 10.0f;
}

} // namespace

std::string SafariumApp::extractDomain(const std::string& url) {
    return BrowserSettingsStore::normalizeHost(url);
}

ToolbarArtwork SafariumApp::makeDomainArtwork(const std::string& domain, SiteFavicon pageIcon) {
    return [this, domain, pageIcon](const ElementContext& c, DrawList& out, Rect r, float a) {
        if (auto icon = pageIcon ? pageIcon : domainFavicon(domain)) {
            icon.draw(out, r, c.darkMode && c.windowActive, 1, {}, a);
        } else {
            putTextCmd(c, out, "sf:globe", r.center().x, r.center().y, std::min(15.f, r.w),
                       FontWeight::Regular, toolbarInk(c, .6f * a), 1, 1);
        }
    };
}

Image SafariumApp::currentAppIcon() {
#ifdef __APPLE__
    if (settingsStore_.data().useStockSafariAppIcon) {
        if (!images_.count("stockAppIcon")) {
            auto icon = loadAppIconArtwork(BrowserSettingsStore::componentsDir().parent_path() / "SafariAppIcon.icns");
            if (!icon) {
                const std::filesystem::path resources = "/System/Volumes/Preboot/Cryptexes/App/System/Applications/Safari.app/Contents/Resources";
                icon = loadAppIconArtwork(resources / "AppIconUpdated.icns");
                if (!icon) icon = loadAppIconArtwork(resources / "AppIcon.icns");
            }
            images_["stockAppIcon"] = icon;
        }
        if (images_["stockAppIcon"]) return images_["stockAppIcon"];
    }
#endif
    if (!images_.count("appIcon"))
        images_["appIcon"] = loadAppIconArtwork(BrowserSettingsStore::componentsDir().parent_path() / "AppIcon.icns");
    return images_["appIcon"];
}

SafariumApp::SafariumApp(bool privateMode, std::shared_ptr<BrowserProfile> profile, const std::string& profileId)
    : profile_(profile ? std::move(profile) : std::make_shared<BrowserProfile>()),
      settingsStore_(profile_->settings), privacyEngine_(profile_->privacy),
      bookmarksStore_(profile_->bookmarks), extensionStore_(profile_->extensions),
      downloadsStore_(profile_->downloads), privateMode_(privateMode) {
    if (!privateMode_ && profile_->profiles.isEnabled() && profile_->profiles.find(profileId))
        activeProfileId_ = profileId;
    static std::atomic<uint64_t> nextWindowIdentity{1};
    windowIdentity_ = nextWindowIdentity.fetch_add(1, std::memory_order_relaxed);
    for (auto* alert : {&extensionManagementAlert_, &settingsUI_.helpAlert, &clearHistoryHelpAlert_,
                        &jsAlert_, &aiGateAlert_, &privatePreferenceAlert_, &httpWarningAlert_,
                        &formResubmitAlert_, &appLinkAlert_, &storageAlert_}) {
        alert->icon = [this] { return currentAppIcon(); };
#ifdef __APPLE__
        alert->nativeWindow = [this]() -> std::optional<intptr_t> {
            if (!profile_->nativeLifecycle) return std::nullopt;
            if (privateLocked_ || profile_->activeKeyWindow != this) return 0;
            return ensureOwnTabWindowHandle();
        };
#endif
    }
    windowCfg_.forwardCloseShortcut = true;
    windowCfg_.macOSDropURLScheme = "safarium";
    windowCfg_.animateWindowVisibility = false;
    windowCfg_.title = settingsStore_.data().effectiveAppName();
    windowCfg_.showTitle = false;
    windowCfg_.titlebarHeight = Metrics::kToolbarHeight;
    bar_.privateMode = privateMode_;
#ifdef __APPLE__
    windowCfg_.trafficLights.visible = false;
    syncWindowButtons(false);
#endif
    windowCfg_.titlebarBlur = true;
    windowCfg_.cornerRadius = Metrics::kWindowCornerRadius;
#ifdef _WIN32
    windowCfg_.hasShadow = false; // The custom region has a separate shadow.
#endif
    windowCfg_.defaultWidth = Metrics::kWindowDefaultW;
    windowCfg_.defaultHeight = Metrics::kWindowDefaultH;
    windowCfg_.minWidth = Metrics::kWindowMinW;
    windowCfg_.minHeight = Metrics::kWindowMinH;

    vpW_ = windowCfg_.defaultWidth;
    vpH_ = windowCfg_.defaultHeight;

    sidebarCfg_.side = SidebarConfig::Side::Left;
    sidebarCfg_.dividerWidth = 0.5f;
    sidebarCfg_.insetLeft = 10.0f;
    sidebarCfg_.insetTop = Metrics::kToolbarHeight + 6.0f;
    sidebarCfg_.insetBottom = 10.0f;
    sidebarCfg_.selection.mode = SidebarSelectionConfig::Mode::Subtle;
    sidebarCfg_.selection.cornerRadius = 10.0f;
    startScroll_.vertical = true;
    startScroll_.horizontal = false;
    startScroll_.showsIndicators = true;
    startScroll_.autoHide = true;
    startScroll_.tick(2.0f);
    configureGestures();
#ifdef __APPLE__
    safarium::macRegisterOptionFlagsCallback(this, [this](bool held) {
        setFavoriteOption(held);
    });
    safarium::macRegisterQuickLookCallback(
        this,
        [this]() -> uintptr_t { return tabWindowHandle_; },
        [this](float wx, float wy) { performMacLookUpAtPoint(wx, wy); },
        [this](float wx, float wy, std::function<void(safarium::MacLookUpHit)> done) {
            prepareMacForceLookUpAtPoint(wx, wy, std::move(done));
        },
        [this](bool suppress) {
            suppressWebPointerForLookUp_ = suppress;
            if (suppress) {
                pointerDown_ = false;
                if (const uint64_t pressedSlot = std::exchange(webLeftPressSlot_, 0)) {
                    const int pidx = findTabIndexBySlotId(pressedSlot);
                    if (pidx >= 0 && pidx < int(webTabs_.size()) && webTabs_[pidx].tab) {
                        // Release Chromium's open mouse-down off-bounds so Blink clears mouse_pressed_
                        // without clicking the link, starting a drag, or freezing the cursor.
                        webTabs_[pidx].tab->sendMouseClick(-10000, -10000, 0, true, 1);
                    }
                }
            }
            if (bar_.selected < 0 || bar_.selected >= int(webTabs_.size())) return;
            auto* tab = webTabs_[bar_.selected].tab.get();
            if (!tab) return;
            if (suppress) {
                tab->executeJavaScript(
                    "(() => { const s = window.getSelection(); if (s && !s.isCollapsed) s.removeAllRanges();"
                    " const old = window.__sxForceClickStop; if (old) removeEventListener('click', old, true);"
                    " const stop = e => { e.preventDefault(); e.stopImmediatePropagation();"
                    " removeEventListener('click', stop, true); window.__sxForceClickStop = null; };"
                    " window.__sxForceClickStop = stop; addEventListener('click', stop, true);"
                    " const clear = () => { removeEventListener('click', stop, true);"
                    " removeEventListener('pointerdown', clear, true); removeEventListener('keydown', clear, true);"
                    " if (window.__sxForceClickStop === stop) window.__sxForceClickStop = null; };"
                    " addEventListener('pointerdown', clear, true); addEventListener('keydown', clear, true);"
                    " setTimeout(clear, 2000); })()");
            } else {
                tab->executeJavaScript(
                    "(() => { const stop = window.__sxForceClickStop;"
                    " if (stop) removeEventListener('click', stop, true);"
                    " window.__sxForceClickStop = null; })()");
            }
        });
    safarium::macRegisterFullScreenTitlebar(
        this,
        [this]() -> uintptr_t { return tabWindowHandle_; },
        [this]() { wakeDisplay(); });
    safarium::macRegisterWindowResizeCallback(
        this,
        [this]() -> uintptr_t { return tabWindowHandle_; },
        [this]() {
            if (!immediateFrameInProgress()) {
                requestImmediateFrame({.waitForCompletion = false, .allowWhileHidden = false});
            }
        });
#endif
    configureNotifications();
    profilesSettingsPane_.onProfilesChanged = [this] {
        syncProfileToolbarBadge();
        refreshExtensionButtons();
        syncStoresToUi();
        wakeDisplay();
        if (profile_) {
            for (auto* w : profile_->browserWindows) {
                if (w && w != this) {
                    w->syncProfileToolbarBadge();
                    w->refreshExtensionButtons();
                    w->syncStoresToUi();
                    w->wakeDisplay();
                }
            }
        }
    };
    profilesSettingsPane_.onOpenProfileWindow = [this](const std::string& pid) {
        openProfileWindow(pid);
    };
    profilesSettingsPane_.onDeleteProfile = [this](const std::string& pid) {
        return deleteProfile(pid);
    };
    profilesSettingsPane_.onLayoutChanged = [this] {
        syncSettingsWindowHeight();
        wakeDisplay();
    };
    bar_.prepareProfileMenu = [this] {
        bar_.profileItems.clear();
        if (!profile_->profiles.isEnabled()) return;
        const auto* cur = profile_->profiles.activeOrDefault(activeProfileId_);
        if (cur) {
            ContextMenu::Item hdr{cur->name, 0, false};
            hdr.isSectionHeader = true;
            bar_.profileItems.push_back(std::move(hdr));
        }
        auto& groupStore = activeTabGroupStore();
        const int activeGroupIdx = activeTabGroupIndex();
        const auto& groups = groupStore.groups();
        for (int gi = 0; gi < int(groups.size()); ++gi) {
            const int tabCount = (gi == activeGroupIdx) ? int(bar_.tabs.size()) : int(tabGroupAt(gi).tabs.size());
            std::string label = (gi == 0)
                ? (std::to_string(tabCount) + (tabCount == 1 ? " Tab" : " Tabs"))
                : groups[gi].name;
            ContextMenu::Item row{std::move(label)};
            row.checked = (gi == activeGroupIdx);
            row.action = [this, profile = activeProfileId_, id = groups[gi].id] {
                if (activeProfileId_ == profile) switchTabGroup(activeTabGroupStore().indexForId(id));
            };
            bar_.profileItems.push_back(std::move(row));
        }
        bar_.profileItems.emplace_back();
        {
            ContextMenu::Item emptyGrp{"New Empty Tab Group"};
            emptyGrp.action = [this] {
                const int idx = createTabGroup("Untitled");
                if (idx >= 0) switchTabGroup(idx);
            };
            bar_.profileItems.push_back(std::move(emptyGrp));
            const int curTabs = int(bar_.tabs.size());
            ContextMenu::Item fromTabs{"New Tab Group with " + std::to_string(curTabs) + (curTabs == 1 ? " Tab" : " Tabs")};
            fromTabs.action = [this] {
                if (!saveSession()) { reportTabGroupSaveFailure(); return; }
                auto& gs = activeTabGroupStore();
                const auto curGroupTabs = tabGroupAt(activeTabGroupIndex()).tabs;
                const int idx = gs.createGroup("Untitled", curGroupTabs);
                if (idx >= 0) switchTabGroup(idx);
                else reportTabGroupSaveFailure();
            };
            bar_.profileItems.push_back(std::move(fromTabs));
        }
        bar_.profileItems.emplace_back();
        for (const auto& p : profile_->profiles.profiles()) {
            const std::string pid = p.id;
            ContextMenu::Item newWin{"New " + p.name + " Window"};
            newWin.action = [this, pid] { openProfileWindow(pid); };
            bar_.profileItems.push_back(std::move(newWin));
        }
        bar_.profileItems.emplace_back();
        ContextMenu::Item manage{"Manage Profiles…"};
        manage.action = [this] {
            setSettingsTab(11);
            setSettingsSheetOpen(true);
        };
        bar_.profileItems.push_back(std::move(manage));
    };
    syncProfileToolbarBadge();

    privacySheet_.size = {820, 580};
    privacySheet_.margin = 24;
    privacySheet_.onInput = [this](const InputEvent& event) { return privacyReportInput(event); };
    privacySheet_.dismissOnEscape = true;
    privacySheet_.dismissOnOutsideClick = true;
    privacySheet_.onDismiss = [this]() {
        privacySheetOpen_ = false;
        privacySheetAnim_.target = 0.0f;
    };

    darkMix_.snap(0.0f);
    addressPopoverExpand_.snap(0.0f);

    favorites_.clear();
    recents_.clear();
    readingList_.clear();
    bookmarks_.clear();

    // Load wallpapers once per BrowserProfile from SafariShell/Resources/Assets/Components/wallpapers/manifest.json
    if (!profile_->wallpapersLoaded) {
        profile_->wallpapersLoaded = true;
        std::error_code ec;
        const auto dir = (BrowserSettingsStore::componentsDir() / "wallpapers").string();
        std::string manifestPath = dir + "/manifest.json";
        Json root;
        if (std::filesystem::exists(manifestPath, ec) && Json::loadFile(manifestPath, root) && root.isObject()) {
            const Json& arr = root.get("wallpapers");
            if (arr.isArray()) {
                for (const auto& w : arr.aval) {
                    if (!w.isObject()) continue;
                    std::string id = w.get("id").asString();
                    std::string name = w.get("name").asString(id);
                    std::string file = w.get("file").asString();
                    std::string thumb = w.get("thumbnail").asString();
                    if (id.empty() || file.empty()) continue;
                    std::string fullPath = dir + "/" + file;
                    std::string thumbPath = thumb.empty() ? fullPath : (dir + "/" + thumb);
                    profile_->wallpapers.push_back({id, name, fullPath, thumbPath});
                }
            }
        }
    }
    wallpapers_ = profile_->wallpapers;

    const auto& sd = settingsStore_.data();
    showBackgroundImg_ = sd.showBackgroundImage;
    selectedWallpaperIdx_ = std::clamp(sd.startPageWallpaperIndex, 0, std::max(0, (int)wallpapers_.size() - 1));
    refreshDefaultBrowserStatus();
    syncWindowTitle();

    configureHistoryPage();

    for (auto* popup : {&protectionLevel_,&minFont_,&trackingScope_}) {
        popup->overlay = true;

    }
    protectionLevel_.addItem("Standard (Recommended)",1);
    protectionLevel_.addItem("Strict",2);
    trackingScope_.addItem("in Private Browsing",1);
    trackingScope_.addItem("in all browsing",2);
    for (int i=0;i<8;++i) minFont_.addItem(std::to_string(BrowserSettingsData::fontSizes[i]),i+1);
    auto preferenceChange = [this](int BrowserSettingsData::*field) {
        return [this,field](int id) {
            auto& prefs = settingsStore_.data();
            prefs.*field = id-1;
            settingsStore_.save();
            WebEngine::shared().applySettings(prefs);
        };
    };
    protectionLevel_.onChange = preferenceChange(&BrowserSettingsData::privacyProtectionLevel);
    minFont_.onChange = preferenceChange(&BrowserSettingsData::minFontSize);
    trackingScope_.onChange = preferenceChange(&BrowserSettingsData::advancedFingerprintScope);
    settingsSheet_.size = {880.0f, 472.0f};
    settingsSheet_.margin = 68.0f;
    settingsSheet_.dismissOnEscape = true;
    settingsSheet_.dismissOnOutsideClick = true;
    settingsSheet_.onDismiss = [this]() {
        settingsToolbar_.resetInteraction();
        protectionLevel_.close();
        trackingScope_.close();
        minFont_.close();
        settingsSheetOpen_ = false;
        settingsHomepage_.blur();
    };

    configureSettingsForms();

    clearHistorySheet_.size = {416.f, 184.f};
    clearHistorySheet_.margin = 12.f;
    clearHistorySheet_.dismissOnEscape = true;
    clearHistorySheet_.dismissOnOutsideClick = false;
    clearHistorySheet_.onDismiss = [this]() {
        clearHistorySheetOpen_ = false;
        clearHistoryProfileId_.clear();
    };
    historyActions_.cancel.config.onClick = [this] { setClearHistorySheetOpen(false); };
    historyActions_.primary.config.onClick = [this] { confirmClearHistory(); };
    historyActions_.auxiliary.config.onClick = [this] {
        AlertOptions info;
        info.headline = "Clear History";
        info.informativeText = "The time range applies to your browsing history. Clearing history also removes "
                               "cookies and website data for all sites, which may sign you out.";
        info.actions = {{1, "OK", AlertActionRole::Default}};
        clearHistoryHelpAlert_.present(std::move(info), [](AlertResult) {});
    };
    importActions_.cancel.config.onClick = [this] { answerFileDialog({}); };
    importActions_.primary.config.onClick = [this] { finishProfileImport(); };
    importActions_.auxiliary.config.onClick = [this] { openImportAccessSettings(); };
    configureSettingsPopup(clearHistoryRangePopup_);
    clearHistoryRangePopup_.config.height = 26;
    const char* ranges[] = {"Last Hour","Today","Today and Yesterday","All History"};
    for (int i=0;i<4;++i) clearHistoryRangePopup_.addItem(ranges[i],i+1);
    clearHistoryRangePopup_.onChange = [this](int index) { clearHistoryRangeIdx_=index-1; };

    if (!profile_->webSettingsApplied) {
        WebEngine::shared().applySettings(sd);
        profile_->webSettingsApplied = true;
    }

    syncStoresToUi();
    bar_.favoritesBarVisible = sd.showFavoritesBar;
    configureTabLayouts();
    setupCustomization();
    setupToolbar();
    registerBrowserWindow();
}

bool SafariumApp::tabWindowHandleOwnedByOther(uintptr_t handle) const {
    if (handle == 0 || !profile_) return false;
    for (const auto* w : profile_->browserWindows) {
        if (w && w != this && w->tabWindowHandle_ == handle) return true;
    }
    if (auto sw = profile_->settingsWindow.lock(); sw && sw.get() != this && sw->tabWindowHandle_ == handle)
        return true;
    if (auto pw = profile_->privacyReportWindow.lock(); pw && pw.get() != this && pw->tabWindowHandle_ == handle)
        return true;
    return false;
}

uintptr_t SafariumApp::ensureOwnTabWindowHandle() {
    if (tabWindowHandle_ != 0) return tabWindowHandle_;
    if (!profile_ || !profile_->nativeLifecycle) return 0;
    const std::string probe = "__safarium_win_" + std::to_string(windowIdentity_) + "__";
    if (setWindowTitle(probe)) {
        const TabWindowHandle found = findTabWindowByTitle(probe);
        setWindowTitle(windowCfg_.title);
        if (found != 0 && !tabWindowHandleOwnedByOther(found)) {
            tabWindowHandle_ = found;
#ifdef __APPLE__
            if (bar_.lights.visible && windowCfg_.macOSNativeWindowButtons)
                macSetWindowButtonsTransparent(found, true);
#endif
            return tabWindowHandle_;
        }
    }
    return 0;
}

#ifdef __APPLE__
void SafariumApp::savePrimaryFrame() const {
    if (primaryWindow_ && !privateMode_ && !normalWindowFrame_.empty())
        saveStoreJson(BrowserSettingsStore::appSupportDir() + "/window-frame-cpp.json", Json(normalWindowFrame_));
}

void SafariumApp::trackWindowPlacement() {
    if (windowPlacement_ || !tabWindowHandle_ || !profile_->nativeLifecycle || privateMode_ ||
        auxiliaryWindow_ != AuxiliaryWindow::None || profile_->terminating) return;
    // Moving the primary window is independent of the startup tab preference.
    // Secondary frames travel with their own tabs, never with a window index.
    if (primaryWindow_ && !windowCfg_.openAtCursor && normalWindowFrame_.empty()) {
        Json saved;
        if (Json::loadFile(BrowserSettingsStore::appSupportDir() + "/window-frame-cpp.json", saved))
            normalWindowFrame_ = saved.asString();
    }
    windowPlacement_ = trackMacWindowPlacement(tabWindowHandle_, normalWindowFrame_, [this](std::string frame) {
        if (profile_->terminating || webFullscreen_ || frame == normalWindowFrame_) return;
        normalWindowFrame_ = std::move(frame);
        if (primaryWindow_) savePrimaryFrame();
        else if (settingsStore_.data().restoreSessionOnLaunch) {
            for (auto* owner : profile_->browserWindows)
                if (owner && owner->primaryWindow_) { owner->saveSecondaryWindowsSession(); break; }
        }
    });
}
#endif

SafariumApp::~SafariumApp() {
#ifdef __APPLE__
    windowPlacement_.reset();
#endif
    clearHoveredDropTarget(false);
    if (profile_) {
        for (auto* w : profile_->browserWindows) {
            if (w && w->hoveredDropTarget_ == this) w->hoveredDropTarget_ = nullptr;
        }
    }
    unregisterBrowserWindow();
#ifdef __APPLE__
    safarium::macUnregisterOptionFlagsCallback(this);
    safarium::macUnregisterQuickLookCallback(this);
    safarium::macUnregisterFullScreenTitlebar(this);
    safarium::macUnregisterWindowResizeCallback(this);
#endif
    closeWebTabs(false);
}

void SafariumApp::closeWebTabs(bool stopNotifications) {
    welcome_.reset();
    if (stopNotifications && primaryWindow_ && !privateMode_) saveSession();
#ifdef __APPLE__
    endLiveText();
    extensions::closePanel(this);
    SafariumRemoveWebScroller(this);
#endif
    if (fullscreenHost_) fullscreenHost_->cancelImmediately();
    closePictureInPicture(true, false, false, false);
    translator_.cancelAll();
    aiSettingsPane_.close();
    profilesSettingsPane_.close();
    aiGateAlert_.dismiss();
    if(primaryWindow_&&stopNotifications)profile_->aiGate->stop();
    if(notifyAIRequest_&&notifyAIRequest_->completion)notifyAIRequest_->completion->cancel();
    notifyAIRequest_.reset();
    if (describedGeneration_) describedGeneration_->cancel();
    describedGeneration_.reset();
    cancelPrivateAuthentication();
    privatePreferenceAlert_.dismiss();
    httpWarningAlert_.dismiss();
    formResubmitAlert_.dismiss();
    appLinkAlert_.dismiss();
    storageAlert_.dismiss();
    if (primaryWindow_ && stopNotifications) profile_->notifications.stop();
    if (nativeFileDialogPending_) cancelFileDialog();
    pendingJsDialogs_.clear();
    pendingPermissions_.clear();
    activePermission_.reset();
    if (auto cancel = std::exchange(cancelPermissionSheet_, {})) cancel();
    permissionAlert_.dismiss();
    if (jsAlert_.isOpen()) answerJsDialog(false);
    touchFetcher_.cancelAll();
    pendingDownloadTabClosures_.clear();
    downloadBrowsers_.clear();
    bar_.downloads.entries.clear();
    if (extensionPopupTab_) {
        extensionPopupTab_->close();
        extensionPopupTab_.reset();
    }
    for (int i = 0; i < int(webTabs_.size()); ++i) {
        if (!privateMode_ && i < int(bar_.tabs.size()) &&
            !bar_.tabs[i].address.empty() && !bar_.tabs[i].address.starts_with("safarium://") &&
            !bar_.tabs[i].address.starts_with("devtools:") && !bar_.tabs[i].address.starts_with("data:")) {
            if (webTabs_[i].tab) webTabs_[i].tab->consumeFrame(webTabs_[i].frame);
            updateAndPersistThumbnail(i, true);
        }
        if (webTabs_[i].tab) {
            cancelDownloadPrompts(webTabs_[i].slotId);
            webTabs_[i].reader.reset();
            webTabs_[i].tab->close();
            webTabs_[i].tab.reset();
        }
    }
}

void SafariumApp::openDefaultPage(const std::string& choice, const std::string& sourcePage) {
    if (choice == "Homepage") navigateActiveTab(settingsStore_.data().homepage);
    else if (choice == "Empty Page") navigateActiveTab("about:blank");
    else if (choice == "Same Page" && !sourcePage.empty()) navigateActiveTab(sourcePage);
}

void SafariumApp::openInitialTabs(bool restore, std::string sourcePage) {
    // A fresh normal window may be the first one after the last normal
    // window closed. Private windows cannot own the saved session.
    const auto& windows = profile_->browserWindows;
    primaryWindow_ = !privateMode_ && (restore || (profile_->nativeLifecycle &&
        std::none_of(windows.begin(), windows.end(), [this](auto* w) {
            return w && w != this && w->primaryWindow_;
        })));
    if (restore && !privateMode_ && settingsStore_.data().restoreSessionOnLaunch) {
        loadSecondaryWindowsSession();
        auto& groupStore = activeTabGroupStore();
        const int active = std::clamp(groupStore.activeIndex(), 0, std::max(0, int(groupStore.groups().size()) - 1));
        if (!groupStore.groups().empty() && !groupStore.groups()[active].tabs.empty()) loadTabGroup(active);
        else openDefaultPage(settingsStore_.data().newWindowsOpenWith, sourcePage);
    } else if (!privateMode_) {
        openDefaultPage(settingsStore_.data().newWindowsOpenWith, sourcePage);
        if (!primaryWindow_ && !profile_->terminating) {
            for (auto* w : profile_->browserWindows) {
                if (w && w->primaryWindow_) { w->saveSecondaryWindowsSession(); break; }
            }
        }
    }
    if (!welcome_ && !privateLocked_ && activeTabIsStartPage()) {
        bar_.focusAddress();
    }
}

static Json encodeWindowTabs(const TabGroupRecord& group) {
    Json result = Json::object();
    result["selected"] = group.selectedIdx;
    Json tabs = Json::array();
    for (const auto& tab : group.tabs) {
        Json item = Json::object();
        item["title"] = tab.title;
        item["url"] = tab.url;
        item["pinned"] = tab.pinned;
        Json back = Json::array(), forward = Json::array();
        for (const auto& url : tab.backUrls) back.push(Json(url));
        for (const auto& url : tab.forwardUrls) forward.push(Json(url));
        item["backUrls"] = std::move(back);
        item["forwardUrls"] = std::move(forward);
        tab.previews.write(item, tab.backUrls.size(), tab.forwardUrls.size());
        tabs.push(std::move(item));
    }
    result["tabs"] = std::move(tabs);
    return result;
}

static TabGroupRecord decodeWindowTabs(const Json& value) {
    TabGroupRecord group;
    for (const auto& t : value.get("tabs").aval) {
        if (!t.isObject()) continue;
        TabGroupTab tab;
        tab.title = t.get("title").asString();
        tab.url = t.get("url").asString();
        tab.pinned = t.get("pinned").asBool(false);
        for (const auto& u : t.get("backUrls").aval) tab.backUrls.push_back(u.asString());
        for (const auto& u : t.get("forwardUrls").aval) tab.forwardUrls.push_back(u.asString());
        tab.previews.read(t, tab.backUrls.size(), tab.forwardUrls.size());
        group.tabs.push_back(std::move(tab));
    }
    if (!group.tabs.empty())
        group.selectedIdx = std::clamp(value.get("selected").asInt(0), 0, int(group.tabs.size()) - 1);
    return group;
}

bool SafariumApp::saveSecondaryWindowsSession() {
    if (privateMode_ || !profile_ || auxiliaryWindow_ != AuxiliaryWindow::None) return false;
    // Constructing a child registers it before the window host accepts it.
    // Do not checkpoint both that transient child and its pending record.
    if (restoringSecondaryWindows_) return false;
    if (!primaryWindow_) {
        for (auto* w : profile_->browserWindows)
            if (w && w->primaryWindow_) return w->saveSecondaryWindowsSession();
        return !profile_->nativeLifecycle;
    }
    Json root = Json::array();
    // The primary window's tabs live in its own profile's group store.
    // Older readers skip records without tabs.
    if (activeProfileId_ != ProfileStore::kPersonalId) {
        Json primary = Json::object();
        primary["primaryProfileId"] = activeProfileId_;
        root.aval.push_back(std::move(primary));
    }
    auto append = [&](const TabGroupRecord& current, const std::string& profileId, const std::string& frame,
                      const std::string& groupId, const TabGroupRecord& ungrouped) {
        if (current.tabs.empty()) return;
        Json winObj = encodeWindowTabs(current);
        winObj["profileId"] = profileId;
        if (!frame.empty()) winObj["frame"] = frame;
        if (!groupId.empty()) {
            winObj["groupId"] = groupId;
            winObj["ungrouped"] = encodeWindowTabs(ungrouped);
        }
        root.aval.push_back(std::move(winObj));
    };
    for (auto* w : profile_->browserWindows) {
        if (!w || w == this || w->privateMode_ || w->auxiliaryWindow_ != AuxiliaryWindow::None) continue;
        std::string frame;
#ifdef __APPLE__
        frame = w->normalWindowFrame_;
#endif
        append(w->captureWindowTabs(false), w->activeProfileId_, frame,
               w->activeTabGroupIndex() ? w->selectedGroupId_ : "", w->windowDefault_);
    }
    // An OS window that couldn't be opened must survive saves by other windows.
    for (const auto& session : pendingRestoredWindows_)
        append(session.current, session.profileId, session.frame, session.current.id, session.ungrouped);
    return saveStoreJson(BrowserSettingsStore::appSupportDir() + "/session-windows-cpp.json", root, 0);
}

void SafariumApp::loadSecondaryWindowsSession() {
    pendingRestoredWindows_.clear();
    Json root;
    if (!Json::loadFile(BrowserSettingsStore::appSupportDir() + "/session-windows-cpp.json", root) || !root.isArray()) return;
    for (const auto& winObj : root.aval) {
        if (!winObj.isObject()) continue;
        const auto primary = winObj.get("primaryProfileId").asString();
        if (!primary.empty() && profile_->profiles.isEnabled() && profile_->profiles.find(primary)) {
            // No outgoing session exists yet. Switching via setActiveProfile
            // here would save the blank startup tab over Personal.
            activeProfileId_ = primary;
            syncProfileToolbarBadge();
            syncRecentlyClosedFromProfile();
            refreshExtensionButtons();
            syncStoresToUi();
            continue;
        }
        RestoredWindowSession session;
        session.frame = winObj.get("frame").asString();
        session.current = decodeWindowTabs(winObj);
        if (session.current.tabs.empty()) continue;
        session.profileId = winObj.get("profileId").asString(ProfileStore::kPersonalId);
        session.current.id = winObj.get("groupId").asString();
        session.ungrouped = decodeWindowTabs(winObj.get("ungrouped"));
        pendingRestoredWindows_.push_back(std::move(session));
    }
}

void SafariumApp::restorePendingSecondaryWindows() {
    if (pendingRestoredWindows_.empty() || !profile_ || !profile_->nativeLifecycle ||
        restoringSecondaryWindows_ || notificationTime() < retryWindowRestoreAt_) return;
    restoringSecondaryWindows_ = true;
    std::vector<RestoredWindowSession> remaining;
    for (auto& session : pendingRestoredWindows_) {
        // Do not reopen pages from a deleted profile in Personal.
        if (session.profileId != ProfileStore::kPersonalId &&
            (!profile_->profiles.isEnabled() || !profile_->profiles.find(session.profileId))) continue;
        auto child = std::make_shared<SafariumApp>(false, profile_, session.profileId);
        // The group file may have reached disk before the window list did.
        if (!session.current.id.empty() && child->activeTabGroupStore().indexForId(session.current.id) < 0) {
            if (!session.ungrouped.tabs.empty()) session.current = std::move(session.ungrouped);
            session.current.id.clear();
        }
        child->selectedGroupId_ = session.current.id;
#ifdef __APPLE__
        child->normalWindowFrame_ = session.frame;
#endif
        child->windowDefault_ = session.ungrouped;
        child->bar_.tabs.clear();
        child->webTabs_.clear();
        child->histories_.clear();
        for (const auto& t : session.current.tabs) {
            child->insertRestoredTab(int(child->bar_.tabs.size()), t);
            child->webTabs_.back().pendingRestoredNavigation = !t.url.empty() && !t.url.starts_with("safarium://");
        }
        child->bar_.selected = session.current.selectedIdx;
        if (!openWindow(child, WindowKind::Independent)) {
            remaining.push_back(std::move(session));
            continue;
        }
        child->ensureOwnTabWindowHandle();
        child->bar_.layout(child->vpW_, child->vpH_);
        const auto& activeUrl = child->bar_.tabs[child->bar_.selected].address;
        if (!activeUrl.empty() && !activeUrl.starts_with("safarium://")) {
            child->ensureWebTabFor(child->bar_.selected, activeUrl);
        }
    }
    pendingRestoredWindows_ = std::move(remaining);
    restoringSecondaryWindows_ = false;
    retryWindowRestoreAt_ = pendingRestoredWindows_.empty() ? 0 : notificationTime() + 2.0;
    if (!saveSecondaryWindowsSession()) checkpoint_.retryAt = notificationTime() + 2.0;
}

TabGroupRecord SafariumApp::captureWindowTabs(bool saveThumbnails) {
    syncWebTabsSize();
    syncHistoriesSize();
    TabGroupRecord group;
    for (int i = 0; i < (int)bar_.tabs.size(); ++i) {
        const auto& tab = bar_.tabs[i];
        if (tab.address.starts_with("devtools:") || tab.address.starts_with("data:")) continue;
        if (saveThumbnails && !tab.address.empty() && !tab.address.starts_with("safarium://") && i < int(webTabs_.size())) {
            if (webTabs_[i].tab) webTabs_[i].tab->consumeFrame(webTabs_[i].frame);
            updateAndPersistThumbnail(i, true);
        }
        if (i == bar_.selected) group.selectedIdx = int(group.tabs.size());
        HistoryPreviewKeys previews;
        auto [backUrls, forwardUrls] = persistedTabHistory(i, &previews);
        group.tabs.push_back({tab.title, tab.address, tab.pinned, std::move(backUrls), std::move(forwardUrls), std::move(previews)});
    }
    return group;
}

bool SafariumApp::saveCurrentTabGroup(bool saveThumbnails) {
    auto current = captureWindowTabs(saveThumbnails);
    const int index = activeTabGroupIndex();
    if (!primaryWindow_ && profile_->nativeLifecycle && index == 0) {
        windowDefault_ = std::move(current);
        return true;
    }
    auto& store = activeTabGroupStore();
    if (primaryWindow_) {
        // A secondary window may have become primary after a close or detach.
        if (index && !windowDefault_.tabs.empty() &&
            !store.updateGroupTabs(0, windowDefault_.tabs, windowDefault_.selectedIdx)) return false;
        windowDefault_ = {};
        if (!store.setActiveIndex(index)) return false;
    }
    return store.updateGroupTabs(index, std::move(current.tabs), current.selectedIdx);
}

// SIGKILL has no termination callback. Persist structural edits after the
// window finishes processing them, without capturing frames on every edit.
void SafariumApp::checkpointSession() {
    if (!profile_->nativeLifecycle || profile_->terminating || privateMode_ ||
        auxiliaryWindow_ != AuxiliaryWindow::None || !settingsStore_.data().restoreSessionOnLaunch ||
        restoringSecondaryWindows_ || bar_.tabs.empty() || webTabs_.size() != bar_.tabs.size()) {
        checkpoint_.retryAt = 0;
        return;
    }

    auto& saved = checkpoint_;
    const bool retry = saved.retryAt > 0;
    if (retry && notificationTime() < saved.retryAt) return;
    saved.retryAt = 0;
    auto unchanged = [&] {
        if (saved.selected != bar_.selected || saved.primary != primaryWindow_ ||
            saved.profile != activeProfileId_ || saved.group != selectedGroupId_ ||
            saved.tabs.size() != bar_.tabs.size()) return false;
        for (size_t i = 0; i < saved.tabs.size(); ++i) {
            const auto& tab = bar_.tabs[i];
            if (saved.tabs[i].slot != webTabs_[i].slotId || saved.tabs[i].pinned != tab.pinned ||
                saved.tabs[i].address != tab.address) return false;
        }
        return true;
    };
    if (!retry && unchanged()) return;

    bool persisted = false;
    if (primaryWindow_) {
#ifdef __APPLE__
        if (!saved.primary) savePrimaryFrame();
#endif
        const bool changedProfile = retry || saved.profile != activeProfileId_ || !saved.primary;
        persisted = saveCurrentTabGroup(false) && (!changedProfile || saveSecondaryWindowsSession());
    } else {
        persisted = saveSecondaryWindowsSession();
    }
    // Keep a failed checkpoint dirty, without retrying disk IO every frame.
    if (!persisted) {
        saved.retryAt = notificationTime() + 2.0;
        return;
    }
    saved.profile = activeProfileId_;
    saved.group = selectedGroupId_;
    saved.selected = bar_.selected;
    saved.primary = primaryWindow_;
    saved.tabs.clear();
    for (size_t i = 0; i < bar_.tabs.size(); ++i)
        saved.tabs.push_back({webTabs_[i].slotId, bar_.tabs[i].address, bar_.tabs[i].pinned});
}

bool SafariumApp::saveSession() {
    if (privateMode_ || profile_->terminating) return false;
    const bool saved = saveCurrentTabGroup();
    // Other windows should still be saved if this group's file is unavailable.
    return saveSecondaryWindowsSession() && saved;
}

#ifdef __APPLE__
static void appendExtensionMenu(std::vector<ContextMenu::Item>& out, const std::string& id,
                                const std::vector<extensions::MenuItem>& items) {
    for (const auto& item : items) {
        if (item.separator) { out.emplace_back(); continue; }
        ContextMenu::Item row{item.title, 0, item.enabled};
        row.checked = item.checked;
        if (!item.children.empty()) appendExtensionMenu(row.children, id, item.children);
        else row.action = [id, key=item.id] { extensions::click(id, key); };
        out.push_back(std::move(row));
    }
}
#endif

void SafariumApp::syncExtensionActions() {
#ifdef __APPLE__
    if (!WebEngine::shared().isAvailable()) return;
    if (auxiliaryWindow_ == AuxiliaryWindow::None && (!profile_->nativeLifecycle || profile_->activeBrowserWindow == this)) {
        auto* slot = bar_.selected >= 0 && bar_.selected < int(webTabs_.size()) &&
            !activeTabIsStartPage() && !activeTabIsHistoryPage() ? &webTabs_[bar_.selected] : nullptr;
        if (slot && slot->tab) {
            extensions::setTab(slot->tab->browserIdentifier(), slot->url, slot->pageTitle, privateMode_,
                               slot->isLoading, slot->frame);
        } else extensions::setTab(0, {}, {}, privateMode_, false, {});
        std::string url;
        bool incognito = false;
        while (extensions::takeURL(url, incognito)) {
            if (incognito && !privateMode_) {
                auto child = std::make_shared<SafariumApp>(true, profile_);
                if (openWindow(child, WindowKind::Independent)) child->navigateActiveTab(url);
            } else {
                bar_.newTab();
                navigateActiveTab(url);
            }
        }
    }
    else return;
    if (extensions::takeRegistryChange() && extensionStore_.load()) {
        ++profile_->extensionsRevision;
        return;
    }
    if (extensionActionRevision_ == extensions::revision() && !extensionIconsDirty_) return;
    extensionActionRevision_ = extensions::revision();
    for (auto& b : bar_.extensions.buttons) b.badge.clear();
    for (const auto& action : extensions::actions(extensionIconsDirty_)) {
        const auto pos = std::find(toolbarExtIDs_.begin(), toolbarExtIDs_.end(), action.id);
        if (pos != toolbarExtIDs_.end() && size_t(pos - toolbarExtIDs_.begin()) < bar_.extensions.buttons.size()) {
            auto& button = bar_.extensions.buttons[pos - toolbarExtIDs_.begin()];
            button.badge = action.badge;
            button.badgeColor = Vec4::hex(action.badgeColor);
        }
        if (!action.icon.empty()) {
            if (auto image = loadImage(action.icon)) images_["ext_ico:" + action.id] = std::move(image);
        }
    }
    extensionIconsDirty_ = false;
#endif
}

void SafariumApp::refreshExtensionButtons() {
    // 3. Extensions capsule built dynamically from real enabled extensions in extensionStore_
    extensionsRevision_ = profile_->extensionsRevision;
    extensionIconsDirty_ = true;
#ifdef __APPLE__
    extensions::reloadRegistry();
    bar_.prepareExtensionMenu = [this](int index, std::vector<ContextMenu::Item>& rows) {
        const auto* ext = toolbarExtensionForSlot(index);
        if (!ext) return;
        auto manage = std::move(rows.front());
        rows.clear();
        ContextMenu::Item submenu{ext->name};
        appendExtensionMenu(submenu.children, ext->id, extensions::menu(ext->id));
        if (submenu.children.empty()) {
            submenu.children.push_back({"Open " + ext->name});
            submenu.children.back().action = [this, index] { setExtensionPopoverIdx(index); };
            submenu.addSeparator();
            submenu.children.push_back({"Version " + ext->version, 0, false});
        }
        rows.push_back(std::move(submenu));
        rows.emplace_back();
        if (!privateMode_ && std::filesystem::exists(std::filesystem::path(ext->path) / "safarium-described-extension.json")) {
            rows.push_back({"Edit Extension…"});
            rows.back().action = [this, index] { if (auto* e = toolbarExtensionForSlot(index)) openDescribedEditor(*e); };
        }
        rows.push_back(std::move(manage));
        rows.emplace_back();
        rows.push_back({"Customize Toolbar…"});
        rows.back().action = [this] { bar_.onAction(BrowserToolbar::Action::CustomizeToolbar, 0); };
    };
#endif
    for (const auto& ext : extensionStore_.extensions()) {
        const auto key = "ext_ico:" + ext.id;
        images_.erase(key);
        profile_->sharedMissingImages.erase(key);
        profile_->sharedImages.erase(key);
        if (!ext.iconPath.empty()) {
            if (auto image = loadImageFile(ext.iconPath)) images_[key] = std::move(image);
        }
    }
    layoutExtensionButtons(extensionLayout());
}

void SafariumApp::layoutExtensionButtons(const ExtensionToolbarLayout& layout, const std::string& placeholder) {
    std::vector<Rect> oldCells;
    for (int i = 0; i < int(toolbarExtIDs_.size()); ++i) oldCells.push_back(bar_.extensions.cell(i));
    auto oldButtons = std::move(bar_.extensions.buttons);
    auto oldIDs = std::move(toolbarExtIDs_);
    bar_.extensions.buttons.clear();
    bar_.extensionZones.clear();
    toolbarExtIDs_.clear();
    {
        std::vector<const InstalledExtension*> enabledExts;
        for (const auto& e : extensionStore_.extensions()) {
            const auto& hidden = layout.hidden;
            if (e.enabled && (!privateMode_ || e.allowInPrivate) &&
                (privateMode_ || profile_->profiles.isExtensionEnabled(activeProfileId_, e.id)) &&
                std::find(hidden.begin(), hidden.end(), e.id) == hidden.end()) enabledExts.push_back(&e);
        }
        const auto& order = layout.order;
        std::stable_sort(enabledExts.begin(), enabledExts.end(), [&](auto a, auto b) {
            return std::find(order.begin(), order.end(), a->id) < std::find(order.begin(), order.end(), b->id);
        });
        for (int i = 0; i < (int)enabledExts.size(); ++i) {
            std::string extId = enabledExts[i]->id;
            toolbarExtIDs_.push_back(extId);
            auto& zones = layout.zones;
            auto zone = zones.find(extId);
            bar_.extensionZones.push_back(zone == zones.end() ? "leftOfAddressBar" : zone->second);
            ToolbarButton b;
            b.placeholder = extId == placeholder;
            b.size = 18.0f;
            b.opticalOffset = {0.0f, 0.0f};
            auto previous = std::find(oldIDs.begin(), oldIDs.end(), extId);
            if (previous != oldIDs.end()) {
                const auto& old = oldButtons[previous - oldIDs.begin()];
                b.badge = old.badge;
                b.badgeColor = old.badgeColor;
            }
            b.toolTip = enabledExts[i]->name;
            b.artwork = [this, extId](const ElementContext& c, DrawList& out, Rect r, float a) {
                auto it = images_.find("ext_ico:" + extId);
                if (it != images_.end() && it->second) {
                    ImageStyle st;
                    st.layer = ImageLayer::Main;
                    st.scale = ImageScale::Fit;
                    st.opacity = a;
                    st.radius = 4.0f;
                    out.drawImage(it->second, r, st);
                    return;
                }
                Vec4 ink = c.darkMode ? Vec4::rgba(1, 1, 1, 1.0f * a) : Vec4::rgba(0.16f, 0.16f, 0.16f, 1.0f * a);
                putTextCmd(c, out, "sf:puzzlepiece.extension.fill", r.center().x, r.center().y, 15.0f, FontWeight::Regular, ink, 1);
            };
            bar_.extensions.buttons.push_back(b);
        }
    }
    bar_.layout(vpW_, vpH_);
    if (prefersReducedMotion()) return;
    for (int i = 0; i < int(toolbarExtIDs_.size()); ++i) {
        auto previous = std::find(oldIDs.begin(), oldIDs.end(), toolbarExtIDs_[i]);
        if (previous == oldIDs.end()) continue;
        auto j = previous - oldIDs.begin();
        auto cell = bar_.extensions.cell(i);
        if (oldCells[j].w <= 0 || cell.w <= 0) continue;
        auto& motion = bar_.extensions.buttons[i].movement;
        motion = oldButtons[j].movement;
        auto delta = oldCells[j].center() - cell.center();
        if (delta.lenSq() > .01f) motion.start(delta + motion.offset());
    }
}

void SafariumApp::setupToolbar() {
    // 1. Default Tab (single Start Page matching SafariShell)
    bar_.tabs = {
        {"Start Page", "", {}},
    };
    histories_.resize(bar_.tabs.size());
    for (size_t i = 0; i < bar_.tabs.size(); ++i) {
        if (!bar_.tabs[i].address.empty()) {
            histories_[i].stack = {"", bar_.tabs[i].address};
            histories_[i].cursor = 1;
        } else {
            histories_[i].stack = {""};
            histories_[i].cursor = 0;
        }
    }
    bar_.selected = 0;

    syncRecentlyClosedFromProfile();

    // 2. Downloads Popover entries
    syncDownloadsToUi();
    bar_.downloads.onDragFiles = [this](const std::vector<std::string>& paths, const Image& icon) {
        if (paths.empty()) return false;
        for (const auto& path : paths) {
            std::error_code ec;
            const std::filesystem::path file(reinterpret_cast<const char8_t*>(path.c_str()));
            if (!std::filesystem::is_regular_file(file, ec)) return false;
        }
#ifdef __APPLE__
        // The generic macOS file source exports only the first URL.
        const bool started = macStartFileDragSession(ensureOwnTabWindowHandle(), paths);
#else
        DragData data;
        data.isFile = true;
        data.filePaths = paths;
        const bool started = startDragSession(data, DragOperation::Copy, &icon, {12.f, 12.f});
#endif
        if (started) pointerDown_ = false;
        return started;
    };
    bar_.downloads.onAction = [this](int idx, const std::string& action) {
        if (action == "reveal" || action == "open") {
            std::string target;
            if (idx >= 0 && idx < (int)bar_.downloads.entries.size() && !bar_.downloads.entries[idx].path.empty()) {
                target = bar_.downloads.entries[idx].path;
                if (action == "reveal") {
                    namespace fs = std::filesystem;
                    std::error_code ec;
                    if (!fs::exists(target, ec)) {
                        if (fs::exists(target + ".crdownload", ec)) target += ".crdownload";
                        else if (fs::exists(target + ".download", ec)) target += ".download";
                        else {
                            fs::path parent = fs::path(target).parent_path();
                            if (!parent.empty() && fs::exists(parent, ec)) target = parent.string();
                        }
                    }
                }
            } else {
                target = settingsStore_.data().downloadsLocation;
                if (target.empty() || target == "Ask for each download") target = safariumHomeDir() + "/Downloads";
            }
            std::string escaped;
            for (char c : target) {
                if (c == '\'' ) escaped += "'\\''";
                else escaped.push_back(c);
            }
#if defined(__APPLE__)
            std::string cmd = (action == "reveal" && idx >= 0 && idx < (int)bar_.downloads.entries.size() && !bar_.downloads.entries[idx].path.empty())
                ? ("open -R '" + escaped + "' >/dev/null 2>&1 &")
                : ("open '" + escaped + "' >/dev/null 2>&1 &");
            std::system(cmd.c_str());
#elif defined(_WIN32)
            auto path = std::filesystem::path(target).make_preferred();
            if (action == "reveal" && idx >= 0 && idx < (int)bar_.downloads.entries.size() && !bar_.downloads.entries[idx].path.empty()) {
                const auto args = L"/select,\"" + path.wstring() + L"\"";
                ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
            } else {
                ShellExecuteW(nullptr, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            }
#else
            std::string dir = target;
            auto sl = dir.find_last_of('/');
            if (sl != std::string::npos) dir = dir.substr(0, sl);
            std::string escDir;
            for (char c : dir) { if (c == '\'') escDir += "'\\''"; else escDir.push_back(c); }
            std::string cmd = "xdg-open '" + escDir + "' >/dev/null 2>&1 &";
            std::system(cmd.c_str());
#endif
        } else if (action == "copy_address" && idx >= 0 && idx < (int)bar_.downloads.entries.size()) {
            const auto& url = bar_.downloads.entries[idx].url;
            if (!url.empty()) setClipboardText(url);
        } else if (action == "remove" && idx >= 0 && idx < (int)bar_.downloads.entries.size()) {
            removeDownload(bar_.downloads.entries[idx]);
        }
    };

    configureSettingsPopup(findMatchPopup_);
    findMatchPopup_.config.height = 22;
    findMatchPopup_.config.fontSize = 12;
    findMatchPopup_.config.padX = 8;
    findMatchPopup_.addItem("Contains", 1);
    findMatchPopup_.addItem("Starts With", 2);
    findMatchPopup_.setValue(1);

    // Website Settings Page Zoom PopUpButton (WebsiteSettingsPopoverController.swift:62)
    {
        for (int z : Metrics::kPageZoomLevels) wsZoomPopup_.addItem(std::to_string(z) + "%", z);
        wsZoomPopup_.setValue(100);
        configureSettingsPopup(wsZoomPopup_);
        wsZoomPopup_.config.height = 24.0f;
        const std::vector<std::string> options[] = {
            {"Allow All Auto-Play","Stop Media with Sound","Never Auto-Play"},
            {"Block and Notify","Block","Allow"},
            {"Ask","Deny","Allow"}, {"Ask","Deny","Allow"},
            {"Ask","Deny","Allow"}, {"Ask","Deny","Allow"}
        };
        for (size_t i = 0; i < wsPolicyPopups_.size(); ++i) {
            auto& popup = wsPolicyPopups_[i];
            configureSettingsPopup(popup);
            popup.config.height = 24;
            for (int j = 0; j < 3; ++j) popup.addItem(options[i][j], j + 1);
            popup.onChange = [this, i](int choice) {
                if (websiteSettingsHost_.empty()) return;
                auto site = settingsStore_.siteSettingsForHost(websiteSettingsHost_);
                const std::string permissions[] = {"Ask","Deny","Allow"};
                const std::string autoplay[] = {"Allow All Auto-Play","Stop Media with Sound","Never Auto-Play"};
                int index = std::clamp(choice - 1, 0, 2);
                switch (i) {
                    case 0: site.autoplay = autoplay[index]; break;
                    case 1: site.popUpBlocker = index != 2; site.notifyBlockedPopups = index == 0; break;
                    case 2: site.camera = permissions[index]; break;
                    case 3: site.microphone = permissions[index]; break;
                    case 4: site.screenSharing = permissions[index]; break;
                    case 5: site.location = permissions[index]; break;
                }
                settingsStore_.setSiteSettingsForHost(websiteSettingsHost_, site);
                WebEngine::shared().applySettings(settingsStore_.data());
            };
        }
        wsZoomPopup_.onChange = [this](int val) { applyZoomToActiveTab(val); };
    }

    refreshExtensionButtons();

    // 4. Page Menu items (exact PageMenuPopoverController.swift items via BrowserToolbar's native ContextMenu!)
    struct ReaderFontOption { const char* id; const char* label; int itemId; };
    static constexpr ReaderFontOption kReaderFonts[] = {
        {"athelas",  "Athelas",         410},
        {"charter",  "Charter",         411},
        {"georgia",  "Georgia",         412},
        {"iowan",    "Iowan",           413},
        {"newyork",  "New York",        414},
        {"palatino", "Palatino",        415},
        {"sf",       "San Francisco",   416},
        {"seravek",  "Seravek",         417},
        {"times",    "Times New Roman", 418},
    };
    bar_.pageItems = {
        {"Show Reader",             14, true, {}, "sf:doc.plaintext"},
        {},
        {"Theme",                   401, false},
        {"ThemeSwatches",           402, true},
        {"Font",                    403, false},
        {"Athelas",                 410, true},
        {"Charter",                 411, true},
        {"Georgia",                 412, true},
        {"Iowan",                   413, true},
        {"New York",                414, true},
        {"Palatino",                415, true},
        {"San Francisco",           416, true},
        {"Seravek",                 417, true},
        {"Times New Roman",         418, true},
        {"Hide Distracting Items…", 1, true, {}, "sf:eye.slash"},
        {"Show Hidden Items",       12, true, {}, "sf:arrow.uturn.backward"},
        {"Describe Extension…",     2, true, {}, "sf:plus.square"},
        {"Notify Me…",              3, true, {}, "sf:bell"},
        {"Enter Picture in Picture", 15, true, {}, "sf:pip.enter"},
        {},
        {"Zoom", 0, true,
         {{"50%", 50}, {"75%", 75}, {"85%", 85}, {"100%", 100}, {"115%", 115},
          {"125%", 125}, {"150%", 150}, {"175%", 175}, {"200%", 200}, {"250%", 250}, {"300%", 300}},
         "sf:plus.magnifyingglass", "100%", true},
        {"Find on Page…",     7, true, {}, "sf:doc.text.magnifyingglass"},
        {"Reload Page",       8, true, {}, "sf:arrow.clockwise"},
        {"Website Settings…", 10, true, {}, "sf:gear"},
        {"Cancel", 13},

    };
    bar_.onReaderHold = [this] {
        if (!isReaderModeAvailable()) return false;
        toggleReaderMode();
        return true; // Both opening and closing consume the release.
    };
    bar_.preparePageMenu = [this] {
        auto& items = bar_.pageItems;
        int idx = bar_.selected;
        bool live = idx >= 0 && idx < (int)webTabs_.size() && webTabs_[idx].tab;
        bool picking = live && !webTabs_[idx].pickerHost.empty();
        const bool web = live && bar_.tabs[idx].isWebPage();
        const bool readerActive = web && webTabs_[idx].readerMode;
        const bool readerAvailable = isReaderModeAvailable();
        if (web && !webTabs_[idx].isLoading && !webTabs_[idx].readerCheckInFlight &&
            !webTabs_[idx].readerAvailable && webTabs_[idx].readerCheckRequest == 0) {
            refreshReaderAvailability(idx, false);
        }
        const size_t hiddenCount = web ? activeDistractionStore().hiddenCountForHost(extractDomain(bar_.tabs[idx].address)) : 0;
        const bool canDescribe = !privateMode_ && WebEngine::shared().isAvailable();
        const bool canNotify = !privateMode_ && WebEngine::shared().isAvailable() && web && isNotifyPageURL(bar_.tabs[idx].address);
        const bool pipActive = isPictureInPictureActive();
        const bool canPip = pipActive || (live && (webTabs_[idx].hasPlayableVideo ||
                                                   (webTabs_[idx].tab && webTabs_[idx].tab->hasPlayableVideo())));
        int sepIndex = 0;
        for (auto& item : items) {
            if (item.isSeparator()) {
                if (sepIndex == 0) {
                    // Separator immediately below "Hide Reader" in Reader mode only.
                    item.hidden = !readerActive;
                } else {
                    item.hidden = !readerActive && !web && !canDescribe && !canNotify && !canPip;
                }
                ++sepIndex;
                continue;
            }
            item.onInput = {};
            item.isSectionHeader = false;
            item.height.reset();
            // SF Symbols have different optical widths at the same point size.
            item.symbolSize = item.id == 1 ? 10.f : item.id == 3 || item.id == 7 ? 13.f : 12.f;
            if (item.id == 14) {
                configureReaderMenuItem(
                    item,
                    readerActive,
                    readerAvailable,
                    web && !picking && readerAvailable,
                    std::make_shared<ReaderMenuButtonState>(),
                    [this] {
                        bar_.closeMenu();
                        toggleReaderMode();
                    });
                continue;
            }
            if (item.id == 401 || item.id == 403) {
                item.hidden = !readerActive;
                item.enabled = false;
                item.isSectionHeader = true;
                item.height = 24.f;
                item.customContent = [](const ContextMenu::RowContext& row) {
                    const auto& c = row.context;
                    const Vec4 ink = c.darkMode ? Vec4::rgba(1, 1, 1, .48f) : Vec4::rgba(0, 0, 0, .42f);
                    drawPopoverText(c, row.drawList, row.transform, row.item.label,
                                    row.rect.x + 6.f, row.rect.center().y + 1.f, 12.f, FontWeight::Semibold, ink, 0, row.clip);
                };
                continue;
            }
            if (item.id == 402) {
                item.hidden = !readerActive;
                item.enabled = readerActive;
                item.picker = true; // Suppress outer blue row highlight
                item.height = 54.f;
                struct ThemeCircle { const char* id; uint32_t bg; uint32_t border; float borderA; bool darkCheck; };
                static constexpr ThemeCircle kThemes[4] = {
                    {"white", 0xffffff, 0x000000, .28f, true},
                    {"sepia", 0xf6efe1, 0x4f321c, .28f, true},
                    {"gray",  0x4a4a4d, 0xffffff, .22f, false},
                    {"black", 0x121214, 0xffffff, .22f, false},
                };
                auto circleRect = [](Rect r, int k) -> Rect {
                    const float d = 42.f;
                    const float pad = 4.f;
                    const float avail = std::max(d * 4.f, r.w - pad * 2.f);
                    const float gap = (avail - d * 4.f) / 3.f;
                    const float x = r.x + pad + float(k) * (d + gap);
                    const float y = r.center().y - d * 0.5f;
                    return {x, y, d, d};
                };
                item.customContent = [this, circleRect](const ContextMenu::RowContext& row) {
                    const auto& c = row.context;
                    const std::string activeTheme = effectiveReaderTheme();
                    for (int k = 0; k < 4; ++k) {
                        const Rect cr = circleRect(row.rect, k);
                        const auto& th = kThemes[k];
                        drawPopoverRect(c, row.drawList, row.transform, cr, cr.h * 0.5f,
                                        Vec4::hex(th.border, th.borderA), row.clip);
                        const Rect innerCr = cr.inset(1.f);
                        drawPopoverRect(c, row.drawList, row.transform, innerCr, innerCr.h * 0.5f,
                                        Vec4::hex(th.bg), row.clip);
                        if (activeTheme == th.id) {
                            const Vec4 chk = th.darkCheck ? Vec4::hex(0x1d1d1f) : Vec4::hex(0xffffff);
                            drawPopoverText(c, row.drawList, row.transform, "sf:checkmark",
                                            cr.center().x, cr.center().y, 14.f, FontWeight::Medium, chk, 1, row.clip);
                        }
                    }
                };
                item.onInput = [this, circleRect](const InputEvent& ev, Rect r) -> bool {
                    if (ev.type == InputEvent::MouseDown) {
                        for (int k = 0; k < 4; ++k) {
                            if (circleRect(r, k).contains({ev.x, ev.y})) {
                                setReaderTheme(kThemes[k].id);
                                return true;
                            }
                        }
                        return true;
                    }
                    return ev.type == InputEvent::MouseUp;
                };
                continue;
            }
            if (item.id >= 410 && item.id <= 418) {
                const auto& opt = kReaderFonts[item.id - 410];
                item.hidden = !readerActive;
                item.enabled = readerActive;
                item.picker = false;
                item.height = 26.f;
                const std::string fontId = opt.id;
                item.customContent = [this, fontId](const ContextMenu::RowContext& row) {
                    const auto& c = row.context;
                    const bool selected = readerFont_ == fontId;
                    const Vec4 ink = row.highlighted ? Vec4::hex(0xffffff) :
                        (c.darkMode ? Vec4::hex(0xffffff, .92f) : Vec4::rgba(0, 0, 0, .86f));
                    const Vec4 chkInk = row.highlighted ? Vec4::hex(0xffffff) :
                        (c.darkMode ? Vec4::rgba(1, 1, 1, .65f) : Vec4::rgba(0, 0, 0, .55f));
                    const float cy = row.rect.center().y;
                    if (selected) {
                        drawPopoverText(c, row.drawList, row.transform, "sf:checkmark",
                                        row.rect.x + 12.f, cy, 11.5f, FontWeight::Semibold, chkInk, 1, row.clip);
                    }
                    drawPopoverText(c, row.drawList, row.transform, row.item.label,
                                    row.rect.x + 28.f, cy, 13.5f, FontWeight::Regular, ink, 0, row.clip);
                };
                item.onInput = [this, fontId](const InputEvent& ev, Rect r) -> bool {
                    if (ev.type == InputEvent::MouseDown && r.contains({ev.x, ev.y})) {
                        setReaderFont(fontId);
                        return true;
                    }
                    return ev.type == InputEvent::MouseUp;
                };
                continue;
            }
            item.customContent = [](const ContextMenu::RowContext& row) {
                const auto& c = row.context;
                const auto& item = row.item;
                const auto r = row.rect;
                const bool active = row.highlighted || (item.picker && row.transform.rect(r).contains(c.mouse));
                const auto ink = active ? Vec4::hex(0xffffff) :
                    c.darkMode ? Vec4::hex(0xffffff, .925f) : Vec4::hex(0x48484a);
                const auto secondary = active ? Vec4::rgba(1,1,1,.85f) :
                    c.darkMode ? Vec4::rgba(1,1,1,.55f) : Vec4::rgba(0,0,0,.45f);
                if (active && item.picker)
                    drawPopoverRect(c, row.drawList, row.transform, r, 6, themeFor(c).accentBlue, row.clip);
                const float y = r.center().y;
                const float labelX = r.x + 28.f;
                drawPopoverText(c, row.drawList, row.transform, item.symbol, r.x + 12.5f, y, item.symbolSize,
                                FontWeight::Regular, ink, 1, row.clip);
                float right = r.right() - 6;
                if (item.picker) {
                    drawPopoverText(c, row.drawList, row.transform, "sf:chevron.up.chevron.down", r.right() - 10, y, 9.5f,
                                    FontWeight::Semibold, secondary, 1, row.clip);
                    right = r.right() - 19;
                }
                if (!item.detail.empty()) {
                    drawPopoverText(c, row.drawList, row.transform, item.detail, right, y, 12.5f,
                                    item.picker ? FontWeight::Medium : FontWeight::Regular,
                                    item.picker ? ink : secondary, 2, row.clip);
                    right -= item.picker ? 46 : 26;
                }
                auto title = row.transform.rect({labelX, r.y, std::max(0.f, right - labelX), r.h});
                Vec4 clip{title.x, row.clip.y, title.w, row.clip.w};
                drawPopoverText(c, row.drawList, row.transform, item.label, labelX, y, 13,
                                FontWeight::Regular, item.enabled ? ink : secondary, 0, clip);
            };
            if (item.id == 1) {
                item.label = picking ? "Done" : "Hide Distracting Items…";
                item.detail = hiddenCount ? std::to_string(hiddenCount) : "";
                item.hidden = !web || readerActive;
                item.enabled = web && (!picking || !webTabs_[idx].pendingSelectors.empty());
            }
            if (item.id == 12) item.hidden = !hiddenCount || picking || readerActive;
            if (item.id == 2) item.hidden = !canDescribe || readerActive;
            if (item.id == 3) {
                item.hidden = !canNotify || readerActive;
                item.label = canNotify && profile_->notifications.store.taskForURL(bar_.tabs[idx].address)
                    ? "Edit Notify Me…" : "Notify Me…";
            }
            if (item.id == 15) {
                item.hidden = !canPip || picking || readerActive;
                item.enabled = canPip;
                item.label = pipActive ? "Exit Picture in Picture" : "Enter Picture in Picture";
                item.symbol = pipActive ? "sf:pip.exit" : "sf:pip.enter";
            }
            if (item.id == 8) item.hidden = readerActive;
            if (item.id == 10) item.hidden = readerActive;
            if (item.id == 13) item.hidden = !picking || readerActive;
            if (item.picker) item.detail = std::to_string(zoomPercent_) + "%";
        }
    };
    bar_.onPageItem = [this](int id) {
        if (id >= 50 && id <= 300) {
            applyZoomToActiveTab(id);
        } else if (id == 1 || id == 12 || id == 13) {
            int idx = bar_.selected;
            if (idx < 0 || idx >= (int)webTabs_.size() || !webTabs_[idx].tab) return;
            auto& slot = webTabs_[idx];
            auto host = extractDomain(bar_.tabs[idx].address);
            if (id == 13 || !slot.pickerHost.empty()) {
                finishDistractionControl(id == 1);
            } else if (id == 12) {
                slot.tab->executeJavaScript(distraction::showHiddenItemsScript(selectorJson(activeDistractionStore(), host)));
                if (!privateMode_) activeDistractionStore().clearHost(host);
                syncDistractionControls();
            } else if (!host.empty()) {
                dismissPopovers();
                slot.pickerHost = host;
                slot.pendingSelectors.clear();
                slot.tab->executeJavaScript(distraction::enterPickerScript(selectorJson(activeDistractionStore(), host)));
                slot.tab->setFocus(true);
                syncDistractionControls();
            }
        } else if (id == 2) {
            openDescribePanel();
        } else if (id == 3) {
            showNotifyMe();
        } else if (id == 15) {
            dismissPopovers();
            togglePictureInPictureForActiveTab();
        } else if (id == 7) {
            setFindBarOpen(true);
        } else if (id == 8) {
            reloadTabs();
        } else if (id == 9) {
            saveActivePageAsPdf();
        } else if (id == 14) {
            toggleReaderMode();
        } else if (id == 11) {
            toggleMuteTab(bar_.selected);
        } else if (id == 10) {
            setWebsiteSettingsOpen(true);
        }
    };
    bar_.onDistractionControlFinished = [this](bool commit) { finishDistractionControl(commit); };

    bar_.prepareTranslateMenu = [this] {
        translateMenuLanguages_ = systemPreferredLanguages();
#if defined(__APPLE__) || defined(_WIN32)
        // Limit the menu, not the languages checked for automatic offers.
        if (translateMenuLanguages_.size() > 6) translateMenuLanguages_.resize(6);
#endif
        bar_.translateItems.clear();
        const int idx = bar_.selected;
        const bool valid = idx >= 0 && idx < int(webTabs_.size()) && webTabs_[idx].tab;
        const std::string detected = valid ? webTabs_[idx].detectedPageLang : std::string();
        const std::string activeTarget = valid ? webTabs_[idx].translatedTargetLang : std::string();
        const bool isTranslated = !activeTarget.empty();

        for (size_t i = 0; i < translateMenuLanguages_.size(); ++i) {
            const auto& lang = translateMenuLanguages_[i];
            const bool alreadyCurrent = isTranslated
                ? sameTranslateLanguage(activeTarget, lang.code)
                : sameTranslateLanguage(detected, lang.code);
            bar_.translateItems.push_back({"Translate to " + lang.displayName, int(1000 + i), !alreadyCurrent});
        }
        bar_.translateItems.push_back({"Preferred Languages…", 2000, true});
        bar_.translateItems.push_back({});
        bar_.translateItems.push_back({"View Original", 2001, isTranslated});
        bar_.translateItems.push_back({"Report Translation Issue", 2002, isTranslated});
    };
    bar_.onTranslateItem = [this](int id) {
        if (id >= 1000 && id < 2000) {
            const size_t i = size_t(id - 1000);
            if (i < translateMenuLanguages_.size()) {
                translateActiveTabTo(translateMenuLanguages_[i].code);
            }
        } else if (id == 2000) {
            openSystemPreferredLanguages();
        } else if (id == 2001) {
            restoreOriginalActiveTab();
        } else if (id == 2002) {
            const int idx = bar_.selected;
            if (idx >= 0 && idx < int(webTabs_.size()) && !webTabs_[idx].translatedTargetLang.empty()) {
                const std::string target = webTabs_[idx].translatedTargetLang;
                translator_.clearCache(target);
                translateTabToLanguage(webTabs_[idx].slotId, target);
            }
        }
    };

    bar_.onTabDetach = [this](int index, Vec2) {
        dropDetachedTab(index);
    };
    bar_.prepareTabMenu = [this](int index, std::vector<ContextMenu::Item>& items) {
        if (bar_.multiSelection().contains(index)) {
            const auto indices = bar_.multiSelection();
            bool anyAudio = false, allMuted = true;
            for (int i : indices) {
                const bool muted = isTabMuted(i);
                if (!muted && !isTabAudioPlaying(i)) continue;
                anyAudio = true;
                if (!muted) {
                    allMuted = false;
                    break;
                }
            }
            auto count = std::to_string(indices.size()) + " Tabs";
            if (anyAudio) {
                ContextMenu::Item mute{(allMuted ? "Unmute " : "Mute ") + count, 0, true};
                mute.action = [this, indices, allMuted] {
                    for (int i : indices) {
                        if (i < 0 || i >= int(bar_.tabs.size()) || !bar_.tabs[i].isWebPage()) continue;
                        if (!(isTabAudioPlaying(i) || isTabMuted(i))) continue;
                        if (isTabMuted(i) == allMuted) toggleMuteTab(i);
                    }
                };
                items.insert(items.begin() + 2, std::move(mute));
            }
            if (indices.size() < bar_.tabs.size()) {
                ContextMenu::Item move{"Move " + count + " to New Window"};
                move.action = [this, indices] { moveTabsToWindow(indices); };
                items.insert(items.end() - 2, std::move(move));
            }
            return;
        }
        if (index == bar_.selected) {
            ContextMenu::Item copy{"Copy Link", 0, bar_.tabs[index].isWebPage()};
            copy.action = [this] { copyActiveUrl(); };
            auto text = getClipboardText();
            auto start = text.find_first_not_of(" \t\r\n");
            text = start == std::string::npos ? "" : text.substr(start, text.find_last_not_of(" \t\r\n") - start + 1);
            bool url = text.starts_with("https://") || text.starts_with("http://");
            ContextMenu::Item paste{url ? "Paste and Go" : "Paste and Search", 0, !text.empty()};
            paste.action = [this, text] { navigateActiveTab(text); };
            items.insert(items.begin(), {copy, paste, {}});
        }
        size_t muteInsertPos = (index == bar_.selected) ? 3 : 0;
        if (isTabAudioPlaying(index) || isTabMuted(index)) {
            const bool muted = isTabMuted(index);
            ContextMenu::Item mute{muted ? "Unmute Tab" : "Mute Tab", 0, true};
            mute.action = [this, index] { toggleMuteTab(index); };
            items.insert(items.begin() + muteInsertPos, std::move(mute));
            ++muteInsertPos;
        }
        bool otherPlaying = false;
        for (int j = 0; j < int(bar_.tabs.size()); ++j) {
            if (j != index && bar_.tabs[j].isWebPage() && isTabAudioPlaying(j) && !isTabMuted(j)) {
                otherPlaying = true;
                break;
            }
        }
        if (otherPlaying) {
            ContextMenu::Item muteOthers{"Mute Other Tabs", 0, true};
            muteOthers.action = [this, index] {
                for (int j = 0; j < int(bar_.tabs.size()); ++j)
                    if (j != index && bar_.tabs[j].isWebPage() && isTabAudioPlaying(j) && !isTabMuted(j))
                        toggleMuteTab(j);
            };
            items.insert(items.begin() + muteInsertPos, std::move(muteOthers));
        }
        if (bar_.tabs.size() > 1) {
            ContextMenu::Item move{"Move Tab to New Window"};
            move.action = [this, index] { moveTabsToWindow({index}); };
            items.insert(items.end() - 2, std::move(move));
        }
        if (!privateMode_) {
            ContextMenu::Item groups{"Move to Tab Group"};
            syncWebTabsSize();
            const auto slot = webTabs_[index].slotId;
            ContextMenu::Item create{"New Tab Group with This Tab"};
            create.action = [this, slot] {
                const int source = findTabIndexBySlotId(slot);
                if (source < 0) return;
                auto& store = activeTabGroupStore();
                const int destination = store.createGroup("");
                if (destination < 0) reportTabGroupSaveFailure();
                else if (!moveTabToGroup(source, destination)) store.removeGroup(destination);
            };
            groups.children.push_back(std::move(create));
            const auto& all = activeTabGroupStore().groups();
            for (int i = 0; i < (int)all.size(); ++i) {
                ContextMenu::Item group{all[i].name};
                group.checked = i == activeTabGroupIndex();
                group.enabled = !group.checked;
                group.action = [this, slot, id = all[i].id] {
                    const int destination = activeTabGroupStore().indexForId(id);
                    if (destination >= 0) moveTabToGroup(findTabIndexBySlotId(slot), destination);
                };
                groups.children.push_back(std::move(group));
            }
            items.insert(items.end() - 2, std::move(groups));
        }
        if (index == bar_.selected && bar_.tabs[index].isWebPage()) {
            ContextMenu::Item settings{"Settings for " + extractDomain(bar_.tabs[index].address) + "…"};
            settings.action = [this] { setWebsiteSettingsOpen(true); };
            items.push_back({});
            items.push_back(std::move(settings));
        }
    };

    // 6. Address Bar Focus Panel (Safarium Favorites / Recently Viewed / Reading List inside BrowserToolbar's native panel!)
    bar_.addressPanelHeight = 460.0f;
    bar_.onAddressEdited = [this](const std::string& text) { updateAddressSuggestions(text); };
    // Intercept before the editor replaces the current tab's saved address.
    bar_.onAppLink = [this](const std::string& text) {
        if (text.find(':') == text.npos) return false;
        return promptForAppLink(resolveShellInput(settingsStore_.data().effectiveSearchEngine(privateMode_), text));
    };
    bar_.addressKey = [this](const InputEvent& ev) { return handleAddressKey(ev); };
    bar_.drawAddressContent = [this](const ElementContext& ctx, DrawList& out, Rect b) {
        drawAddressPanelContent(ctx, out, b);
    };
    bar_.addressInput = [this](const InputEvent& ev, Rect b) {
        handleAddressPanelInput(ev, b);
    };

#ifdef __APPLE__
    bar_.showPreviewGlass = [this](Rect box, bool dark) {
        if (!syncMacNativePreviewGlass(tabWindowHandle_, box, dark)) return false;
        nativePreviewWindow_ = tabWindowHandle_;
        return true;
    };
#endif
    bar_.drawHoverPreview = [this](const ElementContext& c, DrawList& out, int index, Rect b) {
        if (index < 0 || index >= int(bar_.tabs.size())) return;
        const auto& tab = bar_.tabs[index];
        const float visibleH = std::max(1.f, b.h - 60.f);
        const Vec4 cardClip{b.x, b.y, b.w, visibleH};
        if (index < int(webTabs_.size()) && !tab.address.empty() && !tab.address.starts_with("safarium://")) {
            auto& slot = webTabs_[index];
            hydrateThumbnailFromCache(index);
            if (!slot.tab && !slot.thumbnail && WebEngine::shared().canCreateTabs()) {
                ensureWebTabFor(index, tab.address);
            }
            if (slot.tab) {
                if (slot.tab->consumeFrame(slot.frame) && isMeaningfulThumbnailFrame(slot.frame))
                    updateAndPersistThumbnail(index, false);
                if ((!slot.frame || !isMeaningfulThumbnailFrame(slot.frame)) &&
                    (!slot.thumbnail || slot.thumbnailStale) && !slot.failure.error())
                    requestSlotBackgroundSnapshot(index, false);
            }
            const Image& previewImg = tabThumbnailImage(index);
            if (previewImg && !slot.failure.error()) {
                // Preserve the page crop while leaving the caption open to the live page.
                const float iw = float(previewImg.width()), ih = float(previewImg.height());
                const float scale = std::max(b.w / iw, b.h / ih);
                const float srcW = std::min(iw, b.w / scale);
                ImageStyle st;
                st.layer = ImageLayer::Overlay;
                st.scale = ImageScale::Stretch;
                st.source = {(iw - srcW) * .5f, 0, srcW, std::min(ih, b.h / scale)};
                st.radius = 18.f;
                st.clipRect = cardClip;
                out.drawImage(previewImg, b, st);
                return;
            }
        }
        // Start Page preview: show active wallpaper when enabled, else clean Swift placeholder.
        if (tab.address.empty() && showBackgroundImg_) {
            Image wp;
            if (!settingsStore_.data().customWallpaperPath.empty()) {
                auto it = images_.find("wp_custom");
                if (it != images_.end()) wp = it->second;
            } else if (selectedWallpaperIdx_ >= 0 && selectedWallpaperIdx_ < int(wallpapers_.size())) {
                auto it = images_.find("wp_thumb:" + wallpapers_[selectedWallpaperIdx_].id);
                if (it == images_.end() || !it->second) it = images_.find("wp_full:" + wallpapers_[selectedWallpaperIdx_].id);
                if (it != images_.end()) wp = it->second;
            }
            if (wp) {
                ImageStyle st;
                st.layer = ImageLayer::Overlay;
                st.scale = ImageScale::Fill;
                st.radius = 18;
                st.clipRect = cardClip;
                out.drawImage(wp, b, st);
                return;
            }
        }
        out.uiOverlayRects.push_back(makeRectCmd(c, b, 18,
            c.darkMode ? Vec4::rgba(.16f, .165f, .18f, .96f) : Vec4::rgba(.95f, .955f, .97f, .96f)));
        out.uiOverlayRects.back().clipRect = cardClip;
        const float iconY = b.center().y - 27.f;
        if (tab.favicon && !tab.address.empty()) {
            DrawList favDL;
            tab.favicon(c, favDL, {b.center().x - 18.f, iconY - 18.f, 36.f, 36.f}, 1.f);
            for (auto& img : favDL.images) {
                img.style.layer = ImageLayer::Overlay;
                img.style.clipRect = cardClip;
                img.afterRects += out.uiOverlayRects.size();
                out.images.push_back(std::move(img));
            }
            for (auto& rCmd : favDL.uiMainRects) { rCmd.clipRect = cardClip; out.uiOverlayRects.push_back(rCmd); }
            for (auto& tCmd : favDL.texts) { tCmd.tier = 2; tCmd.clipRect = cardClip; out.texts.push_back(std::move(tCmd)); }
        } else {
            putTextCmd(c, out, tab.address.empty() ? "sf:safari" : "sf:globe", b.center().x, iconY,
                       30, FontWeight::Regular,
                       c.darkMode ? Vec4::rgba(1, 1, 1, .42f) : Vec4::rgba(0, 0, 0, .32f), 1, 2, cardClip);
        }
    };
    bar_.drawDragPreview = [this](const ElementContext& c, DrawList& out, int index, Rect b) {
        if (index < 0 || index >= (int)bar_.tabs.size()) return;
        const auto& tab = bar_.tabs[index];
        const bool start = tab.address.empty();
        if (!start && !tab.address.starts_with("safarium://") && index < (int)webTabs_.size()) {
            auto& slot = webTabs_[index];
            if (slot.tab) slot.tab->consumeFrame(slot.frame);
            if (slot.frame) {
                ImageStyle st;
                st.layer = ImageLayer::Overlay;
                st.scale = ImageScale::Fill;
                st.radius = 0;
                out.drawImage(slot.frame, b, st);
                return;
            }
        }
        out.uiOverlayRects.push_back(makeRectCmd(c, b, 0, Vec4::hex(c.darkMode ? 0x292A2E : 0xF2F4F7, .96f)));
        putTextCmd(c, out, start ? "sf:safari" : "sf:globe", b.center().x, b.center().y,
                   30, FontWeight::Regular, toolbarInk(c, c.darkMode ? .42f : .32f), 1, 2);
    };

    bar_.onReorder = [this](const std::vector<int>& order) {
        syncWebTabsSize();
        syncHistoriesSize();
        auto slots = std::move(webTabs_);
        auto histories = std::move(histories_);
        webTabs_.clear();
        histories_.clear();
        for (int i : order) {
            webTabs_.push_back(std::move(slots[i]));
            histories_.push_back(std::move(histories[i]));
        }
        syncNavState();
    };
    bar_.prepareHistoryMenu = [this](bool forward, bool alternate, auto& items) {
        prepareHistoryMenu(forward, alternate, items);
    };
    bar_.onAction = [this](A act, int idx) {
        syncHistoriesSize();
        switch (act) {
        case A::Sidebar:
            if (!tabOverviewOpen_) setSidebarOpen(!sidebarOpen_);
            break;
        case A::Overview:
            setTabOverviewOpen(!tabOverviewOpen_);
            break;
        case A::Back:
        case A::Forward:
            stepHistory(act == A::Forward);
            break;
        case A::Stop:
            cancelPendingPull();
            if (bar_.selected >= 0 && bar_.selected < int(webTabs_.size()) && webTabs_[bar_.selected].tab) {
                auto& slot = webTabs_[bar_.selected];
                // CEF deliberately ignores ERR_ABORTED. Keep the failed URL
                // available for another pull even if Stop preceded load start.
                slot.failure.cancelRetry();
                if (slot.refreshCover) clearReloadHold(slot);
                slot.tab->stop();
                pullRefresh_.notifyRefreshTerminated();
            }
            break;
        case A::Reload:
            reloadTabs();
            break;
        case A::ReloadWithoutContentBlockers: {
            if (bar_.selected < 0 || bar_.selected >= int(bar_.tabs.size()) ||
                (idx >= 0 && idx != bar_.selected)) break;
            const auto& tab = bar_.tabs[bar_.selected];
            const auto host = BrowserSettingsStore::normalizeHost(tab.address);
            if (!tab.isWebPage() || host.empty()) break;
            auto site = settingsStore_.siteSettingsForHost(host);
            site.contentBlockers = false;
            settingsStore_.setSiteSettingsForHost(host, site);
            // The renderer reads the site policy at document start.
            WebEngine::shared().applySettings(settingsStore_.data());
            reloadTabs(true);
            break;
        }
        case A::Share: {
            if (!tabOverviewOpen_) openShareMenu();
            break;
        }
        case A::Navigate: {
            if (bar_.selected >= 0 && bar_.selected < (int)bar_.tabs.size()) {
                std::string raw = bar_.tabs[bar_.selected].address;
                navigateActiveTab(raw);
            }
            break;
        }
        case A::Select:
            setHoveredLink({}, true);
#ifdef __APPLE__
            endLiveText();
#endif
            if (appLinkSlotId_ && findTabIndexBySlotId(appLinkSlotId_) != bar_.selected) appLinkAlert_.dismiss();
            resetGestures();
            if (fullscreenHost_) {
                uint64_t selSid = (bar_.selected >= 0 && bar_.selected < int(webTabs_.size())) ? webTabs_[bar_.selected].slotId : 0;
#ifndef __APPLE__
                const auto fullscreenSid = fullscreenHost_->fullscreenTabSlotId();
                if (fullscreenSid && fullscreenSid != selSid) {
                    const int previous = findTabIndexBySlotId(fullscreenSid);
                    if (previous >= 0 && webTabs_[previous].tab)
                        fullscreenHost_->requestUserExit(webTabs_[previous].tab.get());
                }
#endif
                fullscreenHost_->onActiveTabChanged(selSid);
            } else if (webFullscreen_ && findTabIndexBySlotId(fullscreenSlot_) != bar_.selected) {
                setWebFullscreen(false);
            }
            startPress_ = {};
            startMenu_.close();
            historyMenu_.close();
            historyOutline_.setFocused(false);
            historySearchFocused_=false;
            // Selection presents an immediate frame before the next tick. Size the
            // destination with its own notification row from the first frame.
            syncNotifyBanner();
            lastNotifyHeight_ = notifyBanner_.height();
            syncWebTabsSize();
            for (int i = 0; i < int(webTabs_.size()); ++i) {
                if (i != bar_.selected && !webTabs_[i].pickerHost.empty()) finishDistractionControlForTab(i,false);
                if (i != bar_.selected && webTabs_[i].tab) {
                    if (webTabs_[i].frame) {
                        webTabs_[i].tab->consumeFrame(webTabs_[i].frame);
                        // Keep the departing viewport at display resolution. The
                        // overview thumbnail is a separate, much smaller asset.
                        if (!webTabs_[i].isLoading && webTabs_[i].tab->hasNativeChildView())
                            rememberTabPreview(webTabs_[i]);
                        updateAndPersistThumbnail(i, false);
                    }
                    releaseBackgroundTabFrame(i);
                    if (!webTabs_[i].tab->hasNativeChildView())
                        webTabs_[i].tab->setTabActive(false);
                }
            }
            if (bar_.selected >= 0 && bar_.selected < int(webTabs_.size())) {
                auto& selSlot = webTabs_[bar_.selected];
                const bool canSwapLive = prevHadUnderlayPunchout_ && selSlot.tab &&
                    selSlot.tab->hasEverBeenActivated();
                if (selSlot.tab) selSlot.tab->setTabActive(true);
                selSlot.lastActive = notificationTime();
                if (selSlot.tab && selSlot.tab->hasNativeChildView() && !selSlot.frame && !selSlot.failure.error()) {
                    // An attached child can replace its sibling directly. Avoid
                    // stretching a 560px overview thumbnail over a live page.
                    // Keep the bridge for a first visit or a non-native source.
                    if (!canSwapLive && !selSlot.isLoading && !selSlot.reloadHold && selSlot.thumbnail &&
                        selSlot.persistedThumbnailUrl == bar_.tabs[bar_.selected].address &&
                        !activeTabIsStartPage() && !activeTabIsHistoryPage())
                        coverNativeReturn(selSlot, returnPreview(bar_.selected));
                    else
                        selSlot.tab->requestBackgroundSnapshot();
                }
            }
            if (findBarOpen_ && findTabIndexBySlotId(findTabId_) != bar_.selected)
                setFindBarOpen(false, true);
            if (!keepOverviewOnSelect_) setTabOverviewOpen(false);
            startScroll_.scrollTo({});
            scrollY_ = 0.0f;
            syncNavState();
            if (bar_.selected >= 0 && bar_.selected < (int)bar_.tabs.size()) {
                const auto& addr = bar_.tabs[bar_.selected].address;
                if (!addr.empty() && addr.rfind("safarium://", 0) != 0) {
                    ensureWebTabFor(bar_.selected, addr);
                }
            }
            restoreZoomForActiveTab();
            devToolsDividerDragging_ = false;
            resizeWebTabs();
            syncDevToolsWindows();
#ifdef __APPLE__
            // Deactivation hides the outgoing NSView immediately. While Metal
            // still has a transparent page area that exposes an empty window.
            // Install the selected child or its cover first, in either direction.
            if (tabWindowHandle_ && prevHadUnderlayPunchout_ && !webFullscreen_ &&
                !tabOverviewOpen_ && !overviewAnimating_ && !immediateFrameInProgress())
                requestImmediateFrame({.waitForCompletion = true});
#endif
            for (int i = 0; i < int(webTabs_.size()); ++i)
                if (i != bar_.selected && webTabs_[i].tab && webTabs_[i].tab->hasNativeChildView())
                    webTabs_[i].tab->setTabActive(false);
            break;
        case A::NewTab: {
            const bool wasOverview = tabOverviewOpen_;
            syncHistoriesSize();
            syncWebTabsSize();
            syncStoresToUi();
            openDefaultPage(settingsStore_.data().newTabsOpenWith,
                            idx >= 0 && idx < int(bar_.tabs.size()) ? bar_.tabs[idx].address : std::string{});
            if (wasOverview) pinchCard_ = bar_.selected;
            setTabOverviewOpen(false);
            syncNavState();
            break;
        }
        case A::Close:
            closeTab(idx);
            break;
        case A::Audio:
            toggleMuteTab(idx);
            break;
        case A::Reopen:
            reopenClosedTab(idx);
            break;
        case A::Duplicate:
            duplicateTab(idx);
            syncNavState();
            break;
        case A::DuplicateSelection: {
            auto indices = bar_.multiSelection();
            bar_.clearSelection();
            syncWebTabsSize();
            syncHistoriesSize();
            for (int i : indices) {
                if (i < 0 || i >= int(bar_.tabs.size())) continue;
                const auto tab = bar_.tabs[i];
                auto [backUrls, forwardUrls] = persistedTabHistory(i);
                lg::Image seedThumb;
                if (i < int(webTabs_.size())) {
                    if (webTabs_[i].frame && isMeaningfulThumbnailFrame(webTabs_[i].frame))
                        seedThumb = downscaleThumbnail(webTabs_[i].frame, 560);
                    else
                        seedThumb = webTabs_[i].thumbnail;
                }
                bar_.tabs.push_back({tab.title, tab.address, tab.favicon});
                syncWebTabsSize();
                syncHistoriesSize();
                const int at = int(bar_.tabs.size()) - 1;
                histories_[at] = TabHistory{{tab.address}, 0, std::move(backUrls), std::move(forwardUrls)};
                if (seedThumb) webTabs_[at].thumbnail = std::move(seedThumb);
                else hydrateThumbnailFromCache(at);
                if (tab.isWebPage()) ensureWebTabFor(at, tab.address);
            }
            bar_.layout(vpW_, vpH_);
            syncNavState();
            break;
        }
        case A::Pin:
            syncWebTabsSize();
            syncHistoriesSize();
            syncNavState();
            break;
        case A::Extension:
            setExtensionPopoverIdx((activeExtensionPopoverIdx_ == idx) ? -1 : idx);
            break;
        case A::CustomizeToolbar:
            if (customizeSheet_.presented()) {
                customizeSheet_.dismiss();
                break;
            }
            dismissPopovers();
            bar_.dismissTabPreview();
            bar_.customizing = true;
            bar_.layout(vpW_, vpH_);
            customizeSheet_.open(prefersReducedMotion());
            break;
        case A::ManageExtension:
            if (auto* ext = toolbarExtensionForSlot(idx))
                setSettingsSelectedExtIdx(int(ext - extensionStore_.extensions().data()));
            setExtensionPopoverIdx(-1);
            settingsTab_ = 4;
            setSettingsSheetOpen(true);
            break;
        default:
            break;
        }
    };

    bar_.layout(vpW_, vpH_);
    syncNavState();
}

void SafariumApp::syncHistoriesSize() {
    if (histories_.size() != bar_.tabs.size()) {
        histories_.resize(bar_.tabs.size());
        for (size_t i = 0; i < bar_.tabs.size(); ++i) {
            if (histories_[i].stack.empty()) {
                histories_[i].stack.push_back(bar_.tabs[i].address);
                histories_[i].cursor = 0;
            }
        }
    }
}

static bool isThumbnailableTabUrl(const std::string& url) {
    return !url.empty() && !url.starts_with("safarium://") &&
           !url.starts_with("devtools:") && !url.starts_with("data:");
}

static bool isShellNativeAddress(const std::string& addr) {
    return addr.empty() || addr == "safarium://start" || addr == "safarium://history";
}

static std::string encodeHistoryUrl(const std::string& addr) {
    return addr.empty() ? std::string("safarium://start") : addr;
}

static std::string decodeHistoryUrl(const std::string& addr) {
    return addr == "safarium://start" ? std::string() : addr;
}

bool SafariumApp::canTabGoBack(int index) const {
    if (index < 0 || index >= int(bar_.tabs.size())) return false;
    const bool native = isShellNativeAddress(bar_.tabs[index].address);
    if (index < int(histories_.size())) {
        const auto& h = histories_[index];
        if (h.cursor > 0 || !h.restoredBack.empty()) return true;
    }
    if (!native && index < int(webTabs_.size()) &&
        (webTabs_[index].canGoBack || !webTabs_[index].pendingNavFromUrl.empty())) return true;
    return false;
}

bool SafariumApp::canTabGoForward(int index) const {
    if (index < 0 || index >= int(bar_.tabs.size())) return false;
    const bool native = isShellNativeAddress(bar_.tabs[index].address);
    if (index < int(histories_.size())) {
        const auto& h = histories_[index];
        if (h.cursor + 1 < int(h.stack.size()) || !h.restoredForward.empty()) return true;
    }
    if (!native && index < int(webTabs_.size()) &&
        (webTabs_[index].canGoForward || !webTabs_[index].pendingNavForwardUrl.empty())) return true;
    return false;
}

namespace {
using HistoryStacks = std::pair<std::vector<std::string>, std::vector<std::string>>;

struct HistoryTimeline {
    struct Visit { std::string url, preview; };
    std::vector<Visit> visits;
    int current = 0;

    // Both stacks keep the nearest destination at the back.
    HistoryStacks stacksAt(int position, HistoryPreviewKeys* previews) const {
        auto stack = [&](int step, std::vector<std::string>* keys) {
            std::vector<std::string> entries;
            if (keys) keys->clear();
            for (int i = position + step; i >= 0 && i < int(visits.size()) && entries.size() < 50; i += step) {
                const auto& visit = visits[i];
                if (visit.url.empty() || visit.url == "about:blank") continue;
                entries.push_back(visit.url);
                if (keys) keys->push_back(visit.preview);
            }
            std::reverse(entries.begin(), entries.end());
            if (keys) std::reverse(keys->begin(), keys->end());
            return entries;
        };
        return {stack(-1, previews ? &previews->back : nullptr), stack(1, previews ? &previews->forward : nullptr)};
    }
};

// A run of live CEF pages occupies one slot in the shell's history. Expand
// it before splitting the timeline at the current page or a menu destination.
HistoryTimeline historyTimeline(const TabHistory& h, const WebTabSlot& slot, const std::string& currentAddr,
                                const auto& snapshots) {
    const bool currentNative = isShellNativeAddress(currentAddr);
    const bool hasLiveWeb = slot.tab &&
        slot.navigationIndex >= slot.minLiveNavigationIndex &&
        slot.navigationIndex < int(slot.navigationEntries.size());

    int webStackIdx = -1;
    if (hasLiveWeb) {
        if (!currentNative && h.cursor >= 0 && h.cursor < int(h.stack.size()) && !isShellNativeAddress(h.stack[h.cursor])) {
            webStackIdx = h.cursor;
        } else {
            for (int s = int(h.stack.size()) - 1; s >= 0; --s) {
                if (!isShellNativeAddress(h.stack[s])) { webStackIdx = s; break; }
            }
        }
    }

    HistoryTimeline result;
    auto& timeline = result.visits;
    auto restored = [&](const auto& urls, const auto& keys, size_t i) {
        timeline.push_back({encodeHistoryUrl(urls[i]), keys.size() == urls.size() ? keys[i] : std::string{}});
    };
    auto live = [&](int k, const std::string& url) {
        auto& visit = timeline.emplace_back(encodeHistoryUrl(url), std::string{});
        if (!hasLiveWeb) return;
        for (const auto& s : snapshots) {
            if (s.slot == slot.slotId && s.entry == k + 1 && s.url == url) {
                visit.preview = s.previewKey;
                break;
            }
        }
    };
    for (size_t i = 0; i < h.restoredBack.size(); ++i) restored(h.restoredBack, h.previews.back, i);

    const int clampedCursor = std::clamp(h.cursor, 0, std::max(0, int(h.stack.size()) - 1));
    for (int s = 0; s < clampedCursor && s < int(h.stack.size()); ++s) {
        if (s == webStackIdx) {
            for (int k = slot.minLiveNavigationIndex; k <= slot.navigationIndex; ++k)
                live(k, slot.navigationEntries[k].url);
        } else {
            timeline.push_back({encodeHistoryUrl(h.stack[s]), {}});
        }
    }
    if (!currentNative && hasLiveWeb) {
        for (int k = slot.minLiveNavigationIndex; k < slot.navigationIndex; ++k)
            live(k, slot.navigationEntries[k].url);
    }

    result.current = int(timeline.size());
    live(slot.navigationIndex, currentAddr);

    if (!currentNative && hasLiveWeb) {
        for (int k = slot.navigationIndex + 1; k < int(slot.navigationEntries.size()); ++k)
            live(k, slot.navigationEntries[k].url);
    }
    for (int s = clampedCursor + 1; s < int(h.stack.size()); ++s) {
        if (s == webStackIdx) {
            for (int k = slot.navigationIndex; k < int(slot.navigationEntries.size()); ++k)
                live(k, slot.navigationEntries[k].url);
        } else {
            timeline.push_back({encodeHistoryUrl(h.stack[s]), {}});
        }
    }
    for (size_t i = h.restoredForward.size(); i > 0; --i) restored(h.restoredForward, h.previews.forward, i - 1);
    return result;
}
} // namespace

HistoryStacks SafariumApp::persistedTabHistory(int index, HistoryPreviewKeys* previews) {
    syncWebTabsSize();
    syncHistoriesSize();
    if (index < 0 || index >= int(bar_.tabs.size())) return {};
    auto& slot = webTabs_[index];
    if (slot.tab) updateNavigationEntries(slot);
    auto timeline = historyTimeline(histories_[index], slot, decodeHistoryUrl(bar_.tabs[index].address), snapshots_);
    auto stacks = timeline.stacksAt(timeline.current, previews);
    if (previews && !privateMode_ && settingsStore_.data().restoreSessionOnLaunch) {
        // Only write visits actually retained by this session. The cache
        // lives with the active profile and never contains private pages.
        for (auto& s : snapshots_) {
            if (s.slot != slot.slotId || s.saved || s.previewKey.empty() || !isThumbnailableTabUrl(s.url)) continue;
            const auto saved = [&](const auto& keys) { return std::find(keys.begin(), keys.end(), s.previewKey) != keys.end(); };
            if (!saved(previews->back) && !saved(previews->forward)) continue;
            activeThumbnailCache().saveHistoryPreview(s.previewKey, s.url, s.image, s.encoded);
            s.saved = true;
        }
    }
    return stacks;
}

void SafariumApp::applyRestoredDestination(int index, const std::string& targetAddr) {
    if (index < 0 || index >= int(bar_.tabs.size()) || index >= int(webTabs_.size()) || index >= int(histories_.size())) return;
    if (findBarOpen_ && index == bar_.selected) setFindBarOpen(false, true);
    auto& tab = bar_.tabs[index];
    auto& slot = webTabs_[index];
    tab.address = targetAddr;
    histories_[index].stack = {targetAddr};
    histories_[index].cursor = 0;
    slot.pendingRestoredNavigation = true;
    slot.pendingLiveHistoryStep = false;
    slot.pendingNavFromUrl.clear();
    slot.pendingNavFromTitle.clear();
    slot.pendingNavFromFavicon = {};
    slot.pendingNavForwardUrl.clear();
    slot.stoppedWhileLoadingUrl.clear();
    slot.canGoBack = false;
    slot.canGoForward = false;
    slot.backEntryId = 0;
    slot.forwardEntryId = 0;
    if (targetAddr.empty() || targetAddr == "safarium://history") {
        tab.title = targetAddr.empty() ? "Start Page" : "History";
        tab.favicon = {};
        if (slot.tab) slot.tab->setFocus(false);
    } else {
        auto domain = extractDomain(targetAddr);
        std::string foundTitle;
        for (const auto& entry : activeHistoryStore().entries()) {
            if (entry.url == targetAddr && !entry.title.empty()) { foundTitle = entry.title; break; }
        }
        tab.title = !foundTitle.empty() ? foundTitle : (slot.url == targetAddr && !slot.pageTitle.empty() ? slot.pageTitle : domain);
        tab.favicon = makeDomainArtwork(domain);
        requestDomainFavicon(targetAddr, domain);
        ensureWebTabFor(index, targetAddr);
        if (slot.tab && index == bar_.selected) slot.tab->setFocus(true);
        if (index == bar_.selected) restoreZoomForActiveTab();
    }
    if (index == bar_.selected) {
        startScroll_.scrollTo({});
        scrollY_ = 0.0f;
        syncNavState();
    }
}

void SafariumApp::jumpToRestoredHistory(int index, bool forward, int restoredIndex) {
    syncWebTabsSize();
    syncHistoriesSize();
    if (index < 0 || index >= int(bar_.tabs.size()) || index >= int(histories_.size()) || index >= int(webTabs_.size())) return;
    auto& slot = webTabs_[index];
    if (slot.tab) updateNavigationEntries(slot);
    auto& h = histories_[index];
    const auto& targetStack = forward ? h.restoredForward : h.restoredBack;
    if (restoredIndex < 0 || restoredIndex >= int(targetStack.size())) return;

    const std::string targetAddr = decodeHistoryUrl(targetStack[restoredIndex]);
    // Freeze the departing visit before splitting the stacks. Otherwise
    // the reverse swipe has only a URL, even though we just saw this page.
    if (!isShellNativeAddress(targetAddr) && !isShellNativeAddress(bar_.tabs[index].address)) {
        rememberFrame(slot);
        slot.departingPaintRev = paintRevision(slot.frame);
    }
    auto timeline = historyTimeline(h, slot, decodeHistoryUrl(bar_.tabs[index].address), snapshots_);
    // Restored stacks occupy the two ends of the expanded timeline.
    const int target = forward ? int(timeline.visits.size()) - 1 - restoredIndex : restoredIndex;
    std::tie(h.restoredBack, h.restoredForward) = timeline.stacksAt(target, &h.previews);
    applyRestoredDestination(index, targetAddr);
}

void SafariumApp::stepHistory(bool forward, bool fromSwipe) {
    syncWebTabsSize();
    syncHistoriesSize();
    const int idx = bar_.selected;
    if (idx < 0 || idx >= int(histories_.size()) || idx >= int(webTabs_.size())) return;
    if (forward ? bar_.canGoForward : bar_.canGoBack) cancelPendingPull();
    auto& slot = webTabs_[idx];
    const bool native = activeTabIsStartPage() || activeTabIsHistoryPage();
    if (!fromSwipe && !swipe_.isTrackingOrAnimating() && swipe_.isHoldingCommittedSnapshot()) {
        swipe_.finishTransitionRevealIfNeeded();
    }
    if (!forward && !native && slot.tab && !slot.pendingNavFromUrl.empty()) {
        const std::string cancelledUrl = bar_.tabs[idx].address;
        const std::string backUrl = std::exchange(slot.pendingNavFromUrl, {});
        const std::string backTitle = std::exchange(slot.pendingNavFromTitle, {});
        const lg::ToolbarArtwork backFavicon = std::exchange(slot.pendingNavFromFavicon, {});
        slot.tab->stop();
        clearReloadHold(slot);
        swipe_.finishTransitionRevealIfNeeded();
        slot.isLoading = false;
        slot.estimatedProgress = 1.f;
        slot.url = backUrl;
        slot.stoppedWhileLoadingUrl.clear();
        slot.pendingNavForwardUrl = cancelledUrl;
        auto& tab = bar_.tabs[idx];
        tab.address = backUrl;
        tab.title = !backTitle.empty() ? backTitle : extractDomain(backUrl);
        tab.favicon = backFavicon ? backFavicon : makeDomainArtwork(extractDomain(backUrl));
        auto& history = histories_[idx];
        if (history.cursor >= 0 && history.cursor < int(history.stack.size()) &&
            !isShellNativeAddress(history.stack[history.cursor])) {
            history.stack[history.cursor] = backUrl;
        }
        syncNavState();
        wakeDisplay();
        return;
    }
    if (forward && !native && slot.tab && !slot.pendingNavForwardUrl.empty()) {
        std::string target = std::exchange(slot.pendingNavForwardUrl, {});
        navigateActiveTab(target);
        return;
    }
    if (!native && slot.tab && (forward ? slot.canGoForward : slot.canGoBack)) {
        const int delta = forward ? 1 : -1;
        auto performLiveStep = [this, sid = slot.slotId, forward](bool skipHold) {
            int i = findTabIndexBySlotId(sid);
            if (i < 0 || i >= int(webTabs_.size()) || !webTabs_[i].tab) return;
            auto& s = webTabs_[i];
            s.pendingLiveHistoryStep = true;
            s.pendingNavFromUrl.clear();
            s.pendingNavFromTitle.clear();
            s.pendingNavFromFavicon = {};
            s.pendingNavForwardUrl.clear();
            s.stoppedWhileLoadingUrl.clear();
            if (s.isLoading) s.estimatedProgress = 0.f;
            s.failure.clearError();
            s.failure.dismissBanner();
            s.navigationReady = false;
            if (!skipHold && !swipe_.visuals()) {
                beginReloadHold(s);
                s.historyHold = s.reloadHold;
                // BFCache can replace the child synchronously in GoBack.
                // Submit the opaque frame before letting Chromium traverse.
                if (s.historyHold && s.tab->hasNativeChildView() && !immediateFrameInProgress())
                    requestImmediateFrame({.waitForCompletion = true});
            }
            if (forward) s.tab->goForward();
            else s.tab->goBack();
        };
        if (slot.tab->hasPostData(delta)) {
            swipe_.finishTransitionRevealIfNeeded();
            confirmFormResubmission([performLiveStep] { performLiveStep(false); });
            return;
        }
        performLiveStep(false);
        return;
    }
    auto& history = histories_[idx];
    const int next = history.cursor + (forward ? 1 : -1);
    if (next >= 0 && next < int(history.stack.size())) {
        stepShellHistory(forward);
        return;
    }
    const auto& restored = forward ? history.restoredForward : history.restoredBack;
    if (!restored.empty()) {
        jumpToRestoredHistory(idx, forward, int(restored.size()) - 1);
    }
}

void SafariumApp::stepShellHistory(bool forward) {
    const int idx = bar_.selected;
    if (idx < 0 || idx >= int(histories_.size()) || idx >= int(webTabs_.size())) return;
    auto& slot = webTabs_[idx];
    const bool native = activeTabIsStartPage() || activeTabIsHistoryPage();
    auto& history = histories_[idx];
    const int next = history.cursor + (forward ? 1 : -1);
    if (next < 0 || next >= int(history.stack.size())) return;
    history.cursor = next;
    if (findBarOpen_) setFindBarOpen(false, true);
    auto& tab = bar_.tabs[idx];
    tab.address = history.stack[next];
    if (tab.address.empty() || tab.address == "safarium://history") {
        clearReloadHold(slot);
        tab.title = tab.address.empty() ? "Start Page" : "History";
        tab.favicon = {};
        if (slot.tab) {
            if (slot.isLoading) {
                slot.stoppedWhileLoadingUrl = slot.url;
                slot.tab->stop();
                slot.isLoading = false;
                slot.estimatedProgress = 1.f;
                clearReloadHold(slot);
            }
            slot.tab->setFocus(false);
        }
        slot.pendingNavFromUrl.clear();
        slot.pendingNavFromTitle.clear();
        slot.pendingNavFromFavicon = {};
        slot.pendingNavForwardUrl.clear();
    } else {
        auto domain = extractDomain(tab.address);
        tab.title = slot.url == tab.address && !slot.pageTitle.empty() ? slot.pageTitle : domain;
        tab.favicon = makeDomainArtwork(domain);
        const bool resumeStopped = !slot.stoppedWhileLoadingUrl.empty() && slot.stoppedWhileLoadingUrl == tab.address;
        const bool returningToLivePage = native && slot.url == tab.address && !resumeStopped;
        slot.stoppedWhileLoadingUrl.clear();
        ensureWebTabFor(idx, tab.address);
        if (resumeStopped && slot.tab) slot.tab->navigate(tab.address);
        if (slot.tab) slot.tab->setFocus(true);
        restoreZoomForActiveTab();
        if (returningToLivePage)
            coverNativeReturn(slot, returnPreview(idx));
        // Returning from a grid/History overlay reveals the same live document.
        // The overlay is not another page in Chromium's forward list.
        if (native && !forward) history.stack.resize(next + 1);
    }
    syncNavState();
}

void SafariumApp::prepareHistoryMenu(bool forward, bool alternate, std::vector<ContextMenu::Item>& items) {
    syncWebTabsSize();
    syncHistoriesSize();
    const int idx = bar_.selected;
    if (idx < 0 || idx >= int(webTabs_.size()) || idx >= int(histories_.size())) return;
    auto& slot = webTabs_[idx];
    if (slot.slotId == 0) slot.slotId = nextTabSlotId_++;
    const auto sid = slot.slotId;
    const int delta = forward ? 1 : -1;
    const bool native = activeTabIsStartPage() || activeTabIsHistoryPage();
    if (!native && slot.tab) updateNavigationEntries(slot);
    auto label = [alternate](std::string title, const std::string& url) {
        if (alternate || title.empty()) title = url;
        std::replace(title.begin(), title.end(), '\n', ' ');
        std::replace(title.begin(), title.end(), '\r', ' ');
        return ellipsizeLabel(title.empty() ? "Untitled" : title, alternate ? 72 : 60);
    };
    if (!native && slot.tab && !forward && !slot.pendingNavFromUrl.empty()) {
        ContextMenu::Item item{label(slot.pendingNavFromTitle, slot.pendingNavFromUrl)};
        item.action = [this, sid] {
            int index = findTabIndexBySlotId(sid);
            if (index >= 0 && index == bar_.selected) stepHistory(false);
        };
        items.push_back(std::move(item));
    }
    if (!native && slot.tab && forward && !slot.pendingNavForwardUrl.empty()) {
        ContextMenu::Item item{label("", slot.pendingNavForwardUrl)};
        item.action = [this, sid] {
            int index = findTabIndexBySlotId(sid);
            if (index >= 0 && index == bar_.selected) stepHistory(true);
        };
        items.push_back(std::move(item));
    }
    if (!native && slot.tab && slot.navigationIndex >= slot.minLiveNavigationIndex &&
        slot.navigationIndex < int(slot.navigationEntries.size())) {
        for (int i = slot.navigationIndex + delta;
             i >= slot.minLiveNavigationIndex && i < int(slot.navigationEntries.size()) && items.size() < 25;
             i += delta) {
            auto& entry = slot.navigationEntries[i];
            if (entry.url == "about:blank") continue;
            ContextMenu::Item item{label(entry.title, entry.url)};
            const int offset = i - slot.navigationIndex;
            item.action = [this, sid, offset, revision = slot.navigationRevision] {
                int index = findTabIndexBySlotId(sid);
                if (index < 0 || index != bar_.selected || webTabs_[index].navigationRevision != revision) return;
                auto& current = webTabs_[index];
                if (!current.tab || activeTabIsStartPage() || activeTabIsHistoryPage() || offset == 0) return;
                auto performMenuJump = [this, sid, offset, revision] {
                    int i = findTabIndexBySlotId(sid);
                    if (i < 0 || i != bar_.selected || webTabs_[i].navigationRevision != revision) return;
                    auto& cur = webTabs_[i];
                    if (!cur.tab || activeTabIsStartPage() || activeTabIsHistoryPage() || offset == 0) return;
                    cur.pendingLiveHistoryStep = true;
                    cur.failure.clearError();
                    cur.failure.dismissBanner();
                    if (!WebEngine::shared().isAvailable()) {
                        const int steps = std::abs(offset);
                        for (int step = 0; step < steps; ++step) {
                            if (offset < 0) cur.tab->goBack();
                            else cur.tab->goForward();
                        }
                    } else if (offset == -1) {
                        cur.tab->goBack();
                    } else if (offset == 1) {
                        cur.tab->goForward();
                    } else {
                        cur.tab->executeJavaScript("window.history.go(" + std::to_string(offset) + ");");
                    }
                };
                if (current.tab->hasPostData(offset)) {
                    confirmFormResubmission(std::move(performMenuJump));
                    return;
                }
                performMenuJump();
            };
            items.push_back(std::move(item));
        }
    }
    const auto& shell = histories_[idx];
    for (int target = shell.cursor + delta;
         target >= 0 && target < int(shell.stack.size()) && items.size() < 25;
         target += delta) {
        const auto& url = shell.stack[target];
        std::string text = url.empty() ? (alternate ? "safarium://start" : "Start Page")
                         : url == "safarium://history" ? (alternate ? "safarium://history" : "History")
                         : label(slot.url == url ? slot.pageTitle : "", url);
        ContextMenu::Item item{std::move(text)};
        const int steps = std::abs(target - shell.cursor);
        item.action = [this, sid, cursor = shell.cursor, target, steps, forward, url] {
            int index = findTabIndexBySlotId(sid);
            if (index < 0 || index != bar_.selected || histories_[index].cursor != cursor) return;
            const auto& history = histories_[index];
            if (target < 0 || target >= int(history.stack.size()) || history.stack[target] != url) return;
            for (int step = 0; step < steps; ++step) stepShellHistory(forward);
        };
        items.push_back(std::move(item));
    }
    const auto& restored = forward ? shell.restoredForward : shell.restoredBack;
    for (int r = int(restored.size()) - 1; r >= 0 && items.size() < 25; --r) {
        const std::string raw = restored[r];
        if (raw.empty() || raw == "about:blank") continue;
        const std::string decoded = decodeHistoryUrl(raw);
        std::string text;
        if (decoded.empty()) {
            text = alternate ? "safarium://start" : "Start Page";
        } else if (decoded == "safarium://history") {
            text = alternate ? "safarium://history" : "History";
        } else {
            std::string foundTitle;
            for (const auto& entry : activeHistoryStore().entries()) {
                if (entry.url == decoded && !entry.title.empty()) { foundTitle = entry.title; break; }
            }
            text = label(foundTitle, decoded);
        }
        ContextMenu::Item item{std::move(text)};
        item.action = [this, sid, forward, r, expected = raw] {
            int index = findTabIndexBySlotId(sid);
            if (index < 0 || index != bar_.selected || index >= int(histories_.size())) return;
            const auto& stack = forward ? histories_[index].restoredForward : histories_[index].restoredBack;
            if (r < 0 || r >= int(stack.size()) || stack[r] != expected) return;
            jumpToRestoredHistory(index, forward, r);
        };
        items.push_back(std::move(item));
    }
}

void SafariumApp::syncActiveLoadingProgress() {
    if (bar_.selected < 0 || bar_.selected >= int(webTabs_.size()) ||
        activeTabIsStartPage() || activeTabIsHistoryPage()) {
        bar_.updateLoadingProgress(0, 1.f, false, {});
        return;
    }
    const auto& slot = webTabs_[bar_.selected];
    bar_.updateLoadingProgress(slot.slotId, slot.estimatedProgress, slot.isLoading, bar_.tabs[bar_.selected].address);
}

void SafariumApp::syncNavState() {
    syncHistoriesSize();
    int navIdx = bar_.selected;
    if (!tabOverviewOpen_ && overviewSelectionSlot_ != 0) {
        const int destIdx = findTabIndexBySlotId(overviewSelectionSlot_);
        if (destIdx >= 0 && destIdx < int(bar_.tabs.size())) navIdx = destIdx;
    }
    if (navIdx >= 0 && navIdx < (int)histories_.size() && navIdx < (int)bar_.tabs.size()) {
        const auto& addr = bar_.tabs[navIdx].address;
        bar_.canGoBack = canTabGoBack(navIdx);
        bar_.canGoForward = canTabGoForward(navIdx);
        bar_.canShare = !addr.empty();
    } else {
        bar_.canGoBack = false;
        bar_.canGoForward = false;
        bar_.canShare = false;
    }
    bar_.sidebarVisible = sidebarOpen_;
    if (!privateMode_ && auxiliaryWindow_ == AuxiliaryWindow::None && bar_.selected >= 0 && bar_.selected < int(bar_.tabs.size()) &&
        bar_.active() && (!profile_->nativeLifecycle || profile_->activeBrowserWindow == this)) {
        profile_->settingsCurrentPage = bar_.tabs[bar_.selected].address;
        profile_->settingsOpenHosts.clear();
        for (const auto& tab : bar_.tabs) if (tab.isWebPage()) {
            auto host = BrowserSettingsStore::normalizeHost(tab.address);
            if (!host.empty()) profile_->settingsOpenHosts.push_back(std::move(host));
        }
    }
    syncActiveLoadingProgress();
    syncDistractionControls();
    syncWindowTitle();
}

bool SafariumApp::activeTabIsStartPage() const {
    if (bar_.tabs.empty() || bar_.selected < 0 || bar_.selected >= (int)bar_.tabs.size()) return true;
    return bar_.tabs[bar_.selected].address.empty();
}

void SafariumApp::syncWebTabsSize() {
    webTabs_.resize(bar_.tabs.size());
    for (auto& s : webTabs_) {
        if (s.slotId == 0) s.slotId = nextTabSlotId_++;
    }
}

int SafariumApp::findTabIndexBySlotId(uint64_t slotId) const {
    if (slotId == 0) return -1;
    for (int i = 0; i < (int)webTabs_.size(); ++i) {
        if (webTabs_[i].slotId == slotId) return i;
    }
    return -1;
}

void SafariumApp::updateTabAudioIndicator(int idx) {
    if (idx < 0 || idx >= (int)bar_.tabs.size() || idx >= (int)webTabs_.size()) return;
    bool muted = webTabs_[idx].muted;
    bool audible = webTabs_[idx].audible;
    if (muted) {
        bar_.tabs[idx].pageIndicator = [](const ElementContext& c, DrawList& out, Rect r, float a) {
            auto tint = themeFor(c).accentBlue;
            tint.w *= a;
            const float pt = std::clamp(r.h * 0.70f, 8.5f, 12.5f);
            putTextCmd(c, out, "sf:speaker.slash.fill", r.center().x, r.center().y,
                       pt, FontWeight::Medium, tint, 1, 1);
        };
    } else if (audible) {
        bar_.tabs[idx].pageIndicator = [](const ElementContext& c, DrawList& out, Rect r, float a) {
            auto tint = themeFor(c).accentBlue;
            tint.w *= a;
            const float pt = std::clamp(r.h * 0.70f, 8.5f, 12.5f);
            putTextCmd(c, out, "sf:speaker.wave.2.fill", r.center().x, r.center().y,
                       pt, FontWeight::Medium, tint, 1, 1);
        };
    } else {
        bar_.tabs[idx].pageIndicator = {};
    }
}

void SafariumApp::reorderTab(int from, int to) {
    bar_.moveTab(from, to);
}

void SafariumApp::togglePinTab(int idx) {
    bar_.togglePin(idx);
}

bool SafariumApp::fitsHistoryPane(const Image& image) const {
    if (!image) return false;
    const auto pane = webBounds(true);
    const float scale = webDeviceScale();
    return image.width() + 1 >= pane.w * scale && image.height() + 1 >= pane.h * scale;
}

Image SafariumApp::historyImage(const PageSnapshot& snapshot) const {
    if (fitsHistoryPane(snapshot.image)) return snapshot.image;
#ifdef __APPLE__
    // Older entries retain the exact encoded capture, never a resized copy.
    // Decode only the tab selected for display.
    if (!snapshot.image && snapshot.encoded) {
        CefMacSurfacePool pool;
        CefSurfaceStats stats{};
        const auto& data = *snapshot.encoded;
        CefCaptureViewport vp{};
        vp.cropTopFraction = snapshot.cropTopFraction;
        auto surface = pool.decodeEncodedImageToSurface(data.data(), data.size(), false, stats, {}, vp);
        if (surface) {
            auto image = Image::fromNativeSurface(stats.width, stats.height, std::move(surface));
            if (fitsHistoryPane(image)) return image;
        }
    }
#endif
    return {};
}

Image SafariumApp::returnPreview(int index) const {
    if (index < 0 || index >= int(webTabs_.size())) return {};
    const auto& slot = webTabs_[index];
    if (fitsHistoryPane(slot.frame) && isMeaningfulThumbnailFrame(slot.frame)) return slot.frame;
    for (const auto& saved : tabPreviews_)
        if (saved.slot == slot.slotId && saved.entry == slot.entryId && saved.url == slot.url)
            return historyImage(saved);
    return {};
}

void SafariumApp::rememberTabPreview(WebTabSlot& slot) {
    const int entry = slot.entryId;
    if (!entry || !slot.frame || slot.failure.error() || !isMeaningfulThumbnailFrame(slot.frame)) return;
    if (!fitsHistoryPane(slot.frame)) return;
    // Pin the surface itself so subsequent paints cannot mutate its pixels.
    const auto& frame = slot.frame;
    Image image;
    std::shared_ptr<const std::vector<uint8_t>> encoded;
    float cropTopFraction = 0.0f;
    if (auto surface = frame.nativeSurface()) {
#ifdef __APPLE__
        encoded = macNavigationData(*surface);
        cropTopFraction = macCaptureViewport(*surface).cropTopFraction;
#endif
        image = Image::fromNativeSurface(frame.width(), frame.height(), std::move(surface));
    } else {
        const bool bgra = frame.hasNativeBGRAStorage();
        image = Image::fromPixels(frame.width(), frame.height(), bgra ? frame.bgraPixels() : frame.pixels(),
                                  bgra ? PixelFormat::PremultipliedBGRA8 : PixelFormat::PremultipliedRGBA8);
    }
    if (!image) return;
    std::erase_if(tabPreviews_, [&](auto& s) { return s.slot == slot.slotId; });
    tabPreviews_.push_back({slot.slotId,entry,std::move(image),{},slot.pageBackground,slot.url,
                          NativePreview::none,std::move(encoded),{},false,cropTopFraction});
    // Keep the newest decoded frames within the existing memory budget.
    // Like the Swift store, keep older compressed entries in memory only.
    size_t pixels = 0, bytes = 0;
    int decoded = 0;
    for (auto it = tabPreviews_.rbegin(); it != tabPreviews_.rend(); ++it) {
        if (it->image) {
            const size_t cost = size_t(it->image.width()) * it->image.height() * 4;
            if (decoded && (decoded >= 4 || pixels + cost > 48*1024*1024)) it->image = {};
            else { pixels += cost; ++decoded; }
        }
        if (it->encoded) {
            if (bytes + it->encoded->size() > 64*1024*1024) it->encoded.reset();
            else bytes += it->encoded->size();
        }
    }
    std::erase_if(tabPreviews_, [](const auto& snap) { return !snap.image && !snap.encoded; });
}

void SafariumApp::beginReloadHold(WebTabSlot& slot, const Image* preview) {
    if (slot.failure.error()) return;
    Image frame = preview ? *preview : slot.frame;
    if (!preview && !fitsHistoryPane(frame) && slot.entryId)
        frame = returnPreview(findTabIndexBySlotId(slot.slotId));
    if (!fitsHistoryPane(frame) || !isMeaningfulThumbnailFrame(frame)) return;
    // consumeFrame updates same-sized images in place. Keep a separate image
    // identity so a blank paint cannot replace the cover. Retaining the
    // IOSurface also keeps it out of the capture pool without a readback.
    if (auto surface = frame.nativeSurface()) {
        slot.reloadHoldFrame = Image::fromNativeSurface(frame.width(), frame.height(), std::move(surface));
    } else {
        const bool bgra = frame.hasNativeBGRAStorage();
        slot.reloadHoldFrame = Image::fromPixels(frame.width(), frame.height(),
            bgra ? frame.bgraPixels() : frame.pixels(),
            bgra ? PixelFormat::PremultipliedBGRA8 : PixelFormat::PremultipliedRGBA8);
    }
#ifdef __APPLE__
    if (!preview && slot.tab && slot.tab->hasNativeChildView())
        setMacNavigationCover(slot.tab->nativeChildViewHandle(), slot.reloadHoldFrame.nativeSurface());
#endif
    slot.refreshCover.reset();
    slot.reloadHold = true;
    slot.releaseReloadOnScroll = false;
    slot.nativeRevealUntil = 0.f;
    slot.reloadHoldCommitted = preview != nullptr;
    slot.reloadHoldStartedAt = time_;
    slot.reloadHoldNextCapture = time_ + 0.06f;
    slot.reloadHoldStartNavRev = slot.navigationRevision;
    slot.reloadHoldCommitPaintRev = paintRevision(slot.frame);
}

void SafariumApp::coverNativeReturn(WebTabSlot& slot, const Image& preview) {
    if (!slot.tab || !slot.tab->hasNativeChildView()) return;
    if (!fitsHistoryPane(preview)) {
        slot.tab->requestBackgroundSnapshot();
        return;
    }
    // The opener may only have a thumbnail. Warm the native child behind
    // that exact preview until a new paint is available for this selection.
    beginReloadHold(slot, &preview);
    slot.tab->requestBackgroundSnapshot();
}

void SafariumApp::clearReloadHold(WebTabSlot& slot) {
    slot.refreshCover.reset();
#ifdef __APPLE__
    if (slot.reloadHold && slot.tab) setMacNavigationCover(slot.tab->nativeChildViewHandle(), {});
#endif
    slot.shellCover = WebTabSlot::ShellCover::none;
    slot.historyHold = false;
    slot.nativeRevealUntil = 0.f;
    slot.reloadHold = false;
    slot.reloadHoldCommitted = false;
    slot.releaseReloadOnScroll = false;
    slot.reloadHoldFrame = {};
    slot.reloadHoldStartedAt = 0.f;
    slot.reloadHoldNextCapture = 0.f;
    slot.reloadHoldStartNavRev = 0;
    slot.reloadHoldCommitPaintRev = 0;
}

void SafariumApp::releaseNavigationCoverForInput(WebTabSlot& slot) {
#ifdef __APPLE__
    if (!slot.reloadHoldFrame || slot.historyHold || slot.shellCover != WebTabSlot::ShellCover::none ||
        !slot.tab || !slot.tab->hasNativeChildView()) return;
    if (slot.reloadHoldCommitted) {
        clearReloadHold(slot);
    } else {
        // Keep the pending hold until commit. This prevents load callbacks
        // from putting the cover back over the moving native page.
        setMacNavigationCover(slot.tab->nativeChildViewHandle(), {});
        slot.refreshCover.reset();
        slot.reloadHoldFrame = {};
        slot.releaseReloadOnScroll = false;
    }
#endif
}

bool SafariumApp::promptForAppLink(const std::string& url, uint64_t source) {
    const auto scheme = appLinkScheme(url);
    if (scheme.empty()) return false;
    auto target = profile_->appLinkResolver(scheme, url);
    if (!target) return false;
    // Consume background and repeated handoffs without queuing a prompt
    // for a different tab or letting Chromium store the callback as a page.
    if (source && findTabIndexBySlotId(source) != bar_.selected) return true;
    if (bar_.selected < 0 || bar_.selected >= int(bar_.tabs.size()) || privateLocked_ || !bar_.active() ||
        (profile_->nativeLifecycle && profile_->activeKeyWindow != this) || tabOverviewOpen_ ||
        settingsSheetOpen_ || privacySheetOpen_ || clearHistorySheetOpen_ || isFileDialogOpen() ||
        isPermissionDialogOpen() || browserPromptOpen() ||
        httpWarningAlert_.isOpen() || formResubmitAlert_.isOpen()) return true;
    if (!source) syncWebTabsSize();
    auto& slot = webTabs_[bar_.selected];
    if (source) clearReloadHold(slot);
    const auto sid = slot.slotId;
    AlertOptions options;
    options.headline = "Open " + target->name + "?";
    options.informativeText = "This will send the “" + scheme + "” link to " + target->name + ".";
    options.actions = {{1, "Open", AlertActionRole::Default}, {2, "Cancel", AlertActionRole::Cancel}};
    appLinkSlotId_ = sid;
    appLinkAlert_.present(std::move(options), [this, sid, open = std::move(target->open)](AlertResult result) {
        appLinkSlotId_ = 0;
        if (result.kind != AlertResultKind::Action || result.actionID != 1 || privateLocked_ ||
            bar_.selected < 0 || findTabIndexBySlotId(sid) != bar_.selected) return;
        if (!open()) {
            AlertOptions error;
            error.headline = "The application couldn’t open the link.";
            error.actions = {{1, "OK", AlertActionRole::Default}};
            appLinkAlert_.present(std::move(error), [](AlertResult) {});
        }
    });
    wakeDisplay();
    return true;
}

void SafariumApp::confirmFormResubmission(std::function<void()> onSend) {
    if (!onSend) return;
    AlertOptions opts;
    opts.headline = "Are you sure you want to send a form again?";
    opts.informativeText = "To reopen this page Safarium must resend a form. This might result in duplicate purchases, comments, or other actions.";
    opts.actions = {
        {1, "Send", AlertActionRole::Default},
        {2, "Cancel", AlertActionRole::Cancel}
    };
    formResubmitAlert_.present(std::move(opts), [cb = std::move(onSend)](AlertResult res) {
        if (res.kind == AlertResultKind::Action && res.actionID == 1) cb();
    });
    wakeDisplay();
}

#ifdef __APPLE__
namespace {
constexpr const char* kLookUpMeasureFn =
    "const sxParseCssLuma = (() => {"
    " let ctx = null;"
    " return (css) => {"
    "   if (!css || css === 'none' || css === 'transparent' || css === 'rgba(0, 0, 0, 0)') return null;"
    "   if (!ctx) { const c = document.createElement('canvas'); c.width = 1; c.height = 1; ctx = c.getContext('2d', { willReadFrequently: true }); }"
    "   if (!ctx) return null;"
    "   ctx.clearRect(0, 0, 1, 1); ctx.fillStyle = 'rgba(0,0,0,0)'; ctx.fillStyle = css; ctx.fillRect(0, 0, 1, 1);"
    "   const d = ctx.getImageData(0, 0, 1, 1).data;"
    "   const a = d[3] / 255; if (!(a > 0.01)) return null;"
    "   return { l: (0.2126 * d[0] + 0.7152 * d[1] + 0.0722 * d[2]) / 255, a }; };"
    "})();"
    "const sxGradLuma = (img) => {"
    " if (!img || img === 'none') return null;"
    " const stops = img.match(/(?:#[0-9a-fA-F]{3,8}|(?:rgba?|hsla?|oklch|oklab|lab|lch|color)\\([^)]*\\))/g) || [];"
    " let sum = 0, aSum = 0, cnt = 0;"
    " for (const st of stops) { const p = sxParseCssLuma(st); if (p) { sum += p.l; aSum += p.a; cnt++; } }"
    " return cnt > 0 ? { l: sum / cnt, a: aSum / cnt } : null; };"
    "const sxColors = (el) => {"
    " if (!el || el.nodeType !== 1) return { textLuma: -1, bgLuma: -1 };"
    " const tag = el.localName;"
    " if (tag === 'img' || tag === 'picture' || tag === 'svg' || tag === 'canvas' || tag === 'video') return { textLuma: -1, bgLuma: -1 };"
    " const win = el.ownerDocument && el.ownerDocument.defaultView || window;"
    " const cs = win.getComputedStyle(el);"
    " const clipText = !!cs && ((cs.backgroundClip || '').includes('text') || (cs.webkitBackgroundClip || '').includes('text'));"
    " let tc = clipText ? null : (sxParseCssLuma(cs && cs.webkitTextFillColor) || sxParseCssLuma(cs && cs.color));"
    " if (!tc && clipText) tc = sxGradLuma(cs && cs.backgroundImage);"
    " const layers = [];"
    " let cur = clipText ? (el.parentElement || (el.getRootNode && el.getRootNode() instanceof ShadowRoot ? el.getRootNode().host : null)) : el;"
    " let opaque = false;"
    " for (let i = 0; cur && i < 32; i++) {"
    "   const s = win.getComputedStyle(cur);"
    "   const cClip = !!s && ((s.backgroundClip || '').includes('text') || (s.webkitBackgroundClip || '').includes('text'));"
    "   if (!cClip) {"
    "     const gi = sxGradLuma(s && s.backgroundImage);"
    "     if (gi) { layers.push(gi); if (gi.a >= 0.99) { opaque = true; break; } }"
    "     const bc = sxParseCssLuma(s && s.backgroundColor);"
    "     if (bc) { layers.push(bc); if (bc.a >= 0.99) { opaque = true; break; } }"
    "   }"
    "   const parent = cur.parentElement;"
    "   if (parent) { cur = parent; continue; }"
    "   const root = cur.getRootNode && cur.getRootNode();"
    "   cur = (root && root instanceof ShadowRoot) ? root.host : null;"
    " }"
    " let bg = 1.0;"
    " if (!opaque) {"
    "   const rootStyle = win.getComputedStyle(el.ownerDocument.documentElement);"
    "   const scheme = (rootStyle && rootStyle.colorScheme) || '';"
    "   const prefersDark = win.matchMedia && win.matchMedia('(prefers-color-scheme: dark)').matches;"
    "   if (scheme.includes('dark') && (scheme === 'dark' || !scheme.includes('light') || prefersDark)) bg = 0.12;"
    "   else if (tc && tc.l > 0.72) bg = 0.14;"
    " }"
    " for (let i = layers.length - 1; i >= 0; i--) bg = layers[i].a * layers[i].l + (1 - layers[i].a) * bg;"
    " const textL = tc ? tc.l : (bg < 0.5 ? 0.85 : 0.10);"
    " return { textLuma: textL, bgLuma: bg }; };"
    "const sxMeasure = (r, text) => {"
    " const b = Array.from(r.getClientRects()).find(x => x.width > 0 && x.height > 0);"
    " if (!b) return null;"
    " const v = window.visualViewport;"
    " const el = r.startContainer && (r.startContainer.nodeType === 1 ? r.startContainer : r.startContainer.parentElement);"
    " const col = sxColors(el);"
    " return { text, left: b.left, top: b.top, width: b.width, height: b.height,"
    " textLuma: col.textLuma, bgLuma: col.bgLuma,"
    " dpr: devicePixelRatio, scale: v ? v.scale : 1,"
    " offsetLeft: v ? v.offsetLeft : 0, offsetTop: v ? v.offsetTop : 0 }; };";
} // namespace

void SafariumApp::performMacLookUpSelection(const std::string& text, float fallbackX, float fallbackY) {
    if (text.empty() || bar_.selected < 0 || bar_.selected >= int(webTabs_.size())) return;
    auto& slot = webTabs_[bar_.selected];
    if (!slot.tab) {
        safarium::macShowLookUp(tabWindowHandle_, text, 0.f, 0.f, 0.f, 0.f, fallbackX, fallbackY);
        return;
    }
    const Rect web = webBounds();
    const float backing = std::max(0.5f, webDeviceScale());
    const uint64_t sid = slot.slotId;
    const uintptr_t winNum = tabWindowHandle_;
    Json args = Json::object();
    args["expression"] = Json(std::string("(() => { ") + kLookUpMeasureFn +
        " const s = getSelection(); if (!s || !s.rangeCount || s.isCollapsed) return null;"
        " return sxMeasure(s.getRangeAt(0), ''); })()");
    args["returnByValue"] = Json(true);
    slot.tab->requestPageInfo("Runtime.evaluate", args,
        [this, sid, winNum, text, web, backing, fallbackX, fallbackY](Json resp) {
            int idx = findTabIndexBySlotId(sid);
            if (idx < 0 || idx != bar_.selected) return;
            const auto& val = resp.get("result").get("value");
            if (val.isObject() && val.get("width").asDouble(0) > 0.0 && val.get("height").asDouble(0) > 0.0) {
                const float dpr = float(val.get("dpr").asDouble(backing));
                const float scale = std::max(0.1f, float(val.get("scale").asDouble(1.0)));
                const float toPt = std::max(0.25f, dpr / backing) * scale;
                const float rx = web.x + (float(val.get("left").asDouble()) - float(val.get("offsetLeft").asDouble())) * toPt;
                const float ry = web.y + (float(val.get("top").asDouble()) - float(val.get("offsetTop").asDouble())) * toPt;
                const float rw = float(val.get("width").asDouble()) * toPt;
                const float rh = float(val.get("height").asDouble()) * toPt;
                const float textLuma = float(val.get("textLuma").asDouble(-1.0));
                const float bgLuma = float(val.get("bgLuma").asDouble(-1.0));
                if (webTabs_[idx].tab) webTabs_[idx].tab->executeJavaScript("window.getSelection()?.removeAllRanges();");
                safarium::macShowLookUp(winNum, text, rx, ry, rw, rh, fallbackX, fallbackY, textLuma, bgLuma);
                return;
            }
            safarium::macShowLookUp(winNum, text, 0.f, 0.f, 0.f, 0.f, fallbackX, fallbackY);
        });
}

void SafariumApp::prepareMacForceLookUpAtPoint(float winX, float winY,
                                               std::function<void(safarium::MacLookUpHit)> done) {
    static const bool dbg = [] { const char* e = std::getenv("SAFARIUM_LOOKUP_DEBUG"); return e && e[0] == '1'; }();
    if (!done) return;
    if (dbg) {
        std::fprintf(stderr, "[lk-prep] winPt=(%.1f,%.1f) start=%d hist=%d ov=%d sel=%d\n",
                     winX, winY, (int)activeTabIsStartPage(), (int)activeTabIsHistoryPage(),
                     (int)tabOverviewOpen_, bar_.selected);
    }
    if (activeTabIsStartPage() || activeTabIsHistoryPage() || tabOverviewOpen_ ||
        bar_.selected < 0 || bar_.selected >= int(webTabs_.size())) {
        done({});
        return;
    }
    auto& slot = webTabs_[bar_.selected];
    if (!slot.tab) { done({}); return; }
    const Rect web = webBounds();
    const float localX = winX - web.x;
    const float localY = winY - web.y;
    if (dbg) {
        std::fprintf(stderr, "[lk-prep] web=(%.1f,%.1f,%.1f,%.1f) local=(%.1f,%.1f)\n",
                     web.x, web.y, web.w, web.h, localX, localY);
    }
    if (localX < 0.f || localY < 0.f || localX > web.w || localY > web.h) { done({}); return; }
    const float backing = std::max(0.5f, webDeviceScale());
    const uint64_t sid = slot.slotId;
    std::string expr = std::string("((px, py, backing) => { ") + kLookUpMeasureFn +
        " const v = window.visualViewport;"
        " const k = (devicePixelRatio / backing) * (v ? v.scale : 1);"
        " let x = px / k + (v ? v.offsetLeft : 0), y = py / k + (v ? v.offsetTop : 0);"
        " let doc = document, ox = 0, oy = 0, el = doc.elementFromPoint(x, y);"
        " for (let depth = 0; el && depth < 12; depth++) {"
        "   if (el.shadowRoot) { const inner = el.shadowRoot.elementFromPoint(x, y); if (inner && inner !== el) { el = inner; continue; } }"
        "   if (el.localName === 'iframe') {"
        "     try { const idoc = el.contentDocument; if (idoc) { const fr = el.getBoundingClientRect();"
        "       const ix = x - fr.left, iy = y - fr.top; const inner = idoc.elementFromPoint(ix, iy);"
        "       if (inner) { ox += fr.left; oy += fr.top; x = ix; y = iy; doc = idoc; el = inner; continue; } } } catch (e) {}"
        "   } break;"
        " }"
        " for (let n = el; n; n = n.parentElement || (n.getRootNode && n.getRootNode() instanceof ShadowRoot ? n.getRootNode().host : null)) {"
        "   if (n.localName !== 'a') continue;"
        "   const rawHref = typeof n.href === 'string' ? n.href : (n.href && n.href.baseVal);"
        "   if (!rawHref) continue;"
        "   let resolved = null; try { resolved = new URL(rawHref, doc.baseURI || location.href).href; } catch (e) { continue; }"
        "   if (!/^https?:/i.test(resolved)) break;"
        "   const rects = Array.from(n.getClientRects()).filter(b => b.width > 0 && b.height > 0);"
        "   let b = rects.find(b => x >= b.left && x <= b.right && y >= b.top && y <= b.bottom) || n.getBoundingClientRect();"
        "   if ((b.height > 48 || b.width > 500) && el && el !== n && n.contains(el)) {"
        "     const cRects = Array.from(el.getClientRects()).filter(r => r.width > 0 && r.height > 0);"
        "     const cb = cRects.find(r => x >= r.left && x <= r.right && y >= r.top && y <= r.bottom) || el.getBoundingClientRect();"
        "     if (cb.width > 4 && cb.height > 4 && cb.width * cb.height < b.width * b.height * 0.85) b = cb;"
        "   }"
        "   const col = sxColors(el || n);"
        "   return { link: resolved, left: b.left + ox, top: b.top + oy, width: b.width, height: b.height,"
        "     textLuma: col.textLuma, bgLuma: col.bgLuma,"
        "     dpr: devicePixelRatio, scale: v ? v.scale : 1, offsetLeft: v ? v.offsetLeft : 0, offsetTop: v ? v.offsetTop : 0 };"
        " }"
        " let node = null, off = 0;"
        " const cp = doc.caretPositionFromPoint && doc.caretPositionFromPoint(x, y);"
        " if (cp) { node = cp.offsetNode; off = cp.offset; }"
        " else { const cr = doc.caretRangeFromPoint && doc.caretRangeFromPoint(x, y); if (cr) { node = cr.startContainer; off = cr.startOffset; } }"
        " if (!node || node.nodeType !== 3) return null;"
        " const data = node.data;"
        " const seg = Array.from(new Intl.Segmenter(undefined, {granularity: 'word'}).segment(data))"
        "   .find(s => s.isWordLike && off >= s.index && off <= s.index + s.segment.length);"
        " if (!seg) return null;"
        " const r = doc.createRange(); r.setStart(node, seg.index); r.setEnd(node, seg.index + seg.segment.length);"
        " const hit = Array.from(r.getClientRects()).some(b => x >= b.left - 1 && x <= b.right + 1 && y >= b.top - 1 && y <= b.bottom + 1);"
        " if (!hit) return null;"
        " const m = sxMeasure(r, seg.segment); if (m) { m.left += ox; m.top += oy; } return m;"
        " })(" + std::to_string(localX) + ", " + std::to_string(localY) + ", " + std::to_string(backing) + ")";
    Json args = Json::object();
    args["expression"] = Json(std::move(expr));
    args["returnByValue"] = Json(true);
    slot.tab->requestPageInfo("Runtime.evaluate", args,
        [this, sid, web, backing, cb = std::move(done)](Json resp) {
            int idx = findTabIndexBySlotId(sid);
            if (idx < 0 || idx != bar_.selected) { cb({}); return; }
            if (dbg) {
                std::fprintf(stderr, "[lk-eval] resp=%s\n", resp.dump().c_str());
            }
            const auto& val = resp.get("result").get("value");
            if (!val.isObject()) { cb({}); return; }
            const std::string link = val.get("link").asString();
            const std::string term = val.get("text").asString();
            if ((link.empty() && term.empty()) || val.get("width").asDouble(0) <= 0.0 || val.get("height").asDouble(0) <= 0.0) { cb({}); return; }
            const float dpr = float(val.get("dpr").asDouble(backing));
            const float scale = std::max(0.1f, float(val.get("scale").asDouble(1.0)));
            const float toPt = std::max(0.25f, dpr / backing) * scale;
            safarium::MacLookUpHit hit;
            hit.term = term;
            hit.linkUrl = link;
            hit.documentUrl = webTabs_[idx].url;
            float rx = web.x + (float(val.get("left").asDouble()) - float(val.get("offsetLeft").asDouble())) * toPt;
            float ry = web.y + (float(val.get("top").asDouble()) - float(val.get("offsetTop").asDouble())) * toPt;
            float rw = float(val.get("width").asDouble()) * toPt;
            float rh = float(val.get("height").asDouble()) * toPt;
            // Clamp link highlight/anchor rect to visible web viewport so links partially
            // scrolled behind the toolbar never paint over the toolbar or anchor offscreen.
            const float cx0 = std::max(rx, web.x);
            const float cy0 = std::max(ry, web.y);
            const float cx1 = std::min(rx + rw, web.right());
            const float cy1 = std::min(ry + rh, web.bottom());
            if (cx1 > cx0 + 1.f && cy1 > cy0 + 1.f) {
                rx = cx0; ry = cy0; rw = cx1 - cx0; rh = cy1 - cy0;
            }
            hit.rectX = rx;
            hit.rectY = ry;
            hit.rectW = rw;
            hit.rectH = rh;
            hit.textLuma = float(val.get("textLuma").asDouble(-1.0));
            hit.bgLuma = float(val.get("bgLuma").asDouble(-1.0));
            cb(std::move(hit));
        });
}

void SafariumApp::performMacLookUpAtPoint(float winX, float winY) {
    const uintptr_t winNum = tabWindowHandle_;
    const uint64_t sid = (bar_.selected >= 0 && bar_.selected < int(webTabs_.size()))
        ? webTabs_[bar_.selected].slotId : 0;
    prepareMacForceLookUpAtPoint(winX, winY, [this, sid, winNum, winX, winY](safarium::MacLookUpHit hit) {
        if (!hit.linkUrl.empty()) {
            safarium::macShowLookUpLink(winNum, hit.linkUrl, hit.documentUrl,
                                        hit.rectX, hit.rectY, hit.rectW, hit.rectH, winX, winY,
                                        hit.textLuma, hit.bgLuma);
            return;
        }
        if (!hit.term.empty()) {
            const int idx = sid ? findTabIndexBySlotId(sid) : -1;
            if (idx >= 0 && idx == bar_.selected && webTabs_[idx].tab) {
                webTabs_[idx].tab->executeJavaScript(
                    "(() => { const s = window.getSelection(); if (s && !s.isCollapsed) s.removeAllRanges(); })()");
            }
            safarium::macShowLookUp(winNum, hit.term, hit.rectX, hit.rectY, hit.rectW, hit.rectH, winX, winY,
                                    hit.textLuma, hit.bgLuma);
            return;
        }
        safarium::macClearLookUpMouseSuppression(winNum);
    });
}
#endif

bool SafariumApp::reloadWebTab(WebTabSlot& slot, bool ignoreCache, const Image* refreshFrame) {
    if (const auto& error = slot.failure.error()) {
        // The surviving CEF document may still be the previous page.
        // Both the toolbar and a pull must retry the failed destination.
        const auto url = error->failedUrl.empty() ? slot.url : error->failedUrl;
        if (url.empty()) return false;
        slot.failure.beginRetry();
        slot.tab->navigate(url);
        return true;
    }
    const bool captured = refreshFrame && fitsHistoryPane(*refreshFrame) &&
                          isMeaningfulThumbnailFrame(*refreshFrame);
    // A repeat pull can reuse the visible surface while the hidden page
    // already reports a different canvas, toolbar and player state.
    const auto visible = slot.refreshCover;
    beginReloadHold(slot, captured ? refreshFrame : nullptr);
    slot.releaseReloadOnScroll = slot.reloadHold && slot.tab->hasNativeChildView();
    if (refreshFrame && slot.reloadHold) {
        slot.reloadHoldCommitted = false;
        if (visible) slot.refreshCover = visible;
        else slot.refreshCover = WebTabSlot::RefreshCover{
            .background = slot.pageBackground,
            .titleBar = toolbarEdge_.slot == slot.slotId ? toolbarEdge_.displayed : Vec4{},
            .video = slot.hasPlayableVideo || slot.tab->hasPlayableVideo()};
#ifdef __APPLE__
        if (captured && slot.tab->hasNativeChildView())
            setMacNavigationCover(slot.tab->nativeChildViewHandle(), slot.reloadHoldFrame.nativeSurface());
#endif
    }
    return slot.tab->reload(ignoreCache);
}

void SafariumApp::reloadTabs(bool ignoreCache) {
    syncWebTabsSize();
    auto reload = [&](int i, bool confirmedPost = false) {
        const auto& url = bar_.tabs[i].address;
        if (url.empty() || url.starts_with("safarium://")) return;
        if (i == bar_.selected) cancelPendingPull();
        auto& slot = webTabs_[i];
        if (!confirmedPost && slot.tab && !slot.failure.error() && slot.tab->hasPostData(0)) {
            const uint64_t sid = slot.slotId;
            confirmFormResubmission([this, sid, ignoreCache] {
                int idx = findTabIndexBySlotId(sid);
                if (idx < 0 || idx >= int(webTabs_.size()) || idx >= int(bar_.tabs.size())) return;
                auto& s = webTabs_[idx];
                if (!s.tab) return;
                if (idx == bar_.selected) bar_.beginImmediateReloadFeedback(s.slotId);
                s.navigationPrivacy = {};
                reloadWebTab(s, ignoreCache);
            });
            return;
        }
        if (i == bar_.selected) bar_.beginImmediateReloadFeedback(slot.slotId);
        slot.navigationPrivacy = {};
        if (slot.tab) reloadWebTab(slot, ignoreCache);
        else ensureWebTabFor(i, url);
    };
    if (ignoreCache || bar_.multiSelection().empty()) reload(bar_.selected);
    else for (int i : bar_.multiSelection()) reload(i, true);
}

void SafariumApp::toggleMuteTab(int idx) {
    syncWebTabsSize();
    if (idx < 0 || idx >= (int)webTabs_.size() || bar_.tabs[idx].address.empty() ||
        bar_.tabs[idx].address.starts_with("safarium://")) return;
    webTabs_[idx].muted = !webTabs_[idx].muted;
    if (webTabs_[idx].tab) {
        webTabs_[idx].tab->setAudioMuted(webTabs_[idx].muted);
    }
    updateTabAudioIndicator(idx);
}

bool SafariumApp::isTabMuted(int idx) const {
    if (idx < 0 || idx >= (int)webTabs_.size()) return false;
    return webTabs_[idx].muted;
}

void SafariumApp::setTabAudioPlaying(int idx, bool playing) {
    syncWebTabsSize();
    if (idx < 0 || idx >= (int)webTabs_.size()) return;
    webTabs_[idx].audible = playing;
    updateTabAudioIndicator(idx);
}

bool SafariumApp::isTabAudioPlaying(int idx) const {
    if (idx < 0 || idx >= (int)webTabs_.size()) return false;
    return webTabs_[idx].audible;
}

void SafariumApp::ensureFullscreenHost() {
    if (fullscreenHost_) return;
    FullscreenHostCallbacks cbs;
    cbs.webBounds = [this]() { return webBounds(); };
    cbs.ownerWindowHandle = [this]() { return tabWindowHandle_; };
    cbs.pageZoomFactor = [this]() {
        return std::max(0.25f, float(zoomPercent_) / 100.0f);
    };
    cbs.isSelectedTab = [this](uint64_t slotId) {
        return bar_.selected >= 0 && bar_.selected < int(webTabs_.size()) &&
               webTabs_[bar_.selected].slotId == slotId;
    };
    cbs.tabTitle = [this](uint64_t slotId) -> std::string {
        int idx = findTabIndexBySlotId(slotId);
        if (idx >= 0 && idx < int(bar_.tabs.size()) && !bar_.tabs[idx].title.empty())
            return bar_.tabs[idx].title;
        if (idx >= 0 && idx < int(webTabs_.size()) && !webTabs_[idx].pageTitle.empty())
            return webTabs_[idx].pageTitle;
        return settingsStore_.data().effectiveAppName();
    };
    cbs.onInWindowFullscreenChanged = [this](bool active) { setWebFullscreen(active); };
    cbs.setWindowFullscreen = [this](bool fs) { setWindowFullscreen(fs); };
    cbs.isWindowFullscreen = [this]() { return isWindowFullscreen(); };
    cbs.onWillEnterFullscreen = [this]() {
        privateResignTime_.reset();
        bar_.dismissTabPreview();
        dismissPopovers();
        elastic_.resetImmediately();
    };
    cbs.onRestoreWindowedWebSize = [this]() {
        for (auto& slot : webTabs_) {
            slot.lastResizeW = 0;
            slot.lastResizeH = 0;
        }
        resizeWebTabs();
    };
    cbs.onDidFinishExit = [this]() {
        privateResignTime_.reset();
        if (!privateLocked_ && bar_.selected >= 0 && bar_.selected < int(webTabs_.size()) && webTabs_[bar_.selected].tab)
            webTabs_[bar_.selected].tab->setFocus(true);
        if (!privateLockFocused_ && privateLockEnabled() && !privateLocked_)
            privateResignTime_ = notificationTime();
    };
    cbs.onShowVideoMenuFallback = [this](double rate, bool showStats, float wx, float wy) {
        std::vector<ContextMenu::Item> items;
        items.push_back({"Playback Speed", 0, false});
        constexpr double rates[5] = {0.5, 1.0, 1.25, 1.5, 2.0};
        constexpr const char* labels[5] = {"0.5×", "1×", "1.25×", "1.5×", "2×"};
        for (int i = 0; i < 5; ++i) {
            items.push_back({labels[i], 201 + i, true, {}, std::abs(rate - rates[i]) < 0.01 ? "sf:checkmark" : ""});
        }
        items.push_back({});
        items.push_back({showStats ? "Hide Media Statistics" : "Show Media Statistics", 206, true});
        if (bar_.selected >= 0 && bar_.selected < int(webTabs_.size()) && webTabs_[bar_.selected].tab)
            webTabs_[bar_.selected].tab->requestBackgroundSnapshot();
        const Rect web = webBounds();
        showWebMenu(std::move(items), {web.x + wx, web.y + wy});
    };
    cbs.onRequestExitFullscreen = [this]() {
        if (!fullscreenHost_) return;
        int idx = findTabIndexBySlotId(fullscreenHost_->fullscreenTabSlotId());
        if (idx < 0) idx = bar_.selected;
        WebTab* tab = (idx >= 0 && idx < int(webTabs_.size())) ? webTabs_[idx].tab.get() : nullptr;
        fullscreenHost_->requestUserExit(tab);
    };
    fullscreenHost_ = std::make_unique<FullscreenHost>(std::move(cbs));
}

void SafariumApp::ensurePipController() {
    if (pipController_) return;
    PipHostCallbacks cbs;
    cbs.onUserClose = [this]() {
        closePictureInPicture(/*pauseVideo=*/true, /*notifyPage=*/true, /*focusSourceTab=*/false, true);
    };
    cbs.onUserReturnToTab = [this]() {
        closePictureInPicture(/*pauseVideo=*/false, /*notifyPage=*/true, /*focusSourceTab=*/true, true);
    };
    cbs.onTogglePlay = [this]() {
        const int idx = findTabIndexBySlotId(pipTabSlotId_);
        if (idx >= 0 && idx < int(webTabs_.size()) && webTabs_[idx].tab) {
            webTabs_[idx].tab->togglePictureInPicturePlay();
        }
    };
    cbs.onSeekRelative = [this](double delta) {
        const int idx = findTabIndexBySlotId(pipTabSlotId_);
        if (idx >= 0 && idx < int(webTabs_.size()) && webTabs_[idx].tab) {
            webTabs_[idx].tab->seekPictureInPictureRelative(delta);
        }
    };
    cbs.onSeekAbsolute = [this](double target) {
        const int idx = findTabIndexBySlotId(pipTabSlotId_);
        if (idx >= 0 && idx < int(webTabs_.size()) && webTabs_[idx].tab) {
            webTabs_[idx].tab->seekPictureInPictureAbsolute(target);
        }
    };
    cbs.onPreferredFrameSizeChanged = [this](int pw, int ph) {
        const int idx = findTabIndexBySlotId(pipTabSlotId_);
        if (idx >= 0 && idx < int(webTabs_.size()) && webTabs_[idx].tab) {
            webTabs_[idx].tab->setPictureInPictureTargetSize(pw, ph);
        }
    };
    cbs.onWindowDidClose = [this]() {
        wakeDisplay();
    };
    pipController_ = std::make_unique<PipWindowController>(std::move(cbs));
}

void SafariumApp::startPipTaintedMirror(const std::string& srcUrl, const PipPlaybackState& st) {
    if (srcUrl.empty()) return;
    if (!(srcUrl.rfind("http://", 0) == 0 || srcUrl.rfind("https://", 0) == 0 || srcUrl.rfind("file://", 0) == 0)) return;
    if (pipMirrorTab_ && pipMirrorUrl_ == srcUrl) {
        syncPipTaintedMirror(st);
        return;
    }
    stopPipTaintedMirror();
    pipMirrorUrl_ = srcUrl;

    WebTabCallbacks cbs{};
    cbs.privateMode = privateMode_;
    cbs.profileId = privateMode_ ? std::string() : activeProfileId_;
    cbs.backgroundCheck = true;
    cbs.preferNativeChild = false;
    cbs.startActive = true;
    const double initTime = st.currentTime;
    const bool initPaused = st.paused;
    cbs.onLoadEnd = [this, initTime, initPaused](int) {
        if (!pipMirrorTab_) return;
        char js[512];
        std::snprintf(js, sizeof(js),
            "(()=>{const v=document.querySelector('video');if(!v)return;"
            "v.controls=false;v.muted=true;v.playsInline=true;"
            "v.style.cssText='position:fixed;inset:0;width:100vw;height:100vh;object-fit:cover;background:#000;';"
            "if(document.body)document.body.style.cssText='margin:0;overflow:hidden;background:#000;';"
            "if(isFinite(%.3f)&&%.3f>0)try{v.currentTime=%.3f;}catch(_){}"
            "if(%s){v.pause();}else{const p=v.play();if(p&&p.catch)p.catch(()=>{});}"
            "})();", initTime, initTime, initTime, initPaused ? "true" : "false");
        pipMirrorTab_->executeJavaScript(js);
    };
    const int w = 514;
    const int h = std::max(140, int(std::lround(double(w) / double(st.aspectRatio()))));
    pipMirrorTab_ = WebEngine::shared().createTab(srcUrl, w, h, 2.0f, std::move(cbs));
    if (!pipMirrorTab_) {
        pipMirrorUrl_.clear();
        return;
    }
    pipMirrorTab_->setAudioMuted(true);
    pipMirrorTab_->setTabActive(true);
    pipMirrorTab_->setFrameObserver([this](const uint8_t* bgra, int widthPx, int heightPx,
                                           std::shared_ptr<lg::NativeImageSurface> surface) {
        if (privateLocked_ || !pipController_ || !pipController_->isOpen()) return;
        if (surface) {
            pipController_->submitNativeSurface(widthPx, heightPx, std::move(surface));
        } else if (bgra && widthPx > 0 && heightPx > 0) {
            PipVideoFrame f{};
            f.pixels = bgra;
            f.width = widthPx;
            f.height = heightPx;
            f.bgra = true;
            pipController_->submitFrame(f);
        }
    });
}

void SafariumApp::syncPipTaintedMirror(const PipPlaybackState& st) {
    if (!pipMirrorTab_) return;
    char js[384];
    std::snprintf(js, sizeof(js),
        "(()=>{const v=document.querySelector('video');if(!v)return;"
        "v.controls=false;v.muted=true;"
        "if(isFinite(%.3f)&&Math.abs((v.currentTime||0)-%.3f)>0.35)try{v.currentTime=%.3f;}catch(_){}"
        "if(%s){if(!v.paused)v.pause();}else{if(v.paused){const p=v.play();if(p&&p.catch)p.catch(()=>{});}}"
        "})();", st.currentTime, st.currentTime, st.currentTime, st.paused ? "true" : "false");
    pipMirrorTab_->executeJavaScript(js);
}

void SafariumApp::stopPipTaintedMirror() {
    if (pipMirrorTab_) {
        pipMirrorTab_->setFrameObserver({});
        pipMirrorTab_->close();
        pipMirrorTab_.reset();
    }
    pipMirrorUrl_.clear();
}

void SafariumApp::handlePipEvent(uint64_t tabSlotId, const std::string& type, const std::string& json) {
    if (privateLocked_) return;
    const int idx = findTabIndexBySlotId(tabSlotId);
    if (idx < 0 || idx >= int(webTabs_.size()) || !webTabs_[idx].tab) return;

    auto parseState = [](const std::string& raw) {
        PipPlaybackState st{};
        Json obj;
        if (Json::parse(raw, obj) && obj.isObject()) {
            st.currentTime   = obj.get("cur").asDouble(0.0);
            st.duration      = obj.get("dur").asDouble(0.0);
            st.paused        = obj.get("paused").asBool(true);
            st.muted         = obj.get("muted").asBool(false);
            st.liveStream    = obj.get("live").asBool(false);
            st.naturalWidth  = float(obj.get("natW").asDouble(16.0));
            st.naturalHeight = float(obj.get("natH").asDouble(9.0));
        }
        return st;
    };

    if (type == "enter") {
        if (pipTabSlotId_ != 0 && pipTabSlotId_ != tabSlotId) {
            const int prevIdx = findTabIndexBySlotId(pipTabSlotId_);
            if (prevIdx >= 0 && prevIdx < int(webTabs_.size()) && webTabs_[prevIdx].tab) {
                webTabs_[prevIdx].tab->exitPictureInPicture(false);
                webTabs_[prevIdx].tab->setPictureInPictureActive(false);
            }
        }
        if (fullscreenHost_ && fullscreenHost_->isFullscreenActive() &&
            fullscreenHost_->fullscreenTabSlotId() == tabSlotId) {
            fullscreenHost_->requestUserExit(webTabs_[idx].tab.get());
        }
        pipTabSlotId_ = tabSlotId;
        stopPipTaintedMirror();
        webTabs_[idx].hasPlayableVideo = true;
        webTabs_[idx].tab->setPictureInPictureActive(true);
        ensurePipController();
        pipController_->open(parseState(json), tabWindowHandle_);
        wakeDisplay();
        return;
    }

    if (type == "tainted") {
        if (pipTabSlotId_ == tabSlotId && pipController_ && pipController_->isOpen()) {
            Json obj;
            std::string src;
            if (Json::parse(json, obj) && obj.isObject()) src = obj.get("src").asString();
            startPipTaintedMirror(src, parseState(json));
        }
        return;
    }

    if (type == "state") {
        if (pipTabSlotId_ == tabSlotId && pipController_ && pipController_->isOpen()) {
            const auto st = parseState(json);
            pipController_->updatePlaybackState(st);
            if (pipMirrorTab_) syncPipTaintedMirror(st);
        }
        return;
    }

    if (type == "exit") {
        if (pipTabSlotId_ == tabSlotId) {
            closePictureInPicture(/*pauseVideo=*/false, /*notifyPage=*/false, /*focusSourceTab=*/false, true);
        }
        return;
    }
}

void SafariumApp::handlePipFrame(uint64_t tabSlotId, const uint8_t* pixels, int width, int height,
                                 bool bgra, uint64_t seq) {
    if (privateLocked_ || tabSlotId != pipTabSlotId_ || !pipController_ || !pipController_->isOpen()) return;
    PipVideoFrame frame{};
    frame.pixels = pixels;
    frame.width = width;
    frame.height = height;
    frame.bgra = bgra;
    frame.seq = seq;
    pipController_->submitFrame(frame);
}

void SafariumApp::togglePictureInPictureForActiveTab(std::optional<lg::Vec2> point) {
    if (isPictureInPictureActive()) {
        closePictureInPicture(/*pauseVideo=*/false, /*notifyPage=*/true, /*focusSourceTab=*/true, true);
        return;
    }
    const int idx = bar_.selected;
    if (idx < 0 || idx >= int(webTabs_.size()) || !webTabs_[idx].tab) return;
    webTabs_[idx].tab->enterPictureInPicture(point);
}

void SafariumApp::closePictureInPicture(bool pauseVideo, bool notifyPage, bool focusSourceTab, bool animate) {
    stopPipTaintedMirror();
    const uint64_t sid = pipTabSlotId_;
    pipTabSlotId_ = 0;
    const int idx = sid ? findTabIndexBySlotId(sid) : -1;
    if (idx >= 0 && idx < int(webTabs_.size()) && webTabs_[idx].tab) {
        if (notifyPage) webTabs_[idx].tab->exitPictureInPicture(pauseVideo);
        webTabs_[idx].tab->setPictureInPictureActive(false);
        if (focusSourceTab && idx != bar_.selected) {
            selectTab(idx);
        }
    }
    if (pipController_ && pipController_->isOpen()) {
        pipController_->close(animate);
    }
    wakeDisplay();
}

bool SafariumApp::activeTabHasPlayableVideo() const {
    const int idx = bar_.selected;
    if (idx < 0 || idx >= int(webTabs_.size())) return false;
    return webTabs_[idx].hasPlayableVideo ||
           (webTabs_[idx].tab && webTabs_[idx].tab->hasPlayableVideo());
}

bool SafariumApp::capturePictureInPictureToPNG(const std::string& path) {
    return pipController_ && pipController_->isOpen() && pipController_->captureNextFrameToPNG(path);
}

void SafariumApp::setPictureInPictureTuckSide(PipTuckSide side) {
    if (pipController_ && pipController_->isOpen()) pipController_->setTuckSide(side);
}

PipTuckSide SafariumApp::pictureInPictureTuckSide() const {
    return (pipController_ && pipController_->isOpen()) ? pipController_->tuckSide() : PipTuckSide::None;
}

#ifdef __APPLE__
void SafariumApp::syncWindowButtons(bool fullscreen) {
    if (auxiliaryWindow_ != AuxiliaryWindow::None) return;
    // Keep the AppKit controls in the hit-test and accessibility trees.
    // LiquidGlass paints both the resting and hovered background states.
    const bool native = fullscreen || !webFullscreen_;
    const bool glass = !fullscreen && !webFullscreen_ && !windowFocused_;
    if (native == windowCfg_.macOSNativeWindowButtons && glass == bar_.lights.visible) return;
    windowCfg_.macOSNativeWindowButtons = native;
    bar_.lights.visible = glass;
    if (tabWindowHandle_) macSetWindowButtonsTransparent(tabWindowHandle_, glass);
    wakeDisplay();
}
#endif

void SafariumApp::onWindowFullscreenChanged(bool fullscreen) {
#if !defined(__APPLE__)
    if (!fullscreen && webFullscreen_ && fullscreenHost_ && fullscreenHost_->isFullscreenActive()) {
        int idx = findTabIndexBySlotId(fullscreenHost_->fullscreenTabSlotId());
        if (idx < 0) idx = bar_.selected;
        WebTab* tab = (idx >= 0 && idx < int(webTabs_.size())) ? webTabs_[idx].tab.get() : nullptr;
        fullscreenHost_->requestUserExit(tab);
    }
#else
    syncWindowButtons(fullscreen);
#endif
}

void SafariumApp::setWebFullscreen(bool fs) {
    if (webFullscreen_ == fs) return;
    resetGestures();
    auto action = fullscreenZoom_.reset();
    int old = findTabIndexBySlotId(fullscreenSlot_);
    if (!action.script.empty() && old >= 0 && webTabs_[old].tab)
        webTabs_[old].tab->executeJavaScriptInAllFrames(action.script);
    fullscreenSlot_ = fs && bar_.selected >= 0 && bar_.selected < int(webTabs_.size()) ?
        webTabs_[bar_.selected].slotId : 0;
#ifdef __APPLE__
    fullscreenExitFrame_ = {};
    if (!fs && old >= 0 && old == bar_.selected && webTabs_[old].tab &&
        !webTabs_[old].tab->hasNativeChildView() && webTabs_[old].frame) {
        // Keep the last video frame separate from the incoming CEF paints.
        // YouTube lays out its player over several frames after Esc.
        if (isMeaningfulThumbnailFrame(webTabs_[old].frame))
            webTabs_[old].thumbnail = downscaleThumbnail(webTabs_[old].frame, 560);
        fullscreenExitFrame_ = std::move(webTabs_[old].frame);
        fullscreenExitSlot_ = webTabs_[old].slotId;
        fullscreenExitDeadline_ = time_ + 1.f;
    }
#endif
    webFullscreen_ = fs;
    if (!fs && old >= 0 && old < int(webTabs_.size())) {
        webTabs_[old].lastResizeW = 0;
        webTabs_[old].lastResizeH = 0;
    }
    privateResignTime_.reset();
#ifdef __APPLE__
    syncWindowButtons(isWindowFullscreen());
#endif
    if (fs) {
        findMatchPopup_.blur();
        bar_.dismissTabPreview();
        dismissPopovers();
        elastic_.resetImmediately();
    } else if (!privateLockFocused_ && privateLockEnabled() && !privateLocked_) {
        privateResignTime_ = notificationTime();
    }
    favoritesMenu_.close();
    pressedFavorite_ = FavoriteTarget::None;
    resizeWebTabs();
#ifdef __APPLE__
    if (fullscreenExitFrame_) {
        const int width = int(std::round(webBounds().w / std::max(.25f, zoomPercent_ * .01f)));
        webTabs_[old].tab->executeJavaScript("window.__sxFsNotifyPainted?.(" + std::to_string(width) + ");");
    }
#endif
}

void SafariumApp::saveActivePageAsPdf(const std::string& path,
                                      std::function<void(const std::string&, bool)> onDone) {
    syncWebTabsSize();
    if (bar_.selected < 0 || bar_.selected >= (int)webTabs_.size() || !webTabs_[bar_.selected].tab) {
        if (onDone) onDone(path, false);
        return;
    }
    std::string outPath = path;
    if (outPath.empty()) {
        std::string dir = settingsStore_.data().downloadsLocation;
        if (dir.empty()) dir = std::filesystem::temp_directory_path().string();
        std::string title = (bar_.selected < (int)bar_.tabs.size() && !bar_.tabs[bar_.selected].title.empty())
                                ? bar_.tabs[bar_.selected].title
                                : "SafariumPage";
        std::string safe;
        for (char ch : title) {
            if (std::isalnum((unsigned char)ch) || ch == '-' || ch == '_') safe.push_back(ch);
            else if (ch == ' ') safe.push_back('_');
            if (safe.size() >= 36) break;
        }
        if (safe.empty()) safe = "SafariumPage";
        outPath = dir + "/" + safe + ".pdf";
    }
    webTabs_[bar_.selected].tab->printToPdf(outPath, [this, onDone](const std::string& savedPath, bool ok) {
        if (ok) {
            std::string fname = savedPath;
            auto slash = fname.find_last_of("/\\");
            if (slash != std::string::npos) fname = fname.substr(slash + 1);
            bar_.downloads.prepend({fname, "PDF Saved", 1.0f});
            bar_.downloads.entries.front().path = savedPath;
            shareDownload(bar_.downloads.entries.front());
            if (!privateMode_) downloadsStore_.recordDownload(fname, "PDF Saved", savedPath, true);
        }
        if (onDone) onDone(savedPath, ok);
    });
}

void SafariumApp::openWebContextMenu(const WebContextMenuParams& params) {
    webContextParams_ = params;
    webCefMenuCommands_.clear();
    webExtMenuCommands_.clear();
    std::vector<ContextMenu::Item> items;
    const auto web = webBounds();
#ifdef __APPLE__
    const bool nativeTopInset = !webFullscreen_ && profile_ && profile_->nativeLifecycle &&
        auxiliaryWindow_ == AuxiliaryWindow::None && macSupportsNativeTopContentInset();
#else
    const bool nativeTopInset = false;
#endif
    const Vec2 point{web.x + float(params.x), (nativeTopInset ? 0.f : web.y) + float(params.y)};

    auto searchEngineLabel = [](SearchEngineId id) -> const char* {
        switch (id) {
            case SearchEngineId::DuckDuckGo: return "DuckDuckGo";
            case SearchEngineId::Bing:       return "Bing";
            case SearchEngineId::Yahoo:      return "Yahoo";
            case SearchEngineId::Ecosia:     return "Ecosia";
            case SearchEngineId::Perplexity: return "Perplexity";
            case SearchEngineId::Kagi:       return "Kagi";
            case SearchEngineId::Startpage:  return "Startpage";
            case SearchEngineId::Brave:      return "Brave";
            case SearchEngineId::Google:
            default:                         return "Google";
        }
    };
    auto truncatedSelection = [](std::string raw) -> std::string {
        for (char& ch : raw) if (ch == '\n' || ch == '\r' || ch == '\t') ch = ' ';
        const auto first = raw.find_first_not_of(' ');
        if (first == std::string::npos) return {};
        const auto last = raw.find_last_not_of(' ');
        raw = raw.substr(first, last - first + 1);
        if (raw.size() > 32) {
            size_t cut = 31;
            while (cut > 0 && (static_cast<unsigned char>(raw[cut]) & 0xC0u) == 0x80u) --cut;
            raw = raw.substr(0, cut) + "…";
        }
        return raw;
    };

    const bool hasLink = !params.linkUrl.empty();
    const bool hasImage = (params.mediaType == WebMediaType::Image) && !params.sourceUrl.empty();
    const bool hasVideo = (params.mediaType == WebMediaType::Video);
    const bool hasAudio = (params.mediaType == WebMediaType::Audio);
    const std::string selPreview = truncatedSelection(params.selectionText);
    const bool hasSelection = !selPreview.empty();
    const std::string searchWithLabel = std::string("Search with ") +
        searchEngineLabel(settingsStore_.data().effectiveSearchEngine(privateMode_));

    if (params.isEditable) {
        if (hasSelection) {
            items.push_back({"Look Up “" + selPreview + "”", 122, true});
            items.push_back({searchWithLabel, 123, true});
            items.push_back({});
        }
        const uint32_t ef = params.editStateFlags;
        items.push_back({"Undo", 130, (ef & (1u << 0)) != 0});
        items.push_back({"Redo", 131, (ef & (1u << 1)) != 0});
        items.push_back({});
        items.push_back({"Cut", 132, (ef & (1u << 2)) != 0});
        items.push_back({"Copy", 106, (ef & (1u << 3)) != 0 || hasSelection});
        items.push_back({"Paste", 107, (ef & (1u << 4)) != 0});
        items.push_back({"Paste and Match Style", 133, (ef & (1u << 4)) != 0});
        items.push_back({"Select All", 134, (ef & (1u << 6)) != 0});
    } else if (hasLink || hasImage) {
        if (hasLink) {
            items.push_back({"Open Link in New Tab", 101, true});
            items.push_back({"Open Link in New Window", 121, true});
            items.push_back({});
            items.push_back({"Download Linked File", 140, true});
            items.push_back({"Download Linked File As…", 141, true});
            items.push_back({});
            items.push_back({"Copy Link", 102, true});
        }
        if (hasImage) {
            if (hasLink) items.push_back({});
            items.push_back({"Open Image in New Tab", 142, true});
            items.push_back({"Open Image in New Window", 143, true});
            items.push_back({});
            items.push_back({"Save Image to “Downloads”", 144, true});
            items.push_back({"Save Image As…", 145, true});
            items.push_back({});
            items.push_back({"Copy Image Address", 146, true});
            items.push_back({"Copy Image", 147, true});
        }
        items.push_back({});
        items.push_back({"Share…", hasImage ? 149 : 148, true});
    } else if (hasVideo || hasAudio) {
        const bool paused = (params.mediaStateFlags & (1u << 1)) != 0;
        const bool muted = (params.mediaStateFlags & (1u << 2)) != 0;
        items.push_back({paused ? "Play" : "Pause", 160, true});
        items.push_back({muted ? "Unmute" : "Mute", 161, true});
        if (hasVideo) {
            items.push_back({"Enter Full Screen", 162, true});
            const bool pipHere = isPictureInPictureActive() &&
                bar_.selected >= 0 && bar_.selected < int(webTabs_.size()) &&
                webTabs_[bar_.selected].slotId == pipTabSlotId_;
            items.push_back({pipHere ? "Exit Picture in Picture" : "Enter Picture in Picture", 163, true});
        }
        if (!params.sourceUrl.empty()) {
            items.push_back({});
            items.push_back({hasVideo ? "Open Video in New Tab" : "Open Audio in New Tab", 142, true});
            items.push_back({hasVideo ? "Download Video" : "Download Audio", 144, true});
            items.push_back({hasVideo ? "Copy Video Address" : "Copy Audio Address", 146, true});
        }
        items.push_back({});
        items.push_back({"Share…", 149, true});
    } else if (hasSelection) {
        items.push_back({"Look Up “" + selPreview + "”", 122, true});
        items.push_back({searchWithLabel, 123, true});
        items.push_back({});
        items.push_back({"Copy", 106, true});
        items.push_back({"Copy Link with Highlight", 124, true});
        items.push_back({});
        items.push_back({"Share…", 150, true});
    } else {
        items.push_back({"Back", 103, params.canGoBack || bar_.canGoBack});
        if (params.canGoForward || bar_.canGoForward) items.push_back({"Forward", 104, true});
        items.push_back({"Reload Page", 105, true});
        items.push_back({});
        if (params.isSubframe && !params.frameUrl.empty()) {
            items.push_back({"Open Frame in New Tab", 151, true});
            items.push_back({});
        }
        items.push_back({"Show Page Source", 111, true});
        items.push_back({"Save Page As…", 112, true});
        items.push_back({});
        items.push_back({"Print Page…", 113, true});
    }

    // Adaptive extension context menu items (Chromium live CefMenuModel + MV3 contexts matching)
    std::vector<ContextMenu::Item> extItems;
    std::set<std::string> seenExtLabels;
    int nextDynamicId = 5000;

    auto buildCefCustom = [&](auto& self, const std::vector<WebCustomMenuItem>& src) -> std::vector<ContextMenu::Item> {
        std::vector<ContextMenu::Item> out;
        for (const auto& c : src) {
            if (c.separator) {
                if (!out.empty() && !out.back().isSeparator()) out.push_back({});
                continue;
            }
            if (!c.children.empty()) {
                auto kids = self(self, c.children);
                if (!kids.empty()) {
                    ContextMenu::Item sub{c.label, 0, c.enabled, std::move(kids)};
                    out.push_back(std::move(sub));
                }
            } else if (!c.label.empty()) {
                const int id = nextDynamicId++;
                webCefMenuCommands_[id] = c.commandId;
                ContextMenu::Item leaf{c.label, id, c.enabled};
                leaf.checked = c.checked;
                out.push_back(std::move(leaf));
            }
        }
        while (!out.empty() && out.back().isSeparator()) out.pop_back();
        return out;
    };
    for (auto& ci : buildCefCustom(buildCefCustom, params.customItems)) {
        if (!ci.isSeparator()) seenExtLabels.insert(ci.label);
        extItems.push_back(std::move(ci));
    }

#ifdef __APPLE__
    // Also adaptively filter bridged MV3 extension contextMenus by active target contexts.
    auto contextMatches = [&](const std::vector<std::string>& contexts) -> bool {
        const bool plainPage = !params.isEditable && !hasLink && !hasImage && !hasVideo && !hasAudio && !hasSelection;
        if (contexts.empty()) return plainPage;
        for (const auto& raw : contexts) {
            std::string c = raw;
            for (char& ch : c) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            if (c == "all") return true;
            if (c == "editable" && params.isEditable) return true;
            if (c == "selection" && hasSelection) return true;
            if (c == "link" && hasLink) return true;
            if (c == "image" && hasImage) return true;
            if (c == "video" && hasVideo) return true;
            if (c == "audio" && hasAudio) return true;
            if (c == "frame" && params.isSubframe) return true;
            if (c == "page" && plainPage) return true;
        }
        return false;
    };
    auto buildBridgedTree = [&](auto& self, const std::string& extId,
                                const std::vector<extensions::MenuItem>& list) -> std::vector<ContextMenu::Item> {
        std::vector<ContextMenu::Item> out;
        for (const auto& m : list) {
            if (m.separator) {
                if (!out.empty() && !out.back().isSeparator()) out.push_back({});
                continue;
            }
            if (!m.children.empty()) {
                auto kids = self(self, extId, m.children);
                if (!kids.empty()) {
                    out.push_back({m.title, 0, m.enabled, std::move(kids)});
                }
                continue;
            }
            if (!contextMatches(m.contexts) || m.title.empty()) continue;
            const int id = nextDynamicId++;
            webExtMenuCommands_[id] = {extId, m.id};
            ContextMenu::Item leaf{m.title, id, m.enabled};
            leaf.checked = m.checked;
            out.push_back(std::move(leaf));
        }
        while (!out.empty() && out.back().isSeparator()) out.pop_back();
        return out;
    };
    for (const auto& ext : extensionStore_.extensions()) {
        if (!ext.enabled || (privateMode_ && !ext.allowInPrivate)) continue;
        if (seenExtLabels.contains(ext.name)) continue;
        auto rawTree = extensions::menu(ext.id);
        if (rawTree.empty()) continue;
        auto filtered = buildBridgedTree(buildBridgedTree, ext.id, rawTree);
        if (filtered.empty()) continue;
        if (filtered.size() == 1 && filtered[0].children.empty() && filtered[0].label == ext.name) {
            extItems.push_back(std::move(filtered[0]));
        } else {
            extItems.push_back({ext.name, 0, true, std::move(filtered)});
        }
    }
#endif

    if (!extItems.empty()) {
        items.push_back({});
        for (auto& ei : extItems) items.push_back(std::move(ei));
    }
    items.push_back({});
    items.push_back({"Inspect Element", 110, true});

    if (bar_.selected >= 0 && bar_.selected < int(webTabs_.size()) && webTabs_[bar_.selected].tab)
        webTabs_[bar_.selected].tab->requestBackgroundSnapshot();
    showWebMenu(std::move(items), point);
}

bool SafariumApp::buildNativeWebContextMenu(const WebContextMenuParams& params,
                                            const std::vector<WebCustomMenuItem>& chromiumItems,
                                            std::vector<WebCustomMenuItem>& outItems) {
    webContextParams_ = params;
    webCefMenuCommands_.clear();
    webExtMenuCommands_.clear();
    outItems.clear();

    auto addItem = [&](const std::string& label, int actionId, bool enabled = true) {
        WebCustomMenuItem it;
        it.commandId = actionId;
        it.label = label;
        it.enabled = enabled;
        it.isNative = false;
        outItems.push_back(std::move(it));
    };
    auto addSep = [&]() {
        if (outItems.empty() || outItems.back().separator) return;
        WebCustomMenuItem sep;
        sep.separator = true;
        outItems.push_back(std::move(sep));
    };
    auto lowerStr = [](std::string s) {
        for (char& ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        return s;
    };
    auto searchEngineLabel = [](SearchEngineId id) -> const char* {
        switch (id) {
            case SearchEngineId::DuckDuckGo: return "DuckDuckGo";
            case SearchEngineId::Bing:       return "Bing";
            case SearchEngineId::Yahoo:      return "Yahoo";
            case SearchEngineId::Ecosia:     return "Ecosia";
            case SearchEngineId::Perplexity: return "Perplexity";
            case SearchEngineId::Kagi:       return "Kagi";
            case SearchEngineId::Startpage:  return "Startpage";
            case SearchEngineId::Brave:      return "Brave";
            case SearchEngineId::Google:
            default:                         return "Google";
        }
    };
    auto truncatedSelection = [](std::string raw) -> std::string {
        for (char& ch : raw) if (ch == '\n' || ch == '\r' || ch == '\t') ch = ' ';
        const auto first = raw.find_first_not_of(' ');
        if (first == std::string::npos) return {};
        const auto last = raw.find_last_not_of(' ');
        raw = raw.substr(first, last - first + 1);
        if (raw.size() > 32) {
            size_t cut = 31;
            while (cut > 0 && (static_cast<unsigned char>(raw[cut]) & 0xC0u) == 0x80u) --cut;
            raw = raw.substr(0, cut) + "…";
        }
        return raw;
    };

    const bool hasLink = !params.linkUrl.empty();
    const bool hasImage = (params.mediaType == WebMediaType::Image) && !params.sourceUrl.empty();
    const bool hasVideo = (params.mediaType == WebMediaType::Video);
    const bool hasAudio = (params.mediaType == WebMediaType::Audio);
    const std::string selPreview = truncatedSelection(params.selectionText);
    const bool hasSelection = !selPreview.empty();
    const std::string searchWithLabel = std::string("Search with ") +
        searchEngineLabel(settingsStore_.data().effectiveSearchEngine(privateMode_));

    auto isExtensionCmd = [](int cid) {
        return (cid >= 220 && cid <= 250) || (cid >= 49000 && cid <= 49999);
    };
    auto isSpellSuggestion = [](int cid) {
        return (cid >= 200 && cid <= 206);
    };
    auto isMacEditableSubmenu = [&](const WebCustomMenuItem& it) -> bool {
        if (it.children.empty()) return false;
        const std::string low = lowerStr(it.label);
        return low.find("spelling") != std::string::npos ||
               low.find("substitutions") != std::string::npos ||
               low.find("transformations") != std::string::npos ||
               low.find("font") != std::string::npos ||
               low.find("speech") != std::string::npos ||
               low.find("writing direction") != std::string::npos ||
               low.find("paragraph direction") != std::string::npos;
    };
    auto isSpeechSubmenu = [&](const WebCustomMenuItem& it) -> bool {
        return !it.children.empty() && lowerStr(it.label).find("speech") != std::string::npos;
    };

    if (params.isEditable) {
        bool hadSpell = false;
        for (const auto& ci : chromiumItems) {
            if (!ci.separator && isSpellSuggestion(ci.commandId)) {
                outItems.push_back(ci);
                hadSpell = true;
            }
        }
        if (hadSpell) addSep();
        if (hasSelection) {
            addItem("Look Up “" + selPreview + "”", 122, true);
            addItem(searchWithLabel, 123, true);
            addSep();
        }
        const uint32_t ef = params.editStateFlags;
        if ((ef & (1u << 0)) != 0 || (ef & (1u << 1)) != 0) {
            addItem("Undo", 130, (ef & (1u << 0)) != 0);
            addItem("Redo", 131, (ef & (1u << 1)) != 0);
            addSep();
        }
        addItem("Cut", 132, (ef & (1u << 2)) != 0);
        addItem("Copy", 106, (ef & (1u << 3)) != 0 || hasSelection);
        addItem("Paste", 107, (ef & (1u << 4)) != 0);
        if ((ef & (1u << 4)) != 0) addItem("Paste and Match Style", 133, true);
        addItem("Select All", 134, (ef & (1u << 6)) != 0);

        bool addedNativeSubSep = false;
        bool hasSpelling = false, hasSubstitutions = false, hasFont = false, hasSpeech = false, hasDirection = false;
        for (const auto& ci : chromiumItems) {
            if (!ci.separator && isMacEditableSubmenu(ci)) {
                if (!addedNativeSubSep) { addSep(); addedNativeSubSep = true; }
                WebCustomMenuItem kept = ci;
                const std::string low = lowerStr(kept.label);
                if (low.find("spelling") != std::string::npos) hasSpelling = true;
                if (low.find("substitutions") != std::string::npos) hasSubstitutions = true;
                if (low.find("font") != std::string::npos) hasFont = true;
                if (low.find("speech") != std::string::npos) hasSpeech = true;
                if (low.find("writing direction") != std::string::npos || low.find("paragraph direction") != std::string::npos) {
                    hasDirection = true;
                    if (low == "writing direction") kept.label = "Paragraph Direction";
                }
                outItems.push_back(std::move(kept));
            }
        }
#ifdef __APPLE__
        auto makeCustomItem = [](const std::string& label, int actionId, bool enabled = true, bool checked = false) {
            WebCustomMenuItem it;
            it.commandId = actionId;
            it.label = label;
            it.enabled = enabled;
            it.checked = checked;
            it.isNative = false;
            return it;
        };
        auto makeSep = []() {
            WebCustomMenuItem s;
            s.separator = true;
            return s;
        };
        if (!hasSpelling || !hasSubstitutions || !hasFont || !hasSpeech || !hasDirection) {
            if (!addedNativeSubSep) { addSep(); addedNativeSubSep = true; }
        }
        if (!hasSpelling) {
            WebCustomMenuItem sub;
            sub.label = "Spelling and Grammar";
            sub.children = {
                makeCustomItem("Show Spelling and Grammar", 300),
                makeCustomItem("Check Document Now", 301),
                makeSep(),
                makeCustomItem("Check Spelling While Typing", 302, true, macTextMenuPref(0)),
                makeCustomItem("Check Grammar With Spelling", 303, true, macTextMenuPref(1)),
                makeCustomItem("Correct Spelling Automatically", 304, true, macTextMenuPref(2)),
            };
            outItems.push_back(std::move(sub));
        }
        if (!hasSubstitutions) {
            WebCustomMenuItem sub;
            sub.label = "Substitutions";
            sub.children = {
                makeCustomItem("Show Substitutions", 310),
                makeSep(),
                makeCustomItem("Smart Copy/Paste", 311, true, macTextMenuPref(3)),
                makeCustomItem("Smart Quotes", 312, true, macTextMenuPref(4)),
                makeCustomItem("Smart Dashes", 313, true, macTextMenuPref(5)),
                makeCustomItem("Smart Links", 314, true, macTextMenuPref(6)),
                makeCustomItem("Data Detectors", 315, true, macTextMenuPref(7)),
                makeCustomItem("Text Replacement", 316, true, macTextMenuPref(8)),
            };
            outItems.push_back(std::move(sub));
        }
        if (!hasFont) {
            WebCustomMenuItem sub;
            sub.label = "Font";
            sub.children = {
                makeCustomItem("Show Fonts", 320),
                makeCustomItem("Bold", 321),
                makeCustomItem("Italic", 322),
                makeCustomItem("Underline", 323),
                makeSep(),
                makeCustomItem("Bigger", 324),
                makeCustomItem("Smaller", 325),
                makeSep(),
                makeCustomItem("Show Colors", 326),
            };
            outItems.push_back(std::move(sub));
        }
        if (!hasSpeech) {
            WebCustomMenuItem sub;
            sub.label = "Speech";
            sub.children = {
                makeCustomItem("Start Speaking", 330, true),
                makeCustomItem("Stop Speaking", 331, macIsSpeechSpeaking()),
            };
            outItems.push_back(std::move(sub));
        }
        if (!hasDirection) {
            WebCustomMenuItem sub;
            sub.label = "Paragraph Direction";
            sub.children = {
                makeCustomItem("Default", 340),
                makeCustomItem("Left to Right", 341),
                makeCustomItem("Right to Left", 342),
            };
            outItems.push_back(std::move(sub));
        }
#endif
    } else if (hasLink || hasImage) {
        if (hasLink) {
            addItem("Open Link in New Tab", 101, true);
            addItem("Open Link in New Window", 121, true);
            addSep();
            addItem("Download Linked File", 140, true);
            addItem("Download Linked File As…", 141, true);
            addSep();
            addItem("Copy Link", 102, true);
        }
        if (hasImage) {
            if (hasLink) addSep();
            addItem("Open Image in New Tab", 142, true);
            addItem("Open Image in New Window", 143, true);
            addSep();
            addItem("Save Image to “Downloads”", 144, true);
            addItem("Save Image As…", 145, true);
            addSep();
            addItem("Copy Image Address", 146, true);
            addItem("Copy Image", 147, true);
        }
        addSep();
        addItem("Share…", hasImage ? 149 : 148, true);
    } else if (hasVideo || hasAudio) {
        const bool paused = (params.mediaStateFlags & (1u << 1)) != 0;
        const bool muted = (params.mediaStateFlags & (1u << 2)) != 0;
        addItem(paused ? "Play" : "Pause", 160, true);
        addItem(muted ? "Unmute" : "Mute", 161, true);
        if (hasVideo) {
            addItem("Enter Full Screen", 162, true);
            const bool pipHere = isPictureInPictureActive() &&
                bar_.selected >= 0 && bar_.selected < int(webTabs_.size()) &&
                webTabs_[bar_.selected].slotId == pipTabSlotId_;
            addItem(pipHere ? "Exit Picture in Picture" : "Enter Picture in Picture", 163, true);
        }
        if (!params.sourceUrl.empty()) {
            addSep();
            addItem(hasVideo ? "Open Video in New Tab" : "Open Audio in New Tab", 142, true);
            addItem(hasVideo ? "Download Video" : "Download Audio", 144, true);
            addItem(hasVideo ? "Copy Video Address" : "Copy Audio Address", 146, true);
        }
        addSep();
        addItem("Share…", 149, true);
    } else if (hasSelection) {
        addItem("Look Up “" + selPreview + "”", 122, true);
        addItem(searchWithLabel, 123, true);
        addSep();
        addItem("Copy", 106, true);
        addItem("Copy Link with Highlight", 124, true);
        addSep();
        addItem("Share…", 150, true);
        bool hadSpeech = false;
        for (const auto& ci : chromiumItems) {
            if (!ci.separator && isSpeechSubmenu(ci)) {
                addSep();
                outItems.push_back(ci);
                hadSpeech = true;
                break;
            }
        }
#ifdef __APPLE__
        if (!hadSpeech) {
            addSep();
            WebCustomMenuItem sub;
            sub.label = "Speech";
            WebCustomMenuItem start; start.commandId = 330; start.label = "Start Speaking"; start.enabled = true;
            WebCustomMenuItem stop; stop.commandId = 331; stop.label = "Stop Speaking"; stop.enabled = macIsSpeechSpeaking();
            sub.children = {std::move(start), std::move(stop)};
            outItems.push_back(std::move(sub));
        }
#endif
    } else {
        addItem("Back", 103, params.canGoBack || bar_.canGoBack);
        if (params.canGoForward || bar_.canGoForward) addItem("Forward", 104, true);
        addItem("Reload Page", 105, true);
        addSep();
        if (params.isSubframe && !params.frameUrl.empty()) {
            addItem("Open Frame in New Tab", 151, true);
            addSep();
        }
        addItem("Show Page Source", 111, true);
        addItem("Save Page As…", 112, true);
        addSep();
        addItem("Print Page…", 113, true);
    }

    // Preserve all live Chromium extension submenus in place (exact IDs, icons, and arbitrary depth)
    std::set<std::string> seenExtLabels;
    bool addedExtSep = false;
    for (const auto& ci : chromiumItems) {
        if (ci.separator) continue;
        bool hasExtLeaf = isExtensionCmd(ci.commandId);
        if (!hasExtLeaf && !ci.children.empty()) {
            auto checkExt = [&](auto& self, const std::vector<WebCustomMenuItem>& kids) -> bool {
                for (const auto& k : kids) {
                    if (!k.separator && isExtensionCmd(k.commandId)) return true;
                    if (!k.children.empty() && self(self, k.children)) return true;
                }
                return false;
            };
            hasExtLeaf = checkExt(checkExt, ci.children);
        }
        if (hasExtLeaf && !ci.label.empty()) {
            if (!addedExtSep) { addSep(); addedExtSep = true; }
            seenExtLabels.insert(ci.label);
            outItems.push_back(ci);
        }
    }

#ifdef __APPLE__
    // Append bridged MV3 extension menus not already provided by Chromium's live model.
    int nextDynamicId = 1000; // Fits within MENU_ID_USER_FIRST..MENU_ID_USER_LAST (26500..28500)
    auto contextMatches = [&](const std::vector<std::string>& contexts) -> bool {
        const bool plainPage = !params.isEditable && !hasLink && !hasImage && !hasVideo && !hasAudio && !hasSelection;
        if (contexts.empty()) return plainPage;
        for (const auto& raw : contexts) {
            const std::string c = lowerStr(raw);
            if (c == "all") return true;
            if (c == "editable" && params.isEditable) return true;
            if (c == "selection" && hasSelection) return true;
            if (c == "link" && hasLink) return true;
            if (c == "image" && hasImage) return true;
            if (c == "video" && hasVideo) return true;
            if (c == "audio" && hasAudio) return true;
            if (c == "frame" && params.isSubframe) return true;
            if (c == "page" && plainPage) return true;
        }
        return false;
    };
    auto buildBridgedTree = [&](auto& self, const std::string& extId,
                                const std::vector<extensions::MenuItem>& list) -> std::vector<WebCustomMenuItem> {
        std::vector<WebCustomMenuItem> out;
        for (const auto& m : list) {
            if (m.separator) {
                if (!out.empty() && !out.back().separator) {
                    WebCustomMenuItem sep;
                    sep.separator = true;
                    out.push_back(std::move(sep));
                }
                continue;
            }
            if (!m.children.empty()) {
                auto kids = self(self, extId, m.children);
                if (!kids.empty()) {
                    WebCustomMenuItem sub;
                    sub.label = m.title;
                    sub.enabled = m.enabled;
                    sub.children = std::move(kids);
                    out.push_back(std::move(sub));
                }
                continue;
            }
            if (!contextMatches(m.contexts) || m.title.empty() || nextDynamicId >= 1800) continue;
            const int id = nextDynamicId++;
            webExtMenuCommands_[id] = {extId, m.id};
            WebCustomMenuItem leaf;
            leaf.commandId = id;
            leaf.label = m.title;
            leaf.enabled = m.enabled;
            leaf.checked = m.checked;
            out.push_back(std::move(leaf));
        }
        while (!out.empty() && out.back().separator) out.pop_back();
        return out;
    };
    for (const auto& ext : extensionStore_.extensions()) {
        if (!ext.enabled || (privateMode_ && !ext.allowInPrivate)) continue;
        if (seenExtLabels.contains(ext.name)) continue;
        auto rawTree = extensions::menu(ext.id);
        if (rawTree.empty()) continue;
        auto filtered = buildBridgedTree(buildBridgedTree, ext.id, rawTree);
        if (filtered.empty()) continue;
        if (!addedExtSep) { addSep(); addedExtSep = true; }
        if (filtered.size() == 1 && filtered[0].label == ext.name) {
            outItems.push_back(std::move(filtered[0]));
        } else {
            WebCustomMenuItem root;
            root.label = ext.name;
            root.enabled = true;
            root.children = std::move(filtered);
            outItems.push_back(std::move(root));
        }
    }
#endif

    addSep();
    addItem("Inspect Element", 110, true);
    return true;
}

void SafariumApp::showWebMenu(std::vector<ContextMenu::Item> items, Vec2 point) {
    // Use the last painted page, before toolbar effects or tab overview blending.
    // Keep the appearance stable while video and other page content change.
    const int i = bar_.selected;
    webMenuDark_ = darkMode_ || webFullscreen_ || (i >= 0 && i < int(webTabs_.size()) && webTabs_[i].darkPage);
    openWebMenu(webContextMenu_, std::move(items), point, {vpW_, vpH_}, webMenuDark_, rendererRef_);
}

void SafariumApp::triggerWebContextMenuAction(int actionId) {
    webContextMenu_.close();
    WebTab* activeTab = (bar_.selected >= 0 && bar_.selected < int(webTabs_.size()))
        ? webTabs_[bar_.selected].tab.get() : nullptr;
    if (actionId <= 0) {
        if (activeTab) activeTab->cancelContextMenu();
        return;
    }
    if (auto cefIt = webCefMenuCommands_.find(actionId); cefIt != webCefMenuCommands_.end()) {
        if (activeTab) activeTab->executeContextMenuCommand(cefIt->second);
        return;
    }
    if (activeTab) activeTab->cancelContextMenu();
#ifdef __APPLE__
    if (auto extIt = webExtMenuCommands_.find(actionId); extIt != webExtMenuCommands_.end()) {
        extensions::ClickContext clickCtx;
        clickCtx.pageUrl = webContextParams_.pageUrl.empty()
            ? (bar_.selected >= 0 && bar_.selected < int(bar_.tabs.size()) ? bar_.tabs[bar_.selected].address : std::string{})
            : webContextParams_.pageUrl;
        clickCtx.frameUrl = webContextParams_.frameUrl;
        clickCtx.linkUrl = webContextParams_.linkUrl;
        clickCtx.srcUrl = webContextParams_.sourceUrl;
        clickCtx.selectionText = webContextParams_.selectionText;
        clickCtx.editable = webContextParams_.isEditable;
        switch (webContextParams_.mediaType) {
            case WebMediaType::Image: clickCtx.mediaType = "image"; break;
            case WebMediaType::Video: clickCtx.mediaType = "video"; break;
            case WebMediaType::Audio: clickCtx.mediaType = "audio"; break;
            default: break;
        }
        extensions::click(extIt->second.first, extIt->second.second, clickCtx);
        return;
    }
#endif

    auto shareAtContextPoint = [&](ShareItemKind kind, const std::string& payload) {
        if (payload.empty()) return;
        const Rect web = webBounds();
        const Rect anchor{web.x + float(webContextParams_.x) - 2.f, web.y + float(webContextParams_.y) - 2.f, 4.f, 4.f};
        if (lg::queryShareCapabilities().supported &&
            showSharePicker({{{kind, payload, {}}}, anchor, SharePreferredEdge::MinY})) {
            return;
        }
        setClipboardText(payload);
    };

    switch (actionId) {
    case 101: // Open Link in New Tab
        if (!webContextParams_.linkUrl.empty()) {
            syncWebTabsSize();
            openLinkInTab(webTabs_[bar_.selected].slotId, webContextParams_.linkUrl, settingsStore_.data().activateNewTabs, true);
        }
        break;
    case 121: // Open Link in New Window
        if (!webContextParams_.linkUrl.empty()) {
            if (promptForAppLink(webContextParams_.linkUrl)) break;
            auto child = std::make_shared<SafariumApp>(privateMode_, profile_, activeProfileId_);
            if (openWindow(child, WindowKind::Independent)) child->navigateActiveTab(webContextParams_.linkUrl, "", true);
        }
        break;
    case 122: // Look Up
        if (!webContextParams_.selectionText.empty()) {
#ifdef __APPLE__
            const Rect web = webBounds();
            performMacLookUpSelection(webContextParams_.selectionText,
                                      web.x + float(webContextParams_.x),
                                      web.y + float(webContextParams_.y));
#endif
        }
        break;
    case 123: // Search with <Engine>
        if (!webContextParams_.selectionText.empty()) {
            syncWebTabsSize();
            const std::string searchUrl = resolveShellInput(
                settingsStore_.data().effectiveSearchEngine(privateMode_), webContextParams_.selectionText);
            openLinkInTab(webTabs_[bar_.selected].slotId, searchUrl, true, false);
        }
        break;
    case 124: { // Copy Link with Highlight
        std::string base = !webContextParams_.pageUrl.empty()
            ? webContextParams_.pageUrl
            : (bar_.selected >= 0 && bar_.selected < int(bar_.tabs.size()) ? bar_.tabs[bar_.selected].address : std::string{});
        if (!base.empty() && !webContextParams_.selectionText.empty()) {
            const auto hashPos = base.find('#');
            if (hashPos != std::string::npos) base.erase(hashPos);
            std::string enc;
            for (unsigned char c : webContextParams_.selectionText) {
                if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') enc.push_back(char(c));
                else {
                    char hex[4];
                    std::snprintf(hex, sizeof(hex), "%%%02X", unsigned(c));
                    enc += hex;
                }
            }
            setClipboardText(base + "#:~:text=" + enc);
        }
        break;
    }
    case 102: // Copy Link
        if (!webContextParams_.linkUrl.empty()) setClipboardText(webContextParams_.linkUrl);
        break;
    case 103:
        if (bar_.onAction) bar_.onAction(BrowserToolbar::Action::Back, bar_.selected);
        break;
    case 104:
        if (bar_.onAction) bar_.onAction(BrowserToolbar::Action::Forward, bar_.selected);
        break;
    case 105:
        if (bar_.onAction) bar_.onAction(BrowserToolbar::Action::Reload, bar_.selected);
        break;
    case 106:
        if (activeTab) activeTab->copySelection();
        break;
    case 107:
        if (activeTab) activeTab->pasteClipboard();
        break;
    case 130:
        if (activeTab) activeTab->undo();
        break;
    case 131:
        if (activeTab) activeTab->redo();
        break;
    case 132:
        if (activeTab) activeTab->cutSelection();
        break;
    case 133:
        if (activeTab) activeTab->pasteAndMatchStyle();
        break;
    case 134:
        if (activeTab) activeTab->selectAll();
        break;
    case 140: // Download Linked File
        if (activeTab && !webContextParams_.linkUrl.empty()) activeTab->startDownload(webContextParams_.linkUrl);
        break;
    case 141: // Download Linked File As…
        if (activeTab && !webContextParams_.linkUrl.empty() && !isFileDialogOpen())
            activeTab->startDownload(webContextParams_.linkUrl, {.saveAs = true});
        break;
    case 142: // Open Image / Media in New Tab
        if (!webContextParams_.sourceUrl.empty()) {
            syncWebTabsSize();
            openLinkInTab(webTabs_[bar_.selected].slotId, webContextParams_.sourceUrl, settingsStore_.data().activateNewTabs, true);
        }
        break;
    case 143: // Open Image in New Window
        if (!webContextParams_.sourceUrl.empty()) {
            auto child = std::make_shared<SafariumApp>(privateMode_, profile_, activeProfileId_);
            if (openWindow(child, WindowKind::Independent)) child->navigateActiveTab(webContextParams_.sourceUrl, "", true);
        }
        break;
    case 144: // Save Image to “Downloads” / Download Media
        if (activeTab && !webContextParams_.sourceUrl.empty()) activeTab->startDownload(webContextParams_.sourceUrl);
        break;
    case 145: // Save Image As…
        if (activeTab && !webContextParams_.sourceUrl.empty() && !isFileDialogOpen())
            activeTab->startDownload(webContextParams_.sourceUrl, {.saveAs = true});
        break;
    case 146: // Copy Image / Media Address
        if (!webContextParams_.sourceUrl.empty()) setClipboardText(webContextParams_.sourceUrl);
        break;
    case 147: // Copy Image
        if (activeTab) activeTab->copyImageAt(webContextParams_.x, webContextParams_.y, webContextParams_.sourceUrl);
        break;
    case 148: // Share Link
        shareAtContextPoint(ShareItemKind::URL, webContextParams_.linkUrl);
        break;
    case 149: // Share Image / Media
        shareAtContextPoint(ShareItemKind::URL, !webContextParams_.sourceUrl.empty() ? webContextParams_.sourceUrl : webContextParams_.pageUrl);
        break;
    case 150: // Share Selection
        shareAtContextPoint(ShareItemKind::Text, webContextParams_.selectionText);
        break;
    case 151: // Open Frame in New Tab
        if (!webContextParams_.frameUrl.empty()) {
            syncWebTabsSize();
            openLinkInTab(webTabs_[bar_.selected].slotId, webContextParams_.frameUrl, settingsStore_.data().activateNewTabs, true);
        }
        break;
    case 160: case 161: case 162: {
        if (activeTab) {
            char js[360];
            const char* op = actionId == 160 ? "if(m.paused)m.play();else m.pause();"
                           : actionId == 161 ? "m.muted=!m.muted;"
                                             : "if(m.requestFullscreen)m.requestFullscreen();";
            std::snprintf(js, sizeof(js),
                "(()=>{const el=document.elementFromPoint(%d,%d);"
                "const m=el&&((el.tagName==='VIDEO'||el.tagName==='AUDIO')?el:el.closest&&el.closest('video,audio'));"
                "if(m){%s}})();", webContextParams_.x, webContextParams_.y, op);
            activeTab->executeJavaScript(js);
        }
        break;
    }
    case 163:
        if (isPictureInPictureActive() &&
            bar_.selected >= 0 && bar_.selected < int(webTabs_.size()) &&
            webTabs_[bar_.selected].slotId == pipTabSlotId_) {
            closePictureInPicture(/*pauseVideo=*/false, /*notifyPage=*/true, /*focusSourceTab=*/false, true);
        } else {
            togglePictureInPictureForActiveTab(lg::Vec2{float(webContextParams_.x), float(webContextParams_.y)});
        }
        break;
    case 201: case 202: case 203: case 204: case 205: {
        constexpr double rates[5] = {0.5, 1.0, 1.25, 1.5, 2.0};
        if (activeTab) {
            char js[160];
            std::snprintf(js, sizeof(js), "window.__sxActiveVideoMenu && window.__sxActiveVideoMenu.setRate(%.3f);",
                          rates[actionId - 201]);
            activeTab->executeJavaScript(js);
        }
        break;
    }
    case 206:
        if (activeTab)
            activeTab->executeJavaScript("window.__sxActiveVideoMenu && window.__sxActiveVideoMenu.toggleStats();");
        break;
#ifdef __APPLE__
    case 300: case 301:
        macShowSpellingPanel(webContextParams_.selectionText);
        break;
    case 302: case 303: case 304: {
        const bool enabled = macToggleTextMenuPref(actionId - 302);
        if (actionId == 302 && activeTab) {
            activeTab->executeJavaScript(
                enabled ? "(()=>{const e=document.activeElement;if(e)e.spellcheck=true;})();"
                        : "(()=>{const e=document.activeElement;if(e)e.spellcheck=false;})();");
        }
        break;
    }
    case 310:
        macShowSubstitutionsPanel();
        break;
    case 311: case 312: case 313: case 314: case 315: case 316:
        macToggleTextMenuPref(3 + (actionId - 311));
        break;
    case 320:
        macShowFontsPanel();
        break;
    case 321:
        if (activeTab) activeTab->executeJavaScript("document.execCommand('bold');");
        break;
    case 322:
        if (activeTab) activeTab->executeJavaScript("document.execCommand('italic');");
        break;
    case 323:
        if (activeTab) activeTab->executeJavaScript("document.execCommand('underline');");
        break;
    case 324:
        if (activeTab) activeTab->executeJavaScript("document.execCommand('increaseFontSize');");
        break;
    case 325:
        if (activeTab) activeTab->executeJavaScript("document.execCommand('decreaseFontSize');");
        break;
    case 326:
        macShowColorsPanel();
        break;
    case 330:
        if (!webContextParams_.selectionText.empty()) {
            macStartSpeakingText(webContextParams_.selectionText);
        } else if (activeTab) {
            activeTab->executeJavaScript(
                "(()=>{const s=String(window.getSelection()||'');if(s)return;const e=document.activeElement;"
                "if(e&&typeof e.select==='function'){e.select();}})();");
        }
        break;
    case 331:
        macStopSpeakingText();
        break;
    case 340: case 341: case 342:
        if (activeTab) {
            const char* js = actionId == 340
                ? "(()=>{const e=document.activeElement;if(e){e.removeAttribute('dir');if(e.style)e.style.direction='';}})();"
                : (actionId == 341
                    ? "(()=>{const e=document.activeElement;if(e){e.setAttribute('dir','ltr');if(e.style)e.style.direction='ltr';}})();"
                    : "(()=>{const e=document.activeElement;if(e){e.setAttribute('dir','rtl');if(e.style)e.style.direction='rtl';}})();");
            activeTab->executeJavaScript(js);
        }
        break;
#endif
    case 108:
        toggleMuteTab(bar_.selected);
        break;
    case 109:
        saveActivePageAsPdf();
        break;
    case 110:
        openDevToolsForActiveTab(webContextParams_.x, webContextParams_.y);
        break;
    case 111:
        if (activeTab) activeTab->viewPageSource();
        break;
    case 112: {
        const int index = bar_.selected;
        if (index < 0 || index >= int(webTabs_.size()) || !webTabs_[index].tab || isFileDialogOpen()) break;
        const auto sid = webTabs_[index].slotId;
        auto title = bar_.tabs[index].title;
        for (auto& ch : title) if (std::string_view("\\/:*?\"<>|").find(ch) != std::string_view::npos || static_cast<unsigned char>(ch) < 32) ch = '_';
        if (title.empty()) title = "SafariumPage";
        FileDialogOptions options;
        options.mode = FileDialogMode::SaveFile;
        options.title = "Save Page As";
        options.suggestedName = title + ".html";
        options.filters = {{"HTML", {"html", "htm"}}, {"PDF", {"pdf"}}};
        nativeFileDialogPending_ = true;
        if (!showFileDialog(std::move(options), [this, sid](FileDialogResult result) {
            nativeFileDialogPending_ = false;
            if (result.status != FileDialogStatus::Accepted || result.paths.empty()) return;
            const int index = findTabIndexBySlotId(sid);
            if (index < 0 || !webTabs_[index].tab) return;
            auto path = result.paths.front();
            std::filesystem::path destination{std::u8string(path.begin(), path.end())};
            if (destination.extension() == ".pdf" || destination.extension() == ".PDF") {
                webTabs_[index].tab->printToPdf(path, [](const std::string&, bool) {});
                return;
            }
            if (!destination.has_extension()) destination += ".html";
            webTabs_[index].tab->getPageSource([destination = std::move(destination)](std::string source) {
                if (source.empty()) return;
                std::ofstream file(destination, std::ios::binary | std::ios::trunc);
                file.write(source.data(), static_cast<std::streamsize>(source.size()));
            });
        })) nativeFileDialogPending_ = false;
        break;
    }
    case 113:
        printActivePage();
        break;
    default:
        break;
    }
}

void SafariumApp::answerJsDialog(bool ok, const std::string& promptInput) {
    if (!jsAlert_.isOpen()) return;
    auto reply = promptInput.empty() ? jsAlert_.promptText() : promptInput;
    auto sid = jsDialogSlotId_;
    jsDialogSlotId_ = 0;
    jsAlert_.dismiss();
    completeJsDialog(sid, ok, reply);
    showNextJsDialog();
}

void SafariumApp::completeJsDialog(uint64_t sid, bool ok, const std::string& input) {
    int idx = findTabIndexBySlotId(sid);
    if (idx < 0 || !webTabs_[idx].tab) return;
    auto& slot = webTabs_[idx];
    if (!ok && jsDialogReq_.type == WebJsDialogType::BeforeUnload && !jsDialogReq_.originUrl.empty()) {
        auto& tab = bar_.tabs[idx];
        slot.url = tab.address = jsDialogReq_.originUrl;
        slot.pageTitle = tab.title = jsDialogReq_.pageTitle.empty() ? extractDomain(slot.url) : jsDialogReq_.pageTitle;
        tab.favicon = makeDomainArtwork(extractDomain(slot.url));
        auto& history = histories_[idx];
        if (history.cursor >= 0 && history.cursor < int(history.stack.size())) history.stack[history.cursor] = slot.url;
        if (idx == bar_.selected) { syncNavState(); restoreZoomForActiveTab(); }
    }
    slot.tab->respondToJsDialog(ok, input);
}

void SafariumApp::dismissJsDialog(uint64_t sid) {
    std::erase_if(pendingJsDialogs_, [sid](const auto& pending) { return pending.first == sid; });
    if (jsDialogSlotId_ != sid) return;
    jsDialogSlotId_ = 0;
    jsAlert_.dismiss();
    showNextJsDialog();
}

void SafariumApp::showNextJsDialog() {
    if (privateLocked_ || browserPromptOpen() || isPermissionDialogOpen()) return;
    while (!pendingJsDialogs_.empty()) {
        auto [sid, request] = std::move(pendingJsDialogs_.front());
        pendingJsDialogs_.pop_front();
        int idx = findTabIndexBySlotId(sid);
        if (idx < 0 || !webTabs_[idx].tab) continue;
        jsDialogReq_ = std::move(request);
        jsDialogSlotId_ = sid;
        AlertOptions options;
        options.iconImage = currentAppIcon();
        if (jsDialogReq_.type == WebJsDialogType::BeforeUnload) {
            options.severity = AlertSeverity::Warning;
            options.headline = jsDialogReq_.isReload ? "Are you sure you want to reload this page?" : "Are you sure you want to leave this page?";
            options.informativeText = jsDialogReq_.message.empty() ? "Changes you made may not be saved." : jsDialogReq_.message;
            options.actions.push_back({1, jsDialogReq_.isReload ? "Reload Page" : "Leave Page", AlertActionRole::Default});
        } else {
            auto host = BrowserSettingsStore::extractHost(jsDialogReq_.originUrl);
            if (host.empty()) host = jsDialogReq_.originUrl.empty() ? "This page" : jsDialogReq_.originUrl;
            options.headline = "From “" + host + "”:";
            options.informativeText = jsDialogReq_.message;
            options.actions.push_back({1, "OK", AlertActionRole::Default});
            if (jsDialogReq_.type == WebJsDialogType::Prompt) options.prompt = AlertPrompt{jsDialogReq_.defaultPrompt, "", false};
        }
        if (jsDialogReq_.type != WebJsDialogType::Alert) options.actions.push_back({2, "Cancel", AlertActionRole::Cancel});
        if (!jsAlert_.present(std::move(options), [this, sid](AlertResult result) {
            if (jsDialogSlotId_ != sid) return;
            jsDialogSlotId_ = 0;
            completeJsDialog(sid, result.kind == AlertResultKind::Action && result.actionID == 1,
                             result.promptText.value_or(""));
            showNextJsDialog();
        })) {
            jsDialogSlotId_ = 0;
            webTabs_[idx].tab->respondToJsDialog(false, "");
            continue;
        }
        return;
    }
}

void SafariumApp::dismissPermission(uint64_t slot, uint64_t id) {
    std::erase_if(pendingPermissions_, [&](const auto& item) { return item.slot == slot && item.id == id; });
    if (!activePermission_ || activePermission_->slot != slot || activePermission_->id != id) return;
    activePermission_.reset();
    if (auto cancel = std::exchange(cancelPermissionSheet_, {})) cancel();
    permissionAlert_.dismiss();
}

void SafariumApp::showNextPermission() {
    if (privateLocked_ || isPermissionDialogOpen() || browserPromptOpen() || !bar_.active() || isFileDialogOpen() ||
        settingsSheetOpen_ || privacySheetOpen_ || tabOverviewOpen_ || bar_.selected < 0 ||
        bar_.selected >= static_cast<int>(webTabs_.size())) return;
    std::erase_if(pendingPermissions_, [&](const auto& item) { return findTabIndexBySlotId(item.slot) < 0; });
    const auto slot = webTabs_[bar_.selected].slotId;
    auto item = std::find_if(pendingPermissions_.begin(), pendingPermissions_.end(), [&](const auto& request) {
        return request.slot == slot;
    });
    if (item == pendingPermissions_.end()) return;
    auto finish = [this](bool allow) {
        cancelPermissionSheet_ = {};
        auto prompt = std::exchange(activePermission_, std::nullopt);
        if (prompt && prompt->respond) prompt->respond(allow);
        showNextJsDialog();
    };
#ifdef __APPLE__
    if (profile_->nativeLifecycle) {
        // Queue until this tab's own window can present the AppKit sheet.
        auto window = ensureOwnTabWindowHandle();
        cancelPermissionSheet_ = showSitePermissionSheet(window, item->headline, item->detail, finish);
        if (!cancelPermissionSheet_) return;
    }
#endif
    activePermission_ = std::move(*item);
    pendingPermissions_.erase(item);
    if (cancelPermissionSheet_) return;
    permissionAlert_.present(currentAppIcon(), activePermission_->headline, activePermission_->detail, finish);
}

void SafariumApp::requestDownloadPermission(uint64_t slot, const std::string& host, std::function<void(bool)> respond) {
    const int idx = findTabIndexBySlotId(slot);
    if (idx < 0) {
        if (respond) respond(false);
        return;
    }
    const auto& tabSlot = webTabs_[idx];
    auto isBlankOrNative = [](const std::string& u) {
        return u.starts_with("about:") || u.starts_with("safarium://") || u.empty();
    };
    const bool hasRealWebUrl = !isBlankOrNative(tabSlot.url) &&
        idx < int(bar_.tabs.size()) && !isBlankOrNative(bar_.tabs[idx].address);
    if (!hasRealWebUrl && !tabSlot.awaitingLinkCommit) {
        if (respond) respond(false);
        return;
    }
    const std::string norm = BrowserSettingsStore::normalizeHost(host);
    if (!norm.empty() && sessionAllowedDownloadHosts_.count(norm)) {
        if (respond) respond(true);
        return;
    }
    pendingDownloadPrompts_.push_back({slot, norm.empty() ? host : norm, std::move(respond)});
    wakeDisplay();
}

void SafariumApp::cancelDownloadPrompts(uint64_t slot) {
    if (pendingDownloadPrompts_.empty()) return;
    std::vector<DownloadPermissionPrompt> canceled;
    for (auto& item : std::exchange(pendingDownloadPrompts_, {})) {
        if (item.slot != slot) pendingDownloadPrompts_.push_back(std::move(item));
        else canceled.push_back(std::move(item));
    }
    if (downloadPromptPressSlot_ == slot) downloadPromptPress_ = 0;
    for (auto& item : canceled) if (item.respond) item.respond(false);
}

void SafariumApp::resolveDownloadPermission(bool allow) {
    const auto current = downloadPrompt();
    if (current == pendingDownloadPrompts_.end()) return;
    auto prompt = std::move(*current);
    pendingDownloadPrompts_.erase(current);
    downloadPromptPress_ = 0;
    if (allow && !prompt.host.empty()) {
        sessionAllowedDownloadHosts_.insert(prompt.host);
        if (!privateMode_) {
            SiteSettings ss = settingsStore_.siteSettingsForHost(prompt.host);
            ss.downloads = "Allow";
            settingsStore_.setSiteSettingsForHost(prompt.host, ss);
        }
    }
    if (prompt.respond) prompt.respond(allow);
    if (!allow) {
        // The blank target belongs to this request until the user decides.
        // The normal deferred cleanup rechecks that it has not navigated.
        pendingDownloadTabClosures_.push_back(prompt.slot);
    } else if (!prompt.host.empty()) {
        std::vector<DownloadPermissionPrompt> approved;
        for (auto& item : std::exchange(pendingDownloadPrompts_, {})) {
            if (item.host != prompt.host) pendingDownloadPrompts_.push_back(std::move(item));
            else approved.push_back(std::move(item));
        }
        for (auto& item : approved) if (item.respond) item.respond(true);
    }
    wakeDisplay();
}

bool SafariumApp::handleDownloadPromptInput(const lg::InputEvent& ev) {
    const auto prompt = downloadPrompt();
    if (prompt == pendingDownloadPrompts_.end()) return false;
    const Vec2 pt{ev.x, ev.y};
    auto hitBtn = [&](Vec2 p) -> int {
        if (downloadPromptCancelRect_.contains(p)) return 1;
        if (downloadPromptAllowRect_.contains(p)) return 2;
        return 0;
    };
    switch (ev.type) {
    case InputEvent::PointerLeave:
        downloadPromptPress_ = 0;
        return true;
    case InputEvent::MouseDown:
        downloadPromptPress_ = hitBtn(pt);
        downloadPromptPressSlot_ = prompt->slot;
        return true;
    case InputEvent::MouseUp: {
        const int target = hitBtn(pt);
        const int pressed = std::exchange(downloadPromptPress_, 0);
        if (target != 0 && target == pressed && downloadPromptPressSlot_ == prompt->slot) {
            resolveDownloadPermission(target == 2);
        }
        return true;
    }
    case InputEvent::KeyDown:
        if (ev.keyCode == KeyCode::Escape) {
            resolveDownloadPermission(false);
            return true;
        }
        if (ev.keyCode == KeyCode::Return || ev.keyCode == KeyCode::KeypadEnter) {
            resolveDownloadPermission(true);
            return true;
        }
        return true;
    default:
        return true;
    }
}

void SafariumApp::drawDownloadPermissionDialog(const ElementContext& ctx, DrawList& out, Renderer& renderer) {
    const auto prompt = downloadPrompt();
    if (prompt == pendingDownloadPrompts_.end()) return;
    const Rect webR = webBounds();
    const bool dark = ctx.darkMode;
    // Calibrated to Safari's download permission sheet (440x145pt, r=16pt, 40pt footer, 40% light scrim).
    const Vec4 scrim = dark ? Vec4::rgba(0.f, 0.f, 0.f, 0.52f) : Vec4::rgba(0.f, 0.f, 0.f, 0.40f);
    out.uiOverlayRects.push_back(makeRectCmd(ctx, webR, 0.f, scrim));

    const float kW = std::min(440.f, std::max(280.f, webR.w - 32.f));
    constexpr float kH = 145.f;
    constexpr float kFooterH = 40.f;
    constexpr float kPadX = 25.f;
    const Rect card{
        std::round(webR.x + (webR.w - kW) * 0.5f),
        std::round(webR.y + (webR.h - kH) * 0.46f),
        kW, kH
    };
    const Vec4 cardFill = dark ? Vec4::hex(0x2c2c2e) : Vec4::hex(0xffffff);
    const Vec4 cardBorder = dark ? Vec4::rgba(1.f, 1.f, 1.f, 0.14f) : Vec4::rgba(0.f, 0.f, 0.f, 0.06f);
    const Vec4 shadow = Vec4::rgba(0.f, 0.f, 0.f, dark ? 0.50f : 0.24f);
    out.uiOverlayRects.push_back(makeRectCmd(ctx, card, 16.f, cardFill, cardBorder, 0.5f, shadow, 26.f, 10.f));

    const Vec4 titleInk = dark ? Vec4::rgba(1.f, 1.f, 1.f, 0.92f) : Vec4::hex(0x454547);
    const Vec4 bodyInk = dark ? Vec4::rgba(1.f, 1.f, 1.f, 0.68f) : Vec4::hex(0x666669);
    const Vec4 divCol = dark ? Vec4::rgba(1.f, 1.f, 1.f, 0.14f) : Vec4::hex(0xd5d5d5);
    const Vec4 accent = Vec4::hex(dark ? 0x4da0ff : 0x3e76de);

    const float textMaxW = std::max(80.f, card.w - 2.f * kPadX);
    constexpr float kTitleFontPt = 14.75f;
    constexpr float kBodyFontPt = 13.5f;
    std::string host = prompt->host;
    const std::string prefix = "Do you want to allow downloads on \xE2\x80\x9C";
    const std::string suffix = "\xE2\x80\x9D?";
    std::string title = prefix + host + suffix;
    if (renderer.measureTextWidth(title, kTitleFontPt, FontWeight::Semibold) > textMaxW && host.size() > 6) {
        const float fixedW = renderer.measureTextWidth(prefix + "\xE2\x80\xA6" + suffix, kTitleFontPt, FontWeight::Semibold);
        const float room = std::max(24.f, textMaxW - fixedW);
        size_t cut = host.size();
        while (cut > 3) {
            --cut;
            while (cut > 3 && (static_cast<unsigned char>(host[cut]) & 0xC0u) == 0x80u) --cut;
            if (renderer.measureTextWidth(host.substr(0, cut), kTitleFontPt, FontWeight::Semibold) <= room) break;
        }
        title = prefix + host.substr(0, cut) + "\xE2\x80\xA6" + suffix;
    }
    const std::string body1 = "You can change which websites can download files in the";
    const std::string body2 = "Websites section of " + settingsStore_.data().effectiveAppName() + " Settings.";

    const Vec4 cardClip{card.x, card.y, card.w, card.h};
    putTextCmd(ctx, out, title, card.x + kPadX, card.y + 30.f, kTitleFontPt, FontWeight::Semibold, titleInk, 0, 2, cardClip);
    putTextCmd(ctx, out, body1, card.x + kPadX, card.y + 58.f, kBodyFontPt, FontWeight::Regular, bodyInk, 0, 2, cardClip);
    putTextCmd(ctx, out, body2, card.x + kPadX, card.y + 77.f, kBodyFontPt, FontWeight::Regular, bodyInk, 0, 2, cardClip);

    const float divY = card.bottom() - kFooterH;
    out.uiOverlayRects.push_back(makeRectCmd(ctx, {card.x, divY, card.w, 1.f}, 0.f, divCol));

    constexpr float kBtnFontPt = 14.25f;
    constexpr float kBtnPadX = 10.f;
    constexpr float kTextGap = 30.f;
    constexpr float kRightInset = 26.f;
    const float allowTextW = renderer.measureTextWidth("Allow", kBtnFontPt, FontWeight::Medium);
    const float cancelTextW = renderer.measureTextWidth("Cancel", kBtnFontPt, FontWeight::Regular);
    const float allowW = allowTextW + 2.f * kBtnPadX;
    const float cancelW = cancelTextW + 2.f * kBtnPadX;
    const float btnH = 28.f;
    const float btnY = divY + (kFooterH - btnH) * 0.5f;
    downloadPromptAllowRect_ = {card.right() - kRightInset - allowTextW - kBtnPadX, btnY, allowW, btnH};
    downloadPromptCancelRect_ = {downloadPromptAllowRect_.x - (kTextGap - 2.f * kBtnPadX) - cancelW, btnY, cancelW, btnH};

    auto drawAction = [&](const Rect& r, const char* label, FontWeight weight, int id) {
        Vec4 ink = accent;
        if (downloadPromptPressSlot_ == prompt->slot && downloadPromptPress_ == id) ink.w *= 0.70f;
        putTextCmd(ctx, out, label, r.center().x, r.center().y, kBtnFontPt, weight, ink, 1, 2);
    };
    drawAction(downloadPromptCancelRect_, "Cancel", FontWeight::Regular, 1);
    drawAction(downloadPromptAllowRect_, "Allow", FontWeight::Medium, 2);
}

size_t SafariumApp::importItemCount(int index) const {
    if (!importScan_) return 0;
    if (index == 1) return importScan_->history.size();
    if (index == 3) return std::count_if(importScan_->extensions.begin(), importScan_->extensions.end(), [](const auto& extension) {
        return !extension.isAlreadyInstalled && extension.compatibility.isImportable();
    });
    return std::count_if(importScan_->bookmarks.begin(), importScan_->bookmarks.end(), [index](const auto& item) {
        return (item.folder == "Reading List") == (index == 2);
    });
}

bool SafariumApp::hasImportData() const {
    return importItemCount(0) || importItemCount(1) || importItemCount(2) || importItemCount(3);
}

bool SafariumApp::importNeedsAccess() const {
    return importScan_ && importScan_->accessBlocked && !importScanning_ && !importJob_;
}

void SafariumApp::beginProfileImport(const std::filesystem::path& path) {
    importActions_.reset();
    importDirectory_ = path;
    fileDialogPressKind_ = 0;
    importScan_.emplace();
    importScanning_ = true;
    for (bool& selected : importSelection_) selected = false;
    bookmarkFileError_ = selectedBrowserProfiles_.empty() ? "Checking profile…" :
        "Checking " + selectedBrowserProfiles_.front().browser + "…";
    const bool blocked = std::any_of(selectedBrowserProfiles_.begin(), selectedBrowserProfiles_.end(),
        [&](const auto& profile) { return profile.directory == path && profile.requiresPermissionGrant; });
    std::packaged_task<BrowserImportScan()> scan([path, blocked, installed = extensionStore_.extensions()] {
        auto result = scanImportProfile(path, installed);
        result.accessBlocked |= blocked;
        return result;
    });
    importScanFuture_ = scan.get_future();
    std::thread(std::move(scan)).detach();
    fileDialogInputFocused_ = false;
}

void SafariumApp::finishProfileImport() {
    if (!importScan_ || importScanning_ || importJob_) return;
    if (importNeedsAccess() && !hasImportData()) {
        openImportAccessSettings();
        return;
    }
    std::vector<BookmarkRecord> selected;
    for (auto& item : importScan_->bookmarks)
        if (importSelection_[item.folder == "Reading List" ? 2 : 0]) selected.push_back(item);
    if (selected.empty() && !importSelection_[1] && !importSelection_[3]) return;
    if (!selected.empty() && !bookmarksStore_.mergeImported(selected)) {
        bookmarkFileError_ = "Could not save imported bookmarks. Try again.";
        return;
    }
    if (importSelection_[1] && !activeHistoryStore().mergeImported(importScan_->history)) {
        savedPagesChanged();
        bookmarkFileError_ = "Could not save imported history. Try again.";
        return;
    }
    savedPagesChanged();
    if (importSelection_[3]) {
        std::vector<ImportedExtensionCandidate> extensions;
        for (const auto& candidate : importScan_->extensions)
            if (!candidate.isAlreadyInstalled && candidate.compatibility.isImportable()) extensions.push_back(candidate);
        if (!extensions.empty()) {
            auto registry = std::shared_ptr<ExtensionRegistryStore>(profile_, &profile_->extensions);
            importJob_ = std::make_shared<ExtensionImportJob>(std::move(extensions), std::move(registry),
                [profile = profile_] { ++profile->extensionsRevision; });
            bookmarkFileError_ = selectedBrowserProfiles_.empty() ? "Importing…" :
                "Importing from " + selectedBrowserProfiles_.front().browser + "…";
            importJob_->advance();
            return;
        }
    }
    if (welcome_) welcome_->importFinished(true);
    answerFileDialog({});
}

void SafariumApp::openNativeFileDialog(FileDialogOptions options) {
    nativeFileDialogPending_ = true;
    if (showFileDialog(std::move(options), [this](FileDialogResult result) {
        answerFileDialog(result.status == FileDialogStatus::Accepted ? result.paths : std::vector<std::string>{});
    })) return;
    nativeFileDialogPending_ = false;
    // The headless renderer has no native dialog backend. Retain the existing
    // deterministic path-sheet entry point so its isolated fixtures can answer.
    fileDialogSheet_.open();
}

void SafariumApp::answerFileDialog(const std::vector<std::string>& paths) {
    const bool native = nativeFileDialogPending_;
    nativeFileDialogPending_ = false;
    if (!fileDialogSheet_.isOpen() && !native) return;
    if (bookmarkFile_ != BookmarkFile::None) {
        bookmarkFileError_.clear();
        if (!paths.empty()) {
            const auto& utf8 = paths.front();
            std::filesystem::path path{std::u8string(utf8.begin(),utf8.end())};
            if (bookmarkFile_==BookmarkFile::Import) {
                std::error_code ec;
                if (std::filesystem::is_directory(path, ec)) {
                    fileDialogSheet_.open();
                    beginProfileImport(path);
                    return;
                }
                auto imported = readImportedBookmarks(path);
                if (imported.empty()) bookmarkFileError_="No supported bookmarks found in this file.";
                else if (!bookmarksStore_.mergeImported(imported)) bookmarkFileError_="Could not save imported bookmarks.";
                else savedPagesChanged();
            } else {
                if (!path.has_extension()) path += ".html";
                std::error_code ec;
                if (!native && std::filesystem::symlink_status(path,ec).type()!=std::filesystem::file_type::not_found)
                    bookmarkFileError_="File already exists. Choose another name.";
                else {
                    auto temporary = path;
                    temporary += ".tmp-" + std::to_string(std::random_device{}());
                    std::ofstream output(temporary,std::ios::binary);
                    output << bookmarksStore_.netscapeHTML();
                    output.close();
                    ec.clear();
                    if (output) std::filesystem::rename(temporary, path, ec);
                    if (!output || ec) {
                        bookmarkFileError_="Could not save the bookmarks file.";
                        std::error_code ignored;
                        std::filesystem::remove(temporary, ignored);
                    }
                }
            }
            if (welcome_ && bookmarkFile_ == BookmarkFile::Import)
                welcome_->importFinished(bookmarkFileError_.empty());
            if (!bookmarkFileError_.empty() && !native) return;
        }
        bookmarkFile_ = BookmarkFile::None;
        importScan_.reset();
        importScanFuture_ = {};
        importJob_.reset();
        importScanning_ = false;
        importProfilePopup_.close();
        selectedBrowserProfiles_.clear();
    }
    int idx = findTabIndexBySlotId(fileDialogSlotId_);
    fileDialogSheet_.dismiss();
    fileDialogInputFocused_ = false;
    fileDialogSlotId_ = 0;
    if (choosingWallpaper_) {
        choosingWallpaper_ = false;
        if (!paths.empty()) {
            if (auto image = loadImageFile(paths.front())) {
                images_["customWallpaper"] = std::move(image);
                settingsStore_.data().customWallpaperPath = paths.front();
                settingsStore_.data().showBackgroundImage = showBackgroundImg_ = true;
                settingsStore_.save();
            }
        }
        return;
    }
    if (idx >= 0 && idx < (int)webTabs_.size() && webTabs_[idx].tab) {
        webTabs_[idx].tab->respondToFileDialog(paths);
    }
}

WebTabCallbacks SafariumApp::callbacksForTab(uint64_t sid) {
    WebTabCallbacks cbs;
    cbs.displayWindow = [this] { return tabWindowHandle_; };
    cbs.preferNativeChild = (profile_ && profile_->nativeLifecycle && auxiliaryWindow_ == AuxiliaryWindow::None);
    cbs.privateMode = privateMode_;
    cbs.profileId = privateMode_ ? std::string() : activeProfileId_;
    cbs.initialDarkMode = darkMode_;
    cbs.initialRefractiveGlass = settingsStore_.data().refractiveGlassToolbar;
#ifdef __APPLE__
    cbs.initialTopInset = (cbs.preferNativeChild && !webFullscreen_ && macSupportsNativeTopContentInset())
        ? int(std::lround(toolbarBackdropBottom())) : 0;
#endif
    cbs.onFrameReady = [this] { wakeDisplay(); };
    cbs.onDevToolsAction = [this,sid](const std::string& action) {
        pendingDevToolsActions_.emplace_back(sid, action);
        wakeDisplay();
    };
    cbs.onDevToolsClosed = [this,sid] {
        pendingDevToolsActions_.emplace_back(sid, "closed");
        wakeDisplay();
    };
    cbs.onAppLink = [this, sid](const std::string& url) { return promptForAppLink(url, sid); };
    cbs.onBeforeMainNavigation = [this, sid] {
        if (webHoverSlot_ == sid) setHoveredLink({}, true);
        if (appLinkSlotId_ == sid) appLinkAlert_.dismiss();
        const int i = findTabIndexBySlotId(sid);
        if (i < 0 || i != bar_.selected || webFullscreen_ || swipe_.visuals() ||
            activeTabIsStartPage() || activeTabIsHistoryPage()) return;
        auto& slot = webTabs_[i];
        if (!slot.tab || !slot.tab->hasNativeChildView() || slot.reloadHold) return;
        // Pin while the outgoing document is still visible. OnLoadStart
        // can be delivered after Chromium has already cleared its surface.
        slot.tab->consumeFrame(slot.frame);
        beginReloadHold(slot);
        // A local link can commit before the next display tick. Finish the
        // opaque cover before returning control to Chromium, as in GoBack.
        if (slot.reloadHold && !immediateFrameInProgress())
            requestImmediateFrame({.waitForCompletion = true});
        wakeDisplay();
    };
    cbs.onNavigationReady = [this, sid] {
        const int i = findTabIndexBySlotId(sid);
        if (i < 0) return;
        auto& slot = webTabs_[i];
        slot.navigationReady = true;
        if (i == bar_.selected && slot.tab && slot.tab->hasNativeChildView() &&
            (slot.reloadHold || swipe_.isHoldingCommittedSnapshot())) {
            slot.tab->requestBackgroundSnapshot();
            wakeDisplay();
        }
    };
    cbs.onLoadStart = [this, sid](const std::string& url) {
        int idx = findTabIndexBySlotId(sid);
        if (idx < 0) return;
        auto& slot = webTabs_[idx];
        if (!url.empty() && url != "about:blank") {
            cancelDownloadPrompts(sid);
            slot.awaitingLinkCommit = false;
            if (url != slot.pendingNavFromUrl) {
                slot.pendingNavFromUrl.clear();
                slot.pendingNavFromTitle.clear();
                slot.pendingNavFromFavicon = {};
                slot.pendingNavForwardUrl.clear();
            }
            slot.stoppedWhileLoadingUrl.clear();
        }
        // AddressChange can run first and already bind entryId to the
        // destination. Never store the outgoing pixels under that new key.
        if (slot.url != url) rememberFrame(slot);
        slot.navigationReady = false;
        slot.thumbnailStale = true;
        if (!slot.reloadHold && idx == bar_.selected && !url.empty() && url != "about:blank" &&
            !swipe_.visuals() && slot.tab && !slot.tab->hasNativeChildView())
            beginReloadHold(slot);
        if (slot.reloadHold && !slot.reloadHoldFrame && slot.shellCover == WebTabSlot::ShellCover::none) {
            // Scrolling released the cover before this commit.
            clearReloadHold(slot);
        } else if (slot.reloadHold) {
            slot.reloadHoldCommitted = true;
            if (slot.refreshCover) slot.refreshCover->firstValidPaint.reset();
            slot.reloadHoldStartedAt = time_;
            slot.reloadHoldCommitPaintRev = paintRevision(slot.frame);
            slot.reloadHoldNextCapture = time_ + 0.05f;
        }
        ++slot.navigationRevision;
        slot.metricsRequestInFlight = false;
        slot.viewportScale = 1;
        slot.viewport = {};
        slot.hasDomFixedHeader = false;
        slot.domFixedHeaderColor = {};
        slot.domFixedOverlay = false;
        slot.hasFullWidthOpaqueStickyHeader = false;
        slot.stickyHeaderSettled = false;
        slot.pendingSettleSnapshotAt = 0.f;
        slot.toolbarDark.reset();
        if (slot.pageIcon) {
            slot.pageIcon = {};
            if (idx < int(bar_.tabs.size()) && bar_.tabs[idx].isWebPage())
                bar_.tabs[idx].favicon = makeDomainArtwork(extractDomain(bar_.tabs[idx].address));
        }
        slot.hasDomEdgeColor = false;
        slot.domEdgeColor = {};
        slot.pinchMetricsPending = false;
        if (!slot.reloadHold) {
            slot.pageBackground = {};
            slot.darkPage = false;
        }
        slot.maxScrollX = -1;
        slot.readerDocumentLoaded = false;
        resetReaderState(idx);
        resetTranslateState(idx);
        if (idx == bar_.selected) {
            dust_.clearAll();
            // Main-frame load confirmation also covers a reload requested
            // while Chromium was already reporting a loading state.
            loadingChanged(true);
        }
        slot.pickerHost.clear();
        slot.pendingSelectors.clear();
        if (idx == bar_.selected) syncDistractionControls();
        wakeDisplay();
    };
    cbs.onConsoleMessage = [this, sid](const std::string& message) {
        constexpr std::string_view prefix = "__SX_DISTRACT__:";
        if (!message.starts_with(prefix)) return;
        int idx = findTabIndexBySlotId(sid);
        if (idx < 0 || idx != bar_.selected) return;
        auto& slot = webTabs_[idx];
        if (slot.pickerHost.empty() || slot.pickerHost != extractDomain(slot.url)) return;
        Json event;
        if (!Json::parse(message.substr(prefix.size()), event)) return;
        const auto type = event.get("type").asString();
        if (type == "escape") finishDistractionControl(false);
        if (type == "hid") {
            auto selector = event.get("selector").asString();
            if (selector.empty() || selector.find_first_of("{}") != std::string::npos) return;
            auto& pending = slot.pendingSelectors;
            if (std::find(pending.begin(),pending.end(),selector)==pending.end())
                pending.push_back(std::move(selector));
            syncDistractionControls();
            const auto& rect = event.get("rect");
            if (rect.isObject() && rect.get("w").asDouble()>2 && rect.get("h").asDouble()>2) {
                auto web = webBounds();
                float zoom = std::max(.25f,zoomPercent_*.01f);
                const float headroom = clampf(std::max(1.f,displayHeadroom()) * .92f,1.6f,2.4f);
                dust_.spawnBurst({web.x+float(rect.get("x").asDouble())*zoom,web.y+float(rect.get("y").asDouble())*zoom,
                                  float(rect.get("w").asDouble())*zoom,float(rect.get("h").asDouble())*zoom},time_,0,headroom);
            }
        }
    };
    cbs.onFavicon = [this, sid](const std::string& rawHost, const std::vector<uint8_t>& png) {
        const int idx = findTabIndexBySlotId(sid);
        if (idx < 0 || idx >= int(bar_.tabs.size())) return;
        const auto host = BrowserSettingsStore::normalizeHost(rawHost);
        if (host.empty() || host.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789.-_") != std::string::npos ||
            host != extractDomain(bar_.tabs[idx].address)) return;
        auto icon = cacheFavicon(host, png, true);
        if (!icon) return;
        webTabs_[idx].pageIcon = icon;
        bar_.tabs[idx].favicon = makeDomainArtwork(host, icon);
        if (!privateMode_ && isTouchArtworkSize(icon.original.width(), icon.original.height()) &&
            !images_.contains("touch:" + host) && !profile_->sharedImages.contains("touch:" + host))
            acceptFavoriteIcon(host, png, {}, true);
        wakeDisplay();
    };
    cbs.onLoadError = [this, sid](const WebPageLoadError& error) {
        int idx = findTabIndexBySlotId(sid);
        if (idx < 0 || idx >= int(bar_.tabs.size())) return;
        auto& slot = webTabs_[idx];
        // Chromium blocks spanning-mode extension pages in off-the-record contexts with
        // ERR_BLOCKED_BY_CLIENT (-20), even when the extension is allowed in Private Browsing.
        // Re-host the page in an extension-locked regular context and return to Private on escape.
        if (privateMode_ && error.errorCode == -20 && slot.privateExtensionHostId.empty() &&
            !allowedPrivateExtensionId(error.failedUrl).empty()) {
            {
                std::lock_guard<std::mutex> lk(pendingPrivateExtNavMu_);
                pendingPrivateExtNavs_.emplace_back(sid, error.failedUrl);
            }
            wakeDisplay();
            return;
        }
        clearReloadHold(slot);
        slot.frame = {};
        slot.failure.fail(error);
        slot.readerDocumentLoaded = false;
        resetReaderState(idx);
        // A previous document can still report its address while a new load fails before commit.
        if (!error.failedUrl.empty() && !bar_.tabs[idx].address.empty() && !bar_.tabs[idx].address.starts_with("safarium://")) {
            slot.url = bar_.tabs[idx].address = error.failedUrl;
            if (idx < int(histories_.size())) {
                auto& h = histories_[idx];
                if (h.cursor >= 0 && h.cursor < int(h.stack.size())) h.stack[h.cursor] = slot.url;
            }
        }
        slot.isLoading = false;
        if (idx == bar_.selected) {
            setHoveredLink({}, true);
            finishNativeWheel();
            elastic_.resetImmediately();
            pullRefresh_.notifyRefreshTerminated();
            syncNavState();
        }
        wakeDisplay();
    };
    cbs.onRenderProcessTerminated = [this, sid](WebRenderTermination reason) {
        int idx = findTabIndexBySlotId(sid);
        if (idx < 0) return;
        auto& slot = webTabs_[idx];
        slot.failure.rendererTerminated(reason, slot.url);
        slot.readerDocumentLoaded = false;
        resetReaderState(idx);
        if (idx == bar_.selected) pullRefresh_.notifyRefreshTerminated();
        wakeDisplay();
    };
    cbs.onRenderProcessResponsivenessChanged = [this, sid](bool responsive) {
        int idx = findTabIndexBySlotId(sid);
        if (idx >= 0) webTabs_[idx].failure.setResponsive(responsive);
        wakeDisplay();
    };
    cbs.onLoadEnd = [this, sid](int status) {
        int idx = findTabIndexBySlotId(sid);
        if (idx < 0 || idx >= (int)bar_.tabs.size()) return;
        webTabs_[idx].failure.finishRetry();
        webTabs_[idx].readerDocumentLoaded = status < 400 && !webTabs_[idx].failure.error();
        if (!webTabs_[idx].readerDocumentLoaded) {
            resetReaderState(idx);
            return;
        }
        const auto& tab = bar_.tabs[idx];
        if (!tab.address.starts_with("https://") && !tab.address.starts_with("http://")) return;
        refreshReaderAvailability(idx, true);
        refreshTranslateAvailability(idx);
        if (privateMode_) {
            auto host = BrowserSettingsStore::normalizeHost(tab.address);
            if (host.empty()) return;
            std::vector<RecentVisit::Page> pages;
            auto prev = std::find_if(recents_.begin(), recents_.end(), [&](const auto& item) { return item.domain == host; });
            if (prev != recents_.end()) pages = std::move(prev->pages);
            std::erase_if(recents_, [&](const auto& item) { return item.domain == host; });
            std::erase_if(pages, [&](const auto& pg) { return pg.url == tab.address; });
            pages.insert(pages.begin(), RecentVisit::Page{tab.title.empty() ? host : tab.title, tab.address, 0, "Just now"});
            recents_.insert(recents_.begin(), RecentVisit{tab.address, host, tab.title, "Just now", 0x007AFF, std::move(pages)});
            if (recents_.size() > 4) recents_.resize(4);
            startRecentDetail_.historyLoaded = addressRecentDetail_.historyLoaded = false;
            return;
        }
        activeHistoryStore().recordVisit(tab.address, tab.title);
        activeSuggestionUsage().recordPassiveVisit(tab.address, tab.title, privateMode_);
        savedPagesChanged();
    };
    cbs.onTitleChange = [this, sid](const std::string& title) {
        int idx = findTabIndexBySlotId(sid);
        if (idx < 0 || idx >= int(bar_.tabs.size()) || title.empty()) return;
        webTabs_[idx].pageTitle = title;
        auto& tab = bar_.tabs[idx];
        if (tab.address.empty() || tab.address.starts_with("safarium://")) return;
        tab.title = title;
        if (idx == bar_.selected) syncWindowTitle();
        if (tab.isWebPage()) activeSuggestionUsage().updateStoredTitle(tab.address, title, privateMode_);
        if (!privateMode_ && tab.isWebPage() && activeHistoryStore().updateTitle(tab.address, title))
            savedPagesChanged();
        wakeDisplay();
    };
    cbs.onAddressChange = [this, sid](const std::string& newUrl) {
        int idx = findTabIndexBySlotId(sid);
        if (idx >= 0 && idx < (int)bar_.tabs.size() && !newUrl.empty()) {
            auto& slot = webTabs_[idx];
            if (slot.failure.error() && !slot.failure.retrying() && slot.failure.error()->failedUrl != newUrl) return;
            const auto old = slot.url;
            if (!slot.pendingNavFromUrl.empty() && newUrl != slot.pendingNavFromUrl) {
                slot.pendingNavFromUrl.clear();
                slot.pendingNavFromTitle.clear();
                slot.pendingNavFromFavicon = {};
            }
            slot.pendingNavForwardUrl.clear();
            const bool documentChanged = readerDocumentUrlKey(old) != readerDocumentUrlKey(newUrl);
            if (old != newUrl) {
                if (!slot.pickerHost.empty() && slot.pickerHost != extractDomain(newUrl))
                    finishDistractionControlForTab(idx,false);
                slot.navigationPrivacy = {};
                if (slot.entryId) rememberFrame(slot);
                ++slot.navigationRevision;
                slot.metricsRequestInFlight = false;
                if (documentChanged) {
                    resetReaderState(idx);
                    resetTranslateState(idx);
                }
            }
            slot.url = newUrl;
            updateNavigationEntries(slot);
            if (documentChanged && !slot.isLoading && readerEligibleUrl(newUrl)) {
                refreshTranslateAvailability(idx);
            }
            auto& address = bar_.tabs[idx].address;
            const bool native = address.empty() || address.starts_with("safarium://");
            // Redirects and in-page navigation can finish behind a native page.
            if (idx < int(histories_.size())) {
                auto& history = histories_[idx];
                for (int i = history.cursor; i >= 0; --i) {
                    auto& entry = history.stack[i];
                    if (entry.empty() || entry.starts_with("safarium://")) continue;
                    if (entry == old) entry = newUrl;
                    break;
                }
            }
            if (native) return;
            address = newUrl;
            if (documentChanged && !slot.isLoading) refreshReaderAvailability(idx, true);
            if (idx == bar_.selected) syncDistractionControls();
            std::string dom = extractDomain(newUrl);
            if (!dom.empty()) {
                if (dom != extractDomain(old)) slot.pageIcon = {};
                bar_.tabs[idx].favicon = makeDomainArtwork(dom, slot.pageIcon);
                requestDomainFavicon(newUrl, dom);
            }
            wakeDisplay();
        }
    };
    cbs.onLoadingStateChange = [this, sid](bool loading, bool back, bool fwd) {
        int idx = findTabIndexBySlotId(sid);
        if (idx >= 0 && idx < (int)webTabs_.size()) {
            auto& slot = webTabs_[idx];
            const bool wasLoading = slot.isLoading;
            // Renderer-initiated main-frame loads can clear the native view
            // before OnLoadStart. Preserve a scroll-released hold as well.
            if (loading && !wasLoading && !slot.reloadHold && idx == bar_.selected &&
                slot.tab && slot.tab->hasNativeChildView() && !webFullscreen_ && !swipe_.visuals())
                beginReloadHold(slot);
            if (loading && !wasLoading && slot.estimatedProgress >= .99f) slot.estimatedProgress = 0;
            slot.isLoading = loading;
            if (!loading && wasLoading) slot.estimatedProgress = 1.f;
            if (wasLoading != loading && idx == bar_.selected) loadingChanged(loading);
            if (slot.pendingRestoredNavigation) {
                slot.canGoBack = false;
                slot.canGoForward = false;
                if (slot.tab) updateNavigationEntries(slot);
            } else {
                slot.canGoBack = back;
                slot.canGoForward = fwd;
                if (slot.tab && ((!loading && wasLoading) || slot.minLiveNavigationIndex > 0 || slot.pendingLiveHistoryStep)) {
                    updateNavigationEntries(slot);
                }
            }
            if (!loading && wasLoading && webTabs_[idx].tab) {
                updatePageMetrics(webTabs_[idx]);
            }
            if (idx == bar_.selected) syncNavState();
            if (!wasLoading || loading) return;
            if (idx >= int(bar_.tabs.size()) || bar_.tabs[idx].address.empty() ||
                bar_.tabs[idx].address.starts_with("safarium://")) return;
            if (webTabs_[idx].tab && idx < (int)bar_.tabs.size()) {
                std::string host = extractDomain(bar_.tabs[idx].address);
                if (activeDistractionStore().hiddenCountForHost(host)) {
                    webTabs_[idx].tab->executeJavaScript(distraction::applyRulesScript(selectorJson(activeDistractionStore(), host)));
                }
                SiteSettings ss = settingsStore_.siteSettingsForHost(host);
                refreshReaderAvailability(idx, true);
                refreshTranslateAvailability(idx);
                webTabs_[idx].tab->setZoomFactor(ss.pageZoom);
                webTabs_[idx].tab->setColorScheme(darkMode_);
                if (webTabs_[idx].muted) webTabs_[idx].tab->setAudioMuted(true);
                if (webTabs_[idx].tab->consumeFrame(webTabs_[idx].frame) && idx == bar_.selected)
                    revealSwipeIfReady(slot);
                if (webTabs_[idx].frame && isMeaningfulThumbnailFrame(webTabs_[idx].frame)) {
                    updateAndPersistThumbnail(idx, true);
                    if (idx != bar_.selected) releaseBackgroundTabFrame(idx);
                } else if (idx != bar_.selected && !webTabs_[idx].failure.error()) {
                    // Match SafariWindowController.swift: capture background tab thumbnail off-screen once settled.
                    if (tabOverviewOpen_ || overviewAnimating_) {
                        requestSlotBackgroundSnapshot(idx, true);
                    } else if (webTabs_[idx].bgSnapshotDueAt <= 0.0) {
                        webTabs_[idx].bgSnapshotDueAt = notificationTime() + 0.4;
                    }
                }
            }
        }
    };
    cbs.onLoadingProgress = [this, sid](float progress) {
        int idx = findTabIndexBySlotId(sid);
        if (idx < 0 || idx >= int(webTabs_.size()) || !webTabs_[idx].isLoading) return;
        webTabs_[idx].estimatedProgress = std::clamp(progress, 0.f, 1.f);
        if (idx == bar_.selected) { syncActiveLoadingProgress(); wakeDisplay(); }
    };
    cbs.onFindResult = [this, sid](int activeMatch, int totalMatches) {
        int idx = findTabIndexBySlotId(sid);
        if (idx >= 0 && sid == findTabId_ && !findBarEdit_.text.empty()) {
            webTabs_[idx].findActive = activeMatch;
            webTabs_[idx].findTotal = totalMatches;
            wakeDisplay();
        }
    };
    cbs.onContextMenu = [this](const WebContextMenuParams& params) {
        openWebContextMenu(params);
        wakeDisplay();
    };
    cbs.onBuildNativeContextMenu = [this](const WebContextMenuParams& params,
                                          const std::vector<WebCustomMenuItem>& chromiumItems,
                                          std::vector<WebCustomMenuItem>& outItems) -> bool {
        return buildNativeWebContextMenu(params, chromiumItems, outItems);
    };
    cbs.onNativeContextMenuAction = [this](int actionId) {
        triggerWebContextMenuAction(actionId);
        wakeDisplay();
    };
    cbs.onJsDialog = [this, sid](const WebJsDialogRequest& req) {
        int idx = findTabIndexBySlotId(sid);
        if (idx < 0) return;
        pendingJsDialogs_.emplace_back(sid, req);
        showNextJsDialog();
        wakeDisplay();
    };
    cbs.onJsDialogReset = [this, sid] { dismissJsDialog(sid); wakeDisplay(); };
    cbs.onPermission = [this, sid](uint64_t id, std::string headline, std::string detail, std::function<void(bool)> respond) {
        if (findTabIndexBySlotId(sid) < 0) { if (respond) respond(false); return; }
        pendingPermissions_.push_back({sid, id, std::move(headline), std::move(detail), std::move(respond)});
        showNextPermission();
        wakeDisplay();
    };
    cbs.onPermissionDismiss = [this, sid](uint64_t id) { dismissPermission(sid, id); wakeDisplay(); };
    cbs.onFileDialog = [this, sid](const WebFileDialogRequest& req) {
        int idx = findTabIndexBySlotId(sid);
        if (idx < 0 || idx >= (int)webTabs_.size()) return;
        if (privateLocked_ || isFileDialogOpen() || bookmarkFile_ != BookmarkFile::None || choosingWallpaper_) {
            if (webTabs_[idx].tab) webTabs_[idx].tab->respondToFileDialog({});
            return;
        }
        fileDialogReq_ = req;
        fileDialogSlotId_ = sid;
        fileDialogEdit_.setText(req.defaultFilePath);
        fileDialogInputFocused_ = true;
        FileDialogOptions options;
        options.title = req.title;
        options.multiple = req.multiple;
        if (req.mode == WebFileDialogRequest::Mode::SaveFile) options.mode = FileDialogMode::SaveFile;
        else if (req.mode == WebFileDialogRequest::Mode::OpenFolders) options.mode = FileDialogMode::OpenFolders;
        for (const auto& [label, extensions] : req.filters) options.filters.push_back({label, extensions});
        if (!req.defaultFilePath.empty()) {
            auto path = std::filesystem::path(std::u8string(req.defaultFilePath.begin(), req.defaultFilePath.end()));
            std::error_code ec;
            if (std::filesystem::is_directory(path, ec)) options.initialDirectory = req.defaultFilePath;
            else {
                auto directory = path.parent_path().u8string();
                options.initialDirectory.assign(directory.begin(), directory.end());
                auto name = path.filename().u8string();
                options.suggestedName.assign(name.begin(), name.end());
            }
        }
        openNativeFileDialog(std::move(options));
    };
    cbs.onFullscreenChange = [this, sid](bool fs) {
        if (privateLocked_) return;
        int idx = findTabIndexBySlotId(sid);
        if (idx < 0 || !webTabs_[idx].tab) return;
        if (fs && idx != bar_.selected) return;
        ensureFullscreenHost();
        if (fs && pipTabSlotId_ == sid) {
            closePictureInPicture(/*pauseVideo=*/false, /*notifyPage=*/true, /*focusSourceTab=*/false, false);
        }
        fullscreenHost_->handleFullscreenModeChange(sid, webTabs_[idx].tab.get(), fs);
    };
#ifdef __APPLE__
    cbs.onFullscreenEscape = [this, sid]() {
        if (!fullscreenHost_ || !fullscreenHost_->isDedicatedSpaceFullscreen() ||
            fullscreenHost_->fullscreenTabSlotId() != sid) return false;
        const int idx = findTabIndexBySlotId(sid);
        if (idx < 0 || !webTabs_[idx].tab) return false;
        fullscreenHost_->requestUserExit(webTabs_[idx].tab.get());
        return true;
    };
#endif
    cbs.onNativeVideoEvent = [this, sid](const NativeVideoEvent& ev) {
        if (privateLocked_) return;
        int idx = findTabIndexBySlotId(sid);
        if (idx < 0 || !webTabs_[idx].tab) return;
        ensureFullscreenHost();
#ifdef __APPLE__
        if (fullscreenExitFrame_ && sid == fullscreenExitSlot_ &&
            ev.id == "fullscreen-painted" && ev.srcUrl.empty()) {
            // Blink reports settled DOM geometry before the last composited
            // player and header frames reach the off-screen surface.
            fullscreenExitDeadline_ = std::min(fullscreenExitDeadline_, time_ + .10f);
        }
#endif
        fullscreenHost_->handleNativeVideoEvent(sid, webTabs_[idx].tab.get(), ev);
    };
    cbs.onHasVideoChange = [this, sid](bool hasVideo) {
        const int idx = findTabIndexBySlotId(sid);
        if (idx >= 0 && idx < int(webTabs_.size())) {
            webTabs_[idx].hasPlayableVideo = hasVideo;
            wakeDisplay();
        }
    };
    cbs.onPipEvent = [this, sid](const std::string& type, const std::string& json, const std::string&) {
        handlePipEvent(sid, type, json);
    };
    cbs.onPipFrame = [this, sid](const uint8_t* pixels, int width, int height, bool bgra, uint64_t seq) {
        handlePipFrame(sid, pixels, width, height, bgra, seq);
    };
    cbs.onSpaceScroll = [this,sid](int dir,bool repeat,float x,float y,bool line) {
        if (findTabIndexBySlotId(sid) == bar_.selected) webGlide(dir,repeat,x,y,line);
    };
    cbs.onViewport = [this,sid](const PageViewport& view) {
        int index = findTabIndexBySlotId(sid);
        if (index < 0) return;
        auto& slot = webTabs_[index];
#ifdef __APPLE__
        // The native child paints independently of Metal. Feed the toolbar
        // during motion, including the last viewport update when scrolling stops.
        // Skip per-frame snapshots and UI wakeups while a settled, opaque,
        // full-width sticky/fixed header covers the top edge.
        if (index == bar_.selected && slot.tab && slot.tab->hasNativeChildView() &&
            !webFullscreen_ && !swipe_.visuals() && !slot.isLoading &&
            (slot.viewport.x != view.x || slot.viewport.y != view.y ||
             slot.viewport.scale != view.scale || slot.viewport.height != view.height)) {
            const bool nativeLiveBypass = macSupportsNativeTopContentInset() && nativeLiveToolbarActive_;
            const bool restBoundaryCrossed = nativeLiveBypass &&
                ((slot.viewport.y <= 0.5f) != (view.y <= 0.5f));
            StickyHeaderScrollState st;
            st.hasNativeChildView = true;
            st.hasFullWidthOpaqueStickyHeader = slot.hasFullWidthOpaqueStickyHeader || nativeLiveBypass;
            st.stickyHeaderSettled = slot.stickyHeaderSettled || nativeLiveBypass;
            st.webFullscreen = webFullscreen_;
            st.swipeVisuals = bool(swipe_.visuals());
            st.isLoading = slot.isLoading;
            st.tabOverviewOpen = tabOverviewOpen_ || overviewAnimating_;
            st.pinching = view.pinching;
            st.pinchActive = pinch_.active();
            st.elasticActive = elastic_.isOverscrolling() || elastic_.isElasticInteractionActive();
            st.pullRefreshActive = pullRefresh_.isActive();
            st.overshootActive = overshoot_.value < 0.999f || overshoot_.returning;
            st.scaleUnchanged = std::abs(slot.viewport.scale - view.scale) < 0.001f;
            st.heightUnchanged = std::abs(slot.viewport.height - view.height) < 0.5f;
            st.xUnchanged = std::abs(slot.viewport.x - view.x) < 0.5f;
            if (!shouldSkipStickyHeaderScrollRedraw(st)) {
                slot.pendingSettleSnapshotAt = 0.f;
                slot.tab->requestBackgroundSnapshot();
                wakeDisplay();
            } else {
                if (nativeLiveBypass) slot.pendingSettleSnapshotAt = time_ + 0.18f;
                if (restBoundaryCrossed) wakeDisplay();
            }
        }
#endif
        if (index == bar_.selected && !pinch_.active())
            overshoot_.observeViewport(view.scale, view.pinching);
        slot.viewport = view;
        slot.scrollX = view.x;
        slot.viewportScale = view.scale <= 1.001f ? 1.f : view.scale;
        slot.viewport.scale = slot.viewportScale;
        if (index == bar_.selected) {
            if (view.pinching && pinch_.active()) slot.pinchMetricsPending = true;
            else {
                slot.pinchMetricsPending = false;
                syncPageScroll(slot,!view.pinching);
            }
        }
    };
    cbs.onScrollOffset = [this,sid](float x,float y) {
        int index = findTabIndexBySlotId(sid);
        if (index < 0 || webTabs_[index].viewport.hasInnerMetrics) return;
        auto& slot = webTabs_[index];
        const bool xUnchanged = std::abs(slot.viewport.x - x) < 0.5f;
        slot.scrollX = slot.viewport.x = x;
        slot.viewport.y = y;
        if (index == bar_.selected) {
            syncPageScroll(slot,true);
#ifdef __APPLE__
            const bool nativeLiveBypass = macSupportsNativeTopContentInset() && nativeLiveToolbarActive_;
#else
            const bool nativeLiveBypass = false;
#endif
            StickyHeaderScrollState st;
            st.hasNativeChildView = slot.tab && slot.tab->hasNativeChildView();
            st.hasFullWidthOpaqueStickyHeader = slot.hasFullWidthOpaqueStickyHeader || nativeLiveBypass;
            st.stickyHeaderSettled = slot.stickyHeaderSettled || nativeLiveBypass;
            st.webFullscreen = webFullscreen_;
            st.swipeVisuals = bool(swipe_.visuals());
            st.isLoading = slot.isLoading;
            st.tabOverviewOpen = tabOverviewOpen_ || overviewAnimating_;
            st.pinchActive = pinch_.active();
            st.elasticActive = elastic_.isOverscrolling() || elastic_.isElasticInteractionActive();
            st.pullRefreshActive = pullRefresh_.isActive();
            st.overshootActive = overshoot_.value < 0.999f || overshoot_.returning;
            st.xUnchanged = xUnchanged;
            if (!shouldSkipStickyHeaderScrollRedraw(st)) wakeDisplay();
        }
    };
    cbs.onPageBackground = [this,sid](float r,float g,float b) {
        int index = findTabIndexBySlotId(sid);
        if (index >= 0) { webTabs_[index].pageBackground = Vec4::rgba(r,g,b,1); wakeDisplay(); }
    };
    cbs.onFixedHeaderColor = [this, sid](bool hasFixed, float r, float g, float b, float a, bool overlay, bool fullWidthOpaqueTop) {
        int index = findTabIndexBySlotId(sid);
        if (index < 0 || index >= int(webTabs_.size())) return;
        auto& slot = webTabs_[index];
        slot.hasDomFixedHeader = hasFixed;
        slot.domFixedHeaderColor = hasFixed ? Vec4::rgba(r, g, b, a) : Vec4{};
        slot.domFixedOverlay = overlay;
        slot.hasFullWidthOpaqueStickyHeader = fullWidthOpaqueTop;
        slot.stickyHeaderSettled = false;
        if (index == bar_.selected) {
#ifdef __APPLE__
            if (slot.tab && slot.tab->hasNativeChildView() && !webFullscreen_ && !swipe_.visuals() && !slot.isLoading)
                slot.tab->requestBackgroundSnapshot();
#endif
            wakeDisplay();
        }
    };
    cbs.onEdgeContentColor = [this, sid](bool hasEdge, float r, float g, float b) {
        int index = findTabIndexBySlotId(sid);
        if (index < 0 || index >= int(webTabs_.size())) return;
        auto& slot = webTabs_[index];
        slot.hasDomEdgeColor = hasEdge;
        slot.domEdgeColor = hasEdge ? Vec4::rgba(r, g, b, 1.f) : Vec4{};
        if (index == bar_.selected) wakeDisplay();
    };
    cbs.onAudioStateChange = [this, sid](bool audible) {
        int idx = findTabIndexBySlotId(sid);
        if (idx >= 0) { setTabAudioPlaying(idx, audible); wakeDisplay(); }
    };
    cbs.onOpenNewTab = [this, sid](const std::string& newUrl, OpenDisposition where) {
        if (privateLocked_) return;
        {
            std::lock_guard<std::mutex> lk(pendingNewTabMu_);
            pendingNewTabUrls_.push_back({sid, newUrl, where});
        }
        wakeDisplay();
    };
    cbs.onDownloadPermissionRequest = [this, sid](const std::string& host, std::function<void(bool)> respond) {
        requestDownloadPermission(sid, host, std::move(respond));
    };
    cbs.onDownloadUpdated = [this, sid](const WebDownloadUpdate& dl) {
        auto fmtSize = [](int64_t b) -> std::string {
            char buf[32];
            if (b >= 1024 * 1024) std::snprintf(buf, sizeof(buf), "%.1f MB", b / (1024.0 * 1024.0));
            else if (b >= 1024) std::snprintf(buf, sizeof(buf), "%.0f KB", b / 1024.0);
            else std::snprintf(buf, sizeof(buf), "%lld B", (long long)b);
            return buf;
        };
        const double now = notificationTime();
        wakeDisplay();
        auto& track = cefDownloadTracks_[dl.id];
        if (dl.canceled || dl.complete) track.sourceSlot = 0;
        if (track.suppressed) {
            if (dl.canceled || dl.complete) cefDownloadTracks_.erase(dl.id);
            return;
        }
        if (track.recorded) return;
        bool justConfirmed = false;
        if (!track.confirmed) {
            // Swift handleDownloadStarted: ignore unconfirmed Save-dialog opens or pre-start cancels.
            const bool hasDestOrBytes = dl.complete || dl.receivedBytes > 0 || !dl.fullPath.empty();
            if (dl.canceled || (!dl.inProgress && !dl.complete && !dl.paused) || !hasDestOrBytes) {
                cefDownloadTracks_.erase(dl.id);
                return;
            }
            track.confirmed = true;
            track.lastBytes = dl.receivedBytes;
            track.lastSampleTime = now;
            track.speedBps = 0.0;
            justConfirmed = true;
            if (!dl.complete) track.sourceSlot = sid;
            const int index = findTabIndexBySlotId(sid);
            if (index >= 0 && webTabs_[index].awaitingLinkCommit)
                pendingDownloadTabClosures_.push_back(sid);
        }
        // Swift smoothed speed calculation (0.65 * prev + 0.35 * inst every >= 0.35s)
        if (dl.inProgress && !dl.paused) {
            const double dt = now - track.lastSampleTime;
            if (dt >= 0.35) {
                const int64_t delta = std::max<int64_t>(0, dl.receivedBytes - track.lastBytes);
                const double inst = double(delta) / dt;
                track.speedBps = track.speedBps > 0.0 ? (track.speedBps * 0.65 + inst * 0.35) : inst;
                track.lastBytes = dl.receivedBytes;
                track.lastSampleTime = now;
            }
        } else {
            track.speedBps = 0.0;
            track.lastSampleTime = now;
            track.lastBytes = dl.receivedBytes;
        }
        std::string sub;
        if (dl.complete) {
            sub = fmtSize(dl.totalBytes > 0 ? dl.totalBytes : dl.receivedBytes);
        } else if (dl.canceled) {
            const std::string recv = fmtSize(dl.receivedBytes);
            sub = dl.totalBytes > 0 ? recv + " of " + fmtSize(dl.totalBytes) : recv;
            sub += " — " + (dl.interruption.empty() ? std::string("stopped") : dl.interruption);
        } else if (dl.paused) {
            const std::string recv = fmtSize(dl.receivedBytes);
            sub = dl.totalBytes > 0 ? (recv + " of " + fmtSize(dl.totalBytes) + " — paused")
                                    : (recv + " — paused");
        } else {
            sub = dl.totalBytes > 0
                ? (fmtSize(dl.receivedBytes) + " of " + fmtSize(dl.totalBytes))
                : fmtSize(dl.receivedBytes);
            if (track.speedBps >= 1.0) {
                sub += " (" + fmtSize(int64_t(track.speedBps)) + "/sec)";
                if (dl.totalBytes > dl.receivedBytes) {
                    const int64_t secs = std::max<int64_t>(1, int64_t((dl.totalBytes - dl.receivedBytes) / track.speedBps + 0.5));
                    auto fmtUnit = [](int64_t n, const char* u) {
                        return std::to_string(n) + " " + u + (n == 1 ? "" : "s");
                    };
                    std::string eta;
                    if (secs >= 3600) {
                        const int64_t h = secs / 3600, m = (secs % 3600) / 60;
                        eta = fmtUnit(h, "hour") + (m > 0 ? (", " + fmtUnit(m, "minute")) : "");
                    } else if (secs >= 60) {
                        const int64_t m = secs / 60, s = secs % 60;
                        eta = fmtUnit(m, "minute") + (s > 0 ? (", " + fmtUnit(s, "second")) : "");
                    } else {
                        eta = fmtUnit(secs, "second");
                    }
                    sub += " — " + eta + " remaining";
                }
            }
        }
        float prog = dl.complete ? 1.0f
            : (dl.totalBytes > 0 ? std::clamp((float)dl.receivedBytes / (float)dl.totalBytes, 0.0f, 0.99f)
               : (dl.percentComplete >= 0 ? std::clamp((float)dl.percentComplete / 100.0f, 0.0f, 0.99f) : 0.0f));
        // A retry only replaces its predecessor after Chromium confirms
        // the destination. A dismissed Save dialog leaves the old row intact.
        int row = bar_.downloads.transferRow(windowIdentity_, dl.id);
        std::function<void()> stopOld;
        if (row < 0 && dl.retryOf && dl.retryOf != dl.id) {
            row = bar_.downloads.transferRow(windowIdentity_, dl.retryOf);
            if (row >= 0) {
                stopOld = bar_.downloads.entries[row].cancel;
                if (stopOld) {
                    auto& previous = cefDownloadTracks_[dl.retryOf];
                    previous.suppressed = true;
                    previous.sourceSlot = 0;
                } else {
                    cefDownloadTracks_.erase(dl.retryOf);
                }
                finishDownloadDockProgress(dl.retryOf, "", false);
            }
        }
        if (row < 0) {
            bar_.downloads.prepend({});
            row = 0;
        }
        auto& entry = bar_.downloads.entries[row];
        if (entry.id != dl.id) entry.displayedProgress = -1.f;
        if (!dl.filename.empty()) entry.name = dl.filename;
        entry.detail = sub;
        entry.progress = prog;
        entry.sourceWindow = windowIdentity_;
        entry.id = dl.id;
        entry.url = dl.url;
        entry.path = dl.fullPath;
        entry.receivedBytes = dl.receivedBytes;
        entry.totalBytes = dl.totalBytes;
        entry.percentComplete = dl.percentComplete;
        entry.paused = dl.paused;
        entry.canceled = dl.canceled;
        entry.setPaused = dl.setPaused;
        entry.cancel = dl.cancel;
        bindDownloadActions(entry);
        shareDownload(entry, dl.retryOf);
        if (stopOld) stopOld();
        if (dl.canceled) {
            finishDownloadDockProgress(dl.id, dl.fullPath, false);
            cefDownloadTracks_.erase(dl.id);
            return;
        }
        {
            DownloadDockItem dockItem;
            dockItem.id = dl.id;
            dockItem.fullPath = dl.fullPath;
            dockItem.receivedBytes = dl.receivedBytes;
            dockItem.totalBytes = dl.totalBytes;
            dockItem.inProgress = dl.inProgress && !dl.paused && !dl.complete && !dl.canceled;
            dockItem.complete = dl.complete;
            dockItem.canceled = dl.canceled;
            dockItem.bytesPerSecond = track.speedBps;
            if (justConfirmed) {
                setDownloadDockCancelHandler([weak = std::weak_ptr<BrowserProfile>(profile_)](uint32_t cancelId) {
                    auto profile = weak.lock();
                    if (!profile) return;
                    for (auto* window : profile->browserWindows) {
                        auto& panel = window->bar_.downloads;
                        const int row = panel.transferRow(window->windowIdentity_, cancelId);
                        if (row < 0) continue;
                        if (auto cancel = panel.entries[row].cancel) {
                            cancel();
                            return;
                        }
                    }
                });
#if defined(__APPLE__)
                beginDownloadDockFlight(dockItem, lastDownloadClickOrigin_.x, lastDownloadClickOrigin_.y,
                                        reinterpret_cast<void*>(tabWindowHandle_));
#else
                const Rect dlRect = bar_.downloadButton();
                const Vec2 targetPt = (dlRect.w > 1.f) ? dlRect.center() : Vec2{std::max(40.f, vpW_ - 120.f), 22.f};
                const Vec2 originPt = (lastDownloadClickOrigin_.x >= 0.f && lastDownloadClickOrigin_.y >= 0.f)
                    ? lastDownloadClickOrigin_
                    : Vec2{vpW_ * 0.5f, vpH_ * 0.5f};
                downloadFlight_.start(originPt, targetPt);
#endif
            } else {
                syncDownloadDockProgress(dockItem);
            }
        }
        if (dl.complete && !track.recorded) {
            track.recorded = true;
            if (!dl.fullPath.empty()) {
                std::string nm = dl.filename;
                if (nm.empty()) {
                    auto sl = dl.fullPath.find_last_of("/\\");
                    nm = (sl != std::string::npos) ? dl.fullPath.substr(sl + 1) : dl.fullPath;
                }
                if (!privateMode_) downloadsStore_.recordDownload(nm, sub, dl.fullPath, true);
            }
            bool anyActive = false;
            for (const auto& e : bar_.downloads.entries)
                if (!e.canceled && !e.paused && e.progress < 1.0f) { anyActive = true; break; }
            if (!anyActive) bar_.triggerDownloadBounce();
        }
    };
    cbs.onLinkHover = [this, sid](const std::string& url) {
        if (sid != webHoverSlot_ || findTabIndexBySlotId(sid) != bar_.selected) return;
        setHoveredLink(url);
    };
    cbs.onCursorChange = [this, sid](lg::CursorShape cursor) {
        int idx = findTabIndexBySlotId(sid);
        if (idx >= 0 && idx < int(webTabs_.size())) {
            webTabs_[idx].cursorShape = cursor;
        }
    };
    cbs.onStartDragging = [this, sid](const DragData& data, uint32_t allowedOps,
                                      const Image& dragImg, Vec2 hotspot, int x, int y) -> bool {
        const auto sourceWindow = ensureOwnTabWindowHandle();
        const auto sourceWebBounds = webBounds();
        return startDragSession(data, allowedOps, dragImg ? &dragImg : nullptr, hotspot,
            [this, sid, x, y, sourceWindow, sourceWebBounds](uint32_t performedOp) {
                int idx = findTabIndexBySlotId(sid);
                if (idx >= 0 && idx < int(webTabs_.size()) && webTabs_[idx].tab) {
                    int endX = x, endY = y;
#ifdef _WIN32
                    auto window = reinterpret_cast<HWND>(sourceWindow);
                    POINT cursor{};
                    if (window && GetCursorPos(&cursor) && ScreenToClient(window, &cursor)) {
                        const float scale = GetDpiForWindow(window) / 96.f;
                        if (scale > 0) {
                            endX = int(std::round(cursor.x / scale - sourceWebBounds.x));
                            endY = int(std::round(cursor.y / scale - sourceWebBounds.y));
                        }
                    }
#else
                    if (auto point = tabDropPointInWindow(sourceWindow)) {
                        endX = int(std::round(point->x - sourceWebBounds.x));
                        endY = int(std::round(point->y - sourceWebBounds.y));
                    }
#endif
                    webTabs_[idx].tab->dragSourceEnded(endX, endY, performedOp);
                    webTabs_[idx].tab->dragSourceSystemEnded();
                }
            });
    };
    if (const int idx = findTabIndexBySlotId(sid); idx >= 0 && idx < int(webTabs_.size()))
        cbs.privateExtensionHostId = webTabs_[idx].privateExtensionHostId;
    cbs.onEscapeExtensionHost = [this, sid](const std::string& nextUrl) {
        {
            std::lock_guard<std::mutex> lk(pendingPrivateExtNavMu_);
            pendingPrivateExtNavs_.emplace_back(sid, nextUrl);
        }
        wakeDisplay();
    };
    return cbs;
}

std::string SafariumApp::allowedPrivateExtensionId(const std::string& url) const {
    if (!privateMode_ || !url.starts_with("chrome-extension://")) return {};
    constexpr size_t prefixLen = 19; // strlen("chrome-extension://")
    const size_t slash = url.find('/', prefixLen);
    if (slash == std::string::npos || slash <= prefixLen) return {};
    const std::string extId = url.substr(prefixLen, slash - prefixLen);
    for (const auto& ext : extensionStore_.extensions()) {
        if (ext.id == extId) return (ext.enabled && ext.allowInPrivate) ? extId : std::string{};
    }
    return {};
}

void SafariumApp::ensureWebTabFor(int index, const std::string& url, bool browserInitiated) {
    syncWebTabsSize();
    if (index < 0 || index >= (int)webTabs_.size()) return;
    if (url.empty() || url.rfind("safarium://", 0) == 0) return;
    ensureOwnTabWindowHandle();
    hydrateThumbnailFromCache(index);
    if (!WebEngine::shared().canCreateTabs()) return;

    auto& slot = webTabs_[index];
    if (slot.slotId == 0) slot.slotId = nextTabSlotId_++;
    uint64_t sid = slot.slotId;
    Rect web = webBounds();
    int w = int(std::round(web.w)), h = int(std::round(web.h));
    const std::string wantedExtHost = allowedPrivateExtensionId(url);
    if (slot.tab && slot.privateExtensionHostId != wantedExtHost) {
        slot.tab->setFocus(false);
        slot.tab->setTabActive(false);
        slot.tab->syncNativeChildView(tabWindowHandle_, {}, {}, false);
        slot.tab->close();
        slot.tab.reset();
        slot.privateExtensionHostId.clear();
        slot.frame = {};
        slot.failure.clearError();
        slot.failure.dismissBanner();
    }

    if (!slot.tab) {
        auto cbs = callbacksForTab(sid);
        cbs.privateExtensionHostId = wantedExtHost;
        cbs.startActive = (index == bar_.selected);
        cbs.initialNavigationBrowserInitiated = browserInitiated;
        if (!browserInitiated && slot.awaitingLinkCommit && slot.openerId) {
            const int parent = findTabIndexBySlotId(slot.openerId);
            if (parent >= 0 && parent != index)
                cbs.initialLinkReferrer = mediaLinkReferrer(webTabs_[parent].url, url);
        }
        slot.tab = WebEngine::shared().createTab(url, w, h, webDeviceScale(), std::move(cbs));
        slot.privateExtensionHostId = slot.tab ? wantedExtHost : std::string{};
        slot.url = url;
        slot.bgSnapshotDueAt = 0.0;
        slot.bgSnapshotRetryAt = 0.0;
        slot.bgSnapshotRetries = 0;
        slot.bgSnapshotRequested = false;
        if (slot.muted && slot.tab) slot.tab->setAudioMuted(true);
    } else if (slot.url != url || slot.pendingRestoredNavigation) {
        if (slot.failure.error()) slot.frame = {};
        slot.failure.clearError();
        slot.failure.dismissBanner();
        if (slot.url != url) slot.pageTitle.clear();
        slot.bgSnapshotDueAt = 0.0;
        slot.bgSnapshotRetryAt = 0.0;
        slot.bgSnapshotRetries = 0;
        slot.bgSnapshotRequested = false;
        if (slot.url != url) slot.persistedThumbnailUrl.clear();
        // Same-document navigation may skip OnLoadStart, and the address
        // callback will already see the new URL. Save the departing entry now.
        if (slot.url != url) rememberFrame(slot);
        if (slot.pendingRestoredNavigation || readerDocumentUrlKey(slot.url) != readerDocumentUrlKey(url)) {
            slot.readerDocumentLoaded = false;
            resetReaderState(index);
        }
        ++slot.navigationRevision;
        slot.metricsRequestInFlight = false;
        slot.url = url;
        slot.tab->navigate(url, browserInitiated);
    }
}

const lg::Image& SafariumApp::tabThumbnailImage(int index) const {
    static const lg::Image kEmpty{};
    if (index < 0 || index >= int(webTabs_.size())) return kEmpty;
    const auto& slot = webTabs_[index];
    if (slot.frame && isMeaningfulThumbnailFrame(slot.frame)) return slot.frame;
    if (slot.thumbnail) return slot.thumbnail;
    if (slot.frame && !slot.isLoading) return slot.frame;
    return kEmpty;
}

void SafariumApp::clearOverviewReturnCache() {
    overviewReturn_ = {};
    overviewReturnSnapshotSlotId_ = 0;
}

const lg::Image& SafariumApp::resolveOverviewReturnImage(int index) {
    static const Image empty;
    if (index < 0 || index >= int(webTabs_.size())) return empty;
    const auto& slot = webTabs_[index];
    if (fitsHistoryPane(slot.frame) && isMeaningfulThumbnailFrame(slot.frame)) return slot.frame;

    // Decode a saved full-size preview once per destination. A navigation,
    // including a revisit to the same URL, invalidates the previous entry.
    if (overviewReturn_.slot == slot.slotId && overviewReturn_.entry == slot.entryId &&
        overviewReturn_.url == slot.url && fitsHistoryPane(overviewReturn_.image))
        return overviewReturn_.image;
    if (auto image = returnPreview(index); image && isMeaningfulThumbnailFrame(image)) {
        overviewReturn_ = {slot.slotId, slot.entryId, std::move(image), {}, slot.pageBackground, slot.url};
        return overviewReturn_.image;
    }
    return empty;
}

void SafariumApp::requestOverviewReturnSnapshotIfNeeded(int index) {
    if (index < 0 || index >= int(bar_.tabs.size()) || index >= int(webTabs_.size()) ||
        !isThumbnailableTabUrl(bar_.tabs[index].address)) return;
    auto& slot = webTabs_[index];
    if (!slot.tab || slot.failure.error() || !slot.tab->isBrowserReady() ||
        overviewReturnSnapshotSlotId_ == slot.slotId || resolveOverviewReturnImage(index)) return;
    resizeForSnapshot(slot);
    overviewReturnSnapshotSlotId_ = slot.slotId;
    // Native background captures normally produce only grid thumbnails.
    // The full viewport capture is also delivered via consumeFrame().
    if (slot.tab->hasNativeChildView()) slot.tab->captureLiveFrameFast({});
    else slot.tab->requestBackgroundSnapshot();
}

void SafariumApp::hydrateThumbnailFromCache(int index) {
    if (privateMode_ || index < 0 || index >= int(bar_.tabs.size()) || index >= int(webTabs_.size())) return;
    if (!isThumbnailableTabUrl(bar_.tabs[index].address)) return;
    auto& slot = webTabs_[index];
    if (slot.thumbnail || (slot.frame && isMeaningfulThumbnailFrame(slot.frame))) return;
    if (auto cached = activeThumbnailCache().get(bar_.tabs[index].address)) {
        slot.thumbnail = std::move(cached);
    }
}

void SafariumApp::updateAndPersistThumbnail(int index, bool forceDisk) {
    if (index < 0 || index >= int(bar_.tabs.size()) || index >= int(webTabs_.size())) return;
    if (!isThumbnailableTabUrl(bar_.tabs[index].address)) return;
    auto& slot = webTabs_[index];
    if (!slot.frame || slot.failure.error()) return;
    const std::string& url = bar_.tabs[index].address;
    const uint64_t rev = paintRevision(slot.frame);
    // Load end may come before the first paint of a restored page.
    if (rev && rev == slot.departingPaintRev) return;
    if (!forceDisk && !slot.thumbnailStale && slot.thumbnail && slot.persistedThumbnailUrl == url &&
        (rev == 0 || rev == slot.thumbnailPaintRev)) return;
    if (privateMode_) {
        if (!isMeaningfulThumbnailFrame(slot.frame)) return;
        slot.thumbnail = downscaleThumbnail(slot.frame, 560);
        slot.persistedThumbnailUrl = url;
        slot.thumbnailPaintRev = rev;
        slot.thumbnailStale = false;
        return;
    }
    if (auto stored = activeThumbnailCache().put(url, slot.frame, true)) {
        slot.thumbnail = std::move(stored);
        slot.persistedThumbnailUrl = url;
        slot.thumbnailPaintRev = rev;
        slot.thumbnailStale = false;
    }
}

void SafariumApp::releaseBackgroundTabFrame(int index) {
    if (index < 0 || index >= int(webTabs_.size()) || index == bar_.selected) return;
    auto& slot = webTabs_[index];
    if (!slot.tab || !slot.tab->hasNativeChildView()) return;
    if (swipe_.visuals() && swipeDestination_.slot == slot.slotId) return;
    if (overviewAnimating_ && index == pinchCard_) return;
    if (webFullscreen_ && slot.slotId == fullscreenSlot_) return;
    slot.frame = {};
    clearReloadHold(slot);
    slot.tab->releaseCachedFrame();
}

void SafariumApp::resizeForSnapshot(WebTabSlot& slot) {
    const Rect full = fullWebBounds(true);
    const int width = int(std::round(full.w));
    const int height = int(std::round(full.h));
    const float scale = webDeviceScale();
    if (width > 0 && height > 0 &&
        (slot.lastResizeW != width || slot.lastResizeH != height || slot.lastResizeScale != scale)) {
        slot.lastResizeW = width;
        slot.lastResizeH = height;
        slot.lastResizeScale = scale;
        slot.tab->resize(width, height, scale);
    }
}

void SafariumApp::requestSlotBackgroundSnapshot(int index, bool force) {
    if (index < 0 || index >= int(webTabs_.size()) || index == bar_.selected) return;
    auto& slot = webTabs_[index];
    if (!slot.tab || slot.failure.error()) return;
    if (!force && slot.bgSnapshotRequested) return;
    resizeForSnapshot(slot);
    slot.tab->requestBackgroundSnapshot();
    if (slot.tab->isBrowserReady()) {
        slot.bgSnapshotRequested = true;
        slot.bgSnapshotRetryAt = notificationTime() + 1.5;
    } else {
        // Browser creation is asynchronous; keep retry active until OnAfterCreated/OnLoadEnd runs.
        slot.bgSnapshotRequested = false;
        slot.bgSnapshotRetryAt = notificationTime() + 0.8;
    }
}

void SafariumApp::ensureOverviewThumbnailsReady() {
    syncWebTabsSize();
    if (bar_.selected >= 0 && bar_.selected < int(webTabs_.size())) {
        auto& activeSlot = webTabs_[bar_.selected];
        // A popover can replace the native frame with a 640px backdrop stream.
        // Keep the last display-sized frame before consuming another paint.
        if (activeSlot.tab && activeSlot.tab->hasNativeChildView() && !activeSlot.isLoading)
            rememberTabPreview(activeSlot);
        if (activeSlot.tab) activeSlot.tab->consumeFrame(activeSlot.frame);
        if (!fitsHistoryPane(activeSlot.frame)) requestOverviewReturnSnapshotIfNeeded(bar_.selected);
        updateAndPersistThumbnail(bar_.selected, true);
    }
    for (int i = 0; i < int(bar_.tabs.size()); ++i) {
        if (!isThumbnailableTabUrl(bar_.tabs[i].address)) continue;
        auto& slot = webTabs_[i];
        hydrateThumbnailFromCache(i);
        if (!slot.tab && !slot.thumbnail && WebEngine::shared().canCreateTabs()) {
            ensureWebTabFor(i, bar_.tabs[i].address);
        }
        if (slot.tab) {
            if (slot.tab->consumeFrame(slot.frame) && isMeaningfulThumbnailFrame(slot.frame)) {
                updateAndPersistThumbnail(i, false);
                if (i != bar_.selected) releaseBackgroundTabFrame(i);
            }
            if (i != bar_.selected && (!slot.frame || !isMeaningfulThumbnailFrame(slot.frame)) &&
                (!slot.thumbnail || slot.thumbnailStale) && !slot.failure.error()) {
                requestSlotBackgroundSnapshot(i, false);
            }
        }
    }
}

void SafariumApp::applyZoomToActiveTab(int percent) {
    bool resetPinchZoom = false;
    if (bar_.selected >= 0 && bar_.selected < int(webTabs_.size())) {
        auto& slot = webTabs_[bar_.selected];
        if (slot.tab && (slot.viewportScale > 1 || slot.viewport.scale > 1.001f)) {
            slot.tab->setPageScale(1);
            slot.viewportScale = 1;
            slot.viewport.scale = 1;
            resetPinchZoom = true;
        }
        slot.overlayChrome.reset();
    }
    toolbarEdge_ = {};
    toolbarHistory_ = {};
    zoomPercent_ = std::clamp(percent, 50, 300);
    wsZoomPopup_.setValue(zoomPercent_);
    for (auto& item : bar_.pageItems) if (item.picker) item.detail = std::to_string(zoomPercent_) + "%";
    syncWebTabsSize();
    if (bar_.selected >= 0 && bar_.selected < (int)bar_.tabs.size()) {
        std::string host = extractDomain(bar_.tabs[bar_.selected].address);
        if (!host.empty()) {
            SiteSettings ss = settingsStore_.siteSettingsForHost(host);
            ss.pageZoom = zoomPercent_ / 100.0f;
            settingsStore_.setSiteSettingsForHost(host, ss);
        }
        if (bar_.selected < (int)webTabs_.size() && webTabs_[bar_.selected].tab) {
            webTabs_[bar_.selected].tab->setZoomFactor(zoomPercent_ / 100.0f);
            if (resetPinchZoom) webTabs_[bar_.selected].tab->requestBackgroundSnapshot();
        }
    }
    wakeDisplay();
}

void SafariumApp::restoreZoomForActiveTab() {
    syncWebTabsSize();
    int pct = static_cast<int>(std::lround(settingsStore_.data().defaultPageZoom * 100.0f));
    if (bar_.selected >= 0 && bar_.selected < (int)bar_.tabs.size()) {
        std::string host = extractDomain(bar_.tabs[bar_.selected].address);
        if (!host.empty()) {
            SiteSettings ss = settingsStore_.siteSettingsForHost(host);
            pct = static_cast<int>(std::lround(ss.pageZoom * 100.0f));
        }
    }
    const int prevZoom = zoomPercent_;
    zoomPercent_ = std::clamp(pct, 50, 300);
    if (zoomPercent_ != prevZoom) {
        if (bar_.selected >= 0 && bar_.selected < int(webTabs_.size())) {
            webTabs_[bar_.selected].overlayChrome.reset();
        }
        toolbarEdge_ = {};
        toolbarHistory_ = {};
        wakeDisplay();
    }
    wsZoomPopup_.setValue(zoomPercent_);
    for (auto& item : bar_.pageItems) if (item.picker) item.detail = std::to_string(zoomPercent_) + "%";
    if (bar_.selected >= 0 && bar_.selected < (int)webTabs_.size() && webTabs_[bar_.selected].tab) {
        webTabs_[bar_.selected].tab->setZoomFactor(zoomPercent_ / 100.0f);
    }
}

void SafariumApp::moveTabsToWindow(const std::set<int>& indices, bool placeAtCursor) {
    if (indices.empty() || *indices.begin() < 0 || *indices.rbegin() >= int(bar_.tabs.size()) ||
        indices.size() >= bar_.tabs.size()) return;
    auto child = std::make_shared<SafariumApp>(privateMode_, profile_, activeProfileId_);
    child->setDarkMode(darkMode_, true);
    // Match source window dimensions so the transferred CEF WebContents needs zero resize/re-layout.
    if (vpW_ >= Metrics::kWindowMinW && vpH_ >= Metrics::kWindowMinH) {
        child->windowCfg_.defaultWidth = vpW_;
        child->windowCfg_.defaultHeight = vpH_;
    }
    child->windowCfg_.openAtCursor = placeAtCursor;
    // Only relinquish ownership after the platform has accepted the window.
    if (!openWindow(child, WindowKind::Independent)) return;
    child->ensureOwnTabWindowHandle();

    syncHistoriesSize();
    syncWebTabsSize();
    const auto sourcePreCompact = bar_.captureVisualTabRects();
    const auto sourcePreSeparate = separateStrip_.currentSlots();
    const auto sourcePreVertical = verticalRail_.currentVisualY();
    child->bar_.tabs.clear();
    child->histories_.clear();
    child->webTabs_.clear();
    child->nextTabSlotId_ = nextTabSlotId_;
    std::unordered_map<uint64_t, uint64_t> parents;
    std::set<uint64_t> moving;
    for (const auto& slot : webTabs_) parents[slot.slotId] = slot.openerId;
    for (int i : indices) moving.insert(webTabs_[i].slotId);
    auto opener = webTabs_[bar_.selected].openerId;
    while (moving.contains(opener)) opener = parents.at(opener);
    // Follow the opener chain to the nearest ancestor staying in the same window.
    for (auto& slot : webTabs_) {
        while (slot.openerId && moving.contains(slot.slotId) != moving.contains(slot.openerId))
            slot.openerId = parents[slot.openerId];
    }
    const bool activeMoved = indices.contains(bar_.selected);
    const int childSelection = activeMoved ? int(std::distance(indices.begin(), indices.find(bar_.selected))) : 0;
    if (activeMoved && findBarOpen_) setFindBarOpen(false, true);
    for (int i : indices) {
        auto& tab = bar_.tabs[i];
        if (tab.favicon) tab.favicon = child->makeDomainArtwork(extractDomain(tab.address), webTabs_[i].pageIcon);
        auto& slot = webTabs_[i];
        slot.metricsRequestInFlight = false;
        if (slot.tab) {
            if (tabWindowHandle_ != 0) slot.tab->syncNativeChildView(tabWindowHandle_, {}, {}, false);
            transferTabDownloads(slot.slotId, *child, slot.slotId);
            slot.tab->setCallbacks(child->callbacksForTab(slot.slotId));
        }
        child->bar_.tabs.push_back(std::move(tab));
        child->histories_.push_back(std::move(histories_[i]));
        child->webTabs_.push_back(std::move(slot));
    }
    bar_.clearSelection();
    std::vector<Rect> remainingCompact, remainingSeparate;
    std::vector<float> remainingVertical;
    for (int i = 0; i < int(sourcePreCompact.size()); ++i)
        if (!indices.contains(i)) remainingCompact.push_back(sourcePreCompact[i]);
    for (int i = 0; i < int(sourcePreSeparate.size()); ++i)
        if (!indices.contains(i)) remainingSeparate.push_back(sourcePreSeparate[i]);
    for (int i = 0; i < int(sourcePreVertical.size()); ++i)
        if (!indices.contains(i)) remainingVertical.push_back(sourcePreVertical[i]);
    for (auto it = indices.rbegin(); it != indices.rend(); ++it) {
        webTabs_.erase(webTabs_.begin() + *it);
        histories_.erase(histories_.begin() + *it);
        bar_.eraseTab(*it);
    }
    if (activeMoved) {
        int parent = findTabIndexBySlotId(opener);
        selectTab(parent >= 0 ? parent : bar_.selected);
    } else {
        syncNavState();
        bar_.layout(vpW_, vpH_);
    }
    layoutAlternateTabs();
    bar_.beginDropReflow(std::move(remainingCompact));
    if (stripHeight_ > 0) separateStrip_.beginDropReflow(std::move(remainingSeparate));
    if (railWidth_ > 0) verticalRail_.beginDropReflow(std::move(remainingVertical));
    child->selectTab(childSelection);
    child->setViewport(child->vpW_, child->vpH_);
    child->requestImmediateFrame();
}

int SafariumApp::singleTabDropIndex(Vec2 point, bool pinned) const {
    if (privateLocked_ || webFullscreen_ || tabOverviewOpen_ || bar_.tabs.empty()) return -1;
    const bool vertical = railWidth_ > 0;
    Rect dropArea{};
    if (vertical) {
        dropArea = {currentSidebarVisibleW(), 0, railWidth_, vpH_};
    } else if (stripHeight_ > 0) {
        dropArea = {currentSidebarVisibleW(), Metrics::kToolbarHeight, vpW_ - currentSidebarVisibleW(), stripHeight_};
    } else {
        for (int i = 0; i < int(bar_.tabs.size()); ++i) {
            const auto tab = bar_.tabRect(i);
            if (tab.w <= 0) continue;
            if (dropArea.w <= 0) dropArea = tab;
            else dropArea.w = tab.right() - dropArea.x;
        }
        if (dropArea.w <= 0) return -1;
        dropArea = dropArea.inset(-10, -10);
    }
    if (!dropArea.contains(point)) return -1;
    const auto firstRegular = std::find_if_not(bar_.tabs.begin(), bar_.tabs.end(),
                                             [](const auto& tab) { return tab.pinned; });
    const int pinnedCount = int(firstRegular - bar_.tabs.begin());
    const int first = pinned ? 0 : pinnedCount;
    const int end = pinned ? pinnedCount : int(bar_.tabs.size());
    for (int i = first; i < end; ++i) {
        const Rect tab = vertical ? verticalRail_.tabRect(i) :
                         stripHeight_ > 0 ? separateStrip_.tabRect(i) : bar_.tabRect(i);
        if (tab.w > 0 && tab.h > 0 && (vertical ? point.y < tab.center().y : point.x < tab.center().x))
            return i;
    }
    return end;
}

void SafariumApp::setExternalTabDrop(int index, bool pinned, const BrowserTab* ghostTab, Vec2 localPointer) {
    if (railWidth_ > 0) {
        verticalRail_.setExternalDrop(index);
    } else {
        if (stripHeight_ > 0) separateStrip_.setExternalDrop(index);
        bar_.setExternalDrop(index, pinned, ghostTab, localPointer);
    }
    wakeDisplay();
}

void SafariumApp::clearExternalTabDrop(bool animateClose) {
    verticalRail_.clearExternalDrop();
    separateStrip_.clearExternalDrop();
    bar_.clearExternalDrop(animateClose);
    wakeDisplay();
}

Rect SafariumApp::externalTabDropSlotRect() const {
    if (railWidth_ > 0) return verticalRail_.externalDropSlotRect();
    if (stripHeight_ > 0) return separateStrip_.externalDropSlotRect();
    return bar_.externalDropSlotRect();
}

bool SafariumApp::canTransferTabTo(const SafariumApp& target) const {
    // A live WebTab keeps the request context it was created with.
    return this != &target && profile_ == target.profile_ && activeProfileId_ == target.activeProfileId_ &&
           privateMode_ == target.privateMode_ && !privateLocked_ && !target.privateLocked_ &&
           target.auxiliaryWindow_ == AuxiliaryWindow::None && !target.closeAfterTabDrop_;
}

SafariumApp* SafariumApp::findTabDropTarget(bool pinned, int& outIndex, Vec2& outLocalPoint) const {
    if (!profile_) return nullptr;
    const auto& windows = profile_->browserWindows;
    if (windows.size() <= 1) return nullptr;
    auto probe = [&](SafariumApp& target) -> SafariumApp* {
        if (!target.tabWindowHandle_ || !canTransferTabTo(target)) return nullptr;
        const auto point = tabDropPointInWindow(target.tabWindowHandle_);
        if (!point) return nullptr;
        const int index = target.singleTabDropIndex(*point, pinned);
        if (index < 0) return nullptr;
        outIndex = index;
        outLocalPoint = *point;
        return &target;
    };
    static std::vector<TabWindowHandle> cachedOrder;
    static double cachedOrderTime = -10.0;
    if (cachedOrder.empty() || std::abs(double(time_) - cachedOrderTime) >= 0.12) {
        cachedOrder = orderedTabWindows();
        cachedOrderTime = double(time_);
    }
    const auto& zOrder = cachedOrder;
    if (!zOrder.empty()) {
        for (const auto handle : zOrder) {
            for (auto* w : windows) {
                if (w && w->tabWindowHandle_ == handle) {
                    if (auto* hit = probe(*w)) return hit;
                    break;
                }
            }
        }
        return nullptr;
    }
    for (auto it = windows.rbegin(); it != windows.rend(); ++it) {
        if (auto* hit = probe(**it)) return hit;
    }
    return nullptr;
}

void SafariumApp::clearHoveredDropTarget(bool animateClose) {
    if (!hoveredDropTarget_) return;
    hoveredDropTarget_->clearExternalTabDrop(animateClose);
    hoveredDropTarget_ = nullptr;
}

void SafariumApp::syncCrossWindowTabDrag() {
    int dragIndex = -1;
    if (bar_.dragDetached()) dragIndex = bar_.draggedTab();
    else if (separateStrip_.detached()) dragIndex = separateStrip_.draggedTab();
    else if (verticalRail_.detached()) dragIndex = verticalRail_.draggedTab();

    if (dragIndex < 0 || dragIndex >= int(bar_.tabs.size())) {
        clearHoveredDropTarget(true);
        bar_.setExternalDropHidden(false);
        return;
    }
    int targetIndex = -1;
    Vec2 localPt{};
    const bool pinned = bar_.tabs[dragIndex].pinned;
    if (auto* target = findTabDropTarget(pinned, targetIndex, localPt)) {
        if (hoveredDropTarget_ && hoveredDropTarget_ != target)
            hoveredDropTarget_->clearExternalTabDrop(true);
        hoveredDropTarget_ = target;
        target->setExternalTabDrop(targetIndex, pinned, &bar_.tabs[dragIndex], localPt);
        // Keep the floating preview until the destination can draw its own tab.
        bar_.setExternalDropHidden(target->externalTabDropSlotRect().w > 10.f && target->railWidth_ == 0);
    } else {
        clearHoveredDropTarget(true);
        bar_.setExternalDropHidden(false);
    }
}

void SafariumApp::restoreSingleTabWindow() {
    singleTabGhosted_ = false;
    singleTabPopupReady_ = false;
    if (singleTabFade_ > 0) requestImmediateFrame({.allowWhileHidden=true});
}

void SafariumApp::syncSingleTabDrag(float dt) {
    // Wait for either the floating detached preview or a destination tab bar's
    // drop preview before fading the source window, and keep it hidden while
    // the drag transitions between them or awaits close after a cross-window drop.
    const bool dragging = bar_.dragging() || separateStrip_.dragging() || verticalRail_.dragging();
    const bool detached = bar_.dragDetached() || separateStrip_.detached() || verticalRail_.detached();
    const bool previewVisible = singleTabPopupReady_ || hoveredDropTarget_ != nullptr ||
        (singleTabGhosted_ && detached);
    const bool hide = closeAfterTabDrop_ || (previewVisible && bar_.tabs.size() == 1 && dragging);
    if (!tabWindowHandle_ || (!hide && singleTabFade_ == 0)) return;
    const float target = hide ? 1.f : 0.f;
    const float t = prefersReducedMotion() ? target :
        clampf(singleTabFade_ + dt * (hide ? 10.f : -8.f), 0.f, 1.f);
    if (t != singleTabFade_ && setTabWindowOpacity(tabWindowHandle_, 1.f - t*t*(3.f - 2.f*t)))
        singleTabFade_ = t;
    singleTabGhosted_ = hide && singleTabFade_ > 0;
    if (t != target) requestImmediateFrame({.allowWhileHidden=true});
}

void SafariumApp::transferTabToWindow(int index, SafariumApp& target, int targetIndex, Vec2 localDropPoint) {
    if (!canTransferTabTo(target) || index < 0 || index >= int(bar_.tabs.size()) ||
        targetIndex < 0 || targetIndex > int(target.bar_.tabs.size())) {
        clearHoveredDropTarget(true);
        restoreSingleTabWindow();
        return;
    }
    syncHistoriesSize();
    syncWebTabsSize();
    target.syncHistoriesSize();
    target.syncWebTabsSize();

    // Capture target's current animated slot geometry (with the open gap) BEFORE mutating its tab list.
    const auto targetPreCompact = target.bar_.captureVisualTabRects();
    const auto targetPreSeparate = target.separateStrip_.currentSlots();
    const auto targetPreVertical = target.verticalRail_.currentVisualY();
    const Rect targetGapSlot = target.externalTabDropSlotRect();
    const Rect sourcePreview = bar_.detachedPreviewAt(localDropPoint);
    // Once the destination is displaying the lifted tab, land from that
    // position instead of flashing back to the thumbnail under the cursor.
    Rect liftedSlot{};
    if (targetGapSlot.w > 10.f && target.railWidth_ == 0) {
        const Rect strip = target.stripHeight_ > 0
            ? Rect{target.currentSidebarVisibleW() + SeparateStrip::kHorizontalInset, targetGapSlot.y,
                   target.vpW_ - target.currentSidebarVisibleW() - 2 * SeparateStrip::kHorizontalInset, targetGapSlot.h}
            : target.bar_.visualTrackRect();
        liftedSlot = targetGapSlot;
        liftedSlot.x = clampf(localDropPoint.x - liftedSlot.w * .5f, strip.x, std::max(strip.x, strip.right() - liftedSlot.w));
    }
    target.clearExternalTabDrop(false);
    if (hoveredDropTarget_ == &target) hoveredDropTarget_ = nullptr;

    const bool singleTab = bar_.tabs.size() == 1;
    const auto sourcePreCompact = bar_.captureVisualTabRects();
    const auto sourcePreSeparate = separateStrip_.currentSlots();
    const auto sourcePreVertical = verticalRail_.currentVisualY();

    BrowserTab tab = singleTab
        ? std::exchange(bar_.tabs.front(), BrowserTab{"Start Page", {}, {}})
        : std::move(bar_.tabs[index]);
    if (tab.favicon) tab.favicon = target.makeDomainArtwork(extractDomain(tab.address), webTabs_[index].pageIcon);
    auto slot = std::move(webTabs_[index]);
    const uint64_t movedOpener = slot.openerId;
    reparentTabChildren(slot.slotId, movedOpener);
    const auto newSlot = target.nextTabSlotId_++;
    transferTabDownloads(slot.slotId, target, newSlot);
    slot.slotId = newSlot;
    slot.openerId = 0;
    slot.metricsRequestInFlight = false;
    if (slot.tab) slot.tab->setCallbacks(target.callbacksForTab(slot.slotId));

    target.bar_.clearSelection();
    if (target.bar_.selected >= targetIndex) ++target.bar_.selected;
    target.bar_.tabs.insert(target.bar_.tabs.begin() + targetIndex, std::move(tab));
    target.histories_.insert(target.histories_.begin() + targetIndex, std::move(histories_[index]));
    target.webTabs_.insert(target.webTabs_.begin() + targetIndex, std::move(slot));

    if (singleTab) {
        if (tabWindowHandle_) {
            setTabWindowOpacity(tabWindowHandle_, 0.f);
            singleTabFade_ = 1.f;
            singleTabGhosted_ = true;
        }
        if (primaryWindow_) {
            primaryWindow_ = false;
            target.primaryWindow_ = true;
        }
        closeAfterTabDrop_ = true;
    } else {
        const bool activeMoved = index == bar_.selected;
        if (activeMoved && findBarOpen_) setFindBarOpen(false, true);
        bar_.clearSelection();
        webTabs_.erase(webTabs_.begin() + index);
        histories_.erase(histories_.begin() + index);
        bar_.eraseTab(index);
        if (activeMoved) {
            int parent = findTabIndexBySlotId(movedOpener);
            selectTab(parent >= 0 ? parent : bar_.selected);
        } else {
            syncNavState();
            bar_.layout(vpW_, vpH_);
        }
        layoutAlternateTabs();
        std::vector<Rect> remCompact = sourcePreCompact, remSeparate = sourcePreSeparate;
        std::vector<float> remVertical = sourcePreVertical;
        if (index < int(remCompact.size())) remCompact.erase(remCompact.begin() + index);
        if (index < int(remSeparate.size())) remSeparate.erase(remSeparate.begin() + index);
        if (index < int(remVertical.size())) remVertical.erase(remVertical.begin() + index);
        bar_.beginDropReflow(std::move(remCompact));
        if (stripHeight_ > 0) separateStrip_.beginDropReflow(std::move(remSeparate));
        if (railWidth_ > 0) verticalRail_.beginDropReflow(std::move(remVertical));
    }

    target.selectTab(targetIndex);
    target.setViewport(target.vpW_, target.vpH_);
    target.layoutAlternateTabs();

    // Anchor the receiving animation to the visible drag preview. The
    // selected compact pill is inset three points inside its layout slot.
    const Rect finalCompact = target.bar_.tabRect(targetIndex);
    const float startW = targetGapSlot.w > 0.f ? targetGapSlot.w : finalCompact.w;
    const float startH = targetGapSlot.h > 0.f ? targetGapSlot.h : finalCompact.h;
    const Rect dropRect{localDropPoint.x - startW * .5f, localDropPoint.y - startH * .5f, startW, startH};
    const bool hasPreview = sourcePreview.w > 0.f && sourcePreview.h > 0.f;
    if (target.railWidth_ > 0) {
        const float incomingY = hasPreview ? sourcePreview.center().y - VerticalRail::rowSize * .5f
                                          : localDropPoint.y - VerticalRail::rowSize * .5f;
        target.verticalRail_.beginDropReflow(targetPreVertical, targetIndex, incomingY);
    } else if (target.stripHeight_ > 0) {
        const Rect finalSep = target.separateStrip_.tabRect(targetIndex);
        auto prior = targetPreSeparate;
        if (prior.empty() && target.bar_.tabs.size() == 2) {
            // A one-tab Separate window had no strip before this drop.
            prior.push_back(target.separateStrip_.tabRect(1 - targetIndex));
        }
        const Rect incoming = liftedSlot.w > 0 ? liftedSlot : hasPreview ? sourcePreview : finalSep;
        target.separateStrip_.beginDropReflow(std::move(prior), targetIndex, incoming);
    } else {
        const Rect incoming = liftedSlot.w > 0 ? liftedSlot : hasPreview ? sourcePreview.inset(-3.f) : dropRect;
        target.bar_.beginDropReflow(targetPreCompact, targetIndex, incoming);
    }
    target.requestImmediateFrame({.waitForCompletion = true});
    target.activateWindow();
}

void SafariumApp::dropSingleTab() {
    dropDetachedTab(0);
}

void SafariumApp::dropDetachedTab(int index) {
    if (index < 0 || index >= int(bar_.tabs.size())) {
        clearHoveredDropTarget(true);
        restoreSingleTabWindow();
        return;
    }
    const bool singleTab = bar_.tabs.size() == 1;
    int targetIndex = -1;
    Vec2 localPt{};
    if (auto* target = findTabDropTarget(bar_.tabs[index].pinned, targetIndex, localPt)) {
        transferTabToWindow(index, *target, targetIndex, localPt);
        return;
    }
    clearHoveredDropTarget(true);

    if (singleTab) {
        // No destination tab strip: retire the child preview before moving
        // its parent window to the drop point.
        if (singleTabGhosted_) requestImmediateFrame({.allowWhileHidden=true});
        if (tabWindowHandle_) moveWindowToTabDrop(tabWindowHandle_);
        restoreSingleTabWindow();
        if (tabWindowHandle_ && focusedTabWindow() != tabWindowHandle_) activateWindow();
    } else {
        moveTabsToWindow({index}, true);
    }
}

bool SafariumApp::canSwipeBackToClose(const WebTabSlot& slot) const {
    const int idx = findTabIndexBySlotId(slot.slotId);
    const bool hasBack = idx >= 0 ? canTabGoBack(idx) : slot.canGoBack;
    return !hasBack && bar_.tabs.size() > 1 && slot.openedFromLink;
}

int SafariumApp::swipeBackCloseDestinationTab(int idx) const {
    if (idx < 0 || idx >= int(webTabs_.size()) || idx >= int(bar_.tabs.size())) return -1;
    if (!canSwipeBackToClose(webTabs_[idx])) return -1;
    if (int opener = findTabIndexBySlotId(webTabs_[idx].openerId); opener >= 0 && opener != idx)
        return opener;
    int fallback = (idx + 1 < int(bar_.tabs.size())) ? (idx + 1) : (idx - 1);
    return (fallback >= 0 && fallback < int(bar_.tabs.size()) && fallback != idx) ? fallback : -1;
}

void SafariumApp::openLinkInTab(uint64_t opener, const std::string& url, bool activate, bool fromLink) {
    if (promptForAppLink(url, opener)) return;
    if (!activate) return openBackgroundLinks(opener, {&url, 1}, {}, fromLink);
    int parent = findTabIndexBySlotId(opener);
    if (parent < 0 || url.empty()) return;
    int anchor = parent;
    if (int chainIdx = findTabIndexBySlotId(unvisitedChildTabChainEndId_); chainIdx >= parent)
        anchor = chainIdx;
    int at = anchor + 1;
    while (at < int(bar_.tabs.size()) && bar_.tabs[at].pinned) ++at;
    unvisitedChildTabChainEndId_ = 0;
    insertLinkTab(opener, at, url, true, fromLink);
}

void SafariumApp::openBackgroundLinks(uint64_t opener, std::span<const std::string> urls,
                                      std::optional<Vec2> drop, bool fromLink) {
    const int parent = findTabIndexBySlotId(opener);
    if (parent < 0 || urls.empty()) return;
    const int count = int(bar_.tabs.size());
    int anchor = parent;
    const bool currentOpener = parent == bar_.selected;
    const auto previousChain = unvisitedChildTabChainEndId_;
    if (currentOpener) {
        if (int chainIdx = findTabIndexBySlotId(previousChain); chainIdx >= parent) anchor = chainIdx;
    }
    int at = anchor + 1;
    while (at < count && bar_.tabs[at].pinned) ++at;

    // Capture presentation positions so a second click continues the current reflow.
    const bool animate = !prefersReducedMotion() && !webFullscreen_;
    std::vector<Rect> slots;
    std::vector<float> rows;
    if (animate) {
        if (railWidth_ > 0) rows = verticalRail_.currentVisualY();
        else if (stripHeight_ > 0) slots = separateStrip_.currentSlots();
        else if (bar_.tabLayout == "compact") slots = bar_.captureVisualTabRects();
    }
    for (auto it = urls.rbegin(); it != urls.rend(); ++it)
        if (!it->empty()) insertLinkTab(opener, at, *it, false, fromLink);
    if (!currentOpener) unvisitedChildTabChainEndId_ = previousChain;
    const int added = int(bar_.tabs.size()) - count;
    if (added <= 0) return;
    syncTabLayout();
    bar_.layout(vpW_, vpH_);
    layoutAlternateTabs();
    // Read final strip geometry even when layout just created a zero-width slot.
    // With Reduce Motion this is also the frame that stays on screen.
    if (stripHeight_ > 0) separateStrip_.finishReflow();
    requestImmediateFrame();
    if (!animate) return;

    if (railWidth_ > 0) {
        // The rail and separate strip are hidden until the second tab opens.
        if (rows.empty() && count == 1) rows.push_back(verticalRail_.tabRect(0).y);
        if (int(rows.size()) != count) return;
        const float y = drop ? drop->y - VerticalRail::rowSize * .5f
                             : verticalRail_.tabRect(at).y - VerticalRail::rowSize * .5f;
        if (drop && added == 1) verticalRail_.beginDropReflow(std::move(rows), at, y);
        else {
            rows.insert(rows.begin() + at, added, y);
            verticalRail_.beginDropReflow(std::move(rows));
        }
        return;
    }
    const bool separate = stripHeight_ > 0;
    if (separate && slots.empty() && count == 1) slots.push_back(separateStrip_.tabRect(0));
    if (int(slots.size()) != count) return;
    const Rect target = separate ? separateStrip_.tabRect(at) : bar_.tabRect(at);
    if (target.w <= 0) return;
    const float width = std::clamp(target.w * .25f, 12.f, 28.f);
    const Rect previous = slots[at - 1];
    const float edge = previous.w > 0 ? previous.right() : target.x;
    const float center = drop ? (separate ? drop->x : target.center().x) : edge;
    const Rect incoming{center - width * .5f, target.y, width, target.h};
    if (separate && drop && added == 1) {
        separateStrip_.beginDropReflow(std::move(slots), at, incoming);
        return;
    }
    slots.insert(slots.begin() + at, added, incoming);
    if (separate) separateStrip_.beginDropReflow(std::move(slots));
    else bar_.beginDropReflow(std::move(slots));
}

void SafariumApp::insertLinkTab(uint64_t opener, int at, const std::string& url, bool activate, bool fromLink) {
    bar_.tabs.insert(bar_.tabs.begin() + at, BrowserTab{"Start Page", {}});
    webTabs_.insert(webTabs_.begin() + at, WebTabSlot{});
    if (webTabs_[at].slotId == 0) webTabs_[at].slotId = nextTabSlotId_++;
    webTabs_[at].openerId = (opener != webTabs_[at].slotId) ? opener : 0;
    webTabs_[at].openedFromLink = true;
    webTabs_[at].awaitingLinkCommit = fromLink;
    histories_.insert(histories_.begin() + at, TabHistory{});
    if (at <= bar_.selected) ++bar_.selected;
    if (activate) {
        unvisitedChildTabChainEndId_ = 0;
        selectTab(at);
        navigateActiveTab(url, "", fromLink);
        return;
    }
    unvisitedChildTabChainEndId_ = webTabs_[at].slotId;
    // Background tab: resolve and create without activating so Swift's background media deferral
    // (WasHidden + sx_defer_media + auto-mute) prevents videos from playing before first visit.
    std::string resolved = resolveShellInput(
        settingsStore_.data().effectiveSearchEngine(privateMode_), url);
    PagePrivacy navPrivacy;
    auto scheme = resolved.find(':');
    if (scheme != std::string::npos)
        for (size_t i = 0; i < scheme; ++i) resolved[i] = char(std::tolower(static_cast<unsigned char>(resolved[i])));
    if (resolved == "safarium://start") resolved.clear();
    else if (resolved.rfind("http:", 0) == 0 || resolved.rfind("https:", 0) == 0) {
        const auto& settings = settingsStore_.data();
        if (settingsStore_.siteSettingsForHost(resolved).contentBlockers) {
            const bool shellHttpsUpgrade = !WebEngine::shared().isAvailable() && settings.upgradeToHTTPS;
            resolved = privacyEngine_.sanitizeURL(resolved, shellHttpsUpgrade, settings.stripLinks(privateMode_),
                                                  settings.enablePrivacyReport, privateMode_, &navPrivacy.upgraded, &navPrivacy.stripped);
        }
    }
    auto& t = bar_.tabs[at];
    t.address = resolved;
    if (resolved.empty()) {
        t.title = "Start Page";
    } else if (resolved == "safarium://history") {
        t.title = "History";
    } else {
    std::string dom = extractDomain(resolved);
    t.title = dom.empty() ? [](const std::string& u) -> std::string {
        if (u.rfind("file://", 0) != 0) return {};
        auto end = u.find_first_of("?#");
        std::string path = (end == std::string::npos) ? u : u.substr(0, end);
        auto slash = path.find_last_of("/\\");
        std::string name = (slash == std::string::npos) ? path : path.substr(slash + 1);
        std::string decoded;
        decoded.reserve(name.size());
        for (size_t i = 0; i < name.size(); ++i) {
            if (name[i] == '%' && i + 2 < name.size()) {
                auto hex = [](char ch) -> int {
                    if (ch >= '0' && ch <= '9') return ch - '0';
                    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
                    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
                    return -1;
                };
                int hi = hex(name[i + 1]), lo = hex(name[i + 2]);
                if (hi >= 0 && lo >= 0) {
                    decoded.push_back(char((hi << 4) | lo));
                    i += 2;
                    continue;
                }
            }
            decoded.push_back(name[i]);
        }
        return decoded;
    }(resolved) : dom;
    t.favicon = makeDomainArtwork(dom);
    if (!dom.empty()) requestDomainFavicon(resolved, dom);
    ensureWebTabFor(at, resolved, !fromLink);
    webTabs_[at].navigationPrivacy = std::move(navPrivacy);
    }
    histories_[at].stack.push_back(resolved);
    histories_[at].cursor = 0;
}

void SafariumApp::closeTab(int idx) {
    removeTab(idx, true);
}

void SafariumApp::reparentTabChildren(uint64_t removed, uint64_t opener) {
    for (auto& slot : webTabs_)
        if (slot.openerId == removed)
            slot.openerId = opener != slot.slotId ? opener : 0;
    if (unvisitedChildTabChainEndId_ == removed) unvisitedChildTabChainEndId_ = 0;
}

static std::string closedTabDisplayLabel(const ClosedTab& t) {
    if (!t.title.empty()) return t.title;
    std::string host = BrowserSettingsStore::normalizeHost(t.address);
    return host.empty() ? t.address : host;
}

void SafariumApp::syncRecentlyClosedFromProfile() {
    bar_.recentlyClosed.clear();
    if (privateMode_ || !profile_) return;
    for (const auto& entry : activeClosedEntries()) {
        if (entry.tabs.empty()) continue;
        if (entry.kind == RecentlyClosedEntry::Kind::Tab) {
            bar_.recentlyClosed.push_back(entry.tabs.front());
        } else if (entry.kind == RecentlyClosedEntry::Kind::Window) {
            const int sel = std::clamp(entry.selectedIdx, 0, int(entry.tabs.size()) - 1);
            ClosedTab summary = entry.tabs[sel];
            const std::string lead = closedTabDisplayLabel(entry.tabs.front());
            const size_t extra = entry.tabs.size() > 1 ? (entry.tabs.size() - 1) : 0;
            if (extra > 0) {
                summary.title = lead + " (and " + std::to_string(extra) + (extra == 1 ? " more tab)" : " more tabs)");
            } else {
                summary.title = lead;
            }
            bar_.recentlyClosed.push_back(std::move(summary));
        } else {
            const int sel = std::clamp(entry.selectedIdx, 0, int(entry.tabs.size()) - 1);
            ClosedTab summary = entry.tabs[sel];
            const std::string gname = entry.groupName.empty() ? "Tab Group" : entry.groupName;
            summary.title = gname + " (" + std::to_string(entry.tabs.size()) +
                            (entry.tabs.size() == 1 ? " tab)" : " tabs)");
            bar_.recentlyClosed.push_back(std::move(summary));
        }
        auto& tab = bar_.recentlyClosed.back();
        if (tab.isWebPage()) tab.favicon = makeDomainArtwork(extractDomain(tab.address));
    }
}

void SafariumApp::broadcastRecentlyClosedChanged() {
    syncRecentlyClosedFromProfile();
    if (profile_) {
        for (auto* w : profile_->browserWindows) {
            if (w && w != this) w->syncRecentlyClosedFromProfile();
        }
        if (profile_->nativeLifecycle) lg::refreshApplicationMenuBar();
    }
}

void SafariumApp::clearRecentlyClosed() {
    if (profile_) activeClosedEntries().clear();
    broadcastRecentlyClosedChanged();
}

void SafariumApp::pushRecentlyClosedEntry(RecentlyClosedEntry entry) {
    if (privateMode_ || !profile_ || entry.tabs.empty()) return;
    // Favicon callbacks capture their window. Rebuild artwork in each
    // receiving window and leave live page state behind.
    for (auto& tab : entry.tabs) {
        tab.favicon = {};
        tab.pageIndicator = {};
        tab.readerActive = false;
    }
    auto& entries = activeClosedEntries();
    entries.insert(entries.begin(), std::move(entry));
    if (entries.size() > 50) entries.resize(50);
    broadcastRecentlyClosedChanged();
}

void SafariumApp::recordWindowClosedEntries() {
    if (recordedOnClose_ || privateMode_ || !profile_ || auxiliaryWindow_ != AuxiliaryWindow::None) return;
    syncHistoriesSize();
    std::vector<ClosedTab> closed;
    int selectedAmongWeb = 0;
    for (int i = 0; i < int(bar_.tabs.size()); ++i) {
        const auto& t = bar_.tabs[i];
        if (!(t.isWebPage() || t.address.starts_with("file://")) || t.address.starts_with("devtools://")) continue;
        if (i == bar_.selected) selectedAmongWeb = int(closed.size());
        auto [backUrls, forwardUrls] = persistedTabHistory(i);
        closed.push_back(ClosedTab{t, int(closed.size()), std::move(backUrls), std::move(forwardUrls)});
    }
    recordedOnClose_ = true;
    if (closed.empty()) return;
    RecentlyClosedEntry entry;
    entry.kind = closed.size() >= 2 ? RecentlyClosedEntry::Kind::Window : RecentlyClosedEntry::Kind::Tab;
    entry.selectedIdx = std::clamp(selectedAmongWeb, 0, int(closed.size()) - 1);
    entry.tabs = std::move(closed);
    pushRecentlyClosedEntry(std::move(entry));
}

void SafariumApp::removeTab(int idx, bool remember) {
    if (idx < 0 || idx >= (int)bar_.tabs.size()) return;
    if (bar_.tabs.size() == 1) {
        if (remember && !privateMode_ && auxiliaryWindow_ == AuxiliaryWindow::None) {
            syncHistoriesSize();
            const auto& lastTab = bar_.tabs[0];
            if ((lastTab.isWebPage() || lastTab.address.starts_with("file://")) && !lastTab.address.starts_with("devtools://")) {
                auto [backUrls, forwardUrls] = persistedTabHistory(0);
                RecentlyClosedEntry entry;
                entry.kind = RecentlyClosedEntry::Kind::Tab;
                entry.tabs.push_back(ClosedTab{lastTab, 0, std::move(backUrls), std::move(forwardUrls)});
                recordedOnClose_ = true;
                pushRecentlyClosedEntry(std::move(entry));
            }
        }
        if (bar_.windowAction) bar_.windowAction(0);
        return;
    }
    syncWebTabsSize();
    syncHistoriesSize();
    for (auto& slot : webTabs_) if (slot.slotId == 0) slot.slotId = nextTabSlotId_++;
    if (tabOverviewOpen_ && !overviewAnimating_) {
        if (prefersReducedMotion()) {
            clearOverviewCloseAnimations();
        } else {
            const auto visTabs = overviewVisibleTabs();
            const OverviewGridLayout g = computeOverviewGrid(contentBounds());
            const float actualScroll = pageTop() + 63.0f - g.topY;
            std::unordered_map<uint64_t, OverviewCardReflow> nextReflow;
            for (int slot = 0; slot < (int)visTabs.size(); ++slot) {
                const int i = visTabs[slot];
                const Rect curR = overviewVisualCardRect(slot, i, g);
                if (i == idx) {
                    OverviewClosingGhost ghost;
                    ghost.tab = bar_.tabs[i];
                    if (!ghost.tab.address.empty() && ghost.tab.address != "safarium://history")
                        ghost.thumbnail = tabThumbnailImage(i);
                    ghost.rect = curR;
                    ghost.scrollAtCapture = actualScroll;
                    ghost.elapsed = 0.0f;
                    ghost.duration = 0.18f;
                    if (overviewClosingGhosts_.size() >= 8) overviewClosingGhosts_.erase(overviewClosingGhosts_.begin());
                    overviewClosingGhosts_.push_back(std::move(ghost));
                } else if (i >= 0 && i < (int)webTabs_.size()) {
                    nextReflow[webTabs_[i].slotId] = {curR, actualScroll};
                }
            }
            std::optional<OverviewCardReflow> nextPlus;
            if (overviewSearchEdit_.text.empty()) {
                nextPlus = OverviewCardReflow{overviewVisualPlusRect((int)visTabs.size(), g), actualScroll};
            }
            overviewReflowBySlot_ = std::move(nextReflow);
            overviewPlusReflow_ = nextPlus;
            overviewReflowElapsed_ = 0.0f;
            overviewReflowDuration_ = 0.24f;
        }
    }
    const bool active = idx == bar_.selected;
    const auto& tab = bar_.tabs[idx];
    const bool devTools = tab.address.starts_with("devtools://");
    if (remember && !privateMode_ && (tab.isWebPage() || tab.address.starts_with("file://")) && !devTools) {
        auto [backUrls, forwardUrls] = persistedTabHistory(idx);
        RecentlyClosedEntry entry;
        entry.kind = RecentlyClosedEntry::Kind::Tab;
        entry.tabs.push_back(ClosedTab{tab, idx, std::move(backUrls), std::move(forwardUrls)});
        pushRecentlyClosedEntry(std::move(entry));
    }
    const auto preCompact = bar_.captureVisualTabRects();
    const auto preSeparate = (stripHeight_ > 0) ? separateStrip_.currentSlots() : std::vector<Rect>{};
    const auto preVertical = (railWidth_ > 0) ? verticalRail_.currentVisualY() : std::vector<float>{};
    auto removed = std::move(webTabs_[idx]);
    if (fullscreenHost_) fullscreenHost_->onTabClosing(removed.slotId);
    if (pipTabSlotId_ == removed.slotId) {
        closePictureInPicture(/*pauseVideo=*/true, /*notifyPage=*/false, /*focusSourceTab=*/false, false);
    }
    std::erase_if(snapshots_, [&](const PageSnapshot& s) { return s.slot == removed.slotId; });
    std::erase_if(tabPreviews_, [&](const PageSnapshot& s) { return s.slot == removed.slotId; });
    webTabs_.erase(webTabs_.begin() + idx);
    histories_.erase(histories_.begin() + idx);
    bar_.eraseTab(idx);
    reparentTabChildren(removed.slotId, removed.openerId);
    if (devTools) {
        for (auto& slot : webTabs_) if (slot.tab) slot.tab->clearDevToolsOverlay();
    }
    if (active) {
        if (findBarOpen_) setFindBarOpen(false, true);
        int parent = findTabIndexBySlotId(removed.openerId);
        int next = parent >= 0 ? parent : std::min(idx, int(bar_.tabs.size()) - 1);
        const bool prevKeep = std::exchange(keepOverviewOnSelect_, tabOverviewOpen_);
        selectTab(next);
        keepOverviewOnSelect_ = prevKeep;
    } else {
        syncNavState();
        bar_.layout(vpW_, vpH_);
    }
    if (tabOverviewOpen_ && !overviewAnimating_) {
        const auto postGrid = computeOverviewGrid(contentBounds());
        const int postCount = int(overviewVisibleTabs().size()) + (overviewSearchEdit_.text.empty() ? 1 : 0);
        const float curScroll = pageTop() + 63.0f - postGrid.topY;
        const float maxScroll = postCount > 0
            ? std::max(0.f, postGrid.cardRect(postCount - 1).bottom() + curScroll + 60.f - vpH_)
            : 0.f;
        overviewScrollY_ = clampf(overviewScrollY_, 0.f, maxScroll);
    }
    layoutAlternateTabs();
    if (!prefersReducedMotion()) {
        auto remCompact = preCompact;
        if (idx < int(remCompact.size())) remCompact.erase(remCompact.begin() + idx);
        bar_.beginDropReflow(std::move(remCompact));
        if (stripHeight_ > 0) {
            auto remSep = preSeparate;
            if (idx < int(remSep.size())) remSep.erase(remSep.begin() + idx);
            separateStrip_.beginDropReflow(std::move(remSep));
        }
        if (railWidth_ > 0) {
            auto remVert = preVertical;
            if (idx < int(remVert.size())) remVert.erase(remVert.begin() + idx);
            verticalRail_.beginDropReflow(std::move(remVert));
        }
        requestImmediateFrame();
    }
    if (removed.tab) removed.tab->stopFinding();
    closeOrKeepDownloading(removed);
}

bool SafariumApp::reopenProfileClosedEntry(const std::shared_ptr<BrowserProfile>& profile,
                                           int entryIndex,
                                           int subTabIndex,
                                           SafariumApp* preferredTarget) {
    if (!profile || entryIndex < 0) return false;
    if (preferredTarget && (preferredTarget->privateMode_ || preferredTarget->profile_ != profile)) return false;

    auto isBrowser = [](const SafariumApp* w) {
        return w && !w->privateMode_ && w->auxiliaryWindow_ == AuxiliaryWindow::None;
    };
    auto findOpenTarget = [&]() -> SafariumApp* {
        if (isBrowser(preferredTarget)) return preferredTarget;
        if (isBrowser(profile->activeBrowserWindow)) return profile->activeBrowserWindow;
        for (auto* w : profile->browserWindows) {
            if (isBrowser(w)) return w;
        }
        return nullptr;
    };

    auto* owner = findOpenTarget();
    auto& entries = owner ? owner->activeClosedEntries() : profile->recentlyClosedEntries;
    if (entryIndex >= int(entries.size())) return false;
    auto syncAll = [&]() {
        // The caller can own the Start Page before it has a native window.
        if (preferredTarget && preferredTarget->profile_ == profile) {
            preferredTarget->broadcastRecentlyClosedChanged();
        } else if (auto* target = findOpenTarget()) {
            target->broadcastRecentlyClosedChanged();
        } else if (profile->nativeLifecycle) {
            lg::refreshApplicationMenuBar();
        }
    };

    // Keep the tab, its navigation history and its live browser slot aligned.
    auto insertTab = [](SafariumApp& target, int at, ClosedTab&& tab) {
        tab.pageIndicator = {};
        if (!tab.favicon && !isShellNativeAddress(tab.address))
            tab.favicon = target.makeDomainArtwork(extractDomain(tab.address));
        target.histories_.insert(target.histories_.begin() + at,
            TabHistory{{tab.address}, 0, std::move(tab.backUrls), std::move(tab.forwardUrls)});
        target.webTabs_.emplace(target.webTabs_.begin() + at);
        target.bar_.tabs.insert(target.bar_.tabs.begin() + at, std::move(tab));
        target.hydrateThumbnailFromCache(at);
    };

    auto openWindow = [&](std::span<const ClosedTab> tabs, int selected) {
        auto child = std::make_shared<SafariumApp>(false, profile, owner ? owner->activeProfileId_ : ProfileStore::kPersonalId);
        child->bar_.tabs.clear();
        child->histories_.clear();
        child->webTabs_.clear();
        // Keep the saved pages intact until the native host accepts the window.
        for (const auto& tab : tabs) insertTab(*child, int(child->bar_.tabs.size()), ClosedTab(tab));
        child->syncWebTabsSize();
        child->primaryWindow_ = !owner;
        child->selectTab(std::clamp(selected, 0, int(tabs.size()) - 1));
        child->syncRecentlyClosedFromProfile();
        return openApplicationWindow(child);
    };

    auto openSingleTab = [&](ClosedTab tab) {
        auto* target = findOpenTarget();
        if (!target) return profile->nativeLifecycle && openWindow({&tab, 1}, 0);
        target->syncHistoriesSize();
        target->syncWebTabsSize();
        const int pins = int(std::count_if(target->bar_.tabs.begin(), target->bar_.tabs.end(),
                                           [](const auto& t) { return t.pinned; }));
        const int at = tab.pinned ? std::clamp(tab.index, 0, pins)
                                  : std::clamp(tab.index, pins, int(target->bar_.tabs.size()));
        insertTab(*target, at, std::move(tab));
        target->selectTab(at);
        if (profile->nativeLifecycle) target->activateWindow();
        return true;
    };

    auto consumeEntry = [&] {
        entries.erase(entries.begin() + entryIndex);
        syncAll();
        return true;
    };
    auto& entry = entries[entryIndex];
    if (entry.tabs.empty()) return false;
    if (subTabIndex >= 0) {
        if (subTabIndex >= int(entry.tabs.size()) || !openSingleTab(entry.tabs[subTabIndex])) return false;
        entry.tabs.erase(entry.tabs.begin() + subTabIndex);
        if (entry.tabs.empty()) return consumeEntry();
        if (subTabIndex < entry.selectedIdx) --entry.selectedIdx;
        entry.selectedIdx = std::clamp(entry.selectedIdx, 0, int(entry.tabs.size()) - 1);
        if (entry.kind == RecentlyClosedEntry::Kind::Window && entry.tabs.size() == 1)
            entry.kind = RecentlyClosedEntry::Kind::Tab;
        syncAll();
        return true;
    }

    if (entry.kind == RecentlyClosedEntry::Kind::Tab) {
        return openSingleTab(entry.tabs.front()) && consumeEntry();
    }

    if (entry.kind == RecentlyClosedEntry::Kind::TabGroup) {
        std::vector<TabGroupTab> groupTabs;
        groupTabs.reserve(entry.tabs.size());
        for (const auto& t : entry.tabs) {
            groupTabs.push_back(TabGroupTab{t.title, t.address, t.pinned, t.backUrls, t.forwardUrls});
        }
        const int sel = std::clamp(entry.selectedIdx, 0, int(groupTabs.size()) - 1);
        const std::string name = entry.groupName.empty() ? "Untitled" : entry.groupName;
        auto& groups = owner ? owner->activeTabGroupStore() : profile->tabGroups;
        const int previous = groups.activeIndex();
        const int newIdx = groups.createGroup(name, groupTabs, sel);
        if (newIdx < 0) {
            if (owner) owner->reportTabGroupSaveFailure();
            return false;
        }
        if (SafariumApp* target = findOpenTarget()) {
            if (!target->switchTabGroup(newIdx)) {
                groups.removeGroup(newIdx);
                return false;
            }
            if (profile->nativeLifecycle) target->activateWindow();
            return consumeEntry();
        }
        if (!profile->nativeLifecycle) return consumeEntry();
        auto child = std::make_shared<SafariumApp>(false, profile, owner ? owner->activeProfileId_ : ProfileStore::kPersonalId);
        child->primaryWindow_ = true; // No open browser was available for this group.
        if (!child->loadTabGroup(newIdx)) {
            groups.removeGroup(newIdx);
            return false;
        }
        child->syncRecentlyClosedFromProfile();
        if (openApplicationWindow(child)) return consumeEntry();
        groups.setActiveIndex(previous);
        groups.removeGroup(newIdx);
        return false;
    }

    if (profile->nativeLifecycle) return openWindow(entry.tabs, entry.selectedIdx) && consumeEntry();
    if (SafariumApp* target = findOpenTarget()) {
        target->syncHistoriesSize();
        target->syncWebTabsSize();
        const bool replaceSingleBlank = (target->bar_.tabs.size() == 1 && target->bar_.tabs[0].address.empty());
        if (replaceSingleBlank) {
            target->bar_.tabs.clear();
            target->histories_.clear();
            target->webTabs_.clear();
        }
        const int base = int(target->bar_.tabs.size());
        for (auto& tab : entry.tabs) insertTab(*target, int(target->bar_.tabs.size()), std::move(tab));
        const int sel = base + std::clamp(entry.selectedIdx, 0, int(entry.tabs.size()) - 1);
        target->selectTab(sel);
        return consumeEntry();
    }
    return false;
}

bool SafariumApp::reopenLastClosedTab() { return reopenClosedTab(0); }

bool SafariumApp::reopenClosedTab(int index) {
    if (privateMode_) return false;
    return reopenProfileClosedEntry(profile_, index, -1, this);
}

int SafariumApp::duplicateTab(int idx) {
    if (idx < 0 || idx >= (int)bar_.tabs.size()) return -1;
    syncHistoriesSize();
    syncWebTabsSize();
    const auto tab = bar_.tabs[idx];
    auto [backUrls, forwardUrls] = persistedTabHistory(idx);
    lg::Image seedThumb;
    if (idx < int(webTabs_.size())) {
        if (webTabs_[idx].frame && isMeaningfulThumbnailFrame(webTabs_[idx].frame))
            seedThumb = downscaleThumbnail(webTabs_[idx].frame, 560);
        else
            seedThumb = webTabs_[idx].thumbnail;
    }
    bar_.tabs.push_back({tab.title, tab.address, tab.favicon});
    syncWebTabsSize();
    syncHistoriesSize();
    int at = int(bar_.tabs.size()) - 1;
    histories_[at] = TabHistory{{tab.address}, 0, std::move(backUrls), std::move(forwardUrls)};
    if (seedThumb) webTabs_[at].thumbnail = std::move(seedThumb);
    else hydrateThumbnailFromCache(at);
    selectTab(at);
    return at;
}

bool SafariumApp::moveTabToGroup(int tabIdx, int targetGroupIdx) {
    if (privateMode_ || tabIdx < 0 || tabIdx >= (int)bar_.tabs.size()) return false;
    const auto& moving = bar_.tabs[tabIdx];
    HistoryPreviewKeys previews;
    auto [backUrls, forwardUrls] = persistedTabHistory(tabIdx, &previews);
    TabGroupTab tab{moving.title, moving.address, moving.pinned,
                    std::move(backUrls), std::move(forwardUrls), std::move(previews)};
    if (!addTabsToGroup(targetGroupIdx, {&tab, 1}, false)) return false;

    if (bar_.tabs.size() == 1) bar_.tabs.push_back({"Start Page", {}});
    removeTab(tabIdx, false);
    saveSession();
    return true;
}

void SafariumApp::copyActiveUrl() {
    if (bar_.selected >= 0 && bar_.selected < (int)bar_.tabs.size()) {
        std::string u = bar_.tabs[bar_.selected].address;
        if (!u.empty()) {
            lastSharedUrl_ = u;
            setClipboardText(u);
        }
    }
}

void SafariumApp::openShareMenu() {
    if (tabOverviewOpen_) return;
    if (bar_.selected < 0 || bar_.selected >= (int)bar_.tabs.size()) return;
    const auto& url = bar_.tabs[bar_.selected].address;
    if (url.empty()) return;
    if (lg::queryShareCapabilities().supported) {
        Rect anchor{mouse_.x - 18, mouse_.y - 18, 36, 36};
        for (float x = 0; x < vpW_; x += 2) {
            if (bar_.customizableItemAt({x,Metrics::kToolbarHeight*.5f}) == ToolbarItem::share) {
                anchor = {x,8,36,36};
                break;
            }
        }
        if (showSharePicker({{{ShareItemKind::URL,url,{}}},anchor,SharePreferredEdge::MaxY})) return;
    }
    bool hasUrl = !url.empty();
    bool web = bar_.tabs[bar_.selected].isWebPage();
    std::vector<ContextMenu::Item> items;
    items.push_back({"Copy URL", 301, hasUrl, {}, "lg:link"});
    items.push_back({"Copy Title & URL", 302, hasUrl, {}, "lg:doc.on.doc"});
    items.push_back({});
    items.push_back({"Add to Reading List", 303, web, {}, "lg:eyeglasses"});
    items.push_back({"Add Bookmark", 304, web, {}, "lg:book"});
    items.push_back({"Save Page as PDF…", 305, hasUrl, {}, "lg:printer"});
    shareMenu_.style.showsImages = true;
    shareMenu_.style.showsStateColumn = false;
    for (auto& item : items) if (!item.isSeparator()) item.symbolSize = 15;
    const float shareW = measureContextMenuWidth(shareMenu_, items, rendererRef_);
    shareMenu_.open({std::max(12.0f, vpW_ - shareW - 12.0f), Metrics::kToolbarHeight + 6.0f}, std::move(items), vpW_, vpH_, true, shareW);
}

void SafariumApp::triggerShareMenuAction(int actionId) {
    shareMenu_.close();
    if (bar_.selected < 0 || bar_.selected >= (int)bar_.tabs.size()) return;
    const auto& t = bar_.tabs[bar_.selected];
    switch (actionId) {
    case 301:
        copyActiveUrl();
        break;
    case 302:
        if (!t.address.empty()) {
            lastSharedUrl_ = t.title + " — " + t.address;
            setClipboardText(lastSharedUrl_);
        }
        break;
    case 303:
        if (!t.address.empty()) addToReadingList(t.title, t.address);
        break;
    case 304:
        bookmarkCurrentPage();
        break;
    case 305:
        saveActivePageAsPdf();
        break;
    default:
        break;
    }
}

void SafariumApp::findNext(bool forward) {
    if (!findBarOpen_) {
        setFindBarOpen(true);
        return;
    }
    syncWebTabsSize();
    if (!findBarEdit_.text.empty() &&
        bar_.selected >= 0 && bar_.selected < (int)webTabs_.size() && webTabs_[bar_.selected].tab) {
        webTabs_[bar_.selected].tab->find(findBarEdit_.text, forward, false, true);
    }
}

void SafariumApp::resetReaderState(int idx) {
    if (idx < 0 || idx >= int(webTabs_.size())) return;
    auto& slot = webTabs_[idx];
    if (slot.reader) {
        slot.reader->close(true);
        slot.reader.reset();
    }
    slot.readerMode = false;
    slot.readerAvailable = false;
    slot.readerCheckInFlight = false;
    slot.readerRechecked = false;
    slot.readerRecheckAt = 0.0;
    ++slot.readerCheckRequest;
    if (idx < int(bar_.tabs.size())) bar_.tabs[idx].readerActive = false;
    if (idx == bar_.selected) {
        bar_.cancelPagePress();
        bar_.clearReaderAvailableHint();
    }
}

std::string SafariumApp::effectiveReaderTheme() const {
    return readerTheme_.empty() ? std::string(darkMode_ ? "black" : "white") : readerTheme_;
}

Vec4 SafariumApp::readerSurround() const {
    const auto theme = effectiveReaderTheme();
    if (theme == "black") return Vec4::hex(0x08080a);
    if (theme == "gray") return Vec4::hex(0x3a3a3d);
    if (theme == "sepia") return Vec4::hex(0xece1cb);
    return Vec4::hex(0xe6e6e6);
}

void SafariumApp::setReaderTheme(const std::string& theme) {
    if (theme != "white" && theme != "sepia" && theme != "gray" && theme != "black") return;
    readerTheme_ = theme;
    syncWebTabsSize();
    for (auto& slot : webTabs_)
        if (slot.reader) slot.reader->update(readerSetThemeScript(readerTheme_));
    wakeDisplay();
}

void SafariumApp::setReaderFont(const std::string& font) {
    if (font.empty()) return;
    readerFont_ = font;
    syncWebTabsSize();
    for (auto& slot : webTabs_)
        if (slot.reader) slot.reader->update(readerSetFontScript(readerFont_));
    wakeDisplay();
}

bool SafariumApp::readerDocumentEligible(int idx) const {
    if (idx < 0 || idx >= int(webTabs_.size()) || idx >= int(bar_.tabs.size())) return false;
    const auto& slot = webTabs_[idx];
    const auto& address = bar_.tabs[idx].address;
    return slot.tab && slot.readerDocumentLoaded && !slot.isLoading && !slot.failure.error() &&
           readerEligibleUrl(address) && readerDocumentUrlKey(address) == readerDocumentUrlKey(slot.url);
}

void SafariumApp::refreshReaderAvailability(int idx, bool allowAutoEnter) {
    syncWebTabsSize();
    if (idx < 0 || idx >= int(webTabs_.size()) || idx >= int(bar_.tabs.size())) return;
    auto& slot = webTabs_[idx];
    if (!readerDocumentEligible(idx) || slot.reader || slot.readerCheckInFlight) return;
    slot.readerCheckInFlight = true;
    const uint64_t sid = slot.slotId;
    const uint64_t request = ++slot.readerCheckRequest;
    Json params;
    params["expression"] = readerAvailabilityScript();
    params["returnByValue"] = true;
    slot.tab->requestPageInfo("Runtime.evaluate", params, [this, sid, request, allowAutoEnter](Json response) {
        const int index = findTabIndexBySlotId(sid);
        if (index < 0 || index >= int(webTabs_.size()) || index >= int(bar_.tabs.size())) return;
        auto& current = webTabs_[index];
        // Document changes invalidate the request. Fragment changes keep the same article.
        if (request != current.readerCheckRequest) return;
        current.readerCheckInFlight = false;
        if (!readerDocumentEligible(index) || current.reader) return;
        const bool available = !response.has("exceptionDetails") &&
                               response.get("result").get("value").asBool(false);
        const bool prev = current.readerAvailable;
        current.readerAvailable = available || current.readerMode;
        if (available) {
            current.readerRecheckAt = 0.0;
            bool entered = false;
            if (allowAutoEnter && !current.readerMode && index == bar_.selected) {
                const std::string host = extractDomain(bar_.tabs[index].address);
                if (!host.empty() && settingsStore_.siteSettingsForHost(host).readerAuto) {
                    entered = toggleReaderMode();
                }
            }
            if (!entered && !prev && !current.readerMode && index == bar_.selected) {
                bar_.showReaderAvailableHint(index);
            }
        } else if (!current.readerMode && !current.isLoading && !current.readerRechecked) {
            current.readerRechecked = true;
            current.readerRecheckAt = notificationTime() + 0.45;
        }
        if (prev != current.readerAvailable) wakeDisplay();
    });
}

bool SafariumApp::toggleReaderMode() {
    syncWebTabsSize();
    if (!isReaderModeAvailable()) return false;
    auto& slot = webTabs_[bar_.selected];
    bar_.clearReaderAvailableHint();
    const bool entering = !slot.readerMode;
    if (entering) {
        // The isolated world rechecks the live DOM before the toolbar can show Reader.
        slot.readerRecheckAt = 0.0;
        slot.reader = std::make_shared<ReaderSession>(*slot.tab,
            std::shared_ptr<AIProviderStore>(profile_, &profile_->aiProviders));
        slot.reader->open(slot.url, readerEnterScript(readerFontScript(), darkMode_, prefersReducedMotion(),
                                                      readerTheme_, readerFont_));
    } else {
        bar_.tabs[bar_.selected].readerActive = slot.readerMode = false;
        slot.reader->close(prefersReducedMotion());
        slot.reader.reset();
    }
    wakeDisplay();
    return entering;
}

bool SafariumApp::isReaderModeActive() const {
    const int i = bar_.selected;
    return i >= 0 && i < int(webTabs_.size()) && i < int(bar_.tabs.size()) &&
           bar_.tabs[i].isWebPage() && webTabs_[i].readerMode && webTabs_[i].reader;
}

bool SafariumApp::isReaderModeAvailable() const {
    if (isReaderModeActive()) return true;
    if (!readerDocumentEligible(bar_.selected)) return false;
    const auto& slot = webTabs_[bar_.selected];
    return slot.readerAvailable && !slot.readerCheckInFlight && !slot.reader && slot.pickerHost.empty();
}

int SafariumApp::contentBlockerHitsForHost(const std::string& host) const {
    return privacyEngine_.blockedCountForHost(host);
}

void SafariumApp::finishDistractionControl(bool commit) {
    finishDistractionControlForTab(bar_.selected,commit);
}

void SafariumApp::finishDistractionControlForTab(int index, bool commit) {
    if (index < 0 || index >= int(webTabs_.size())) return;
    auto& slot = webTabs_[index];
    if (slot.pickerHost.empty()) return;
    if (commit && !privateMode_ && slot.pickerHost == extractDomain(slot.url)) {
        for (const auto& selector : slot.pendingSelectors) activeDistractionStore().addSelector(slot.pickerHost, selector);
    }
    slot.pickerHost.clear();
    slot.pendingSelectors.clear();
    if (slot.tab) slot.tab->executeJavaScript(distraction::exitPickerScript(commit ? "true" : "false"));
    if (index == bar_.selected) syncDistractionControls();
}

void SafariumApp::syncDistractionControls() {
    if (bar_.selected < 0 || bar_.selected >= int(webTabs_.size()) || bar_.selected >= int(bar_.tabs.size())) {
        bar_.setDistractionControlMode(false);
        bar_.setHiddenDistractingItemsCount(0);
        syncTranslateControls();
        return;
    }
    const auto& slot = webTabs_[bar_.selected];
    const auto& tab = bar_.tabs[bar_.selected];
    const bool picking = slot.tab && !slot.pickerHost.empty() && tab.isWebPage();
    bar_.setDistractionControlMode(picking,slot.pendingSelectors.size());
    bar_.setHiddenDistractingItemsCount(tab.isWebPage() ? activeDistractionStore().hiddenCountForHost(extractDomain(tab.address)) : 0);
    syncTranslateControls();
}

void SafariumApp::syncTranslateControls() {
    if (bar_.selected < 0 || bar_.selected >= int(webTabs_.size()) || bar_.selected >= int(bar_.tabs.size())) {
        bar_.setTranslateState(false, false, false);
        return;
    }
    const auto& slot = webTabs_[bar_.selected];
    const auto& tab = bar_.tabs[bar_.selected];
    const bool eligible = slot.tab && tab.isWebPage() && !slot.readerMode;
    const bool active = eligible && !slot.translatedTargetLang.empty();
    // A finished load can precede the language probe. Only offer translation
    // after it returns, and always keep View Original reachable.
    const bool available = active || (eligible && slot.translateAvailable &&
        !isPreferredPageLanguage(slot.detectedPageLang, systemPreferredLanguages()));
    bar_.setTranslateState(available, active, active && slot.translateBusy);
}

void SafariumApp::resetTranslateState(int tabIndex) {
    if (tabIndex < 0 || tabIndex >= int(webTabs_.size())) return;
    auto& slot = webTabs_[tabIndex];
    ++slot.translateGeneration;
    slot.translateAvailable = false;
    slot.translateCheckInFlight = false;
    slot.translateBusy = false;
    slot.detectedPageLang.clear();
    slot.translatedTargetLang.clear();
    slot.translateBatchesSent = 0;
    if (tabIndex == bar_.selected) syncTranslateControls();
}

void SafariumApp::refreshTranslateAvailability(int tabIndex) {
    if (tabIndex < 0 || tabIndex >= int(webTabs_.size()) || tabIndex >= int(bar_.tabs.size())) return;
    auto& slot = webTabs_[tabIndex];
    const auto& tab = bar_.tabs[tabIndex];
    if (!slot.tab || !tab.isWebPage() || slot.translateCheckInFlight) return;
    slot.translateCheckInFlight = true;
    const uint64_t sid = slot.slotId;
    const uint64_t gen = slot.translateGeneration;

    Json args = Json::object();
    args["expression"] = Json(std::string(pageTranslateScript()) +
        "\nwindow.__sxTranslate ? window.__sxTranslate.detectLanguage() : {lang:'',hasText:false};");
    args["returnByValue"] = Json(true);
    slot.tab->requestPageInfo("Runtime.evaluate", args, [this, sid, gen](Json resp) {
        const int idx = findTabIndexBySlotId(sid);
        if (idx < 0 || idx >= int(webTabs_.size())) return;
        auto& s = webTabs_[idx];
        if (s.translateGeneration != gen) return;
        s.translateCheckInFlight = false;
        const auto& val = resp.get("result").get("value");
        if (val.isObject()) {
            const std::string detected = normalizeTranslateLanguageCode(val.get("lang").asString());
            if (!detected.empty()) s.detectedPageLang = detected;
            s.translateAvailable = val.get("hasText").asBool(true);
        } else {
            s.translateAvailable = true;
        }
        if (idx == bar_.selected) {
            syncTranslateControls();
            wakeDisplay();
        }
    });
}

void SafariumApp::translateTabToLanguage(uint64_t tabSlotId, const std::string& targetLang) {
    const std::string normTarget = normalizeTranslateLanguageCode(targetLang);
    if (normTarget.empty()) return;
    const int idx = findTabIndexBySlotId(tabSlotId);
    if (idx < 0 || idx >= int(webTabs_.size()) || !webTabs_[idx].tab) return;

    auto& slot = webTabs_[idx];
    const uint64_t gen = ++slot.translateGeneration;
    slot.translateCheckInFlight = false;
    slot.translatedTargetLang = normTarget;
    slot.translateAvailable = true;
    slot.translateBusy = true;
    slot.translateBatchesSent = 0;
    if (idx == bar_.selected) {
        syncTranslateControls();
        wakeDisplay();
    }

    Json args = Json::object();
    args["expression"] = Json(std::string(pageTranslateScript()) +
        "\nwindow.__sxTranslate && window.__sxTranslate.beginTranslation(" +
        Json(normTarget).dump() + ");");
    args["returnByValue"] = Json(true);
    slot.tab->requestPageInfo("Runtime.evaluate", args, [this, tabSlotId, gen](Json) {
        const int curIdx = findTabIndexBySlotId(tabSlotId);
        if (curIdx < 0 || curIdx >= int(webTabs_.size()) || webTabs_[curIdx].translateGeneration != gen) return;
        pumpNextTranslateBatch(tabSlotId, gen);
    });
}

void SafariumApp::pumpNextTranslateBatch(uint64_t tabSlotId, uint64_t generation) {
    const int idx = findTabIndexBySlotId(tabSlotId);
    if (idx < 0 || idx >= int(webTabs_.size()) || !webTabs_[idx].tab) return;
    auto& slot = webTabs_[idx];
    if (slot.translateGeneration != generation || slot.translatedTargetLang.empty()) return;
    constexpr int kMaxBatchesPerPage = 80;
    if (slot.translateBatchesSent >= kMaxBatchesPerPage) {
        slot.translateBusy = false;
        if (idx == bar_.selected) syncTranslateControls();
        return;
    }

    slot.translateBusy = true;
    if (idx == bar_.selected) syncTranslateControls();

    Json args = Json::object();
    args["expression"] = Json("window.__sxTranslate ? window.__sxTranslate.collectBatch(36, 2400) : {batchId:0,strings:[],hasMore:false};");
    args["returnByValue"] = Json(true);
    slot.tab->requestPageInfo("Runtime.evaluate", args, [this, tabSlotId, generation](Json resp) {
        const int curIdx = findTabIndexBySlotId(tabSlotId);
        if (curIdx < 0 || curIdx >= int(webTabs_.size()) || !webTabs_[curIdx].tab) return;
        auto& s = webTabs_[curIdx];
        if (s.translateGeneration != generation || s.translatedTargetLang.empty()) return;

        const auto& val = resp.get("result").get("value");
        const int batchId = val.isObject() ? int(val.get("batchId").asDouble(0)) : 0;
        const bool hasMore = val.isObject() && val.get("hasMore").asBool(false);
        std::vector<std::string> strings;
        if (val.isObject()) {
            const auto& arr = val.get("strings");
            if (arr.isArray()) {
                strings.reserve(arr.aval.size());
                for (const auto& item : arr.aval) {
                    if (item.isString()) strings.push_back(item.sval);
                }
            }
        }
        if (batchId <= 0 || strings.empty()) {
            s.translateBusy = false;
            if (curIdx == bar_.selected) {
                syncTranslateControls();
                wakeDisplay();
            }
            return;
        }

        ++s.translateBatchesSent;
        const std::string srcLang = s.detectedPageLang.empty() ? std::string("auto") : s.detectedPageLang;
        const std::string dstLang = s.translatedTargetLang;
        translator_.translateBatch(srcLang, dstLang, std::move(strings),
            [this, tabSlotId, generation, batchId, hasMore](TranslateBatchResult res) {
                const int doneIdx = findTabIndexBySlotId(tabSlotId);
                if (doneIdx < 0 || doneIdx >= int(webTabs_.size()) || !webTabs_[doneIdx].tab) return;
                auto& d = webTabs_[doneIdx];
                if (d.translateGeneration != generation || d.translatedTargetLang.empty()) return;

                if (!res.ok) {
                    d.translateBusy = false;
                    if (doneIdx == bar_.selected) {
                        syncTranslateControls();
                        wakeDisplay();
                    }
                    return;
                }
                if (d.detectedPageLang.empty() && !res.detectedSourceLang.empty()) {
                    d.detectedPageLang = res.detectedSourceLang;
                }

                Json arr = Json::array();
                for (const auto& tr : res.translations) arr.push(Json(tr));
                d.tab->executeJavaScript("window.__sxTranslate && window.__sxTranslate.applyBatch(" +
                                         std::to_string(batchId) + "," + arr.dump() + ");");
                if (hasMore) {
                    pumpNextTranslateBatch(tabSlotId, generation);
                } else {
                    d.translateBusy = false;
                    if (doneIdx == bar_.selected) {
                        syncTranslateControls();
                        wakeDisplay();
                    }
                }
            });
    });
}

void SafariumApp::restoreOriginalTab(uint64_t tabSlotId) {
    const int idx = findTabIndexBySlotId(tabSlotId);
    if (idx < 0 || idx >= int(webTabs_.size())) return;
    auto& slot = webTabs_[idx];
    ++slot.translateGeneration;
    slot.translateCheckInFlight = false;
    slot.translatedTargetLang.clear();
    slot.translateBusy = false;
    slot.translateBatchesSent = 0;
    if (slot.tab) {
        slot.tab->executeJavaScript("window.__sxTranslate && window.__sxTranslate.restoreOriginal();");
    }
    if (idx == bar_.selected) {
        syncTranslateControls();
        wakeDisplay();
    }
}

void SafariumApp::translateActiveTabTo(const std::string& targetLang) {
    if (bar_.selected < 0 || bar_.selected >= int(webTabs_.size())) return;
    translateTabToLanguage(webTabs_[bar_.selected].slotId, targetLang);
}

void SafariumApp::restoreOriginalActiveTab() {
    if (bar_.selected < 0 || bar_.selected >= int(webTabs_.size())) return;
    restoreOriginalTab(webTabs_[bar_.selected].slotId);
}

std::string SafariumApp::activeTabDetectedLanguage() const {
    if (bar_.selected < 0 || bar_.selected >= int(webTabs_.size())) return {};
    return webTabs_[bar_.selected].detectedPageLang;
}

std::string SafariumApp::activeTabTranslatedLanguage() const {
    if (bar_.selected < 0 || bar_.selected >= int(webTabs_.size())) return {};
    return webTabs_[bar_.selected].translatedTargetLang;
}

bool SafariumApp::activeTabTranslateBusy() const {
    if (bar_.selected < 0 || bar_.selected >= int(webTabs_.size())) return false;
    return webTabs_[bar_.selected].translateBusy;
}

bool SafariumApp::sharesDownloadsWith(const SafariumApp& other) const {
    return this != &other && profile_ == other.profile_ && !privateMode_ && !other.privateMode_ &&
           auxiliaryWindow_ == AuxiliaryWindow::None && other.auxiliaryWindow_ == AuxiliaryWindow::None;
}

SafariumApp* SafariumApp::downloadOwner(uint64_t sourceWindow) {
    if (sourceWindow == windowIdentity_) return this;
    for (auto* window : profile_->browserWindows)
        if (window->windowIdentity_ == sourceWindow && sharesDownloadsWith(*window)) return window;
    return nullptr;
}

void SafariumApp::bindDownloadActions(DownloadPopover::Entry& entry) {
    // Chromium owns pause and cancel. Resolve window-specific actions at
    // click time so a copied row never calls into a closed browser window.
    const auto source = entry.sourceWindow;
    const auto id = entry.id;
    if (!id || !downloadOwner(source)) return;
    entry.onResumeAttempt = [this, source, id, bytes = entry.receivedBytes] {
        auto* owner = downloadOwner(source);
        if (!owner) return;
        auto it = owner->cefDownloadTracks_.find(id);
        if (it == owner->cefDownloadTracks_.end()) return;
        it->second.speedBps = 0.0;
        it->second.lastBytes = bytes;
        it->second.lastSampleTime = notificationTime();
    };
    entry.retry = {};
    if (!entry.url.empty()) {
        entry.retry = [this, source, id, url = entry.url] {
            auto* owner = downloadOwner(source);
            if (!owner) return;
            const int index = owner->bar_.selected;
            if (index >= 0 && index < int(owner->webTabs_.size()) && owner->webTabs_[index].tab)
                owner->webTabs_[index].tab->startDownload(url, {.retryOf = id});
        };
    }
}

void SafariumApp::shareDownload(const DownloadPopover::Entry& entry, uint32_t retryOf) {
    for (auto* window : profile_->browserWindows) {
        if (!sharesDownloadsWith(*window)) continue;
        auto copy = entry;
        window->bindDownloadActions(copy);
        window->bar_.downloads.updateTransfer(std::move(copy), retryOf);
        window->wakeDisplay();
    }
}

void SafariumApp::removeDownload(const DownloadPopover::Entry& entry) {
    if (entry.id) {
        if (auto* owner = downloadOwner(entry.sourceWindow)) {
            auto it = owner->cefDownloadTracks_.find(entry.id);
            if (it != owner->cefDownloadTracks_.end() && !it->second.recorded) {
                // A late progress callback must not reinsert a removed transfer.
                it->second.suppressed = true;
                it->second.sourceSlot = 0;
                finishDownloadDockProgress(entry.id, "", false);
            }
        }
    }
    if (privateMode_ || auxiliaryWindow_ != AuxiliaryWindow::None) return;
    if (!entry.path.empty()) downloadsStore_.removeByPath(entry.path);
    for (auto* window : profile_->browserWindows) {
        if (!sharesDownloadsWith(*window)) continue;
        auto& panel = window->bar_.downloads;
        int row = panel.transferRow(entry.sourceWindow, entry.id);
        if (!entry.id && !entry.path.empty()) {
            for (int i = 0; i < int(panel.entries.size()); ++i) {
                if (!panel.entries[i].id && panel.entries[i].path == entry.path) { row = i; break; }
            }
        }
        if (row < 0) continue;
        panel.eraseRow(row);
        window->wakeDisplay();
    }
}

void SafariumApp::syncDownloadsToUi() {
    bar_.downloads.entries.clear();
    if (privateMode_) return;
    // The disk history only includes finished files. Seed a new window
    // from a live panel to include in-flight, paused and stopped transfers.
    for (auto* window : profile_->browserWindows) {
        if (!sharesDownloadsWith(*window)) continue;
        bar_.downloads.entries = window->bar_.downloads.entries;
        for (auto& entry : bar_.downloads.entries) {
            entry.visualY.reset();
            entry.displayedProgress = -1.f;
            bindDownloadActions(entry);
        }
        return;
    }
    for (const auto& d : downloadsStore_.entries()) {
        bar_.downloads.entries.push_back({d.name, d.detail, d.complete ? 1.0f : 0.0f});
        bar_.downloads.entries.back().path = d.fullPath;
    }
}

void SafariumApp::savedPagesChanged() {
    ++profile_->savedPagesRevision;
    syncStoresToUi();
}

BrowserProfile::ProfileRuntime* SafariumApp::activeRuntime() const {
    if (privateMode_ || !profile_->profiles.isEnabled()) return nullptr;
    return profile_->secondaryProfileRuntime(activeProfileId_);
}

TabThumbnailCache& SafariumApp::activeThumbnailCache() const {
    if (auto* rt = activeRuntime()) return rt->thumbnailCache;
    return profile_->thumbnailCache;
}

HistoryStore& SafariumApp::activeHistoryStore() {
    if (auto* rt = activeRuntime()) return rt->history;
    return profile_->history;
}

const HistoryStore& SafariumApp::activeHistoryStore() const {
    if (auto* rt = activeRuntime()) return rt->history;
    return profile_->history;
}

TabGroupStore& SafariumApp::activeTabGroupStore() const {
    if (auto* rt = activeRuntime()) return rt->tabGroups;
    return profile_->tabGroups;
}

DistractionControlStore& SafariumApp::activeDistractionStore() {
    if (auto* rt = activeRuntime()) return rt->distractionControl;
    return profile_->distractionControl;
}

SuggestionUsageStore& SafariumApp::activeSuggestionUsage() {
    if (auto* rt = activeRuntime()) return rt->suggestionUsage;
    return profile_->suggestionUsage;
}

std::vector<RecentlyClosedEntry>& SafariumApp::activeClosedEntries() {
    if (auto* rt = activeRuntime()) return rt->recentlyClosedEntries;
    return profile_->recentlyClosedEntries;
}

void SafariumApp::syncProfileToolbarBadge() {
    profilesRevision_ = profile_->profiles.revision();
    if (privateMode_ || !profile_->profiles.isEnabled() || profile_->profiles.profiles().size() <= 1) {
        bar_.profileBadge.visible = false;
        bar_.layout(vpW_, vpH_);
        return;
    }
    const auto* prof = profile_->profiles.activeOrDefault(activeProfileId_);
    if (!prof) {
        bar_.profileBadge.visible = false;
        bar_.layout(vpW_, vpH_);
        return;
    }
    activeProfileId_ = prof->id;
    bar_.profileBadge.visible = true;
    bar_.profileBadge.name = prof->name;
    bar_.profileBadge.symbol = prof->symbol;
    bar_.profileBadge.colorHex = prof->colorHex;
    bar_.layout(vpW_, vpH_);
}

void SafariumApp::setActiveProfile(const std::string& profileId) {
    if (privateMode_ || (!profile_->profiles.isEnabled() && profileId != ProfileStore::kPersonalId)) return;
    const auto* target = profile_->profiles.activeOrDefault(profileId);
    if (!target || target->id == activeProfileId_) return;
    // A deleted profile must not be recreated or overwrite Personal.
    if (profile_->profiles.find(activeProfileId_) && !saveCurrentTabGroup()) {
        reportTabGroupSaveFailure();
        return;
    }
    if (startRecentDetail_.active()) closeRecentDetail(false, true);
    if (addressRecentDetail_.active()) closeRecentDetail(true, true);
    activeProfileId_ = target->id;
    requestedReadingPreviews_.clear();
    selectedGroupId_.clear();
    windowDefault_ = {};
    historyOutlineRevision_ = uint64_t(-1);
    syncRecentlyClosedFromProfile();
    dismissPopovers();
    bar_.input(InputEvent::signal(InputEvent::Cancel));
    auto& incomingStore = activeTabGroupStore();
    const int incomingIdx = std::clamp(incomingStore.activeIndex(), 0,
                                       std::max(0, int(incomingStore.groups().size()) - 1));
    // The outgoing frames belonged to the previous profile and were saved above.
    if (!loadTabGroup(incomingIdx, false)) {
        closeWebTabs(false);
        bar_.tabs.clear();
        webTabs_.clear();
        histories_.clear();
        bar_.selected = -1;
        bar_.newTab();
    }
    syncProfileToolbarBadge();
    refreshExtensionButtons();
    syncStoresToUi();
    syncNavState();
    wakeDisplay();
}

bool SafariumApp::deleteProfile(std::string profileId) {
    // Finish writes before the store removes this profile's directory.
    if (auto it = profile_->profileRuntimes.find(profileId); it != profile_->profileRuntimes.end())
        it->second->thumbnailCache.flushDiskWrites();
    if (!profile_->profiles.deleteProfile(profileId)) return false;
    if (activeProfileId_ == profileId) setActiveProfile(profile_->profiles.defaultProfileId());
    for (auto* w : profile_->browserWindows) {
        if (w && w->activeProfileId_ == profileId) w->setActiveProfile(profile_->profiles.defaultProfileId());
    }
    profile_->profileRuntimes.erase(profileId);
    WebEngine::shared().clearProfileData(profileId);
    return true;
}

void SafariumApp::openProfileWindow(const std::string& profileId) {
    auto child = std::make_shared<SafariumApp>(false, profile_, profileId);
    child->openInitialTabs(false);
    openWindow(child, WindowKind::Independent);
}

void SafariumApp::syncStoresToUi() {
    savedPagesRevision_ = profile_->savedPagesRevision;
    const auto& hist = activeHistoryStore().entries();
    frequentSites_.clear();
    const auto& prefs = settingsStore_.data();
    if (!privateMode_ && prefs.showSuggestionsInStartPage && prefs.showFrequentlyVisited)
        frequentSites_ = activeHistoryStore().frequentSites();
    if (!privateMode_) recents_.clear();
    if (!privateMode_ && !hist.empty()) {
        // History is newest first and already unique by URL. Keep the latest
        // page even for an older site, then collect its other visits from the last 24 hours.
        const auto recentCutoff = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count() - 24 * 3600;
        for (const auto& e : hist) {
            if (recents_.size() == 4 && e.lastVisitedUnix < recentCutoff) break;
            if (!e.url.starts_with("https://") && !e.url.starts_with("http://")) continue;
            const auto host = BrowserSettingsStore::normalizeHost(e.url);
            if (host.empty()) continue;
            const auto& hidden = prefs.hiddenRecentTopics;
            if (std::find(hidden.begin(), hidden.end(), host) != hidden.end()) continue;
            auto card = std::find_if(recents_.begin(), recents_.end(),
                [&](const auto& item) { return item.domain == host; });
            const std::string relTime = HistoryStore::formatRelativeTime(e.lastVisitedUnix);
            if (card == recents_.end()) {
                if (recents_.size() == 4) continue;
                recents_.push_back({e.url, host, e.title, relTime});
                card = std::prev(recents_.end());
            } else if (e.lastVisitedUnix < recentCutoff) continue;
            card->pages.push_back({e.title.empty() ? host : e.title, e.url, 0, relTime});
        }
    }
    // A history clear or Hide Topic in another window can retire the detail
    // currently on screen, including its menu and any pending click.
    for (bool panel : {false, true}) {
        auto& detail = panel ? addressRecentDetail_ : startRecentDetail_;
        if (!detail.open) continue;
        if (std::none_of(recents_.begin(), recents_.end(),
                         [&](const auto& visit) { return visit.domain == detail.domain; }))
            closeRecentDetail(panel, true);
        else {
            detail.historyLoaded = false;
            refreshRecentDetailPages(detail);
        }
    }
    // Sync Favorites, Reading List & Bookmarks strictly from BookmarksStore
    touchIconsDirty_ = true;
    favorites_.clear();
    readingList_.clear();
    bookmarks_.clear();
    std::string activeFavFolder = "Favorites";
    if (!privateMode_ && profile_->profiles.isEnabled()) {
        if (const auto* prof = profile_->profiles.activeOrDefault(activeProfileId_);
            prof && !prof->favoritesFolder.empty() && prof->favoritesFolder != "Reading List")
            activeFavFolder = prof->favoritesFolder;
    }
    if (favoritesFolder_ != activeFavFolder) {
        // The same URL can occupy the same index in both folders. Retire
        // gestures and editors from the previous grid before replacing it.
        favoritesFolder_ = std::move(activeFavFolder);
        startFavoriteExits_.clear();
        addressFavoriteExits_.clear();
        tileMotion_.clear();
        addressTileMotion_.clear();
        startPress_ = {};
        addressFavPress_ = {};
        pressedFavorite_ = FavoriteTarget::None;
        favoritesMenu_.close();
        menuIndex_ = -1;
        if (!recentDetailMenuOpen_ && recentPillMenuPages_.empty()) startMenu_.close();
        if (favoriteSheet_.isOpen()) favoriteSheet_.dismiss();
        favoriteDialogPress_ = 0;
    }
    for (const auto& b : bookmarksStore_.all()) {
        std::string dom = extractDomain(b.url);
        if (b.folder == "Reading List") {
            readingList_.push_back({b.title, dom, b.url, b.colorHex, b.description});
        } else {
            bookmarks_.push_back({b.title, dom, b.url, b.addedUnix, b.builtIn, b.colorHex, b.description});
            if (b.inFolder(favoritesFolder_)) {
                std::string t1 = b.title, t2;
                if (t1.size() > 12) {
                    size_t sp = t1.find(' ');
                    if (sp != std::string::npos && sp > 0 && sp + 1 < t1.size()) {
                        t2 = t1.substr(sp + 1);
                        t1 = t1.substr(0, sp);
                    }
                }
                auto initial = [](const std::string& label) {
                    size_t pos = 0;
                    while (pos < label.size() && static_cast<unsigned char>(label[pos]) < 128 &&
                           !std::isalnum(static_cast<unsigned char>(label[pos]))) ++pos;
                    if (pos == label.size()) return std::string{};
                    size_t end = pos + 1;
                    while (end < label.size() && (label[end] & 0xc0) == 0x80) ++end;
                    if (end == pos + 1) return std::string(1, char(std::toupper(static_cast<unsigned char>(label[pos]))));
                    return label.substr(pos, end - pos);
                };
                auto mono = initial(b.title);
                if (mono.empty()) mono = initial(dom);
                if (mono.empty()) mono = "W";
                favorites_.push_back({t1, t2, dom.empty() ? b.url : dom, b.url, b.colorHex, mono, b.description});
            }
        }
    }
    indexBookmarkShelves(bookmarks_, bookmarkTopics_, bookmarkRecent_);
}

void SafariumApp::setSettingsSelectedExtIdx(int idx) {
    const auto& exts = extensionStore_.extensions();
    if (exts.empty()) { settingsSelectedExtIdx_ = 0; settingsSelectedExtID_.clear(); return; }
    settingsSelectedExtIdx_ = std::clamp(idx, 0, (int)exts.size() - 1);
    if (settingsSelectedExtID_ != exts[settingsSelectedExtIdx_].id) extensionDetailScroll_.scrollTo({});
    settingsSelectedExtID_ = exts[settingsSelectedExtIdx_].id;
}

SafariumApp::ExtDetailMetrics SafariumApp::measureExtensionDetailLayout(int extIdx) const {
    ExtDetailMetrics m;
    const auto& exts = extensionStore_.extensions();
    if (exts.empty()) return m;
    int sel = std::clamp(extIdx, 0, (int)exts.size() - 1);
    const std::string& desc = exts[sel].description;
    auto lines = desc.empty() ? std::vector<std::string>{} : wrapTextLines(desc, 44, 3);
    Rect sh = settingsSurfaceRect();
    if (sh.h <= 1.0f) sh = {0.0f, 68.0f, 700.0f, 460.0f};
    float paneTop = sh.y + 114.0f;
    float descStartY = paneTop + 104.0f;
    m.descLines = (int)lines.size();
    m.descBottomY = descStartY + (float)lines.size() * 16.0f;
    m.privRowY = extensionDetailPrivateRowY(desc, paneTop);
    float permTitleY = m.privRowY + 28.0f;
    auto headLines = wrapTextLines(exts[sel].permissionHeadline, 54, 2);
    auto detLines = wrapTextLines(exts[sel].permissionDetail, 56, 2);
    float permY = permTitleY + 15.0f + (float)headLines.size() * 13.0f + (float)detLines.size() * 13.0f;
    m.permBottomY = permY;
    m.openPopupTopY = sh.bottom() - 78.0f;
    return m;
}

bool SafariumApp::openDevToolsForActiveTab(int inspectX, int inspectY) {
    syncWebTabsSize();
    if (bar_.selected < 0 || bar_.selected >= (int)webTabs_.size() || !webTabs_[bar_.selected].tab) {
        return false;
    }
    auto& slot = webTabs_[bar_.selected];
    const auto& settings = settingsStore_.data();
    slot.devToolsDock = settings.devSeparateDevTools ? DevToolsDock::Separate :
        settings.devToolsDockMode == "left" ? DevToolsDock::Left :
        settings.devToolsDockMode == "right" ? DevToolsDock::Right : DevToolsDock::Bottom;
    if (!slot.tab->showDevTools(inspectX, inspectY, slot.devToolsDock)) return false;
    slot.devToolsOpen = true;
    resizeWebTabs();
    syncDevToolsWindows();
    return true;
}

bool SafariumApp::activeDevToolsReady() const {
    return bar_.selected >= 0 && bar_.selected < int(webTabs_.size()) &&
           webTabs_[bar_.selected].tab && webTabs_[bar_.selected].devToolsOpen &&
           webTabs_[bar_.selected].tab->devToolsReady();
}

void SafariumApp::closeDevToolsForActiveTab() {
    if (bar_.selected >= 0 && bar_.selected < int(webTabs_.size()) &&
        webTabs_[bar_.selected].devToolsOpen)
        handleDevToolsAction(webTabs_[bar_.selected].slotId, "close");
}

bool SafariumApp::closeFocusedDevTools() {
    auto closeIn = [](SafariumApp& app) {
        for (auto& slot : app.webTabs_) {
            if (slot.devToolsOpen && slot.tab && slot.tab->devToolsFocused()) {
                app.handleDevToolsAction(slot.slotId, "close");
                return true;
            }
        }
        return false;
    };
    if (closeIn(*this)) return true;
    for (auto* window : profile_->browserWindows)
        if (window != this && closeIn(*window)) return true;
    return false;
}

void SafariumApp::handleDevToolsAction(uint64_t slotId, const std::string& action) {
    const int idx = findTabIndexBySlotId(slotId);
    if (idx < 0 || !webTabs_[idx].tab) return;
    auto& slot = webTabs_[idx];
    if (action == "closed" || action == "close") {
        slot.tab->clearDevToolsOverlay();
        slot.devToolsOpen = false;
        devToolsDividerDragging_ = false;
    } else {
        if (!slot.devToolsOpen) return;
        auto& settings = settingsStore_.data();
        slot.devToolsDock = action == "left" ? DevToolsDock::Left :
                            action == "right" ? DevToolsDock::Right :
                            action == "separate" ? DevToolsDock::Separate : DevToolsDock::Bottom;
        settings.devSeparateDevTools = action == "separate";
        if (!settings.devSeparateDevTools) settings.devToolsDockMode = action;
        settingsStore_.save();
    }
    resizeWebTabs();
    syncDevToolsWindows();
}

void SafariumApp::bookmarkCurrentPage() {
    if (bar_.selected < 0 || bar_.selected >= int(bar_.tabs.size())) return;
    const auto& tab = bar_.tabs[bar_.selected];
    if (!tab.isWebPage()) return;
    const std::string url = tab.address;
    bookmarksStore_.addBookmark(tab.title, url, favoritesFolder_);
    savedPagesChanged();
    if (bar_.selected < int(webTabs_.size()) && webTabs_[bar_.selected].tab) {
        Json params;
        params["expression"] =
            "(function(){var s=['meta[name=\"description\" i]','meta[property=\"og:description\" i]',"
            "'meta[name=\"og:description\" i]','meta[name=\"twitter:description\" i]'];"
            "for(var i=0;i<s.length;i++){var e=document.querySelector(s[i]);"
            "var c=e&&e.getAttribute('content');if(c){c=c.replace(/\\s+/g,' ').trim();if(c)return c.slice(0,260);}}"
            "return '';})()";
        params["returnByValue"] = true;
        webTabs_[bar_.selected].tab->requestPageInfo("Runtime.evaluate", params, [this, url](Json response) {
            if (response.has("exceptionDetails")) return;
            auto desc = response.get("result").get("value").asString();
            if (!desc.empty() && bookmarksStore_.updateDescription(url, desc)) {
                savedPagesChanged();
                wakeDisplay();
            }
        });
    }
}

void SafariumApp::addToReadingList(const std::string& title, const std::string& url) {
    if (!url.starts_with("http://") && !url.starts_with("https://")) return;
    bookmarksStore_.addBookmark(title, url, "Reading List");
    if (!privateMode_ && bar_.selected >= 0 && bar_.selected < int(webTabs_.size())) {
        const auto& slot = webTabs_[bar_.selected];
        if (slot.url == url) {
            const auto& frame = (slot.frame && isMeaningfulThumbnailFrame(slot.frame)) ? slot.frame : slot.thumbnail;
            if (frame && isMeaningfulThumbnailFrame(frame)) activeThumbnailCache().put(url, frame, true);
        }
    }
    requestReadingListPreview(url);
    savedPagesChanged();
}

bool SafariumApp::removeFromReadingList(const std::string& url) {
    bool removed = bookmarksStore_.removeBookmark(url, "Reading List");
    if (removed) savedPagesChanged();
    return removed;
}

int SafariumApp::activeTabGroupIndex() const {
    if (selectedGroupId_.empty()) return 0;
    return std::max(0, activeTabGroupStore().indexForId(selectedGroupId_));
}

const TabGroupRecord& SafariumApp::tabGroupAt(int index) const {
    if (index == 0 && !windowDefault_.tabs.empty()) return windowDefault_;
    return activeTabGroupStore().groups()[index];
}

void SafariumApp::insertRestoredTab(int index, const TabGroupTab& tab) {
    const auto addr = decodeHistoryUrl(tab.url);
    auto art = isShellNativeAddress(addr) ? ToolbarArtwork{} : makeDomainArtwork(extractDomain(addr));
    std::string title = tab.title.empty() ? (addr == "safarium://history" ? "History" : "Start Page") : tab.title;
    bar_.tabs.insert(bar_.tabs.begin() + index, BrowserTab{std::move(title), addr, std::move(art), tab.pinned});
    histories_.insert(histories_.begin() + index, TabHistory{{addr}, 0, tab.backUrls, tab.forwardUrls, tab.previews});
    webTabs_.emplace(webTabs_.begin() + index)->slotId = nextTabSlotId_++;
    hydrateThumbnailFromCache(index);
}

bool SafariumApp::addTabsToGroup(int index, std::span<const TabGroupTab> tabs, bool selectFirstNew) {
    if (privateMode_ || tabs.empty() || index < 0 || index >= int(activeTabGroupStore().groups().size()) ||
        index == activeTabGroupIndex()) return false;
    auto position = [](const auto& existing, const TabGroupTab& tab) {
        if (!tab.pinned) return int(existing.size());
        const auto first = std::find_if_not(existing.begin(), existing.end(), [](const auto& t) { return t.pinned; });
        return int(first - existing.begin());
    };

    // A live named group can have newer pages than the store. Publish the
    // insertion to those windows only after the destination has been saved.
    std::optional<TabGroupRecord> destination;
    std::vector<SafariumApp*> views;
    if (index != 0) {
        for (auto* w : profile_->browserWindows) {
            if (!w || w == this || w->privateMode_ || w->activeProfileId_ != activeProfileId_ ||
                w->activeTabGroupIndex() != index) continue;
            if (!destination) destination = w->captureWindowTabs(false);
            views.push_back(w);
        }
    }
    if (!destination) destination = tabGroupAt(index);
    auto& group = *destination;
    for (const auto& tab : tabs) {
        const int at = position(group.tabs, tab);
        if (selectFirstNew) {
            group.selectedIdx = at;
            selectFirstNew = false;
        } else if (!group.tabs.empty() && at <= group.selectedIdx) {
            ++group.selectedIdx;
        }
        group.tabs.insert(group.tabs.begin() + at, tab);
    }
    if (index == 0 && !primaryWindow_ && profile_->nativeLifecycle) {
        // This window's ungrouped tabs live in the window list, not in
        // group zero of the profile store (which belongs to the primary).
        std::swap(group, windowDefault_);
        if (!saveSecondaryWindowsSession()) {
            std::swap(group, windowDefault_);
            reportTabGroupSaveFailure();
            return false;
        }
    } else if (!activeTabGroupStore().updateGroupTabs(index, std::move(group.tabs), group.selectedIdx)) {
        reportTabGroupSaveFailure();
        return false;
    }
    for (auto* w : views) {
        w->syncWebTabsSize();
        w->syncHistoriesSize();
        w->bar_.clearSelection();
        for (const auto& tab : tabs) {
            const int at = position(w->bar_.tabs, tab);
            if (at <= w->bar_.selected) ++w->bar_.selected;
            w->insertRestoredTab(at, tab);
        }
        w->syncTabLayout();
        w->bar_.layout(w->vpW_, w->vpH_);
        w->layoutAlternateTabs();
        w->requestImmediateFrame();
    }
    return true;
}

void SafariumApp::reportStorageFailure(std::string headline) {
    AlertOptions options;
    options.headline = std::move(headline);
    options.informativeText = "Check available disk space and folder permissions, then try again.";
    options.actions = {{1, "OK", AlertActionRole::Default}};
    storageAlert_.present(std::move(options), [](AlertResult) {});
    wakeDisplay();
}

int SafariumApp::createTabGroup(const std::string& name) {
    if (privateMode_) return -1;
    std::vector<TabGroupTab> init;
    init.push_back({"Start Page", "", false});
    const int index = activeTabGroupStore().createGroup(name, init);
    if (index < 0) reportTabGroupSaveFailure();
    return index;
}

bool SafariumApp::switchTabGroup(int groupIdx) {
    if (groupIdx < 0 || groupIdx >= (int)activeTabGroupStore().groups().size()) return false;
    if (privateMode_ || groupIdx == activeTabGroupIndex()) return false;
    if (!saveSession()) { reportTabGroupSaveFailure(); return false; }
    return loadTabGroup(groupIdx);
}

bool SafariumApp::loadTabGroup(int groupIdx, bool saveOutgoingThumbnails) {
    auto& groupStore = activeTabGroupStore();
    if (privateMode_ || groupIdx < 0 || groupIdx >= int(groupStore.groups().size())) return false;
    if (primaryWindow_ && !groupStore.setActiveIndex(groupIdx)) {
        reportTabGroupSaveFailure();
        return false;
    }
    // Persist current live thumbnails and close current live CEF webTabs cleanly
    syncWebTabsSize();
    for (int i = 0; i < int(webTabs_.size()); ++i) {
        if (saveOutgoingThumbnails && i < int(bar_.tabs.size()) && isThumbnailableTabUrl(bar_.tabs[i].address)) {
            if (webTabs_[i].tab) webTabs_[i].tab->consumeFrame(webTabs_[i].frame);
            updateAndPersistThumbnail(i, true);
        }
        closeOrKeepDownloading(webTabs_[i]);
    }
    webTabs_.clear();
    histories_.clear();
    bar_.tabs.clear();

    const auto& grp = tabGroupAt(groupIdx);
    selectedGroupId_ = groupIdx ? grp.id : "";
    if (grp.tabs.empty()) insertRestoredTab(0, {});
    else for (const auto& tab : grp.tabs) insertRestoredTab(int(bar_.tabs.size()), tab);
    int sel = std::clamp(grp.selectedIdx, 0, (int)bar_.tabs.size() - 1);
    selectTab(sel);
    bar_.layout(vpW_, vpH_);
    return true;
}

bool SafariumApp::deleteTabGroup(int groupIdx) {
    auto& store = activeTabGroupStore();
    if (privateMode_ || groupIdx <= 0 || groupIdx >= int(store.groups().size())) return false;
    // Snapshot live pages before removing the group's ID. Keep every window
    // and Recently Closed untouched if the file cannot be replaced.
    std::vector<SafariumApp*> views;
    if (activeTabGroupIndex() == groupIdx) views.push_back(this);
    for (auto* w : profile_->browserWindows) {
        if (w && w != this && !w->privateMode_ && w->activeProfileId_ == activeProfileId_ &&
            w->activeTabGroupIndex() == groupIdx) views.push_back(w);
    }
    const auto& stored = store.groups()[groupIdx];
    RecentlyClosedEntry entry;
    entry.kind = RecentlyClosedEntry::Kind::TabGroup;
    entry.groupName = stored.name;
    const auto group = views.empty() ? stored : views.front()->captureWindowTabs(true);
    entry.selectedIdx = group.selectedIdx;
    for (int i = 0; i < int(group.tabs.size()); ++i) {
        const auto& tab = group.tabs[i];
        const std::string addr = decodeHistoryUrl(tab.url);
        ToolbarArtwork art = isShellNativeAddress(addr) ? ToolbarArtwork{} : makeDomainArtwork(extractDomain(addr));
        std::string title = tab.title.empty() ? (addr == "safarium://history" ? "History" : "Start Page") : tab.title;
        BrowserTab bt{std::move(title), addr, art, tab.pinned};
        entry.tabs.push_back(ClosedTab{std::move(bt), i, tab.backUrls, tab.forwardUrls});
    }
    if (!store.removeGroup(groupIdx)) {
        reportTabGroupSaveFailure();
        return false;
    }
    for (auto* w : views) w->loadTabGroup(0, false);
    if (!views.empty() && !saveSecondaryWindowsSession())
        checkpoint_.retryAt = notificationTime() + 2.0;
    if (!entry.tabs.empty()) pushRecentlyClosedEntry(std::move(entry));
    return true;
}

bool SafariumApp::activeTabIsHistoryPage() const {
    if (bar_.tabs.empty() || bar_.selected < 0 || bar_.selected >= (int)bar_.tabs.size()) return false;
    return bar_.tabs[bar_.selected].address == "safarium://history";
}

void SafariumApp::openHistoryPage() {
    if (!activeTabIsHistoryPage()) navigateActiveTab("safarium://history", "History");
}

bool SafariumApp::hasActiveWebFrame() const {
    if (bar_.selected < 0 || bar_.selected >= (int)webTabs_.size()) return false;
    return static_cast<bool>(webTabs_[bar_.selected].frame);
}

bool SafariumApp::isActiveWebLoading() const {
    if (activeTabIsStartPage() || activeTabIsHistoryPage()) return false;
    if (bar_.selected < 0 || bar_.selected >= (int)webTabs_.size()) return false;
    return webTabs_[bar_.selected].isLoading;
}

int SafariumApp::activeWebFrameWidth() const {
    if (bar_.selected < 0 || bar_.selected >= (int)webTabs_.size()) return 0;
    return webTabs_[bar_.selected].frame ? webTabs_[bar_.selected].frame.width() : 0;
}

int SafariumApp::activeWebFrameHeight() const {
    if (bar_.selected < 0 || bar_.selected >= (int)webTabs_.size()) return 0;
    return webTabs_[bar_.selected].frame ? webTabs_[bar_.selected].frame.height() : 0;
}

float SafariumApp::activeWebFrameStdDev() const {
    if (bar_.selected < 0 || bar_.selected >= (int)webTabs_.size() || !webTabs_[bar_.selected].tab) return 0.0f;
    return webTabs_[bar_.selected].tab->framePixelStdDev();
}

bool SafariumApp::sampleActiveWebHeadingContrast(float& meanLum, float& maxLum, float& minLum) const {
    if (bar_.selected < 0 || bar_.selected >= (int)webTabs_.size() || !webTabs_[bar_.selected].tab) return false;
    return webTabs_[bar_.selected].tab->sampleHeadingBandContrast(meanLum, maxLum, minLum);
}

const InstalledExtension* SafariumApp::toolbarExtensionForSlot(int slot) const {
    const auto& exts = extensionStore_.extensions();
    if (slot < 0 || slot >= int(toolbarExtIDs_.size())) return nullptr;
    for (const auto& e : exts)
        if (e.id == toolbarExtIDs_[slot] && e.enabled && (!privateMode_ || e.allowInPrivate)) return &e;
    return nullptr;
}

std::string SafariumApp::activeExtensionPopupName() const {
    const auto* ext = toolbarExtensionForSlot(activeExtensionPopoverIdx_);
    return ext ? ext->name : "";
}

void SafariumApp::executeActiveTabJs(const std::string& js) {
    if (bar_.selected >= 0 && bar_.selected < (int)webTabs_.size() && webTabs_[bar_.selected].tab) {
        webTabs_[bar_.selected].tab->executeJavaScript(js);
    }
}

void SafariumApp::startDownloadOnActiveTab(const std::string& url) {
    if (bar_.selected >= 0 && bar_.selected < (int)webTabs_.size() && webTabs_[bar_.selected].tab) {
        webTabs_[bar_.selected].tab->startDownload(url);
    }
}

std::vector<std::string> SafariumApp::settingsWebsiteHosts() const {
    std::vector<std::string> hosts;
    auto addUnique = [&](const std::string& h) {
        if (h.empty()) return;
        for (const auto& existing : hosts) {
            if (existing == h) return;
        }
        hosts.push_back(h);
    };
    if (auxiliaryWindow_ == AuxiliaryWindow::Settings)
        for (const auto& host : profile_->settingsOpenHosts) addUnique(host);
    for (const auto& t : bar_.tabs) {
        if (!t.address.empty() && t.address.rfind("safarium://", 0) != 0) {
            addUnique(BrowserSettingsStore::normalizeHost(t.address));
        }
    }
    for (const auto& [h, ps] : settingsStore_.data().perSite) {
        (void)ps;
        addUnique(h);
    }
    return hosts;
}

#ifdef __APPLE__
bool SafariumApp::showNativeExtensionPanel(const InstalledExtension& ext, Rect cell) {
    // The Swift controller owns key focus, hit testing and dismissal.
    if (!profile_->nativeLifecycle || !WebEngine::shared().isAvailable()) return false;
    auto window = ensureOwnTabWindowHandle();
    auto* slot = bar_.selected >= 0 && bar_.selected < int(webTabs_.size()) &&
        !activeTabIsStartPage() && !activeTabIsHistoryPage() ? &webTabs_[bar_.selected] : nullptr;
    if (slot && slot->tab)
        extensions::setTab(slot->tab->browserIdentifier(), slot->url, slot->pageTitle, privateMode_,
                           slot->isLoading, slot->frame);
    else extensions::setTab(0, {}, {}, privateMode_, false, {});
    return extensions::showPanel(this, window, cell.x, cell.y, cell.w, cell.h, ext.id, darkMode_, privateMode_,
                              slot ? slot->tab.get() : nullptr, [this, id = ext.id] {
            for (const auto& item : extensionStore_.extensions())
                if (item.id == id) { confirmExtensionAction(item, false); break; }
        });
}
#endif

void SafariumApp::setExtensionPopoverIdx(int idx) {
    closeExtensionRequested_ = false;
    if (idx >= 0) {
        dismissPopovers();
        bar_.input(InputEvent::signal(InputEvent::PointerLeave));
        const auto* ext = toolbarExtensionForSlot(idx);
        if (!ext || !ext->enabled || (privateMode_ && !ext->allowInPrivate)) return;
#ifdef __APPLE__
        if (showNativeExtensionPanel(*ext, bar_.extensions.cell(idx))) return;
#endif
        activeExtensionPopoverIdx_ = idx;
        closingExtensionPopover_.reset();
        extensionPopoverAnim_.target = 1.0f;
        if (ext && !ext->popupPath.empty() && std::filesystem::exists(ext->popupPath) &&
            WebEngine::shared().isAvailable()) {
            std::string relPopup = ext->popupPath;
            if (!ext->path.empty() && relPopup.rfind(ext->path, 0) == 0) {
                relPopup = relPopup.substr(ext->path.size());
                std::replace(relPopup.begin(), relPopup.end(), '\\', '/');
                while (!relPopup.empty() && relPopup.front() == '/') relPopup.erase(relPopup.begin());
            }
            std::string popupUrl = (!ext->id.empty() && !relPopup.empty())
                                       ? ("chrome-extension://" + ext->id + "/" + relPopup)
                                       : ([](const std::string& p) {
                                             std::string norm = p;
                                             for (char& ch : norm) if (ch == '\\') ch = '/';
                                             std::string enc;
                                             for (unsigned char c : norm) {
                                                 if (c == ' ') enc += "%20";
                                                 else if (c == '#') enc += "%23";
                                                 else if (c == '%') enc += "%25";
                                                 else enc.push_back(static_cast<char>(c));
                                             }
                                             if (!enc.empty() && enc[0] != '/') return std::string("file:///") + enc;
                                             return std::string("file://") + enc;
                                         })(ext->popupPath);

            if (extensionPopupUrl_ != popupUrl || !extensionPopupTab_) {
                extensionPopupTab_.reset();
                extensionPopupFrame_ = {};
                extensionPopupUrl_ = popupUrl;
                extensionPopupLoading_ = true;

                WebTabCallbacks cbs;
                cbs.displayWindow = [this] { return tabWindowHandle_; };
                cbs.privateMode = privateMode_;
    cbs.profileId = privateMode_ ? std::string() : activeProfileId_;
                cbs.initialDarkMode = darkMode_;
                popupWidth_ = 380;
                popupHeight_ = 520;
#ifdef __APPLE__
                if (!privateMode_) SafariumExtensionPopupSize(ext->id.c_str(), &popupWidth_, &popupHeight_, false);
#endif
                popupWidth_ = std::min(popupWidth_, std::max(240, int(vpW_) - 40));
                popupHeight_ = std::min(popupHeight_, std::max(120, int(vpH_) - 128));
                auto context = std::make_shared<ExtensionPopupContext>();
                context->id = ext->id;
                context->width = int(vpW_);
                context->height = int(vpH_);
                context->url = "about:blank";
                const auto index = bar_.selected;
                auto* slot = index >= 0 && index < int(webTabs_.size()) ? &webTabs_[index] : nullptr;
                auto sid = slot ? slot->slotId : 0;
                if (slot && slot->tab && !activeTabIsStartPage() && !activeTabIsHistoryPage()) {
                    context->url = slot->url.empty() ? bar_.tabs[index].address : slot->url;
                    context->title = slot->pageTitle.empty() ? bar_.tabs[index].title : slot->pageTitle;
                    context->loading = slot->isLoading;
                    context->tabID = slot->tab->browserIdentifier();
#ifdef __APPLE__
                    extensions::setTab(context->tabID, context->url, context->title, privateMode_, context->loading, slot->frame);
                    context->tabID = extensions::resolvedTabID();
#endif
                }
                context->reload = [this, sid] {
                    int i = findTabIndexBySlotId(sid);
                    if (i >= 0 && webTabs_[i].tab) webTabs_[i].tab->reload();
                };
                context->close = [this] { closeExtensionRequested_ = true; };
                context->resize = [this, id = ext->id](int w, int h) {
                    if (!extensionPopupTab_) return;
                    w = std::clamp(w, 240, std::max(240, std::min(600, int(vpW_)-40)));
                    h = std::clamp(h, 120, std::max(120, std::min(600, int(vpH_)-128)));
                    if (w == popupWidth_ && h == popupHeight_) return;
                    popupWidth_ = w;
                    popupHeight_ = h;
#ifdef __APPLE__
                    if (!privateMode_) SafariumExtensionPopupSize(id.c_str(), &w, &h, true);
#endif
                    extensionPopupTab_->resize(w, h, 2.f);
                };
                cbs.extensionPopup = std::move(context);
                cbs.onFrameReady = [this] { wakeDisplay(); };
                cbs.onOpenNewTab = [this, sid](const std::string& url, OpenDisposition where) {
                    std::lock_guard<std::mutex> lock(pendingNewTabMu_);
                    pendingNewTabUrls_.push_back({sid, url, where});
                    closeExtensionRequested_ = true;
                };
                cbs.onLoadingStateChange = [this](bool isLoading, bool, bool) {
                    extensionPopupLoading_ = isLoading;
                };
                cbs.onLoadEnd = [this, sid, id = ext->id](int) {
                    extensionPopupLoading_ = false;
#ifdef __APPLE__
                    int i = findTabIndexBySlotId(sid);
                    if (!privateMode_ && extensionPopupTab_ && i >= 0 && i == bar_.selected)
                        extensions::deliverDescribedPage(webTabs_[i].tab.get(), extensionPopupTab_->browserIdentifier(), id);
#endif
                };
                extensionPopupTab_ = WebEngine::shared().createTab(popupUrl, popupWidth_, popupHeight_, 2.0f, std::move(cbs));
            }
        } else {
            extensionPopupTab_.reset();
            extensionPopupFrame_ = {};
            extensionPopupUrl_.clear();
            extensionPopupLoading_ = false;
            popupWidth_ = 320;
            popupHeight_ = 100;
        }
    } else {
#ifdef __APPLE__
        extensions::closePanel(this);
#endif
        if (activeExtensionPopoverIdx_ < 0) return;
        const auto box = extensionPopoverBoxRect();
        const auto* extension = toolbarExtensionForSlot(activeExtensionPopoverIdx_);
        closingExtensionPopover_ = ExtensionPopoverSnapshot{box, {extensionPopoverAnchorX(), box.y - 4.f},
            extension ? extension->name : "Extension", extension && !extension->version.empty() ? "v" + extension->version : ""};
        if (extensionPopupTab_) extensionPopupTab_->consumeFrame(extensionPopupFrame_);
        activeExtensionPopoverIdx_ = -1;
        extensionPopoverAnim_.target = 0.0f;
        extensionPopupTab_.reset();
        extensionPopupUrl_.clear();
        extensionPopupLoading_ = false;
    }
}

namespace {
const char* settingsPaneTitle(int pane) {
    const char* titles[] = {"General","Search","Privacy","Websites","Extensions","Advanced","Tabs","Security","AutoFill","Developer","AI","Profiles"};
    return titles[std::clamp(pane, 0, 11)];
}
}

float SafariumApp::settingsPaneHeightFor(int pane) const {
    switch (std::clamp(pane, 0, 11)) {
    case 0: return 542.f + 96.f;
    case 1: return 318.f + 96.f;
    case 2: return 414.f + 96.f;
    case 3: return 456.f + 96.f;
    case 4: return 520.f + 96.f;
    case 5: return 492.f + 96.f;
    case 6: return tabsSettingsContentHeight() + 96.f;
    case 7: return 256.f + 96.f;
    case 8: return 206.f + 96.f;
    case 9: return 238.f + 96.f;
    case 10: return aiSettingsPane_.preferredContentHeight(*profile_->aiGate) + 96.f;
    case 11: return profilesSettingsPane_.preferredContentHeight(profile_->profiles) + 96.f;
    default: return 542.f + 96.f;
    }
}

void SafariumApp::setSettingsTab(int tab) {
    if (settingsTab_ != tab) {
        settingsUI_.extDetails.reset();
        settingsHomepage_.blur();
        settingsUI_.setHomepageBtn.blur();
        settingsUI_.setDefaultBtn.blur();
        settingsUI_.helpAlert.dismiss();
        for (auto* popup : {&settingsStartupPopup_, &settingsNewWinPopup_, &settingsNewTabPopup_,
                            &settingsDownloadsPopup_, &settingsSearchPopup_, &settingsPrivateSearchPopup_, &settingsUI_.suggestionLayoutPopup,
                            &settingsUI_.removeHistoryPopup, &settingsUI_.removeDownloadsPopup,
                            &settingsUI_.appIconPopup, &settingsUI_.appNamePopup,
                            &settingsUI_.styleSheetPopup, &settingsUI_.defaultEncodingPopup,
                            &protectionLevel_, &minFont_, &trackingScope_, &openPagesPopup_, &autoClosePopup_})
            popup->blur();
    }
    if (settingsTab_ == 3 && tab != 3) {
        settingsWebsiteDefault_.close();
        for (auto& [host, popup] : settingsWebsitePopups_) popup.close();
    }
    if (settingsTab_ == 10 && tab != 10) aiSettingsPane_.close();
    if (settingsTab_ == 11 && tab != 11) profilesSettingsPane_.close();
    settingsTab_ = std::clamp(tab, 0, 11);
    if (settingsTab_ == 10) aiSettingsPane_.reset(profile_->aiProviders, &settingsStore_.data());
    if (settingsTab_ == 11) profilesSettingsPane_.reset(profile_->profiles, bookmarksStore_);
    syncSettingsWindowPane();
}

void SafariumApp::syncSettingsWindowPane() {
    if (auxiliaryWindow_ != AuxiliaryWindow::Settings || displayedSettingsPane_ == settingsTab_) return;
    displayedSettingsPane_ = settingsTab_;
    windowCfg_.title = settingsPaneTitle(settingsTab_);
    windowCfg_.defaultHeight = settingsPaneHeightFor(settingsTab_);
    setWindowTitle(windowCfg_.title);
    resizeWindowContent(windowCfg_.defaultWidth, windowCfg_.defaultHeight, !prefersReducedMotion(), true);
    if (prefersReducedMotion()) settingsPaneOpacity_.snap(1);
    else { settingsPaneOpacity_.snap(0); settingsPaneOpacity_.animateTo(1, .14f); }
}

void SafariumApp::syncSettingsWindowHeight() {
    if (auxiliaryWindow_ != AuxiliaryWindow::Settings) return;
    const int nextH = settingsPaneHeightFor(settingsTab_);
    if (nextH == windowCfg_.defaultHeight) return;
    windowCfg_.defaultHeight = nextH;
    resizeWindowContent(windowCfg_.defaultWidth, windowCfg_.defaultHeight, !prefersReducedMotion(), true);
}

Rect SafariumApp::settingsSurfaceRect() const {
    if (auxiliaryWindow_ == AuxiliaryWindow::Settings) return {0, 0, vpW_, vpH_};
    return settingsSheet_.frame();
}
Rect SafariumApp::privacyReportSurfaceRect() const {
    if (auxiliaryWindow_ == AuxiliaryWindow::PrivacyReport) return {0, 0, vpW_, vpH_};
    return privacySheet_.frame();
}

void SafariumApp::configureAuxiliaryWindow(AuxiliaryWindow window) {
    unregisterBrowserWindow();
    auxiliaryWindow_ = window;
    windowCfg_.forwardCloseShortcut = false;
    windowCfg_.showsApplicationMenuBar = false;
    windowCfg_.showTitle = false;
    windowCfg_.titlebarHeight = 34;
#ifdef __APPLE__
    windowCfg_.macOSNativeWindowButtons = false;
    windowCfg_.trafficLights.visible = true;
#endif
    windowCfg_.titlebarBlur = false;
    windowCfg_.defaultWidth = window == AuxiliaryWindow::Settings ? 880 : 820;
    windowCfg_.minWidth = window == AuxiliaryWindow::Settings ? 880 : 680;
    windowCfg_.trafficLights.offsetX = 9;
    windowCfg_.trafficLights.offsetY = 9;
    windowCfg_.trafficLights.showZoom = window != AuxiliaryWindow::Settings;
    windowCfg_.resizable = window != AuxiliaryWindow::Settings;
    windowCfg_.title = window == AuxiliaryWindow::Settings ? settingsPaneTitle(settingsTab_) : "Privacy Report";
    if (window == AuxiliaryWindow::Settings) {
        displayedSettingsPane_ = settingsTab_;
        settingsPaneOpacity_.snap(1);
    }
    windowCfg_.defaultHeight = window == AuxiliaryWindow::Settings ? settingsPaneHeightFor(settingsTab_) : 580;
    windowCfg_.minHeight = window == AuxiliaryWindow::Settings ? 0 : 460;
    vpW_ = windowCfg_.defaultWidth;
    vpH_ = windowCfg_.defaultHeight;
    settingsSheet_.dismissOnOutsideClick = false;
    privacySheet_.dismissOnOutsideClick = false;
    // These auxiliary windows paint directly into the window. Only their
    // in-window dialogs participate in ModalSheet background dragging.
}

void SafariumApp::setSettingsSheetOpen(bool open, bool snap) {
    if (auxiliaryWindow_ == AuxiliaryWindow::Settings && !open) {
        closeWindow();
        return;
    }
    if (open && auxiliaryWindow_ != AuxiliaryWindow::Settings) {
        if (auxiliaryWindow_ == AuxiliaryWindow::None) {
            syncNavState();
            if (!privateMode_) {
                profile_->settingsOpenHosts.clear();
                for (const auto& tab : bar_.tabs) if (tab.isWebPage()) {
                    auto host = BrowserSettingsStore::normalizeHost(tab.address);
                    if (!host.empty()) profile_->settingsOpenHosts.push_back(std::move(host));
                }
            }
        }
        if (auto existing = profile_->settingsWindow.lock()) {
            existing->setSettingsTab(settingsTab_);
            existing->activateWindow();
            return;
        }
        auto currentPage = profile_->settingsCurrentPage;
        auto openHosts = profile_->settingsOpenHosts;
        auto child = std::make_shared<SafariumApp>(privateMode_, profile_, activeProfileId_);
        // Child construction initializes its empty browser before configuring the auxiliary host.
        profile_->settingsCurrentPage = std::move(currentPage);
        profile_->settingsOpenHosts = std::move(openHosts);
        child->setDarkMode(darkMode_, true);
        child->setSettingsTab(settingsTab_);
        child->configureAuxiliaryWindow(AuxiliaryWindow::Settings);
        child->setSettingsSheetOpen(true, true);
        if (openWindow(child, WindowKind::Independent)) {
            profile_->settingsWindow = child;
            dismissPopovers();
            return;
        }
    }
    settingsSheetOpen_ = open;
    if (open) {
#ifdef __APPLE__
        settingsUI_.defaultBrowser = isDefaultBrowser();
#endif
        dismissPopovers();
        const auto& sd = settingsStore_.data();
        settingsHomepage_.setValue(sd.homepage);
        settingsHomepage_.blur();
        settingsSheet_.open();
    } else {
        settingsHomepage_.blur();
        websiteData_.dismiss();
        settingsSheet_.dismiss();
    }
    (void)snap;
}

void SafariumApp::setClearHistorySheetOpen(bool open, bool snap) {
    if (open && clearHistorySheet_.isOpen()) return;
    clearHistorySheetOpen_ = open;
    if (open) {
        // Settings is shared across browser windows. Keep the owner fixed
        // until the user confirms or cancels, even if focus changes.
        const auto* browser = auxiliaryWindow_ == AuxiliaryWindow::Settings ? profile_->activeBrowserWindow : this;
        clearHistoryProfileId_ = browser ? browser->activeProfileId_ : activeProfileId_;
        clearHistoryRangeIdx_=0;
        historyActions_.reset();
        clearHistoryRangePopup_.setValue(1);
        clearHistorySheet_.open();
    } else {
        clearHistoryRangePopup_.close();
        clearHistorySheet_.dismiss();
        clearHistoryHelpAlert_.dismiss();
    }
    (void)snap;
}

void SafariumApp::navigateActiveTab(const std::string& urlOrQuery, const std::string& titleHint, bool fromLink) {
    navigateTab(bar_.selected, urlOrQuery, titleHint, fromLink);
}

void SafariumApp::navigateTab(int index, const std::string& urlOrQuery, const std::string& titleHint, bool fromLink) {
    if (index < 0 || index >= int(bar_.tabs.size())) return;
    const bool foreground = index == bar_.selected;
    if (foreground) finishDistractionControl(false);
    syncWebTabsSize();
    std::string url = urlOrQuery;
    PagePrivacy navigationPrivacy;
    if (!url.empty()) {
        url = resolveShellInput(settingsStore_.data().effectiveSearchEngine(privateMode_), url);
        if (promptForAppLink(url, foreground ? 0 : webTabs_[index].slotId)) return;
        // Keep the normalizer lossless. Dispatch internal pages and privacy checks case-insensitively.
        auto scheme = url.find(':');
        if (scheme != std::string::npos)
            for (size_t i = 0; i < scheme; ++i) url[i] = char(std::tolower(static_cast<unsigned char>(url[i])));
        if (url == "safarium://start") url.clear();
        else if (url.rfind("http:", 0) == 0 || url.rfind("https:", 0) == 0) {
            const auto& settings = settingsStore_.data();
            const bool siteBlockers = settingsStore_.siteSettingsForHost(url).contentBlockers;
            const bool shellHttpsUpgrade = !WebEngine::shared().isAvailable() && settings.upgradeToHTTPS;
            if (siteBlockers) {
                url = privacyEngine_.sanitizeURL(url, shellHttpsUpgrade, settings.stripLinks(privateMode_),
                                                 settings.enablePrivacyReport, privateMode_, &navigationPrivacy.upgraded, &navigationPrivacy.stripped);
            }
            if (url.rfind("http://", 0) == 0 && settings.warnHTTP) {
                const std::string rawHost = sx::privacy::ExtractHostFromURL(url);
                const std::string host = sx::privacy::NormalizeHost(rawHost);
                auto& privacyCore = sx::privacy::SXPrivacyEngine::Shared();
                bool cefWillUpgrade = false;
                if (WebEngine::shared().isAvailable() && settings.upgradeToHTTPS && siteBlockers) {
                    auto snap = privacyCore.Snapshot();
                    sx::privacy::PolicySnapshot pol = snap ? *snap : sx::privacy::PolicySnapshot{};
                    pol.https_only_mode = true;
                    cefWillUpgrade = privacyCore.ShouldUpgradeMainFrameToHTTPS(url, host, pol, privateMode_);
                }
                if (!cefWillUpgrade && !host.empty() && !sx::privacy::IsPrivateOrLocalNetworkHost(rawHost) &&
                    !privacyCore.IsHostAllowedInsecureHTTP(host, privateMode_)) {
                    AlertOptions opts;
                    opts.severity = AlertSeverity::Warning;
                    opts.headline = "Not Secure Connection";
                    opts.informativeText = "“" + host + "” does not use HTTPS encryption. Information you send or view on this website could be seen by others.";
                    opts.actions = {
                        {1, "Try HTTPS", AlertActionRole::Default},
                        {2, "Continue Over HTTP"},
                        {3, "Cancel", AlertActionRole::Cancel}
                    };
                    const std::string pendingHttpUrl = url;
                    const std::string pendingTitle = titleHint;
                    const bool pendingFromLink = fromLink;
                    const auto destination = webTabs_[index].slotId;
                    httpWarningAlert_.present(std::move(opts), [this, host, pendingHttpUrl, pendingTitle, pendingFromLink,
                                                                destination](AlertResult res) {
                        const int target = findTabIndexBySlotId(destination);
                        if (target < 0 || res.kind != AlertResultKind::Action) return;
                        if (res.actionID == 1) {
                            navigateTab(target, sx::privacy::UpgradeURLSchemeToHTTPS(pendingHttpUrl), pendingTitle, pendingFromLink);
                        } else if (res.actionID == 2) {
                            WebEngine::shared().allowInsecureHTTPForHost(host, privateMode_);
                            navigateTab(target, pendingHttpUrl, pendingTitle, pendingFromLink);
                        }
                    });
                    return;
                }
            }
        }
    }
    if (foreground) {
        cancelPendingPull();
#ifdef __APPLE__
        endLiveText();
#endif
    }
    if (foreground && findBarOpen_ && isShellNativeAddress(url)) setFindBarOpen(false, true);
    syncHistoriesSize();
    auto& t = bar_.tabs[index];
    const std::string prevAddr = t.address;
    auto& slot = webTabs_[index];
    const bool hadLiveTabBefore = slot.tab != nullptr;
    slot.awaitingLinkCommit = fromLink && !isShellNativeAddress(url);
    histories_[index].restoredForward.clear();
    histories_[index].previews.forward.clear();
    if (!hadLiveTabBefore && !isShellNativeAddress(prevAddr) && !isShellNativeAddress(url) && prevAddr != url &&
        WebEngine::shared().canCreateTabs()) {
        auto& rb = histories_[index].restoredBack;
        if (prevAddr != "about:blank") {
            rb.push_back(encodeHistoryUrl(prevAddr));
            auto& keys = histories_[index].previews.back;
            keys.resize(rb.size());
            if (keys.size() > 50) keys.erase(keys.begin(), keys.end() - 50);
            if (rb.size() > 50) rb.erase(rb.begin(), rb.end() - 50);
        }
    }
    if (hadLiveTabBefore && isShellNativeAddress(prevAddr) && !isShellNativeAddress(url)) {
        slot.pendingRestoredNavigation = true;
        if (foreground && slot.tab->hasNativeChildView() && url != "about:blank") {
            // Chromium is still displaying the document hidden by the Start
            // Page or History. Keep the outgoing shell visible through commit.
            clearReloadHold(slot);
            slot.shellCover = prevAddr.empty() ? WebTabSlot::ShellCover::start : WebTabSlot::ShellCover::history;
            slot.reloadHold = true;
            slot.navigationReady = false;
            slot.reloadHoldStartedAt = time_;
            slot.reloadHoldStartNavRev = slot.navigationRevision;
        }
    }
    if (hadLiveTabBefore && !isShellNativeAddress(prevAddr) && !isShellNativeAddress(url) && prevAddr != url) {
        // Cover the very first presentation after an address or favorite
        // selection, before CEF sends any loading callbacks.
        if (foreground && slot.tab->hasNativeChildView() && !webFullscreen_ && !swipe_.visuals() &&
            url != "about:blank" && readerDocumentUrlKey(prevAddr) != readerDocumentUrlKey(url))
            beginReloadHold(slot);
        if (slot.pendingNavFromUrl.empty()) {
            slot.pendingNavFromUrl = prevAddr;
            slot.pendingNavFromTitle = t.title;
            slot.pendingNavFromFavicon = t.favicon;
        }
        slot.pendingNavForwardUrl.clear();
        slot.stoppedWhileLoadingUrl.clear();
    } else {
        slot.pendingNavFromUrl.clear();
        slot.pendingNavFromTitle.clear();
        slot.pendingNavFromFavicon = {};
        slot.pendingNavForwardUrl.clear();
        slot.stoppedWhileLoadingUrl.clear();
        if (isShellNativeAddress(url)) clearReloadHold(slot);
        if (hadLiveTabBefore && isShellNativeAddress(url) && slot.isLoading) {
            slot.tab->stop();
            slot.isLoading = false;
            slot.estimatedProgress = 1.f;
            clearReloadHold(slot);
        }
    }
    t.address = url;
    if (url.empty()) {
        t.title = "Start Page";
        t.favicon = {};
    } else if (url == "safarium://history") {
        t.title = "History";
        t.favicon = {};
    } else {
        std::string dom = extractDomain(url);
        t.title = titleHint.empty() ? dom : titleHint;
        t.favicon = makeDomainArtwork(dom);
        requestDomainFavicon(url, dom);
        if (foreground) {
            SiteSettings ss = settingsStore_.siteSettingsForHost(dom);
            zoomPercent_ = (int)std::round(ss.pageZoom * 100.0f);
            wsZoomPopup_.setValue(zoomPercent_);
            for (auto& item : bar_.pageItems) if (item.picker) item.detail = std::to_string(zoomPercent_) + "%";
        }
        if (slot.tab && slot.url == url && slot.failure.error()) {
            if (foreground) reloadTabs(true);
            else {
                slot.failure.beginRetry();
                slot.tab->navigate(url, !fromLink);
            }
        } else ensureWebTabFor(index, url, !fromLink);
        slot.navigationPrivacy = std::move(navigationPrivacy);
    }

    syncHistoriesSize();
    auto& h = histories_[index];
    if (h.cursor + 1 < (int)h.stack.size()) {
        h.stack.resize((size_t)(h.cursor + 1));
    }
    // CEF owns consecutive web navigations, including redirects and in-page links.
    // Keep one entry for that live document between the shell's native pages.
    const bool live = slot.tab != nullptr;
    const bool native = url.empty() || url.starts_with("safarium://");
    if (live && native) slot.tab->setFocus(false);
    if (live && !native && !h.stack.empty() && !h.stack.back().empty() && !h.stack.back().starts_with("safarium://")) {
        h.stack.back() = url;
    } else if (h.stack.empty() || h.stack.back() != url) {
        h.stack.push_back(url);
        h.cursor = (int)h.stack.size() - 1;
    }

    // A drop can navigate a hidden tab. Leave the visible page's address
    // editor, scroll position, zoom and keyboard focus untouched.
    if (!foreground) return;
    if (bar_.editing()) {
        InputEvent esc{};
        esc.type = InputEvent::KeyDown;
        esc.keyCode = KeyCode::Escape;
        bar_.input(esc);
    }
    startScroll_.scrollTo({});
    scrollY_ = 0.0f;
    setTabOverviewOpen(false);
    syncNavState();
    restoreZoomForActiveTab();
}

void SafariumApp::selectTab(int index) {
#ifdef __APPLE__
    safarium::macDismissLookUp();
#endif
    if (index != bar_.selected && startRecentDetail_.active()) closeRecentDetail(false, true);
    unvisitedChildTabChainEndId_ = 0;
    bar_.select(index);
}

void SafariumApp::ensureAssetsLoaded(Renderer& renderer) {
    rendererRef_ = &renderer;
    const bool auxPrivacy = auxiliaryWindow_ == AuxiliaryWindow::PrivacyReport;
    const bool auxSettings = auxiliaryWindow_ == AuxiliaryWindow::Settings;
    if (!auxPrivacy && !auxSettings && touchIconsDirty_ &&
        (activeTabIsStartPage() || sidebarOpen_ || bar_.favoritesBarVisible || bar_.editing())) {
        loadFavoriteIcons();
    }
    auto loadCachedImage = [&](const std::string& key, const std::string& path) {
        if (images_.count(key) || profile_->sharedMissingImages.contains(key)) return;
        if (auto it = profile_->sharedImages.find(key); it != profile_->sharedImages.end()) {
            images_[key] = it->second;
            return;
        }
        std::error_code ec;
        if (!path.empty() && std::filesystem::exists(path, ec)) {
            const bool wallpaper = key.starts_with("wp_thumb:") || key.starts_with("wp_full:");
            if (Image img = wallpaper ? loadWallpaper(path) : loadImageFile(path)) {
                profile_->sharedImages[key] = img;
                images_[key] = std::move(img);
                return;
            }
        }
        profile_->sharedMissingImages.insert(key);
    };

    if (assetsLoaded_) {
        // Lazily load wallpaper thumbnails & active full wallpaper only when Start Page or Edit Popover needs them.
        if (!auxPrivacy && !auxSettings && (activeTabIsStartPage() || editPopoverOpen_)) {
            const auto& customPath = settingsStore_.data().customWallpaperPath;
            if (!customPath.empty()) loadCachedImage("customWallpaper", customPath);
            if (editPopoverOpen_) {
                for (const auto& wp : wallpapers_) loadCachedImage("wp_thumb:" + wp.id, wp.thumb);
            }
            if (showBackgroundImg_ && selectedWallpaperIdx_ >= 0 && selectedWallpaperIdx_ < int(wallpapers_.size())) {
                const auto& wp = wallpapers_[selectedWallpaperIdx_];
                loadCachedImage("wp_full:" + wp.id, wp.file);
            }
        }
        return;
    }
    assetsLoaded_ = true;
    if (auxPrivacy) return;

    // Load icons for all installed extensions from ExtensionRegistryStore (shared across windows)
    for (const auto& ext : extensionStore_.extensions()) {
        if (!ext.iconPath.empty()) loadCachedImage("ext_ico:" + ext.id, ext.iconPath);
    }
    if (auxSettings) return;

    for (auto& t : bar_.tabs) {
        if (!t.isWebPage()) continue;
        const auto domain = extractDomain(t.address);
        if (!t.favicon) t.favicon = makeDomainArtwork(domain);
        requestDomainFavicon(t.address, domain);
    }

    if (activeTabIsStartPage() || editPopoverOpen_) {
        const auto& customPath = settingsStore_.data().customWallpaperPath;
        if (!customPath.empty()) loadCachedImage("customWallpaper", customPath);
        if (editPopoverOpen_) {
            for (const auto& wp : wallpapers_) loadCachedImage("wp_thumb:" + wp.id, wp.thumb);
        }
        if (showBackgroundImg_ && selectedWallpaperIdx_ >= 0 && selectedWallpaperIdx_ < int(wallpapers_.size())) {
            const auto& wp = wallpapers_[selectedWallpaperIdx_];
            loadCachedImage("wp_full:" + wp.id, wp.file);
        }
    }
}

void SafariumApp::drawDomainIcon(const ElementContext& ctx, DrawList& out, Renderer& renderer,
                                 const std::string& domain, const std::string& fallbackLabel, uint32_t brandHex,
                                 const Rect& r, float radius, int tier, Vec4 clip, float alpha, bool useTouchArtwork, float angle) {
    (void)renderer;
    auto& rectVec = (tier == 0) ? out.backdropRects : (tier == 1 ? out.uiMainRects : out.uiOverlayRects);

    if (!useTouchArtwork) {
        if (auto icon = domainFavicon(domain)) {
            icon.draw(out, r, ctx.darkMode, tier, clip, alpha);
            return;
        }
    }
    auto it = useTouchArtwork ? images_.find("touch:" + domain) : images_.end();
    auto info = touchArtwork_.find(domain);
    const auto* art = info != touchArtwork_.end() ? &info->second : nullptr;
    if (it != images_.end() && it->second) {
        const bool opaqueArt = art && art->opaque;
        Vec4 cardFill = opaqueArt ? Vec4{} : Vec4::rgba(1, 1, 1, alpha);
        ImageStyle st;
        st.layer = (tier == 0) ? ImageLayer::Backdrop : (tier == 1 ? ImageLayer::Main : ImageLayer::Overlay);
        st.scale = ImageScale::Fill;
        st.opacity = alpha;
        st.radius = radius;
        st.clipRect = clip;
        Rect imageRect = r;
        if (art && !art->opaque) {
            st.scale = ImageScale::Fit;
            if (art->tight) {
                imageRect = r.inset(std::round(r.w * .14f));
                st.radius = 0;
            }
        }
        if (angle && drawTiltedFavorite(out, it->second, r, imageRect, radius, angle, cardFill, st)) return;
        if (!opaqueArt)
            rectVec.push_back(makeRectCmd(ctx, r, radius, cardFill, {}, 0.0f, {}, 0, 0, clip));
        out.drawImage(it->second, imageRect, st);
    } else {
        Vec4 bg = Vec4::hex(brandHex);
        if (useTouchArtwork) {
            if (art && art->accent) bg = Vec4::hex(*art->accent);
            else bg = ctx.darkMode ? Vec4::rgba(.34f, .34f, .37f, 1) : Vec4::rgba(.847f, .847f, .859f, 1);
        }
        bg.w *= alpha;
        auto background = [&] { rectVec.push_back(makeRectCmd(ctx, r, radius, bg, {}, 0, {}, 0, 0, clip)); };
        std::string mono = fallbackLabel.empty()
            ? (domain.empty() ? "?" : std::string(1, (char)std::toupper((unsigned char)domain[0])))
            : fallbackLabel;
#ifdef __APPLE__
        if (useTouchArtwork && r.w >= 28.f) {
            const int px = 144;
            const std::string key = "mono:" + mono;
            auto mit = images_.find(key);
            if (mit == images_.end()) {
                auto pixels = macRenderThinMonogramRGBA(mono, px);
                if (!pixels.empty()) {
                    mit = images_.emplace(key, Image::fromPixels(px, px, pixels, PixelFormat::PremultipliedRGBA8)).first;
                }
            }
            if (mit != images_.end() && mit->second) {
                ImageStyle st;
                st.layer = (tier == 0) ? ImageLayer::Backdrop : (tier == 1 ? ImageLayer::Main : ImageLayer::Overlay);
                st.scale = ImageScale::Stretch;
                st.opacity = alpha;
                st.radius = radius;
                st.clipRect = clip;
                if (angle && drawTiltedFavorite(out, mit->second, r, r, radius, angle, bg, st)) return;
                background();
                out.drawImage(mit->second, r, st);
                return;
            }
        }
#endif
        ImageStyle fallback;
        fallback.layer = tier == 1 ? ImageLayer::Main : ImageLayer::Overlay;
        fallback.opacity = alpha;
        fallback.clipRect = clip;
        if (!angle || !drawTiltedFavorite(out, {}, r, r, radius, angle, bg, fallback)) background();
        float fontSz = std::max(8.0f, r.w * (mono.size() > 1 ? 0.36f : 0.44f));
        if (useTouchArtwork) fontSz = r.h * (mono.size() > 1 ? 0.44f : 0.60f);
        putTextCmd(ctx, out, mono, r.center().x, r.center().y - (useTouchArtwork ? r.h * .015f : 0),
                   fontSz, useTouchArtwork ? FontWeight::Regular : FontWeight::Bold,
                   Vec4::rgba(1, 1, 1, alpha), 1, tier, clip);
    }
}

void SafariumApp::setViewport(float widthPt, float heightPt) {
    if (auxiliaryWindow_ != AuxiliaryWindow::None) {
        vpW_ = std::max(1.f, widthPt);
        vpH_ = std::max(1.f, heightPt);
        return;
    }
    const bool sizeChanged = std::abs(vpW_ - std::max(Metrics::kWindowMinW, widthPt)) > 0.5f ||
                             std::abs(vpH_ - std::max(Metrics::kWindowMinH, heightPt)) > 0.5f;
    vpW_ = std::max(Metrics::kWindowMinW, widthPt);
    vpH_ = std::max(Metrics::kWindowMinH, heightPt);
    layoutAlternateTabs();
    bar_.layout(vpW_, vpH_);
    if (sizeChanged && overviewAnimating_) relayoutOverviewTransition();
    resizeWebTabs();
    syncDevToolsWindows();
#ifdef __APPLE__
    if (tabWindowHandle_ != 0 && !webFullscreen_) {
        const Rect web = webBounds();
        const bool useNativeTopInset = macSupportsNativeTopContentInset();
        const Rect clip = useNativeTopInset ? Rect{web.x, 0.f, web.w, web.bottom()} : web;
        syncMacNativeViewsForResize(tabWindowHandle_, clip.x, clip.y, clip.w, clip.h,
                                    web.x, web.w, toolbarBackdropBottom());
    }
#endif
}

float SafariumApp::applicationMenuBarTop() const {
    return Metrics::kToolbarHeight + stripHeight_ + (bar_.favoritesBarVisible ? Metrics::kFavoritesBarHeight : 0.f);
}

float SafariumApp::chromeBottom() const {
    return applicationMenuBarTop() + applicationMenuBarInset();
}
float SafariumApp::pageTop() const {
    return notifyBounds().bottom();
}

float SafariumApp::toolbarBackdropBottom() const {
    // Find has its own sliding material. Extend the shared toolbar surface
    // underneath it only when the notification row follows it.
    return !tabOverviewOpen_ && notifyBanner_.height() > 0 ? pageTop() : describedBannerBounds().bottom();
}

Rect SafariumApp::pageBannerBounds() const {
    const Rect cb = webFullscreen_ ? Rect{0, 0, vpW_, vpH_} : contentBounds();
    float height = 0;
    if (!webFullscreen_ && !activeTabIsStartPage() && !activeTabIsHistoryPage() && bar_.selected >= 0 && bar_.selected < int(webTabs_.size()))
        height = webTabs_[bar_.selected].failure.bannerHeight();
    return {cb.x, webFullscreen_ ? 0 : pageTop(), cb.w, height};
}

Rect SafariumApp::fullWebBounds(bool targetLayout) const {
    auto banner = pageBannerBounds();
    // Resize Chromium once per transition. Draw and hit-test at the moving edge.
    if (targetLayout && !webFullscreen_ && (findBarOpen_ || findBarHiding_))
        banner.y = describedBannerBounds().bottom() + (findBarOpen_ ? Metrics::kFindBarH : 0.f)
                   + notifyBanner_.height();
    float top = banner.bottom();
    const bool macNativeTopInset = [&]() {
#ifdef __APPLE__
        return profile_ && profile_->nativeLifecycle && auxiliaryWindow_ == AuxiliaryWindow::None &&
            macSupportsNativeTopContentInset();
#else
        return false;
#endif
    }();
    const bool useUnderlap = !macNativeTopInset && settingsStore_.data().refractiveGlassToolbar && !webFullscreen_ &&
        applicationMenuBarInset() == 0 && !bar_.favoritesBarVisible && stripHeight_ == 0 &&
        !banner.h && !notifyBanner_.height() && !describedPreview_;
    if (useUnderlap) {
        // Restore the eight points behind the glass continuously, including on reversal.
        const float visible = clampf((top - chromeBottom()) / Metrics::kFindBarH, 0.f, 1.f);
        top -= toolbarGlassUnderlap * (1.f - visible);
    }
    if (!webFullscreen_) {
        const float minTop = chromeBottom() - (useUnderlap ? toolbarGlassUnderlap : 0.f);
        top = std::max(top, minTop);
    }
    return {banner.x, top, banner.w, std::max(1.f, vpH_ - top)};
}

Rect SafariumApp::devToolsBounds(const WebTabSlot& slot, Rect full) const {
    if (!slot.devToolsOpen || !tabWindowHandle_ || webFullscreen_ ||
        slot.devToolsDock == DevToolsDock::Separate) return {};
    if (slot.devToolsDock == DevToolsDock::Bottom) {
        const float height = std::round(std::clamp(slot.devToolsHeight, 180.f, std::max(180.f, full.h-140.f)));
        return {full.x, full.bottom() - height, full.w, height};
    }
    const float width = std::round(std::clamp(slot.devToolsWidth, 280.f, std::max(280.f, full.w-240.f)));
    return {slot.devToolsDock == DevToolsDock::Left ? full.x : full.right()-width,
            full.y, width, full.h};
}

Rect SafariumApp::webBounds(bool targetLayout) const {
    auto full = fullWebBounds(targetLayout);
    if (bar_.selected < 0 || bar_.selected >= int(webTabs_.size()) ||
        activeTabIsStartPage() || activeTabIsHistoryPage()) return full;
    const auto& slot = webTabs_[bar_.selected];
    const auto pane = devToolsBounds(slot, full);
    if (pane.w <= 0) return full;
    if (slot.devToolsDock == DevToolsDock::Bottom) full.h = std::max(1.f, full.h - pane.h - 1);
    else {
        full.w = std::max(1.f, full.w - pane.w - 1);
        if (slot.devToolsDock == DevToolsDock::Left) full.x = pane.right() + 1;
    }
    return full;
}

Rect SafariumApp::devToolsDivider() const {
    if (bar_.selected < 0 || bar_.selected >= int(webTabs_.size()) ||
        activeTabIsStartPage() || activeTabIsHistoryPage() || tabOverviewOpen_) return {};
    const auto& slot = webTabs_[bar_.selected];
    const auto pane = devToolsBounds(slot, fullWebBounds());
    if (pane.w <= 0) return {};
    if (slot.devToolsDock == DevToolsDock::Bottom) return {pane.x, pane.y-1, pane.w, 1};
    return {slot.devToolsDock == DevToolsDock::Left ? pane.right() : pane.x-1, pane.y, 1, pane.h};
}

bool SafariumApp::handleDevToolsDivider(const InputEvent& ev) {
    using E = InputEvent;
    if (ev.type == E::Cancel || ev.type == E::FocusLost || ev.type == E::MouseUp) {
        const bool wasDragging = std::exchange(devToolsDividerDragging_, false);
        return wasDragging && ev.type == E::MouseUp;
    }
    const auto divider = devToolsDivider();
    if (divider.w <= 0) return false;
    if (ev.type == E::MouseDown && divider.inset(-4.f).contains({ev.x, ev.y})) {
        devToolsDividerDragging_ = true;
        return true;
    }
    if (ev.type != E::MouseMove || !devToolsDividerDragging_) return false;
    auto& slot = webTabs_[bar_.selected];
    const auto full = fullWebBounds();
    if (slot.devToolsDock == DevToolsDock::Bottom) slot.devToolsHeight = full.bottom() - ev.y;
    else slot.devToolsWidth = slot.devToolsDock == DevToolsDock::Left ? ev.x - full.x : full.right() - ev.x;
    resizeWebTabs();
    syncDevToolsWindows();
    return true;
}

void SafariumApp::syncDevToolsWindows() {
    const auto full = fullWebBounds();
    for (int i = 0; i < int(webTabs_.size()); ++i) {
        auto& slot = webTabs_[i];
        if (!slot.tab || !slot.devToolsOpen) continue;
        const bool docked = slot.devToolsDock != DevToolsDock::Separate && tabWindowHandle_;
        const bool visible = !privateLocked_ && (!docked ||
            (i == bar_.selected && !activeTabIsStartPage() && !activeTabIsHistoryPage() &&
             !tabOverviewOpen_ && !webFullscreen_ &&
             !settingsSheetOpen_ && !privacySheetOpen_ && !customizeSheet_.isOpen()));
        slot.tab->layoutDevTools(docked ? slot.devToolsDock : DevToolsDock::Separate,
                                 tabWindowHandle_, devToolsBounds(slot, full), visible);
    }
}

float SafariumApp::webDeviceScale() const {
#ifdef _WIN32
    const auto window = reinterpret_cast<HWND>(tabWindowHandle_);
    const UINT dpi = window ? GetDpiForWindow(window) : GetDpiForSystem();
    if (dpi) return std::max(1.f, float(dpi) / 96.f);
#endif
    return 2.f;
}

void SafariumApp::resizeWebTabs() {
    bar_.favoritesBarVisible = settingsStore_.data().showFavoritesBar;
    if (!bar_.favoritesBarVisible) {
        pressedFavorite_ = FavoriteTarget::None;
        favoritesMenu_.close();
    }
    const Rect web = webBounds(true);
    // Like Swift's contentStageView, slide a full-width page behind the clip.
    // Keep unrelated layout updates from submitting intermediate viewport sizes.
    const bool sliding = !webFullscreen_ && sidebarAnimElapsed_ < .35f && devToolsDivider().w <= 0;
    const int rw = int(std::round(sliding ? std::max(200.f, vpW_ - railWidth_) : web.w));
    const int rh = int(std::round(web.h));
    const float scale = webDeviceScale();
    const uint64_t dedicatedFsSlot = (fullscreenHost_ && fullscreenHost_->isDedicatedSpaceFullscreen())
        ? fullscreenHost_->fullscreenTabSlotId() : 0;
    if (fullscreenHost_) fullscreenHost_->onBrowserWindowResized();
    const Rect full = fullWebBounds(true);
    const int targetNativeInset = [&]() {
#ifdef __APPLE__
        return (!webFullscreen_ && macSupportsNativeTopContentInset()) ? int(std::lround(toolbarBackdropBottom())) : 0;
#else
        return 0;
#endif
    }();
    const bool refGlass = settingsStore_.data().refractiveGlassToolbar;
    for (auto& slot : webTabs_) {
        if (dedicatedFsSlot != 0 && slot.slotId == dedicatedFsSlot) continue;
        const bool selected = bar_.selected >= 0 && bar_.selected < int(webTabs_.size()) &&
                              &slot == &webTabs_[bar_.selected];
        // Defer hidden background tab resizes until activation or snapshot capture
        // so live window drags do not wake and re-rasterize every background renderer.
        if (!selected && !slot.audible && !(pipTabSlotId_ != 0 && slot.slotId == pipTabSlotId_)) continue;
        const int width = selected ? rw : int(std::round(full.w));
        const int height = selected ? rh : int(std::round(full.h));
        if (slot.tab && slot.tab->hasNativeChildView()) {
            slot.tab->setNativeTopContentInset(targetNativeInset, refGlass);
        }
        if (slot.tab && (slot.lastResizeW != width || slot.lastResizeH != height || slot.lastResizeScale != scale)) {
            slot.lastResizeW = width;
            slot.lastResizeH = height;
            slot.lastResizeScale = scale;
            slot.tab->resize(width, height, scale);
        }
    }
}

void SafariumApp::setWindowActionCallback(std::function<void(int)> cb) {
    bar_.windowAction = std::move(cb);
}

bool SafariumApp::isEmptyTitlebar(float x, float y) const {
    if (privateLocked_ || welcome_) return y < Metrics::kToolbarHeight && (!bar_.lights.visible || lg::hitTestTrafficLights({x,y},bar_.lights) < 0);
    if (auxiliaryWindow_ != AuxiliaryWindow::None) return y < 34 && lg::hitTestTrafficLights({x,y}, 9, 9, &windowCfg_.trafficLights) < 0;
    if (privacyPopoverOpen_ || websiteSettingsOpen_ || editPopoverOpen_ || activeExtensionPopoverIdx_ >= 0 ||
        notifyPanel_.isOpen() || describeSheet_.isOpen() || describedEditorSheet_.isOpen() ||
        extensionManagementAlert_.isOpen() || customizeSheet_.isOpen() || bar_.menuOpen() || bar_.downloads.isOpen() ||
        webContextMenu_.isOpen() || sidebarMenu_.isOpen() || favoritesMenu_.isOpen() || historyMenu_.isOpen() ||
        startMenu_.isOpen() || shareMenu_.isOpen() || addExtensionsMenu_.isOpen())
        return false;
    return y < webBounds().y && bar_.isEmptyTitlebar(x, y);
}

bool SafariumApp::isMaximizeButton(float x, float y) const {
    if (!windowCfg_.resizable || webFullscreen_) return false;
    if (privateLocked_ || welcome_)
        return bar_.lights.visible && bar_.lights.showZoom && lg::hitTestTrafficLights({x, y}, bar_.lights) == 2;
    if (auxiliaryWindow_ != AuxiliaryWindow::None)
        return windowCfg_.trafficLights.visible && windowCfg_.trafficLights.showZoom &&
               lg::hitTestTrafficLights({x, y}, windowCfg_.trafficLights.offsetX, windowCfg_.trafficLights.offsetY, &windowCfg_.trafficLights) == 2;
    if (privacyPopoverOpen_ || websiteSettingsOpen_ || editPopoverOpen_ || activeExtensionPopoverIdx_ >= 0 ||
        notifyPanel_.isOpen() || describeSheet_.isOpen() || describedEditorSheet_.isOpen() ||
        extensionManagementAlert_.isOpen() || customizeSheet_.isOpen() || settingsSheetOpen_ || privacySheetOpen_ ||
        favoriteSheet_.isOpen() || clearHistorySheetOpen_ || isFileDialogOpen() || browserPromptOpen() ||
        isPermissionDialogOpen() || bar_.menuOpen() || bar_.downloads.isOpen() ||
        webContextMenu_.isOpen() || sidebarMenu_.isOpen() || favoritesMenu_.isOpen() || historyMenu_.isOpen() ||
        startMenu_.isOpen() || shareMenu_.isOpen() || addExtensionsMenu_.isOpen())
        return false;
    return y < webBounds().y && bar_.lights.visible && bar_.lights.showZoom &&
           lg::hitTestTrafficLights({x, y}, bar_.lights) == 2;
}

void SafariumApp::onSystemPreferencesChanged(const SystemPreferences& preferences) {
    const bool reduced = preferences.reduceMotion.value_or(false);
    bar_.setReducedMotion(reduced);
    if (!reduced) return;
    darkMix_.snap(darkMode_ ? 1.f : 0.f);
    setSidebarOpen(sidebarOpen_, true);
    clearOverviewCloseAnimations();
    if (overviewAnimating_) relayoutOverviewTransition();
    editPopoverAnim_.snap(editPopoverOpen_ ? 1.f : 0.f);
    stepStartRows(0, true);
    privacySheetAnim_.snap(privacySheetOpen_ ? 1.f : 0.f);
    websiteSettingsAnim_.snap(websiteSettingsOpen_ ? 1.f : 0.f);
    extensionPopoverAnim_.snap(activeExtensionPopoverIdx_ >= 0 ? 1.f : 0.f);
    findBarHiding_ = false;
    findBarElapsed_ = 1.f;
    findBarSlideY_ = findBarOpen_ ? 0.f : -Metrics::kFindBarH;
    findBarAlpha_ = findBarOpen_ ? 1.f : 0.f;
    resizeWebTabs();
}

void SafariumApp::setDarkMode(bool dark, bool snap) {
    snap |= prefersReducedMotion();
    darkMode_ = dark;
    refreshMenuAppearance();
    float tgt = dark ? 1.0f : 0.0f;
    if (snap) darkMix_.snap(tgt);
    else darkMix_.animateTo(tgt, 0.22f);
    for (auto& slot : webTabs_) {
        if (slot.tab) {
            slot.tab->setColorScheme(dark);
            if (slot.reader) slot.reader->update(readerDarkModeSyncScript(dark));
        }
    }
    if (extensionPopupTab_) {
        extensionPopupTab_->setColorScheme(dark);
    }
}

void SafariumApp::setSidebarOpen(bool open, bool snap) {
    snap |= prefersReducedMotion();
    if (!open) bookmarkSearchFocused_ = false;
    if (!snap && sidebarOpen_ == open) return;
    sidebarOpen_ = open;
    bar_.sidebarVisible = open;
    float tgt = open ? 1.0f : 0.0f;
    if (snap) {
        sidebarProgress_ = sidebarAnimStart_ = sidebarAnimTarget_ = tgt;
        sidebarAnimElapsed_ = 0.35f;
        resizeWebTabs();
    } else {
        sidebarAnimStart_ = sidebarProgress_;
        sidebarAnimTarget_ = tgt;
        sidebarAnimElapsed_ = 0.0f;
        // Expand before the first closing frame, shrink only after opening.
        if (!open) resizeWebTabs();
    }
}

void SafariumApp::stepStartRows(float dt, bool snap) {
    const auto rows = startSections();
    auto step = [&](TimedFloat& motion, float target, float duration) {
        if (snap || prefersReducedMotion() || !motion.initialized) motion.snap(target);
        else {
            if (motion.target != target) motion.animateTo(target, duration);
            motion.step(dt, easeFocusRing);
        }
    };
    for (auto id : start_page::defaultOrder) {
        const bool held = startReorder_.source == id;
        if (!held) step(startRowY_[id], rows[id].y, .22f);
        step(startRowLift_[id], held ? 1.f : 0.f, held ? .18f : .22f);
    }
}

void SafariumApp::setEditPopoverOpen(bool open, bool snap) {
    snap |= prefersReducedMotion();
    if (!open) finishStartReorder(false);
    if (open && !editPopoverOpen_) {
        stepStartRows(0, true);
        wallpaperOffset_ = 0.0f;
        const auto rows = startSections();
        for (int i = 0; i < startSectionCount; ++i) editCheckAnim_[i] = settingsStore_.data().*rows[i].preference ? 1.f : 0.f;
    }
    editPopoverOpen_ = open;
    if (open) { setWebsiteSettingsOpen(false); bar_.downloads.close(); }
    editPopoverAnim_.target = open ? 1.0f : 0.0f;
    if (snap) editPopoverAnim_.snap(editPopoverAnim_.target);
}

void SafariumApp::setPrivacySheetOpen(bool open, bool snap) {
    snap |= prefersReducedMotion();
    if (auxiliaryWindow_ == AuxiliaryWindow::PrivacyReport && !open) {
        closeWindow();
        return;
    }
    if (open && auxiliaryWindow_ != AuxiliaryWindow::PrivacyReport) {
        if (auto existing = profile_->privacyReportWindow.lock()) {
            existing->privacyEngine_.refreshSummaryAsync();
            existing->activateWindow();
            return;
        }
        auto child = std::make_shared<SafariumApp>(false, profile_);
        child->setDarkMode(darkMode_, true);
        child->configureAuxiliaryWindow(AuxiliaryWindow::PrivacyReport);
        child->setPrivacySheetOpen(true, true);
        if (openWindow(child, WindowKind::Independent)) {
            profile_->privacyReportWindow = child;
            dismissPopovers();
            return;
        }
    }
    privacySheetOpen_ = open;
    if (open) {
        setEditPopoverOpen(false);
        setWebsiteSettingsOpen(false);
        bar_.downloads.close();
        reportFocused_ = false;
        if (!privateMode_) privacyEngine_.refreshSummaryAsync();
        privacySheet_.open();
    } else {
        privacySheet_.dismiss();
    }
    privacySheetAnim_.target = open ? 1.0f : 0.0f;
    if (snap) privacySheetAnim_.snap(privacySheetAnim_.target);
}

void SafariumApp::setWebsiteSettingsOpen(bool open, bool snap) {
    snap |= prefersReducedMotion();
    if (open) {
        if (bar_.selected < 0 || bar_.selected >= int(bar_.tabs.size()) || !bar_.tabs[bar_.selected].isWebPage()) {
            setSettingsTab(3);
            setSettingsSheetOpen(true);
            return;
        }
        websiteSettingsHost_ = BrowserSettingsStore::normalizeHost(bar_.tabs[bar_.selected].address);
        if (websiteSettingsHost_.empty()) return;
        setEditPopoverOpen(false);
        bar_.downloads.close();
        auto site = settingsStore_.siteSettingsForHost(websiteSettingsHost_);
        wsContentBlockers_ = site.contentBlockers;
        wsAdaptiveDark_ = site.adaptiveDarkMode;
        wsCheckAnim_[0] = wsContentBlockers_ ? 1.f : 0.f;
        wsCheckAnim_[1] = wsAdaptiveDark_ ? 1.f : 0.f;
        wsZoomPopup_.setValue(zoomPercent_);
        wsPolicyPopups_[0].setValue(site.autoplay == "Allow All Auto-Play" ? 1 : site.autoplay == "Never Auto-Play" ? 3 : 2);
        wsPolicyPopups_[1].setValue(!site.popUpBlocker ? 3 : site.notifyBlockedPopups ? 1 : 2);
        const std::string policies[] = {site.camera, site.microphone, site.screenSharing, site.location};
        for (size_t i = 0; i < 4; ++i)
            wsPolicyPopups_[i + 2].setValue(policies[i] == "Allow" ? 3 : policies[i] == "Deny" ? 2 : 1);
    } else {
        wsZoomPopup_.close();
        for (auto& popup : wsPolicyPopups_) popup.close();
    }
    websiteSettingsOpen_ = open;
    websiteSettingsAnim_.target = open ? 1.0f : 0.0f;
    if (snap) websiteSettingsAnim_.snap(websiteSettingsAnim_.target);
}

void SafariumApp::setDownloadsPopoverOpen(bool open, bool snap) {
    if (open) {
        dismissPopovers();
        Rect btn = bar_.downloadButton();
        bar_.downloads.layout({btn.center().x, btn.bottom()}, vpW_, vpH_);
        if (!bar_.downloads.isOpen()) bar_.downloads.toggle();
        if (snap) {
            for (int i = 0; i < 120; ++i) bar_.downloads.tick(1.0f / 120.0f);
        }
    } else {
        bar_.downloads.close();
        if (snap) {
            for (int i = 0; i < 120; ++i) bar_.downloads.tick(1.0f / 120.0f);
        }
    }
}

std::vector<int> SafariumApp::overviewVisibleTabs() const {
    auto fold = [](std::string s) {
        for (char& ch : s) ch = char(std::tolower(static_cast<unsigned char>(ch)));
        return s;
    };
    const auto query = fold(overviewSearchEdit_.text);
    std::vector<int> tabs;
    for (int i = 0; i < int(bar_.tabs.size()); ++i)
        if (query.empty() || fold(bar_.tabs[i].title).find(query) != std::string::npos ||
            fold(bar_.tabs[i].address).find(query) != std::string::npos) tabs.push_back(i);
    return tabs;
}

SafariumApp::OverviewGridLayout SafariumApp::computeOverviewGrid(const Rect& cb) const {
    OverviewGridLayout g{};
    int totalItems = int(overviewVisibleTabs().size()) + (overviewSearchEdit_.text.empty() ? 1 : 0);
    g.cols = (totalItems <= 2) ? 2 : ((totalItems == 3 || std::max(cb.w,640.f) < 900.0f) ? 3 : 4);
    g.rowGap = 45.0f;
    g.topY = pageTop() + 63.0f;
    if (g.cols == 2) {
        // The gap to New Tab scales with the card throughout the pinch.
        g.cardW = std::floor(std::min(460.f, cb.w * .375f));
        g.colGap = std::round(g.cardW * .175f);
    } else {
        const float hMargin = g.cols == 3 ? 52.f : 50.f;
        g.colGap = g.cols == 3 ? 24.f : 20.f;
        const float usableW = std::max(320.f, cb.w - hMargin * 2 - g.colGap * (g.cols - 1));
        g.cardW = std::floor(std::min(usableW / g.cols, g.cols == 3 ? 360.f : 320.f));
    }
    float aspect = std::max(0.4f, std::min(4.0f, cb.w / std::max(1.0f, vpH_ - pageTop())));
    // Rounding the card height shifts the sampled document rows as it scales.
    g.cardH = g.cardW / aspect + Metrics::kOverviewCardHeaderH;
    if (totalItems > 0) {
        const float maxScroll = std::max(0.f, g.cardRect(totalItems - 1).bottom() + 60.f - vpH_);
        g.topY -= clampf(overviewScrollY_, 0.f, maxScroll);
    }
    float rowW = g.cols * g.cardW + (g.cols - 1) * g.colGap;
    g.startX = cb.x + std::floor((cb.w - rowW) * 0.5f);
    return g;
}

Rect SafariumApp::overviewPageRect() const {
    const auto pane = contentBounds();
    return {pane.x, pageTop(), pane.w, std::max(1.f,vpH_ - pageTop())};
}

void SafariumApp::setTabOverviewOpen(bool open, bool snap) {
#ifdef __APPLE__
    if (open) safarium::macDismissLookUp();
#endif
    overviewSelectionSlot_ = 0;
    startOverviewTransition(open, snap, std::nullopt);
}

void SafariumApp::closeOverviewSelecting(int index, std::optional<float> velocity) {
    if (index < 0 || index >= int(bar_.tabs.size())) return;
    syncWebTabsSize();
    if (!overviewAnimating_) pinchCard_ = index;
    overviewSelectionSlot_ = webTabs_[index].slotId;
    const auto& address = bar_.tabs[index].address;
    if (isThumbnailableTabUrl(address)) ensureWebTabFor(index,address);
    startOverviewTransition(false, false, velocity);
}

Rect SafariumApp::overviewVisualCardRect(int slot, int tabIdx, const OverviewGridLayout& g) const {
    const Rect target = g.cardRect(slot);
    if (overviewReflowElapsed_ < overviewReflowDuration_ &&
        tabIdx >= 0 && tabIdx < int(webTabs_.size())) {
        auto it = overviewReflowBySlot_.find(webTabs_[tabIdx].slotId);
        if (it != overviewReflowBySlot_.end()) {
            const float u = clampf(overviewReflowElapsed_ / std::max(0.001f, overviewReflowDuration_), 0.0f, 1.0f);
            const float f = evalCubicBezier(u, 0.22f, 1.0f, 0.36f, 1.0f);
            const float curScroll = pageTop() + 63.0f - g.topY;
            Rect from = it->second.fromRect;
            from.y -= (curScroll - it->second.scrollAtCapture);
            return lerpRect(from, target, f);
        }
    }
    return target;
}

Rect SafariumApp::overviewVisualPlusRect(int plusSlot, const OverviewGridLayout& g) const {
    const Rect target = g.cardRect(plusSlot);
    if (overviewReflowElapsed_ < overviewReflowDuration_ && overviewPlusReflow_) {
        const float u = clampf(overviewReflowElapsed_ / std::max(0.001f, overviewReflowDuration_), 0.0f, 1.0f);
        const float f = evalCubicBezier(u, 0.22f, 1.0f, 0.36f, 1.0f);
        const float curScroll = pageTop() + 63.0f - g.topY;
        Rect from = overviewPlusReflow_->fromRect;
        from.y -= (curScroll - overviewPlusReflow_->scrollAtCapture);
        return lerpRect(from, target, f);
    }
    return target;
}

SafariumApp::OverviewHit SafariumApp::hitOverviewCardAt(Vec2 pt) const {
    if (!tabOverviewOpen_ || overviewAnimating_ || pt.y < pageTop()) return {};
    if (overviewSearchRect().contains(pt)) return {};
    const Rect cb = contentBounds();
    if (pt.x < cb.x || pt.x > cb.right()) return {};
    return hitOverviewCardAt(pt, overviewVisibleTabs(), computeOverviewGrid(cb));
}

SafariumApp::OverviewHit SafariumApp::hitOverviewCardAt(
    Vec2 pt, const std::vector<int>& visible, const OverviewGridLayout& grid) const {
    // Cards wrap across one another after a close. Test in reverse paint
    // order, including the New Tab tile drawn above the last card.
    const int count = int(visible.size());
    if (overviewSearchEdit_.text.empty() && overviewVisualPlusRect(count, grid).contains(pt))
        return {.add = true};
    for (int slot = count - 1; slot >= 0; --slot) {
        const auto card = overviewVisualCardRect(slot, visible[slot], grid);
        if (!card.contains(pt)) continue;
        const Rect close{card.x + 6.f, card.y + 4.5f, 16.f, 16.f};
        return {visible[slot], bar_.tabs.size() > 1 && close.inset(-4.f).contains(pt)};
    }
    return {};
}

void SafariumApp::clearOverviewCloseAnimations() {
    overviewClosingGhosts_.clear();
    overviewReflowBySlot_.clear();
    overviewPlusReflow_.reset();
    overviewReflowElapsed_ = overviewReflowDuration_;
    overviewMiddleDownSlot_ = 0;
}

bool SafariumApp::updateOverviewAnchor() {
    const auto visible = overviewVisibleTabs();
    const auto found = std::find(visible.begin(), visible.end(), pinchCard_);
    if (found == visible.end()) return false;
    const Rect page = overviewPageRect();
    const auto grid = computeOverviewGrid(contentBounds());
    auto card = overviewVisualCardRect(int(found - visible.begin()), pinchCard_, grid);
    card.y += Metrics::kOverviewCardHeaderH;
    card.h -= Metrics::kOverviewCardHeaderH;
    if (interactiveOverview_) {
        const auto held = pinch_.resizeOverview(page, card);
        if (!held) return false;
        overviewZoomRect_ = held->frame;
        overviewCardProgress_ = held->backdrop;
    } else if (tabOverviewOpen_) {
        overviewTargetRect_ = card;
    }
    overviewAnchorDoc_ = card;
    overviewFullK_ = page.w / std::max(1.f, card.w);
    overviewKCur_ = overviewZoomRect_.w / std::max(1.f, card.w);
    return true;
}

void SafariumApp::relayoutOverviewTransition() {
    if (interactiveOverview_) {
        if (updateOverviewAnchor()) return;
        pinch_.reset();
    }
    // Finish the existing choice. A new open/close command would discard
    // the stable tab identity captured when the user chose the card.
    startOverviewTransition(tabOverviewOpen_, true, std::nullopt);
}

void SafariumApp::startOverviewTransition(bool open, bool snap, std::optional<float> velocity) {
    snap |= prefersReducedMotion();
    if (tabOverviewOpen_ == open && !snap && !overviewAnimating_) return;
    const bool transitioning = overviewAnimating_;
    overviewMiddleDownSlot_ = 0;
    if (open && !tabOverviewOpen_ && !transitioning) {
        clearOverviewCloseAnimations();
        clearOverviewReturnCache();
        overviewSearchEdit_.setText("");
        overviewScrollY_ = 0;
        ensureOverviewThumbnailsReady();
    }
    if (!open) overviewSearchFocused_ = false;
    tabOverviewOpen_ = open;
    if (!snap && !velocity) {
        bar_.setOverviewActive(open, false);
        syncNavState();
        bar_.layout(vpW_, vpH_);
    }
    if (open) dismissPopovers();

    const Rect pane = contentBounds();
    const Rect fullPage = overviewPageRect();
    if (!transitioning) {
        if (pinchCard_ < 0) pinchCard_ = bar_.selected;
        auto visible = overviewVisibleTabs();
        auto found = std::find(visible.begin(),visible.end(),pinchCard_);
        if (found == visible.end()) {
            // The Swift exit fallback rebuilds the unfiltered grid if the
            // destination card was removed by a search.
            clearOverviewCloseAnimations();
            overviewSearchEdit_.setText("");
            overviewScrollY_ = 0;
            visible = overviewVisibleTabs();
            found = std::find(visible.begin(),visible.end(),pinchCard_);
        }
        if (found == visible.end() && !visible.empty()) pinchCard_ = visible.front();
        auto grid = computeOverviewGrid(pane);
        const int index = found == visible.end() ? 0 : int(found-visible.begin());
        auto card = (!open && index < int(visible.size()))
            ? overviewVisualCardRect(index, visible[index], grid)
            : grid.cardRect(index);
        if (open || snap) clearOverviewCloseAnimations();
        overviewAnchorDoc_ = {card.x,card.y+Metrics::kOverviewCardHeaderH,card.w,
                              std::max(1.f,card.h-Metrics::kOverviewCardHeaderH)};
    }
    if (!open && !snap && pinchCard_ >= 0 && pinchCard_ < int(bar_.tabs.size()) &&
        isThumbnailableTabUrl(bar_.tabs[pinchCard_].address)) {
        if (!transitioning) overviewReturnSnapshotSlotId_ = 0;
        ensureWebTabFor(pinchCard_, bar_.tabs[pinchCard_].address);
        requestOverviewReturnSnapshotIfNeeded(pinchCard_);
    }
    overviewFullK_ = fullPage.w / std::max(1.f,overviewAnchorDoc_.w);
    const Rect target = open ? overviewAnchorDoc_ : fullPage;
    if (snap) {
        overviewAnimating_ = interactiveOverview_ = false;
        overviewElapsed_ = overviewDuration_;
        overviewKCur_ = open ? 1.f : overviewFullK_;
        overviewStartRect_ = overviewTargetRect_ = overviewZoomRect_ = target;
        overviewCardProgress_ = open ? 1.f : 0.f;
        bar_.setOverviewActive(open, true);
        pinchCard_ = -1;
        auto selectedSlot = std::exchange(overviewSelectionSlot_,0);
        if (!open && selectedSlot) {
            const int index = findTabIndexBySlotId(selectedSlot);
            if (index >= 0 && index != bar_.selected) selectTab(index);
        }
        syncNavState();
        bar_.layout(vpW_, vpH_);
        return;
    }
    const Rect current = transitioning ? overviewZoomRect_ : open ? fullPage : overviewAnchorDoc_;
    overviewStartRect_ = overviewZoomRect_ = current;
    overviewTargetRect_ = target;
    overviewKStart_ = overviewKCur_ = current.w / std::max(1.f,overviewAnchorDoc_.w);
    overviewKTarget_ = target.w / std::max(1.f,overviewAnchorDoc_.w);
    overviewCardProgress_ = clampf((overviewFullK_ - overviewKCur_) / std::max(.001f,overviewFullK_-1),0,1);
    overviewDuration_ = velocity ? .30f : (open ? .165f : .180f);
    overviewElapsed_ = 0;
    overviewReleaseVelocity_ = velocity;
    overviewAnimating_ = true;
    interactiveOverview_ = false;
}

void SafariumApp::updateFindQuery() {
    const int idx = findTabIndexBySlotId(findTabId_);
    if (idx < 0 || !webTabs_[idx].tab) return;
    auto& slot = webTabs_[idx];
    slot.findActive = slot.findTotal = 0;
    if (findBarEdit_.text.empty()) slot.tab->stopFinding();
    else slot.tab->find(findBarEdit_.text, true, false, false);
}

void SafariumApp::setFindBarOpen(bool open, bool snap) {
    snap |= prefersReducedMotion();
    findMatchPopup_.blur();
    if (open) {
        if (activeTabIsStartPage()) return;
        syncWebTabsSize();
        if (bar_.editing()) {
            auto escape = InputEvent::signal(InputEvent::KeyDown);
            escape.keyCode = KeyCode::Escape;
            bar_.input(escape);
        }
        overviewSearchFocused_ = bookmarkSearchFocused_ = historySearchFocused_ = false;
        findBarFocused_ = true;
        findBarEdit_.selectAll(time_);
        findTabId_ = webTabs_[bar_.selected].slotId;
        if (!findBarEdit_.text.empty()) updateFindQuery();
    } else {
        findBarFocused_ = false;
        int idx = findTabIndexBySlotId(findTabId_);
        if (idx >= 0 && webTabs_[idx].tab) {
            webTabs_[idx].tab->stopFinding();
            if (idx == bar_.selected) webTabs_[idx].tab->setFocus(true);
        }
        findTabId_ = 0;
    }
    if (findBarOpen_ == open && !snap) return;
    findBarOpen_ = open;
    if (snap) {
        findBarHiding_ = false;
        findBarElapsed_ = 1.0f;
        findBarSlideY_ = open ? 0.0f : -Metrics::kFindBarH;
        findBarAlpha_ = open ? 1.0f : 0.0f;
        resizeWebTabs();
        return;
    }
    // A quick reversal continues from the presentation position.
    findSlideFrom_ = findBarSlideY_;
    findAlphaFrom_ = findBarAlpha_;
    findBarElapsed_ = 0.f;
    findBarHiding_ = !open;
    resizeWebTabs();
}

void SafariumApp::dismissPopovers() {
    privacyPopoverOpen_ = false;
    setEditPopoverOpen(false);
    privacySheetOpen_ = false;
    setWebsiteSettingsOpen(false);
    setExtensionPopoverIdx(-1);
    bar_.downloads.close();
    bar_.input(InputEvent::signal(InputEvent::PointerLeave));
    if (bar_.editing()) {
        InputEvent esc{};
        esc.type = InputEvent::KeyDown;
        esc.keyCode = KeyCode::Escape;
        bar_.input(esc);
    }
}

float SafariumApp::currentSidebarProgress() const { return clampf(sidebarProgress_, 0.0f, 1.0f); }
float SafariumApp::currentSidebarVisibleW() const { return Metrics::kSidebarWidth * currentSidebarProgress(); }

Rect SafariumApp::contentBounds() const {
    float sbW = currentSidebarVisibleW() + railWidth_;
    return {sbW, 0.0f, std::max(200.0f, vpW_ - sbW), vpH_};
}

Rect SafariumApp::startPageEditButtonRect() const {
    return {vpW_ - Metrics::kEditBtnRightPad - Metrics::kEditBtnW,
            vpH_ - Metrics::kEditBtnBottomPad - Metrics::kEditBtnH,
            Metrics::kEditBtnW, Metrics::kEditBtnH};
}

Rect SafariumApp::editPopoverBoxRect() const {
    Rect editBtn = startPageEditButtonRect();
    const float w = 278.f, h = startSections().back().y + 124.f;
    float x = clampf(editBtn.right() - w, 12.0f, vpW_ - w - 12.0f);
    float y = std::max(8.f, editBtn.y - h - 11.f);
    return {x, y, w, h};
}

static Rect wallpaperGalleryRect(const Rect& box) {
    return {box.x + 16.0f, box.bottom() - 94.0f, box.w - 32.0f, 68.0f};
}

static Rect wallpaperGalleryTile(const Rect& gallery, int slot, float offset) {
    return {gallery.x + slot * 114.0f - offset, gallery.y, 104.0f, 64.0f};
}

Rect SafariumApp::websiteSettingsBoxRect() const {
    Rect activeR = bar_.tabRect(bar_.selected);
    const float anchorX = activeR.w > 1 ? activeR.center().x : vpW_ * .5f;
    const float w = 360, h = 350;
    return {clampf(anchorX - w * .5f, 12, std::max(12.f, vpW_ - w - 12)),
            (activeR.h > 1 ? activeR.bottom() : Metrics::kToolbarHeight) + 11, w, h};
}

PopoverTransform SafariumApp::websiteSettingsTransform(Rect box) const {
    const Rect tab = bar_.tabRect(bar_.selected);
    const float minBeakX = box.x + std::min(26.f, box.w * 0.5f);
    const float maxBeakX = box.right() - std::min(26.f, box.w * 0.5f);
    const float beakX = clampf(tab.w > 1 ? tab.center().x : box.center().x, minBeakX, maxBeakX);
    const Vec2 beak{beakX, box.y - 11};
    return makePopoverTransform(beak, clampf(websiteSettingsAnim_.value, 0.f, 1.1f), 0.f);
}

void SafariumApp::layoutWebsiteSettingsPopups(Rect box, const PopoverTransform& transform) {
    wsZoomPopup_.frame = transform.rect({box.x + 146, box.y + 112, 196, 24});
    constexpr float rows[] = {142, 172, 220, 250, 280, 310};
    for (size_t i = 0; i < wsPolicyPopups_.size(); ++i)
        wsPolicyPopups_[i].frame = transform.rect({box.x + 146, box.y + rows[i], 196, 24});
}

Rect SafariumApp::overviewSearchRect() const {
    return {vpW_ - 9.0f - Metrics::kOverviewSearchW,
            pageTop() + 8.0f,
            Metrics::kOverviewSearchW, Metrics::kOverviewSearchH};
}

namespace {
struct FindBarLayout {
    Rect match, search, nav, prev, next, done, clear;
    explicit FindBarLayout(Rect bar) {
        constexpr float fixed = 102 + 6 + 8 + 40 + 6 + 54;
        const float width = clampf(bar.w - fixed - 32, 180, 482);
        const float x = std::round(bar.center().x - (width + fixed) * .5f);
        const float y = bar.center().y;
        match = {x, y - 11, 102, 22};
        search = {match.right() + 6, y - 11, width, 22};
        nav = {search.right() + 8, y - 12, 40, 24};
        prev = {nav.x, nav.y, 20, nav.h};
        next = {prev.right(), nav.y, 20, nav.h};
        done = {nav.right() + 6, nav.y, 54, nav.h};
        clear = {search.right() - 21, y - 7, 14, 14};
    }
};
}

Rect SafariumApp::findBarRect() const {
    Rect cb = contentBounds();
    return {cb.x, describedBannerBounds().bottom() + findBarSlideY_, cb.w, Metrics::kFindBarH};
}

Rect SafariumApp::privacyShowMoreRect() const {
    const auto layout = startLayout(startPageVisualScrollY());
    return {layout.x + 20, layout.privacyY + 50 + Metrics::kPrivacyCardH - 31, 84, 22};
}

bool SafariumApp::hasActiveDownloads(uint64_t slotId) const {
    return slotId && std::any_of(cefDownloadTracks_.begin(), cefDownloadTracks_.end(),
        [slotId](const auto& entry) { return entry.second.sourceSlot == slotId; });
}

void SafariumApp::transferTabDownloads(uint64_t slot, SafariumApp& target, uint64_t targetSlot) {
    if (!slot) return;
    for (auto it = cefDownloadTracks_.begin(); it != cefDownloadTracks_.end();) {
        if (it->second.sourceSlot != slot) { ++it; continue; }
        const auto id = it->first;
        auto track = cefDownloadTracks_.extract(it++);
        track.mapped().sourceSlot = targetSlot;
        target.cefDownloadTracks_.insert(std::move(track));

        // The same CEF browser will report its next update to the new
        // window. Retarget the existing row before switching callbacks.
        if (privateMode_) {
            const int row = bar_.downloads.transferRow(windowIdentity_, id);
            if (row < 0) continue;
            auto entry = bar_.downloads.entries[row];
            bar_.downloads.eraseRow(row);
            entry.sourceWindow = target.windowIdentity_;
            target.bindDownloadActions(entry);
            target.bar_.downloads.updateTransfer(std::move(entry), 0);
            continue;
        }
        for (auto* window : profile_->browserWindows) {
            if (window != this && !sharesDownloadsWith(*window)) continue;
            auto& panel = window->bar_.downloads;
            const int row = panel.transferRow(windowIdentity_, id);
            if (row < 0) continue;
            auto& entry = panel.entries[row];
            entry.sourceWindow = target.windowIdentity_;
            window->bindDownloadActions(entry);
        }
    }
}

void SafariumApp::transferWindowDownloads() {
    if (privateMode_ || profile_->terminating || cefDownloadTracks_.empty()) return;
    for (auto* peer : profile_->browserWindows) {
        if (!sharesDownloadsWith(*peer) || !canTransferTabTo(*peer)) continue;
        // A tab may already have been closed while its file was downloading.
        // Keep only the initiating browsers, with no page or window callbacks.
        for (auto& slot : webTabs_)
            if (hasActiveDownloads(slot.slotId)) closeOrKeepDownloading(slot);
        for (auto& [slot, browser] : downloadBrowsers_) {
            if (!browser || !hasActiveDownloads(slot)) continue;
            const auto next = peer->nextTabSlotId_++;
            transferTabDownloads(slot, *peer, next);
            browser->setCallbacks(peer->downloadCallbacks(next));
            peer->downloadBrowsers_.emplace(next, std::move(browser));
        }
        return;
    }
}

WebTabCallbacks SafariumApp::downloadCallbacks(uint64_t slot) {
    WebTabCallbacks callbacks;
    callbacks.privateMode = privateMode_;
    callbacks.onDownloadUpdated = callbacksForTab(slot).onDownloadUpdated;
    return callbacks;
}

void SafariumApp::closeOrKeepDownloading(WebTabSlot& slot) {
    cancelDownloadPrompts(slot.slotId);
    if (!slot.tab) return;
    if (!hasActiveDownloads(slot.slotId)) {
        slot.tab->close();
        return;
    }

    // Chromium delivers progress and pause/cancel controls through the initiating
    // browser. Unload the page and keep only the transfer callback until it ends.
    slot.tab->setCallbacks(downloadCallbacks(slot.slotId));
    slot.tab->setFocus(false);
    slot.tab->setTabActive(false);
    slot.tab->syncNativeChildView(tabWindowHandle_, {}, {}, false);
    if (!slot.awaitingLinkCommit) slot.tab->navigate("about:blank");
    downloadBrowsers_.emplace(slot.slotId, std::move(slot.tab));
}

void SafariumApp::processDownloadTabs() {
    // Tab removal can change selection and destroy a CEF browser. Defer it
    // until the callback returns, then recheck that the same tab is still blank.
    for (auto sid : std::exchange(pendingDownloadTabClosures_, {})) {
        const int i = findTabIndexBySlotId(sid);
        if (i < 0 || bar_.tabs.size() <= 1 || bar_.tabs[i].pinned ||
            isShellNativeAddress(bar_.tabs[i].address) || !webTabs_[i].awaitingLinkCommit)
            continue;
        if (std::any_of(pendingDownloadPrompts_.begin(), pendingDownloadPrompts_.end(),
                        [sid](const auto& prompt) { return prompt.slot == sid; })) continue;
        removeTab(i, false);
    }
    std::erase_if(downloadBrowsers_, [this](const auto& entry) {
        return !hasActiveDownloads(entry.first);
    });
}

bool SafariumApp::hasActiveGlassOverlay() const {
    return bar_.menuOpen() || bar_.downloads.isOpen() || bar_.editing() ||
        sidebarMenu_.isOpen() || favoritesMenu_.isOpen() || historyMenu_.isOpen() ||
        startMenu_.isOpen() || webContextMenu_.isOpen() || shareMenu_.isOpen() ||
        privacyPopoverOpen_ || websiteSettingsOpen_ || editPopoverOpen_ ||
        activeExtensionPopoverIdx_ >= 0 || notifyPanel_.isOpen() ||
        describeSheet_.isOpen() || describedEditorSheet_.isOpen() ||
        extensionManagementAlert_.isRendered() ||
        customizeSheet_.isOpen() || settingsSheetOpen_ || privacySheetOpen_ ||
        jsAlert_.isRendered() || formResubmitAlert_.isRendered() || appLinkAlert_.isRendered() || storageAlert_.isRendered() ||
        httpWarningAlert_.isRendered() || permissionAlert_.isRendered();
}

void SafariumApp::setFavoriteOption(bool held) {
    if (startOption_ == held) return;
    startOption_ = held;
    favoriteJiggle_.set(held, prefersReducedMotion());
    wakeDisplay();
}

void SafariumApp::tick(float dt) {
    ensureOwnTabWindowHandle();
    if (!hoveredLink_.empty()) {
        linkOpacity_.step(dt, easeOut);
        if (linkOpacity_.target == 0 && linkOpacity_.elapsed >= linkOpacity_.duration) hoveredLink_.clear();
    }
#ifdef __APPLE__
    trackWindowPlacement();
#endif
    if (welcome_ && welcome_->tick(dt, prefersReducedMotion())) releaseWelcome();
    if (!pendingRestoredWindows_.empty()) restorePendingSecondaryWindows();
    if (closeAfterTabDrop_) {
        if (!closeWindow()) restoreSingleTabWindow();
        return;
    }
    if (clearHistorySheet_.isRendered()) historyActions_.tick(dt, prefersReducedMotion());
    if (fileDialogSheet_.isRendered() && importScan_) importActions_.tick(dt, prefersReducedMotion());
    syncCrossWindowTabDrag();
    syncSingleTabDrag(dt);
    if (privacyPopoverOpen_ || privacyPopoverAnim_.value > .02f) {
        protectionSwitch_.animated = !prefersReducedMotion();
        protectionSwitch_.tick(dt);
        privacyReportButton_.tick(dt, prefersReducedMotion());
        privacyWebsiteButton_.tick(dt, prefersReducedMotion());
    }
    if (privacySheet_.isOpen()) {
        settingsUI_.reportSettingsBtn.tick(dt, prefersReducedMotion());
        settingsUI_.reportClearBtn.tick(dt, prefersReducedMotion());
        settingsUI_.reportSegSpring.target = settingsUI_.reportSegDragging ? settingsUI_.reportSegDragPos : float(privacyTabMode_);
        settingsUI_.reportSegLift.target = settingsUI_.reportSegDragging ? 1.f : 0.f;
        if (prefersReducedMotion()) {
            settingsUI_.reportSegSpring.snap(settingsUI_.reportSegSpring.target);
            settingsUI_.reportSegLift.snap(settingsUI_.reportSegLift.target);
        } else if (dt > 0.f) {
            const float clampedDt = std::min(dt, 0.05f);
            settingsUI_.reportSegSpring.step(clampedDt);
            settingsUI_.reportSegLift.step(clampedDt);
        }
    }
    if (settingsSheet_.isOpen()) {
        settingsToolbar_.tick(dt, prefersReducedMotion());
        tickSettingsAnimations(dt);
        if (settingsTab_ == 3) {
            settingsWebsiteScroll_.tick(dt);
            settingsUI_.websiteSidebar.tick(dt);
        }
        if (settingsTab_ == 11) profilesSettingsPane_.tick(dt, prefersReducedMotion());
        syncSettingsWindowPane();
        settingsPaneOpacity_.step(dt, easeOut);
    }
    if (profilesRevision_ != profile_->profiles.revision()) {
        syncProfileToolbarBadge();
        refreshExtensionButtons();
        syncStoresToUi();
    }
    const auto wallNow = std::chrono::steady_clock::now();
    const float rawWallDt = (lastTickWallClock_.time_since_epoch().count() > 0)
        ? std::chrono::duration<float>(wallNow - lastTickWallClock_).count()
        : dt;
    lastTickWallClock_ = wallNow;
    dt = clampf(dt, 0.001f, 0.05f);
    time_ += dt;
    if (time_ >= nextTranslateDynamicCheck_ && bar_.selected >= 0 && bar_.selected < int(webTabs_.size())) {
        nextTranslateDynamicCheck_ = time_ + 1.5f;
        auto& activeSlot = webTabs_[bar_.selected];
        if (activeSlot.tab && !activeSlot.translatedTargetLang.empty() && !activeSlot.translateBusy) {
            const uint64_t sid = activeSlot.slotId;
            const uint64_t gen = activeSlot.translateGeneration;
            Json checkArgs = Json::object();
            checkArgs["expression"] = Json("!!(window.__sxTranslate && window.__sxTranslate.hasDynamicPending())");
            checkArgs["returnByValue"] = Json(true);
            activeSlot.tab->requestPageInfo("Runtime.evaluate", checkArgs, [this, sid, gen](Json resp) {
                const int idx = findTabIndexBySlotId(sid);
                if (idx < 0 || idx >= int(webTabs_.size())) return;
                auto& s = webTabs_[idx];
                if (s.translateGeneration != gen || s.translatedTargetLang.empty() || s.translateBusy) return;
                if (resp.get("result").get("value").asBool(false)) {
                    pumpNextTranslateBatch(sid, gen);
                }
            });
        }
    }
#ifdef __APPLE__
    if (bar_.selected >= 0 && bar_.selected < int(webTabs_.size())) {
        auto& activeSlot = webTabs_[bar_.selected];
        if (activeSlot.pendingSettleSnapshotAt > 0.f && time_ >= activeSlot.pendingSettleSnapshotAt) {
            activeSlot.pendingSettleSnapshotAt = 0.f;
            if (activeSlot.tab && activeSlot.tab->hasNativeChildView() && !activeSlot.isLoading)
                activeSlot.tab->requestBackgroundSnapshot();
        }
    }
    if (tabWindowHandle_ != 0) {
        const bool nativeFs = safarium::macWindowIsFullScreen(tabWindowHandle_);
        const bool allowFsToolbar = windowCfg_.macOSNativeWindowButtons && !webFullscreen_;
        const float fsReveal = safarium::macSyncFullScreenTitlebar(tabWindowHandle_, allowFsToolbar);
        const bool wantFsInset = nativeFs && allowFsToolbar;
        const float targetReveal = wantFsInset ? fsReveal : 1.f;
        if (bar_.nativeFullScreen != wantFsInset ||
            std::fabs(bar_.fullScreenTitlebarReveal - targetReveal) > 0.002f) {
            bar_.nativeFullScreen = wantFsInset;
            bar_.fullScreenTitlebarReveal = targetReveal;
            bar_.layout(vpW_, vpH_);
            wakeDisplay();
        }
    }
    {
        const bool wantOverlayBackdrop = hasActiveGlassOverlay() &&
            !activeTabIsStartPage() && !activeTabIsHistoryPage() &&
            !tabOverviewOpen_ && !webFullscreen_ && !swipe_.visuals() &&
            bar_.selected >= 0 && bar_.selected < int(webTabs_.size()) &&
            webTabs_[bar_.selected].tab && webTabs_[bar_.selected].tab->hasNativeChildView() &&
            !webTabs_[bar_.selected].failure.error();
        const uint64_t targetSlotId = wantOverlayBackdrop ? webTabs_[bar_.selected].slotId : 0;
        if (overlayBackdropSlotId_ != targetSlotId) {
            if (overlayBackdropSlotId_ != 0) {
                int oldIdx = findTabIndexBySlotId(overlayBackdropSlotId_);
                if (oldIdx >= 0 && oldIdx < int(webTabs_.size()) && webTabs_[oldIdx].tab) {
                    webTabs_[oldIdx].tab->setLiveBackdropStreaming(false);
                }
            }
            overlayBackdropSlotId_ = targetSlotId;
            if (targetSlotId != 0) {
                // The glass backdrop stream is only 640px wide. Retain the
                // current entry at display resolution before it takes over.
                auto& active = webTabs_[bar_.selected];
                if (!active.isLoading) rememberTabPreview(active);
                active.tab->setLiveBackdropStreaming(true);
            }
        }
    }
#endif
    if (idleSleepRequested_ && rawWallDt > dt + 0.05f && !dust_.active()
#ifdef __APPLE__
        && !(fullscreenExitFrame_ && time_ < fullscreenExitDeadline_)
#endif
    ) {
        const float extraIdle = std::min(rawWallDt - dt, 60.0f);
        time_ += extraIdle;
        bar_.advanceIdleClock(extraIdle);
    }
    idleSleepRequested_ = false;
    tickPrivateLock(dt);
    tickAIGate();
    if (appLinkSlotId_ && (privateLocked_ || bar_.selected < 0 || findTabIndexBySlotId(appLinkSlotId_) != bar_.selected))
        appLinkAlert_.dismiss();
    for (auto* alert : {&extensionManagementAlert_, &settingsUI_.helpAlert, &clearHistoryHelpAlert_,
                        &jsAlert_, &aiGateAlert_, &privatePreferenceAlert_, &httpWarningAlert_,
                        &formResubmitAlert_, &appLinkAlert_, &storageAlert_}) alert->tryPresent();
    tickExtensionInstall();
    tickDescribedGeneration();
    tickDescribePanel(dt);
    if ((settingsSheet_.isOpen() || auxiliaryWindow_ == AuxiliaryWindow::Settings) && settingsTab_ == 4) {
        extensionSettingsScroll_.tick(dt);
        extensionDetailScroll_.tick(dt);
        if (auto state = settingsUI_.extDetails) {
            for (auto& [_, f] : state->feedback) {
                f.focus.tick(dt);
                f.hover.tick(dt);
                f.clear.tick(dt);
            }
        }
    }
    if (describedEditorSheet_.isOpen()) {
        describedEditorScroll_.tick(dt);
        const bool reduced = prefersReducedMotion();
        settingsUI_.describedDeleteBtn.tick(dt, reduced);
        settingsUI_.describedCancelBtn.tick(dt, reduced);
        settingsUI_.describedSaveBtn.tick(dt, reduced);
    }
    if (sidebarOpen_ && sidebarMode_ == SidebarMode::Bookmarks) {
        const bool reduced = prefersReducedMotion();
        const bool inViewport = sidebarLayout_.viewport.contains(mouse_);
        bookmarkTopics_.tick(dt, inViewport && bookmarkTopics_.frame.contains(mouse_), reduced);
        bookmarkRecent_.tick(dt, inViewport && bookmarkRecent_.frame.contains(mouse_), reduced);
    } else {
        bookmarkTopics_.hoverAlpha = 0.f;
        bookmarkRecent_.hoverAlpha = 0.f;
    }
    if (privateLocked_) {
        WebEngine::shared().pumpMessageLoop();
        for (auto& slot : webTabs_) if (slot.tab) slot.tab->expirePageRequests();
        return;
    }
    if (jsDialogSlotId_ && findTabIndexBySlotId(jsDialogSlotId_) < 0) dismissJsDialog(jsDialogSlotId_);
    showNextJsDialog();
    showNextPermission();
    if (fileDialogSlotId_ && findTabIndexBySlotId(fileDialogSlotId_) < 0) {
        if (nativeFileDialogPending_) cancelFileDialog();
        if (isFileDialogOpen()) answerFileDialog({});
    }
    if (importScanning_ && importScanFuture_.valid() &&
        importScanFuture_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        try { importScan_ = importScanFuture_.get(); }
        catch (const std::exception&) { importScan_.emplace(); importScan_->error = "Could not read browsing data."; }
        importScanning_ = false;
        for (int i = 0; i < 4; ++i) {
            importSelection_[i] = importItemCount(i) > 0;
            importCheckAnim_[i] = importSelection_[i] ? 1.f : 0.f;
        }
        bookmarkFileError_ = importScan_->error;
        if (importNeedsAccess()) {
            const auto browser = selectedBrowserProfiles_.empty() ? std::string("browser") : selectedBrowserProfiles_.front().browser;
            bookmarkFileError_ = "Allow Full Disk Access for Safarium to read protected " + browser + " data.";
        } else if (!hasImportData() && bookmarkFileError_.empty())
            bookmarkFileError_ = "No importable bookmarks, history, or extensions were found.";
        else if (bookmarkFileError_.empty()) {
            std::vector<std::string> incompatible;
            for (const auto& candidate : importScan_->extensions) if (!candidate.compatibility.isImportable()) incompatible.push_back(candidate.name);
            if (!incompatible.empty()) {
                bookmarkFileError_ = "Incompatible extensions skipped: " + incompatible[0];
                if (incompatible.size() > 1) bookmarkFileError_ += ", " + incompatible[1];
                if (incompatible.size() > 2) bookmarkFileError_ += " +" + std::to_string(incompatible.size() - 2) + " more";
                bookmarkFileError_ += ".";
            }
        }
    }
    if (importJob_) {
        importJob_->advance();
        if (importJob_->finished()) {
            if (importJob_->failures() && importScan_) {
                // Keep only failed packages selected so retry never repeats successful imports.
                importScan_->accessBlocked = false;
                importScan_->extensions = importJob_->failedCandidates();
                for (int i = 0; i < 4; ++i) {
                    importSelection_[i] = i == 3;
                    importCheckAnim_[i] = importSelection_[i] ? 1.f : 0.f;
                }
                bookmarkFileError_ = "Could not install " + importScan_->extensions.front().name;
                if (importJob_->failures() > 1)
                    bookmarkFileError_ += " and " + std::to_string(importJob_->failures() - 1) + " more";
                bookmarkFileError_ += ". Select Import to retry.";
                importJob_.reset();
            } else {
                if (welcome_) welcome_->importFinished(true);
                answerFileDialog({});
            }
        } else if (!importJob_->status().empty()) bookmarkFileError_ = importJob_->status();
    }

    WebEngine::shared().pumpMessageLoop();
    for (const auto& [sid, action] : std::exchange(pendingDevToolsActions_, {}))
        handleDevToolsAction(sid, action);
    syncDevToolsWindows();
    for (auto& slot : webTabs_) if (slot.tab) slot.tab->expirePageRequests();
    updateNotifications();
    swipe_.tick(dt);
    if (!swipe_.isTrackingOrAnimating()) swipeSourceCapture_.reset();
    stepScroll();
    dust_.tick(time_);
    websiteData_.tick(dt);
    if (!swipe_.visuals()) swipeDestination_ = {};
    overshoot_.step(dt);
    if (!activeTabIsStartPage() && !activeTabIsHistoryPage() && bar_.selected >= 0 && bar_.selected < int(webTabs_.size())) {
        auto& slot = webTabs_[bar_.selected];
        if (slot.tab && slot.failure.takeRecovery()) slot.tab->reloadAfterRenderProcessTermination(slot.url);
    }
    if (const float height = pageBannerBounds().h + applicationMenuBarInset(); lastBannerHeight_ != height) {
        lastBannerHeight_ = height;
        resizeWebTabs();
    }
    {
        decltype(pendingPrivateExtNavs_) extNavs;
        {
            std::lock_guard<std::mutex> lk(pendingPrivateExtNavMu_);
            extNavs.swap(pendingPrivateExtNavs_);
        }
        for (const auto& [sid, nextUrl] : extNavs) {
            const int idx = findTabIndexBySlotId(sid);
            if (idx < 0 || idx >= int(bar_.tabs.size())) continue;
            bar_.tabs[idx].address = nextUrl;
            ensureWebTabFor(idx, nextUrl, true);
            if (idx == bar_.selected) resizeWebTabs();
        }
    }
    {
        decltype(pendingNewTabUrls_) urls;
        {
            std::lock_guard<std::mutex> lk(pendingNewTabMu_);
            urls.swap(pendingNewTabUrls_);
        }
        for (const auto& [opener, u, where] : urls) {
            const int source = findTabIndexBySlotId(opener);
            if (source < 0) continue;
            // Chromium requests a foreground tab when the document leaves a
            // drop unhandled. Only redirect that specific navigation.
            if (pendingDrop_.slot == opener && source == bar_.selected &&
                where == OpenDisposition::Foreground && pendingDrop_.url == u &&
                std::chrono::steady_clock::now() < pendingDrop_.expires) {
                pendingDrop_ = {};
                navigateActiveTab(u, "", false);
                continue;
            }
            auto& settings = settingsStore_.data();
            if (where == OpenDisposition::Window || where == OpenDisposition::PrivateWindow ||
                (where == OpenDisposition::Default && settings.openPagesInTabs == 2)) {
                auto child = std::make_shared<SafariumApp>(privateMode_ || where == OpenDisposition::PrivateWindow,
                                                           profile_, activeProfileId_);
                if (openWindow(child,WindowKind::Independent)) { child->navigateActiveTab(u, "", true); continue; }
                if (where == OpenDisposition::PrivateWindow && !privateMode_) continue;
            }
            bool activate = where == OpenDisposition::Background ? settings.activateNewTabs :
                            where == OpenDisposition::Foreground ? !settings.activateNewTabs : true;
            openLinkInTab(opener,u,activate,true);
        }
    }
    {
        const double now = notificationTime();
        for (int i = 0; i < int(webTabs_.size()); ++i) {
            auto& slot = webTabs_[i];
            if (!slot.tab) continue;
            if (slot.reader && slot.reader->failed()) {
                resetReaderState(i);
                wakeDisplay();
            } else if (slot.reader && !slot.readerMode && slot.reader->opened() && i < int(bar_.tabs.size())) {
                if (readerDocumentEligible(i)) bar_.tabs[i].readerActive = slot.readerMode = true;
                else resetReaderState(i);
                wakeDisplay();
            }
            if (slot.readerRecheckAt > 0.0 && now >= slot.readerRecheckAt) {
                slot.readerRecheckAt = 0.0;
                if (!slot.isLoading && !slot.readerAvailable && !slot.readerMode) {
                    refreshReaderAvailability(i, true);
                }
            }
            const bool consumed = slot.tab->consumeFrame(slot.frame);
            const bool snapshotDue = i != bar_.selected &&
                ((slot.bgSnapshotDueAt > 0 && now >= slot.bgSnapshotDueAt) ||
                 (slot.bgSnapshotRetryAt > 0 && now >= slot.bgSnapshotRetryAt));
            const std::string& tabUrl = i < int(bar_.tabs.size()) ? bar_.tabs[i].address : slot.url;
            const bool hasPendingBgSnap = slot.bgSnapshotDueAt > 0.0 || slot.bgSnapshotRetryAt > 0.0;
            const bool needsInitialThumb = (!slot.isLoading || !slot.thumbnail) &&
                                           (!slot.thumbnail || slot.persistedThumbnailUrl != tabUrl) &&
                                           isThumbnailableTabUrl(tabUrl);
            const bool checkMeaningful = slot.frame && (snapshotDue || (consumed && (hasPendingBgSnap || needsInitialThumb)));
            const bool meaningful = checkMeaningful && isMeaningfulThumbnailFrame(slot.frame);
            if (consumed && i == bar_.selected) revealSwipeIfReady(slot);
            if (consumed && meaningful) {
                slot.bgSnapshotDueAt = 0.0;
                slot.bgSnapshotRetryAt = 0.0;
                if (!slot.isLoading || !slot.thumbnail) {
                    updateAndPersistThumbnail(i, false);
                    if (i != bar_.selected) releaseBackgroundTabFrame(i);
                }
            }
            if (i == bar_.selected) continue;
            if (slot.frame && slot.thumbnail && !slot.thumbnailStale && slot.persistedThumbnailUrl == tabUrl) {
                releaseBackgroundTabFrame(i);
            }
            if (slot.bgSnapshotDueAt > 0.0 && now >= slot.bgSnapshotDueAt) {
                slot.bgSnapshotDueAt = 0.0;
                if (!meaningful && (!slot.thumbnail || slot.thumbnailStale) && !slot.failure.error())
                    requestSlotBackgroundSnapshot(i, true);
            } else if (slot.bgSnapshotRetryAt > 0.0 && now >= slot.bgSnapshotRetryAt) {
                slot.bgSnapshotRetryAt = 0.0;
                if (!meaningful && (!slot.thumbnail || slot.thumbnailStale) && !slot.failure.error() && slot.bgSnapshotRetries < 3) {
                    ++slot.bgSnapshotRetries;
                    requestSlotBackgroundSnapshot(i, true);
                }
            }
        }
    }
    syncTabLayout();
    layoutAlternateTabs();
    separateStrip_.tick(dt);
    verticalRail_.tick(dt);
    if (customizeSheet_.isOpen() || bar_.customizing || customizeSheet_.animatingDrag())
        customizeSheet_.tick(dt, prefersReducedMotion());
    if (bar_.customizing && !customizeSheet_.isOpen()) {
        bar_.customizing = false;
        bar_.layout(vpW_, vpH_);
    }
    bar_.tick(dt);
    sidebarMenu_.tick(dt);
    {
        const bool animChecks = !prefersReducedMotion();
        if (websiteSettingsOpen_ || websiteSettingsAnim_.value > 0.01f) {
            stepCheckboxAnim(wsCheckAnim_[0], wsContentBlockers_, dt, 0.14f, animChecks);
            stepCheckboxAnim(wsCheckAnim_[1], wsAdaptiveDark_, dt, 0.14f, animChecks);
        }
        if (editPopoverOpen_ || editPopoverAnim_.value > 0.01f) {
            stepStartRows(dt);
            const auto rows = startSections();
            for (int i = 0; i < startSectionCount; ++i)
                stepCheckboxAnim(editCheckAnim_[i], settingsStore_.data().*rows[i].preference, dt, 0.14f, animChecks);
        }
        if (fileDialogSheet_.isOpen() && importScan_) {
            for (int i = 0; i < 4; ++i)
                stepCheckboxAnim(importCheckAnim_[i], importSelection_[i], dt, 0.14f, animChecks);
        }
    }
    if (extensionsRevision_ != profile_->extensionsRevision) {
        setExtensionPopoverIdx(-1);
        refreshExtensionButtons();
    }
    if (closeExtensionRequested_) setExtensionPopoverIdx(-1);
    syncExtensionActions();
    favoritesMenu_.tick(dt);
    startMenu_.tick(dt);
    const float favoriteTarget = (startShowAll_ || startPress_.dragging) ? 1.f : 0.f;
    if (!startFavoritesExpansion_.initialized) startFavoritesExpansion_.snap(0.f);
    if (prefersReducedMotion()) startFavoritesExpansion_.snap(favoriteTarget);
    else {
        if (startFavoritesExpansion_.target != favoriteTarget) startFavoritesExpansion_.animateTo(favoriteTarget, .28f);
        startFavoritesExpansion_.step(dt, [](float t) { return evalCubicBezier(t, .22f, 1.f, .36f, 1.f); });
    }
    const auto easeLift = [](float t) { return evalCubicBezier(t, .22f, 1.f, .36f, 1.f); };
#if defined(_WIN32) || defined(__linux__)
    // The desktop host can consume bare Alt without sending a key event.
    if (drewFavorites_ && bar_.active() && tabWindowHandle_)
        if (auto held = desktopAltHeld()) setFavoriteOption(*held);
#endif
    favoriteJiggle_.set(startOption_, prefersReducedMotion());
    favoriteJiggle_.tick(dt);
    for (auto* exits : {&startFavoriteExits_, &addressFavoriteExits_}) {
        if (prefersReducedMotion()) exits->clear();
        for (auto& exit : *exits) exit.opacity.tick(dt);
        std::erase_if(*exits, [](const FavoriteExit& exit) { return !exit.opacity.running(); });
    }
    for (auto* grid : {&tileMotion_, &addressTileMotion_}) {
        for (auto& motion : *grid) {
            if (prefersReducedMotion()) {
                if (motion.x.initialized) motion.x.snap(motion.x.target);
                if (motion.y.initialized) motion.y.snap(motion.y.target);
                if (motion.lift.initialized) motion.lift.snap(motion.lift.target);
            } else {
                motion.x.step(dt, easeFocusRing);
                motion.y.step(dt, easeFocusRing);
                motion.lift.step(dt, easeLift);
            }
        }
    }
    if (savedPagesRevision_ != profile_->savedPagesRevision) syncStoresToUi();
    if (!pendingDownloadTabClosures_.empty() || !downloadBrowsers_.empty()) processDownloadTabs();
    pollDownloadDockFlights();
#if !defined(__APPLE__)
    downloadFlight_.tick(dt, prefersReducedMotion(), [this]() { bar_.triggerDownloadBounce(); });
#endif
    darkMix_.step(dt, easeTint);
    if (bar_.editing() && addressQuery_.find_first_not_of(" \t\r\n") == std::string::npos) {
        const float addrTarget = (addressPopoverShowAll_ || addressFavPress_.dragging) ? 1.f : 0.f;
        if (prefersReducedMotion()) addressPopoverExpand_.snap(addrTarget);
        else if (!addressPopoverExpand_.initialized || addressPopoverExpand_.target != addrTarget)
            addressPopoverExpand_.animateTo(addrTarget, .28f);
    } else if (addressRecentDetail_.active()) {
        closeRecentDetail(true, true);
    }
    if (!activeTabIsStartPage() && startRecentDetail_.active()) closeRecentDetail(false, true);
    auto stepDetailSpring = [&](RecentDetailState& d) {
        const float target = d.open ? 1.f : 0.f;
        if (prefersReducedMotion()) {
            d.progress.snap(target);
        } else {
            d.progress.target = target;
            d.progress.step(dt);
            if (std::fabs(d.progress.value - target) < 0.001f && std::fabs(d.progress.velocity) < 0.002f)
                d.progress.snap(target);
        }
    };
    stepDetailSpring(startRecentDetail_);
    stepDetailSpring(addressRecentDetail_);
    addressPopoverExpand_.step(dt, easeFocusRing);
    if (bar_.editing() && addressQuery_.find_first_not_of(" \t\r\n") == std::string::npos)
        updateAddressFavoritesHeight();

    if (sidebarAnimElapsed_ < 0.35f) {
        sidebarAnimElapsed_ = std::min(0.35f, sidebarAnimElapsed_ + dt);
        float e = criticallyDampedProgress(sidebarAnimElapsed_, 0.35f, 20.5f);
        sidebarProgress_ = lerpf(sidebarAnimStart_, sidebarAnimTarget_, e);
        if (sidebarAnimElapsed_ >= 0.35f) {
            sidebarProgress_ = sidebarAnimTarget_;
            if (sidebarOpen_) resizeWebTabs();
        }
    } else {
        sidebarProgress_ = sidebarAnimTarget_;
    }

    if (prefersReducedMotion()) {
        editPopoverAnim_.snap(editPopoverOpen_ ? 1.f : 0.f);
        privacySheetAnim_.snap(privacySheetOpen_ ? 1.f : 0.f);
        websiteSettingsAnim_.snap(websiteSettingsOpen_ ? 1.f : 0.f);
        privacyPopoverAnim_.snap(privacyPopoverOpen_ ? 1.f : 0.f);
        extensionPopoverAnim_.snap(activeExtensionPopoverIdx_ >= 0 ? 1.f : 0.f);
    } else {
        stepPopoverSpring(editPopoverAnim_, editPopoverOpen_, dt);
        stepPopoverSpring(privacySheetAnim_, privacySheetOpen_, dt);
        stepPopoverSpring(websiteSettingsAnim_, websiteSettingsOpen_, dt);
        stepPopoverSpring(privacyPopoverAnim_, privacyPopoverOpen_, dt);
        stepPopoverSpring(extensionPopoverAnim_, activeExtensionPopoverIdx_ >= 0, dt);
    }
    if (activeExtensionPopoverIdx_ < 0 && extensionPopoverAnim_.value <= .02f) {
        closingExtensionPopover_.reset();
        extensionPopupFrame_ = {};
    }

    overviewSearchFocusAnim_.target = overviewSearchFocused_ ? 1.0f : 0.0f;
    startScroll_.tick(dt);
    scrollY_ = startScroll_.offset().y;
    float sbW = currentSidebarVisibleW();
    bool sbVis = (currentSidebarProgress() > 0.005f);
    if (bar_.sidebarVisible != sbVis || std::fabs(bar_.sidebarInset - sbW) > 0.25f) {
        bar_.sidebarVisible = sbVis;
        bar_.sidebarInset = sbW;
        bar_.layout(vpW_, vpH_);
    }
    overviewSearchFocusAnim_.step(dt);
    findBarFocusAnim_.target = findBarFocused_ ? 1.0f : 0.0f;
    findBarFocusAnim_.step(dt);

    if (overviewAnimating_ && !interactiveOverview_) {
        overviewElapsed_ += std::clamp(dt,.001f,1.f/30);
        const float t = overviewElapsed_, duration = overviewDuration_;
        const bool done = t >= duration;
        float rectP;
        if (overviewReleaseVelocity_) {
            // Release velocity is measured in widths per second. Spring the
            // rectangle directly, including when the fingers paused at release.
            auto progress = [&](float time) {
                constexpr float omega = 27.f;
                return 1.f - (1.f + (omega - *overviewReleaseVelocity_) * time) * std::exp(-omega * time);
            };
            rectP = done ? 1.f : progress(t) / progress(duration);
        } else {
            const float f = done ? 1.f : easeOverviewExp(t/duration);
            const float start = std::max(.2f,overviewKStart_), target = std::max(.2f,overviewKTarget_);
            const float current = std::exp(std::log(start)+(std::log(target)-std::log(start))*f);
            rectP = !done && std::abs(target-start)>.01f ? (current-start)/(target-start) : f;
        }
        overviewZoomRect_ = lerpRect(overviewStartRect_,overviewTargetRect_,rectP);
        overviewKCur_ = overviewZoomRect_.w / std::max(1.f,overviewAnchorDoc_.w);
        overviewCardProgress_ = clampf((overviewFullK_-overviewKCur_)/std::max(.001f,overviewFullK_-1),0,1);
        if (done) {
            overviewAnimating_ = false;
            pinchCard_ = -1;
            overviewKCur_ = overviewKTarget_;
            overviewZoomRect_ = overviewTargetRect_;
            overviewCardProgress_ = tabOverviewOpen_ ? 1.f : 0.f;
            bar_.setOverviewActive(tabOverviewOpen_, false);
            const auto selectedSlot = std::exchange(overviewSelectionSlot_,0);
            if (!tabOverviewOpen_ && selectedSlot) {
                const int index = findTabIndexBySlotId(selectedSlot);
                if (index>=0 && index!=bar_.selected) selectTab(index);
            }
        }
    }
    if (prefersReducedMotion() || (!tabOverviewOpen_ && !overviewAnimating_)) {
        if (!overviewClosingGhosts_.empty() || overviewReflowElapsed_ < overviewReflowDuration_)
            clearOverviewCloseAnimations();
    } else {
        if (overviewReflowElapsed_ < overviewReflowDuration_) {
            overviewReflowElapsed_ = std::min(overviewReflowDuration_, overviewReflowElapsed_ + dt);
            // Keep the grid moving as a unit when a card starts expanding
            // before a neighboring tab has finished closing.
            if (overviewAnimating_) updateOverviewAnchor();
            if (overviewReflowElapsed_ >= overviewReflowDuration_) {
                overviewReflowBySlot_.clear();
                overviewPlusReflow_.reset();
            }
        }
        for (auto& gh : overviewClosingGhosts_) gh.elapsed += dt;
        std::erase_if(overviewClosingGhosts_, [](const auto& gh) { return gh.elapsed >= gh.duration; });
    }
    if (findBarOpen_ && !findBarHiding_) {
        constexpr float showDur = 0.17f;
        constexpr float fadeDur = showDur * 0.70f;
        if (findBarElapsed_ < showDur) {
            findBarElapsed_ = std::min(showDur, findBarElapsed_ + dt);
            findBarSlideY_ = lerpf(findSlideFrom_, 0.0f, easeFocusRing(findBarElapsed_ / showDur));
            findBarAlpha_ = lerpf(findAlphaFrom_, 1.f, easeOut(findBarElapsed_ / fadeDur));
        } else {
            findBarSlideY_ = 0.0f;
            findBarAlpha_ = 1.0f;
        }
    } else if (findBarHiding_) {
        constexpr float hideDur = 0.15f;
        constexpr float fadeDur = hideDur * 0.85f;
        findBarElapsed_ = std::min(hideDur, findBarElapsed_ + dt);
        findBarSlideY_ = lerpf(findSlideFrom_, -Metrics::kFindBarH, easeFindHide(findBarElapsed_ / hideDur));
        findBarAlpha_ = findAlphaFrom_ * (1.f - easeIn(findBarElapsed_ / fadeDur));
        if (findBarElapsed_ >= hideDur) {
            findBarHiding_ = false;
            findBarAlpha_ = 0.0f;
            findBarSlideY_ = -Metrics::kFindBarH;
        }
    }
    checkpointSession();
}

void SafariumApp::clearUiPressState() {
    uiPressKind_ = 0; uiPressIndex_ = -1;
    popoverPressKind_ = 0; popoverPressIndex_ = -1;
    extensionPopupPointerDown_ = false;
    fileDialogPressKind_ = 0; fileDialogPressIndex_ = -1;
    addressPressKind_ = 0; addressPressIndex_ = -1;
    addressFavPress_ = {};
    favoriteDialogPress_ = 0;
    describeBannerPress_ = 0;
    describePanelPressKind_ = 0; describePanelPressIndex_ = -1;
    historySearchClearPressed_ = false;
    historyActions_.reset();
    importActions_.reset();
}

namespace {
uint32_t cefDragModifiersFromEvent(const DragEvent& ev) {
    return (ev.shift ? 2u : 0u) | (ev.ctrl ? 4u : 0u) | (ev.alt ? 8u : 0u) | (ev.cmd ? 128u : 0u);
}
std::string encodeDroppedFilePath(const std::string& path) {
    if (path.empty()) return {};
    std::string norm = path;
    for (char& ch : norm) if (ch == '\\') ch = '/';
    std::string encoded = (!norm.empty() && norm.front() != '/') ? "file:///" : "file://";
    for (unsigned char c : norm) {
        if (std::isalnum(c) || c == '/' || c == '-' || c == '_' || c == '.' || c == '~' || c == ':') {
            encoded.push_back(char(c));
        } else {
            char buf[4];
            std::snprintf(buf, sizeof(buf), "%%%02X", unsigned(c));
            encoded += buf;
        }
    }
    return encoded;
}
std::string droppedLink(const DragData& data) {
    std::string url = data.url.empty() ? data.text : data.url;
    const auto first = url.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    url = url.substr(first, url.find_last_not_of(" \t\r\n") - first + 1);
    const auto scheme = url.find("://");
    if (scheme == std::string::npos || url.find_first_of("\r\n") != std::string::npos) return {};
    for (size_t i = 0; i < scheme; ++i) url[i] = char(std::tolower(static_cast<unsigned char>(url[i])));
    if (url.starts_with("https://") || url.starts_with("http://") || url.starts_with("file://") ||
        url == "safarium://start" || url == "safarium://history") return url;
    return {};
}

std::vector<std::string> dropOpenUrlsFromDragData(const DragData& data) {
    std::vector<std::string> urls;
    auto add = [&](std::string url) {
#ifdef __APPLE__
        if (url.starts_with("file://")) url = browserDocumentURL(url);
#endif
        if (!url.empty()) urls.push_back(std::move(url));
    };
    for (const auto& path : data.filePaths) add(encodeDroppedFilePath(path));
    if (data.filePaths.empty()) add(droppedLink(data));
    return urls;
}
} // namespace

bool SafariumApp::blocksContentDrop() const {
    return auxiliaryWindow_ != AuxiliaryWindow::None || privateLocked_ || welcome_ || tabOverviewOpen_ ||
        overviewAnimating_ || settingsSheetOpen_ || privacySheetOpen_ || customizeSheet_.isOpen() ||
        websiteData_.isOpen() || notifyPanel_.isOpen() || isFileDialogOpen() || browserPromptOpen() ||
        isPermissionDialogOpen() || clearHistorySheetOpen_ || describeSheet_.isOpen() ||
        describedEditorSheet_.isOpen();
}

int SafariumApp::dropTabAt(Vec2 point) const {
    if (!webFullscreen_) {
        if (int i = bar_.tabAt(point); i >= 0) return i;
        if (stripHeight_ > 0) {
            if (int i = separateStrip_.tabAt(point); i >= 0) return i;
        }
        if (railWidth_ > 0) {
            if (int i = verticalRail_.hit(point); i >= 0) return i;
        }
        // The web surface extends under the glass. Its hidden rows are toolbar space.
        if (point.y < pageTop()) return -1;
    }
    return webBounds().contains(point) ? bar_.selected : -1;
}

uint32_t SafariumApp::onDragEntered(const DragEvent& ev, const DragData& data) {
    pendingDrop_ = {};
    onDragExited();
    return onDragUpdated(ev, data);
}

uint32_t SafariumApp::onDragUpdated(const DragEvent& ev, const DragData& data) {
    if (blocksContentDrop()) {
        onDragExited();
        return DragOperation::None;
    }
    const Vec2 pointer{ev.x, ev.y};
    const Rect web = webBounds();
    const bool liveWeb = (webFullscreen_ || pointer.y >= pageTop()) && web.contains(pointer) &&
        !activeTabIsStartPage() && !activeTabIsHistoryPage() && bar_.selected >= 0 &&
        bar_.selected < int(webTabs_.size()) && webTabs_[bar_.selected].tab &&
        !webTabs_[bar_.selected].tab->hasNativeChildView();
    // Windowed Chromium owns its own drop targets. Drops reaching the browser
    // view need browser navigation. Only offscreen tabs accept forwarded events.
    bool freshEnter = false;
    if (liveWeb && !ev.cmd && !ev.ctrl) {
        auto& slot = webTabs_[bar_.selected];
        const int x = int(std::round(pointer.x - web.x));
        const int y = int(std::round(pointer.y - web.y));
        const auto mods = cefDragModifiersFromEvent(ev);
        freshEnter = webDragSlot_ != slot.slotId;
        if (freshEnter) {
            onDragExited();
            webDragSlot_ = slot.slotId;
            slot.tab->dragTargetEnter(data, x, y, ev.allowedOps, mods);
        } else {
            slot.tab->dragTargetOver(x, y, ev.allowedOps, mods);
        }
        if (auto op = slot.tab->currentDragOperation(); op != DragOperation::None) return op;
    } else {
        onDragExited();
    }
    if (freshEnter || !data.filePaths.empty() || data.hasImageData || !droppedLink(data).empty())
        return (ev.allowedOps & DragOperation::Copy) ? DragOperation::Copy : ev.allowedOps;
    return DragOperation::None;
}

void SafariumApp::onDragExited() {
    if (!webDragSlot_) return;
    const int idx = findTabIndexBySlotId(std::exchange(webDragSlot_, 0));
    if (idx >= 0 && idx < int(webTabs_.size()) && webTabs_[idx].tab)
        webTabs_[idx].tab->dragTargetLeave();
}

bool SafariumApp::onDragPerformed(const DragEvent& ev, const DragData& data) {
    if (blocksContentDrop()) {
        onDragExited();
        return false;
    }
    const Vec2 pointer{ev.x, ev.y};
    const Rect web = webBounds();
    const bool background = ev.cmd || ev.ctrl;
    const int target = dropTabAt(pointer);
    if (webDragSlot_ && !background && target == bar_.selected && web.contains(pointer) &&
        (webFullscreen_ || pointer.y >= pageTop()) && target >= 0 && target < int(webTabs_.size())) {
        auto& slot = webTabs_[target];
        if (slot.slotId == webDragSlot_ && slot.tab) {
            const auto op = slot.tab->currentDragOperation();
            // Preserve page-managed drops such as file uploads and editable fields.
            if (op != DragOperation::None) {
                // A page accepting the drop will never request navigation.
                // Expire the association even if no further input arrives.
                const auto urls = dropOpenUrlsFromDragData(data);
                if (!urls.empty())
                    pendingDrop_ = {slot.slotId, urls.front(), std::chrono::steady_clock::now() + std::chrono::seconds(1)};
                webDragSlot_ = 0;
                slot.tab->dragTargetDrop(int(std::round(pointer.x - web.x)), int(std::round(pointer.y - web.y)),
                                         cefDragModifiersFromEvent(ev));
                return true;
            }
        }
    }
    onDragExited();
    const auto urls = dropOpenUrlsFromDragData(data);
    if (urls.empty()) return false;
    const bool empty = bar_.tabs.empty();
    if (empty) bar_.newTab();
    syncWebTabsSize();
    const bool createTabs = !empty && (background || target < 0);
    const int destination = createTabs || empty ? bar_.selected : target;
    if (destination < 0 || destination >= int(webTabs_.size())) return false;
    const auto opener = webTabs_[destination].slotId;
    if (createTabs) {
        openBackgroundLinks(opener, urls, pointer, false);
    } else {
        navigateTab(destination, urls.front(), "", false);
        openBackgroundLinks(opener, std::span(urls).subspan(1), {}, false);
    }
    wakeDisplay();
    return true;
}

bool SafariumApp::transientPopoverInput(const InputEvent& ev) {
    using E = InputEvent;
    if (!websiteSettingsOpen_ && !editPopoverOpen_ && activeExtensionPopoverIdx_ < 0) return false;
    const bool press = ev.type == E::MouseDown || ev.type == E::MiddleMouseDown || ev.type == E::ContextMenu;
    const bool release = ev.type == E::MouseUp || ev.type == E::MiddleMouseUp;
    const bool escape = ev.type == E::KeyDown && ev.keyCode == KeyCode::Escape;
    if (escape && startReorder_.source >= 0) {
        finishStartReorder(false);
        return true;
    }
    if (escape || ev.type == E::FocusLost || ev.type == E::Cancel) {
        popoverPressKind_ = 0; popoverPressIndex_ = -1; extensionPopupPointerDown_ = false;
        if (websiteSettingsOpen_) setWebsiteSettingsOpen(false);
        if (editPopoverOpen_) setEditPopoverOpen(false);
        if (activeExtensionPopoverIdx_ >= 0) setExtensionPopoverIdx(-1);
        return escape;
    }
    if (ev.type == E::MouseDown) popoverRelease_ = E::MouseUp;
    else if (ev.type == E::MiddleMouseDown) popoverRelease_ = E::MiddleMouseUp;
    const Vec2 point{ev.x, ev.y};

    if (websiteSettingsOpen_) {
        const auto box = websiteSettingsBoxRect();
        const auto xf = websiteSettingsTransform(box);
        const bool inside = xf.rect(box).contains(point);
        layoutWebsiteSettingsPopups(box, xf);
        PopUpButton* openPopup = wsZoomPopup_.isOpen() ? &wsZoomPopup_ : nullptr;
        for (auto& popup : wsPolicyPopups_) if (popup.isOpen()) openPopup = &popup;
        const bool insideMenu = openPopup && openPopup->contextMenu.bounds().contains(point);
        if (press && !inside && !insideMenu) {
            popoverPressKind_ = 0; popoverPressIndex_ = -1;
            setWebsiteSettingsOpen(false);
            return true;
        }
        ElementContext pctx{};
        pctx.vpW = vpW_; pctx.vpH = vpH_; pctx.time = time_; pctx.mouse = mouse_;
        pctx.darkMode = (darkMix_.value >= 0.5f); pctx.pointerDown = pointerDown_; pctx.windowActive = bar_.active();
        if (openPopup && openPopup->input(ev, pctx)) return true;
        auto inputPopup = [&](PopUpButton& popup) {
            if (!popup.input(ev, pctx)) return false;
            if (popup.isOpen()) websiteSettingsAnim_.snap(1.f);
            return true;
        };
        if (inside || ev.type == E::KeyDown || ev.type == E::PointerLeave || ev.type == E::MouseMove) {
            if (inputPopup(wsZoomPopup_)) return true;
            for (auto& popup : wsPolicyPopups_) if (inputPopup(popup)) return true;
        }
        if (inside && ev.type == E::MouseDown && websiteSettingsAnim_.value > .2f) {
            popoverPressKind_ = 0; popoverPressIndex_ = -1;
            for (int i = 0; i < 2; ++i) {
                const auto row = xf.rect({box.x + 92, box.y + 42 + i * 25.0f, box.w - 110, 20});
                if (row.contains(mouse_) && !websiteSettingsHost_.empty()) {
                    popoverPressKind_ = 1; popoverPressIndex_ = i;
                    return true;
                }
            }
        }
        if (ev.type == E::MouseUp && popoverPressKind_ == 1) {
            int idx = std::exchange(popoverPressIndex_, -1);
            popoverPressKind_ = 0;
            if (inside && idx >= 0 && idx < 2 && !websiteSettingsHost_.empty()) {
                const auto row = xf.rect({box.x + 92, box.y + 42 + idx * 25.0f, box.w - 110, 20});
                if (row.contains(mouse_)) {
                    auto site = settingsStore_.siteSettingsForHost(websiteSettingsHost_);
                    if (idx == 0) site.contentBlockers = wsContentBlockers_ = !wsContentBlockers_;
                    else site.adaptiveDarkMode = wsAdaptiveDark_ = !wsAdaptiveDark_;
                    settingsStore_.setSiteSettingsForHost(websiteSettingsHost_, site);
                    WebEngine::shared().applySettings(settingsStore_.data());
                    if (bar_.selected >= 0 && bar_.selected < int(webTabs_.size()) && webTabs_[bar_.selected].tab) {
                        if (idx == 0) {
                            reloadWebTab(webTabs_[bar_.selected]);
                        } else executeActiveTabJs(wsAdaptiveDark_
                            ? "(function(){if(!document.getElementById('sx-adaptive-dark')){var s=document.createElement('style');s.id='sx-adaptive-dark';s.textContent='html{filter:invert(0.92) hue-rotate(180deg)!important;background:#111!important;}img,video,picture,canvas,svg{filter:invert(1) hue-rotate(180deg)!important;}';(document.head||document.documentElement).appendChild(s);}})();"
                            : "(function(){var el=document.getElementById('sx-adaptive-dark');if(el)el.remove();})();");
                    }
                }
            }
            return true;
        }
        return press || release || inside || popoverRelease_ || ev.type == E::KeyDown || ev.type == E::Scroll;
    }

    if (activeExtensionPopoverIdx_ >= 0) {
        if (extensionPopupTab_ && ev.type == E::KeyDown) {
            sendBrowserKey(extensionPopupTab_.get(), ev);
            return true;
        }
        const auto box = extensionPopoverBoxRect();
        const auto xf = makePopoverTransform({extensionPopoverAnchorX(), box.y - 4.f}, extensionPopoverAnim_.value, 0.f);
        const bool inside = xf.rect(box).contains(point);
        if (press && !inside) {
            popoverPressKind_ = 0; popoverPressIndex_ = -1; extensionPopupPointerDown_ = false;
            setExtensionPopoverIdx(-1);
            return true;
        }
        if (extensionPopoverAnim_.value > .2f) {
            const Vec2 local = xf.anchor + (point - xf.anchor) * (1.f / xf.scale);
            const Rect webR = box;
            if (!extensionPopupTab_) {
                Rect remove{webR.center().x - 80, webR.y + 52, 160, 26};
                if (ev.type == E::MouseDown && remove.contains(local)) popoverPressKind_ = 3;
                if (ev.type == E::MouseUp && popoverPressKind_ == 3) {
                    popoverPressKind_ = 0;
                    auto* ext = toolbarExtensionForSlot(activeExtensionPopoverIdx_);
                    if (ext && remove.contains(local)) {
                        setExtensionPopoverIdx(-1);
                        confirmExtensionAction(*ext, false);
                    }
                }
            } else {
                const int lx = int(std::round(local.x - webR.x));
                const int ly = int(std::round(local.y - webR.y));
                if (inside && webR.contains(local) && ev.type == E::MouseDown) {
                    extensionPopupPointerDown_ = true;
                    extensionPopupTab_->setFocus(true);
                    extensionPopupTab_->sendMouseClick(lx, ly, 0, false, std::max(1, ev.clickCount));
                } else if (ev.type == E::MouseUp && extensionPopupPointerDown_) {
                    extensionPopupPointerDown_ = false;
                    extensionPopupTab_->sendMouseClick(lx, ly, 0, true, std::max(1, ev.clickCount));
                } else if (inside && webR.contains(local) && ev.type == E::MouseMove) {
                    extensionPopupTab_->sendMouseMove(lx, ly, false);
                } else if (inside && webR.contains(local) && ev.type == E::Scroll) {
                    const float scale = scrollUsesPoints(ev) ? 1.f : 40.f;
                    extensionPopupTab_->sendMouseWheel(lx, ly, int(std::round(ev.dx * scale)), int(std::round(ev.dy * scale)));
                }
            }
        }
        return press || release || inside || popoverRelease_ || ev.type == E::KeyDown || ev.type == E::Scroll;
    }

    const auto box = editPopoverBoxRect();
    const float minBeakX = box.x + std::min(26.f, box.w * 0.5f);
    const float maxBeakX = box.right() - std::min(26.f, box.w * 0.5f);
    const float beakX = clampf(startPageEditButtonRect().center().x, minBeakX, maxBeakX);
    const auto xf = makePopoverTransform({beakX, box.bottom() + 11.f}, clampf(editPopoverAnim_.value, 0.f, 1.1f), 0.f);
    const bool inside = xf.rect(box).contains(point);
    if (press && !inside) {
        popoverPressKind_ = 0; popoverPressIndex_ = -1;
        setEditPopoverOpen(false);
        return true;
    }
    if (inside && ev.type == E::Scroll && editPopoverAnim_.value > .2f) {
        const Rect gallery = wallpaperGalleryRect(box);
        const Vec2 local = xf.anchor + (point - xf.anchor) * (1.f / xf.scale);
        if (gallery.contains(local)) {
            const float delta = std::abs(ev.dx) > .001f ? ev.dx : ev.dy;
            const float maxOffset = std::max(0.f, 104.f + wallpapers_.size() * 114.f - gallery.w);
            wallpaperOffset_ = clampf(wallpaperOffset_ - delta * (scrollUsesPoints(ev) ? 1.f : 40.f), 0.f, maxOffset);
        }
        return true;
    }
    if (editPopoverAnim_.value > .2f) {
        const Vec2 local = xf.anchor + (point - xf.anchor) * (1.f / xf.scale);
        if (ev.type == E::MouseMove && popoverPressKind_ == 3) {
            moveStartSection(local, box);
            return true;
        }
        if (ev.type == E::MouseUp && startReorder_.source >= 0) {
            const auto rows = startSections();
            const float end = privateMode_ ? rows[backgroundRow].y - 12 : rows[frequentRow].y - 36;
            finishStartReorder(inside && local.y >= box.y + 32 && local.y < box.y + end);
            return true;
        }
        if (press) finishStartReorder(false);
        const auto rows = startSections();
        auto rowRect = [&](int i) {
            const float y = i < start_page::Count ? startRowY_[i].value : rows[i].y;
            return Rect{box.x + 14.f, box.y + y, box.w - 28.f, 22.f};
        };
        Rect gallery = wallpaperGalleryRect(box);
        if (inside && ev.type == E::MouseDown) {
            popoverPressKind_ = 0; popoverPressIndex_ = -1;
            for (int i = 0; i < startSectionCount; ++i) {
                if (!rows[i].visible) continue;
                const auto row = rowRect(i);
                if (row.contains(local)) {
                    popoverPressKind_ = 3;
                    popoverPressIndex_ = i;
                    startReorder_.down = local;
                    startReorder_.grab = local.y - row.y;
                    return true;
                }
            }
            if (gallery.contains(local)) {
                Rect addTile = wallpaperGalleryTile(gallery, 0, wallpaperOffset_);
                if (addTile.contains(local)) { popoverPressKind_ = 4; popoverPressIndex_ = 0; return true; }
                for (int i = 0; i < (int)wallpapers_.size(); ++i) {
                    if (wallpaperGalleryTile(gallery, i + 1, wallpaperOffset_).contains(local)) {
                        popoverPressKind_ = 5; popoverPressIndex_ = i;
                        return true;
                    }
                }
            }
        }
        if (ev.type == E::MouseUp && popoverPressKind_ >= 3) {
            int kind = std::exchange(popoverPressKind_, 0);
            int idx = std::exchange(popoverPressIndex_, -1);
            if (inside) {
                if (kind == 3 && idx >= 0 && idx < startSectionCount && rows[idx].visible) {
                    if (rowRect(idx).contains(local)) {
                        bool& flag = settingsStore_.data().*rows[idx].preference;
                        flag = !flag;
                        if (idx == backgroundRow) showBackgroundImg_ = flag;
                        settingsStore_.save();
                        if (idx == start_page::Suggestions || idx == frequentRow) savedPagesChanged();
                        for (auto* window : profile_->browserWindows) if (window) window->wakeDisplay();
                    }
                } else if (kind == 4 && gallery.contains(local) && wallpaperGalleryTile(gallery, 0, wallpaperOffset_).contains(local)) {
                    if (!isFileDialogOpen()) {
                        setEditPopoverOpen(false);
                        choosingWallpaper_ = true;
                        fileDialogSlotId_ = 0;
                        fileDialogReq_ = {"Choose Start Page Background", "", false};
                        fileDialogEdit_.setText(settingsStore_.data().customWallpaperPath);
                        fileDialogInputFocused_ = true;
                        FileDialogOptions options;
                        options.title = "Choose Start Page Background";
                        options.filters = {{"Image Files", {"png", "jpg", "jpeg", "webp", "gif", "bmp", "tif", "tiff", "heic"}}};
                        openNativeFileDialog(std::move(options));
                    }
                } else if (kind == 5 && idx >= 0 && idx < int(wallpapers_.size()) &&
                           gallery.contains(local) && wallpaperGalleryTile(gallery, idx + 1, wallpaperOffset_).contains(local)) {
                    selectedWallpaperIdx_ = idx;
                    showBackgroundImg_ = true;
                    images_.erase("customWallpaper");
                    settingsStore_.data().customWallpaperPath.clear();
                    settingsStore_.data().showBackgroundImage = true;
                    settingsStore_.data().startPageWallpaperIndex = selectedWallpaperIdx_;
                    settingsStore_.save();
                }
            }
            return true;
        }
    }
    return press || release || inside || popoverRelease_ || ev.type == E::KeyDown;
}

void SafariumApp::sendBrowserKey(WebTab* tab, const InputEvent& ev) {
    const char c = (ev.ch >= 1 && ev.ch <= 26)
        ? char('a' + ev.ch - 1)
        : char(std::tolower(static_cast<unsigned char>(ev.ch)));
#ifdef __APPLE__
    const bool primaryEdit = ev.cmd && !ev.ctrl && !ev.alt;
#else
    const bool primaryEdit = ev.ctrl && !ev.cmd && !ev.alt;
#endif
    if (primaryEdit) {
        if (!ev.shift && c == 'c') { tab->copySelection(); return; }
        if (!ev.shift && c == 'v') { tab->pasteClipboard(); return; }
        if (!ev.shift && c == 'x') { tab->cutSelection(); return; }
        if (!ev.shift && c == 'a') { tab->selectAll(); return; }
        if (c == 'z') { if (ev.shift) tab->redo(); else tab->undo(); return; }
    }
    auto mapToWindowsVk = [](uint32_t kc, char ch) -> int {
        switch (kc) {
            case KeyCode::Backspace:     return 0x08; // VK_BACK
            case KeyCode::Tab:           return 0x09; // VK_TAB
            case KeyCode::Return:
            case KeyCode::KeypadEnter:   return 0x0D; // VK_RETURN
            case KeyCode::Escape:        return 0x1B; // VK_ESCAPE
            case 116u:                   return 0x21; // VK_PRIOR (PageUp)
            case 121u:                   return 0x22; // VK_NEXT (PageDown)
            case KeyCode::End:           return 0x23; // VK_END
            case KeyCode::Home:          return 0x24; // VK_HOME
            case KeyCode::LeftArrow:     return 0x25; // VK_LEFT
            case KeyCode::UpArrow:       return 0x26; // VK_UP
            case KeyCode::RightArrow:    return 0x27; // VK_RIGHT
            case KeyCode::DownArrow:     return 0x28; // VK_DOWN
            case KeyCode::ForwardDelete: return 0x2E; // VK_DELETE
            default: break;
        }
        if (ch == ' ' || kc == 49u) return 0x20; // VK_SPACE
        if (ch >= 'a' && ch <= 'z') return (int)('A' + (ch - 'a'));
        if ((ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9')) return (int)(unsigned char)ch;
        if (ch != 0) return (int)(unsigned char)ch;
        return (int)kc;
    };
    uint32_t cefMods = (ev.shift ? 2u : 0u) | (ev.ctrl ? 4u : 0u) | (ev.alt ? 8u : 0u) | (ev.cmd ? 128u : 0u);
    int vk = mapToWindowsVk(ev.keyCode, ev.ch);
    auto specialKeyChar = [](uint32_t kc, char ch) -> uint32_t {
        switch (kc) {
#ifdef __APPLE__
            case KeyCode::Backspace:     return 0x7Fu;
            case KeyCode::UpArrow:       return 0xF700u;
            case KeyCode::DownArrow:     return 0xF701u;
            case KeyCode::LeftArrow:     return 0xF702u;
            case KeyCode::RightArrow:    return 0xF703u;
            case KeyCode::ForwardDelete: return 0xF728u;
            case KeyCode::Home:          return 0xF729u;
            case KeyCode::End:           return 0xF72Bu;
            case 116u:                   return 0xF72Cu;
            case 121u:                   return 0xF72Du;
#else
            case KeyCode::Backspace:     return 0x08u;
#endif
            case KeyCode::Tab:           return 0x09u;
            case KeyCode::Return:
            case KeyCode::KeypadEnter:   return 0x0Du;
            case KeyCode::Escape:        return 0x1Bu;
            default: break;
        }
        return static_cast<uint32_t>(static_cast<unsigned char>(ch));
    };
    uint32_t keyChar = specialKeyChar(ev.keyCode, ev.ch);
#ifdef __APPLE__
    auto macEditCommand = [&]() -> const char* {
        if (ev.cmd && !ev.ctrl && !ev.alt) {
            if (ev.keyCode == KeyCode::Backspace)     return "DeleteToBeginningOfLine";
            if (ev.keyCode == KeyCode::ForwardDelete) return "DeleteToEndOfLine";
            if (ev.keyCode == KeyCode::LeftArrow)     return ev.shift ? "MoveToLeftEndOfLineAndModifySelection" : "MoveToLeftEndOfLine";
            if (ev.keyCode == KeyCode::RightArrow)    return ev.shift ? "MoveToRightEndOfLineAndModifySelection" : "MoveToRightEndOfLine";
        } else if (ev.alt && !ev.cmd && !ev.ctrl) {
            if (ev.keyCode == KeyCode::Backspace)     return "DeleteWordBackward";
            if (ev.keyCode == KeyCode::ForwardDelete) return "DeleteWordForward";
            if (ev.keyCode == KeyCode::LeftArrow)     return ev.shift ? "MoveWordLeftAndModifySelection" : "MoveWordLeft";
            if (ev.keyCode == KeyCode::RightArrow)    return ev.shift ? "MoveWordRightAndModifySelection" : "MoveWordRight";
        }
        return nullptr;
    };
    if (const char* cmd = macEditCommand()) {
        tab->sendKeyEventWithCommand(vk, keyChar, cefMods, cmd, (int)ev.keyCode);
        return;
    }
#endif
    tab->sendKeyEvent(vk, keyChar, true, cefMods, (int)ev.keyCode);
    const bool suppressChar = ev.cmd || (ev.ctrl && !ev.alt);
    if (!suppressChar) {
        if (vk == 0x0D) {
            // Chromium requires KEYEVENT_CHAR('\r') for <form> submit and <textarea> newline
            tab->sendCharEvent(0x0Du, cefMods);
        } else if (!ev.text.empty()) {
            // Decode UTF-8 (IME / dead-key composed / international characters) into CEF char events
            const unsigned char* p = reinterpret_cast<const unsigned char*>(ev.text.data());
            size_t n = ev.text.size(), i = 0;
            while (i < n) {
                uint32_t cp = 0;
                if ((p[i] & 0x80) == 0) { cp = p[i]; i += 1; }
                else if ((p[i] & 0xE0) == 0xC0 && i + 1 < n) { cp = ((p[i] & 0x1F) << 6) | (p[i+1] & 0x3F); i += 2; }
                else if ((p[i] & 0xF0) == 0xE0 && i + 2 < n) { cp = ((p[i] & 0x0F) << 12) | ((p[i+1] & 0x3F) << 6) | (p[i+2] & 0x3F); i += 3; }
                else if ((p[i] & 0xF8) == 0xF0 && i + 3 < n) { cp = ((p[i] & 0x07) << 18) | ((p[i+1] & 0x3F) << 12) | ((p[i+2] & 0x3F) << 6) | (p[i+3] & 0x3F); i += 4; }
                else { i += 1; continue; }
                if (cp >= 32 && cp != 127) tab->sendCharEvent(cp, cefMods);
            }
        } else if (static_cast<unsigned char>(ev.ch) >= 32 && static_cast<unsigned char>(ev.ch) != 127) {
            tab->sendCharEvent(static_cast<uint32_t>(static_cast<unsigned char>(ev.ch)), cefMods);
        }
    }
    tab->sendKeyEvent(vk, keyChar, false, cefMods, (int)ev.keyCode);
}

void SafariumApp::onInput(const InputEvent& raw) {
    using E = InputEvent;
#ifdef __APPLE__
    if (raw.type == E::FocusLost || raw.type == E::FocusGained) {
        windowFocused_ = raw.type == E::FocusGained;
        syncWindowButtons(isWindowFullscreen());
    }
#endif
    const bool wheelContinuation = (nativeWheel_.glide.active() || pullRefresh_.isWheelPull()) &&
                                   continuesDiscreteWheel(raw);
    if (wheelContinuation && !raw.dx && !raw.dy) return;
    // Normalize once, before dispatch to the sidebar, popovers or page.
    // Keep the device classification intact for swipe and pull recognition.
    std::optional<InputEvent> wheel;
    float detentsY = 0;
    if (wheelContinuation || (raw.type == E::Scroll && !raw.precise && raw.phase == ScrollPhase::Unspecified)) {
        wheel = raw;
        if (wheelContinuation) {
            wheel->phase = ScrollPhase::Unspecified;
            wheel->precise = wheel->inferredWheelPhase = false;
            wheel->dx /= 40.f;
            wheel->dy /= 40.f;
        }
        detentsY = wheelDetents(wheel->dy);
        const auto points = systemWheelPoints(wheel->dx, wheel->dy, std::max(1.f, webBounds().h));
        wheel->dx = points.x;
        wheel->dy = points.y;
        if (!points.x && !points.y) return;
    }
    const InputEvent& ev = wheel ? *wheel : raw;
#ifdef __APPLE__
    if (liveText_ && handleLiveTextInput(ev)) return;
#endif
    glassPress_.input(ev);
    if (nativeWheel_.glide.active() && !wheelContinuation && (ev.type == E::MouseDown || ev.type == E::KeyDown ||
        ev.type == E::MiddleMouseDown || (ev.type == E::Scroll && ev.precise))) finishNativeWheel();
    if (pendingDrop_.slot && (ev.type == E::MouseDown || ev.type == E::MiddleMouseDown ||
        ev.type == E::KeyDown || ev.type == E::Cancel || ev.type == E::FocusLost)) pendingDrop_ = {};
    if (singleTabGhosted_ && !closeAfterTabDrop_ && (ev.type == E::Cancel || ev.type == E::FocusLost ||
                             (ev.type == E::KeyDown && ev.keyCode == KeyCode::Escape))) {
        const auto cancel = InputEvent::signal(E::Cancel);
        bar_.input(cancel);
        separateStrip_.input(cancel, bar_);
        verticalRail_.input(cancel, bar_);
        clearHoveredDropTarget(true);
        restoreSingleTabWindow();
        if (ev.type != E::FocusLost) return;
    }
    if (ev.type == InputEvent::FocusGained && profile_->nativeLifecycle) {
#ifdef _WIN32
        window_shadow::attach(GetFocus());
#endif
        profile_->activeKeyWindow = this;
        if (!privateMode_ && notifyBanner_.currentTask()) profile_->notifications.refreshNotificationPermission(false);
#ifdef __APPLE__
        refreshDefaultBrowserStatus();
#endif
        refreshMenuAppearance();
        if (auxiliaryWindow_ == AuxiliaryWindow::None) profile_->activeBrowserWindow = this;
    }
    if (profile_->nativeLifecycle &&
        (ev.type == E::FocusGained || ev.type == E::MouseDown)) {
        ensureOwnTabWindowHandle();
#ifdef __APPLE__
        trackWindowPlacement();
#elif !defined(_WIN32)
        if (tabWindowHandle_ == 0 && auxiliaryWindow_ == AuxiliaryWindow::None && ev.type == E::FocusGained) {
            if (const auto window = focusedTabWindow(); window != 0 && !tabWindowHandleOwnedByOther(window))
                tabWindowHandle_ = window;
        }
#endif
    }
    const bool toolbarPopupOpen = bar_.menuOpen() || bar_.downloads.isOpen();
    const bool blocksWebPointer = toolbarPopupOpen || sidebarMenu_.isOpen() || favoritesMenu_.isOpen() ||
        historyMenu_.isOpen() || startMenu_.isOpen() || webContextMenu_.isOpen() || shareMenu_.isOpen() ||
        privacyPopoverOpen_ || websiteSettingsOpen_ || editPopoverOpen_ || activeExtensionPopoverIdx_ >= 0 || notifyPanel_.isOpen() ||
        describeSheet_.isOpen() || describedEditorSheet_.isOpen() || extensionManagementAlert_.isOpen() ||
        settingsSheet_.isOpen() || privacySheet_.isOpen() || clearHistorySheet_.isOpen() ||
        fileDialogSheet_.isOpen() || customizeSheet_.isOpen() || websiteData_.isOpen() ||
        browserPromptOpen() || isPermissionDialogOpen() || tabOverviewOpen_;
    if (webHoverSlot_ && (ev.type == E::PointerLeave || ev.type == E::FocusLost ||
        ev.type == E::Cancel || (ev.type == E::MouseMove && (blocksWebPointer || !webBounds().contains({ev.x, ev.y}))))) {
        const int index = findTabIndexBySlotId(std::exchange(webHoverSlot_, 0));
        setHoveredLink({}, true);
        if (index >= 0 && webTabs_[index].tab) webTabs_[index].tab->sendMouseMove(0, 0, true);
    }
    if (ev.type == E::MouseDown || ev.type == E::FocusLost || ev.type == E::Cancel) {
        webLeftPressSlot_ = 0;
#ifdef __APPLE__
        suppressWebPointerForLookUp_ = false;
#endif
        if (ev.type != E::MouseDown) overviewMiddleDownSlot_ = 0;
    }
#ifdef __APPLE__
    if (suppressWebPointerForLookUp_) {
        if (ev.type == E::MouseUp) {
            suppressWebPointerForLookUp_ = false;
            pointerDown_ = false;
            webLeftPressSlot_ = 0;
            return;
        }
        if (ev.type == E::MouseMove) {
            mouse_ = {ev.x, ev.y};
            return;
        }
    }
#endif
    if (ev.type == E::MiddleMouseDown || ev.type == E::FocusLost || ev.type == E::Cancel) webMiddlePressSlot_ = 0;
    const uint64_t releasedLeft = ev.type == E::MouseUp ? std::exchange(webLeftPressSlot_, 0) : 0;
    const uint64_t releasedMiddle = ev.type == E::MiddleMouseUp ? std::exchange(webMiddlePressSlot_, 0) : 0;
    if (privateLockInput(ev)) return;
    if (welcome_ && !fileDialogSheet_.isOpen()) {
        if (!nativeFileDialogPending_) welcomeInput(ev);
        return;
    }
    if (aiGateAlert_.isOpen()) { aiGateAlert_.input(ev,time_); return; }
    if (privatePreferenceAlert_.isOpen()) { privatePreferenceAlert_.input(ev, time_); return; }
    if (httpWarningAlert_.isOpen()) { httpWarningAlert_.input(ev, time_); return; }
    if (formResubmitAlert_.isOpen()) { formResubmitAlert_.input(ev, time_); return; }
    if (appLinkAlert_.isOpen()) { appLinkAlert_.input(ev, time_); return; }
    if (storageAlert_.isOpen()) { storageAlert_.input(ev, time_); return; }
    if (ev.type == InputEvent::PointerLeave) mouse_ = {-100, -100};
    if (ev.type == E::ContextMenu || ev.type == E::MiddleMouseDown || ev.type == E::MiddleMouseUp)
        mouse_ = {ev.x, ev.y};
    if (ev.type == InputEvent::MouseMove) {
        mouse_ = {ev.x, ev.y};
        if (ev.y > Metrics::kToolbarHeight && !toolbarPopupOpen && !bar_.capturesPointer() && !bar_.editing()) {
            bar_.input(InputEvent::signal(InputEvent::PointerLeave));
        }
    }
    if (ev.type == InputEvent::MouseDown) {
        addressPressKind_ = 0;
        addressPressIndex_ = -1;
        addressFavPress_ = {};
        mouse_ = {ev.x, ev.y};
        sidebarHeaderPress_ = 0;
        pointerDown_ = true;
        if (ev.y > Metrics::kToolbarHeight && !toolbarPopupOpen && !bar_.editing()) {
            bar_.input(InputEvent::signal(InputEvent::PointerLeave));
        }
    }
    if (ev.type == InputEvent::MouseUp) { pointerDown_ = false; mouse_ = {ev.x, ev.y}; }
    if (customizeSheet_.commandActive()) {
        if (customizeSheet_.input(ev, bar_)) return;
    }
    if (popoverRelease_) {
        const bool released = ev.type == *popoverRelease_;
        const bool open = websiteSettingsOpen_ || editPopoverOpen_ || activeExtensionPopoverIdx_ >= 0;
        if (released || ev.type == E::Cancel || ev.type == E::FocusLost ||
            ev.type == E::MouseDown || ev.type == E::MiddleMouseDown) popoverRelease_.reset();
        if (!open && (released || (popoverRelease_ && ev.type == E::MouseMove))) return;
    }
    if (auxiliaryWindow_ != AuxiliaryWindow::None) {
        if (settingsTab_ == 4 && settingsUI_.extDetails && !settingsUI_.extDetails->recording.empty()) {
            if (ev.type == InputEvent::KeyDown && extensionSettingsInput(ev)) return;
            if (ev.type == InputEvent::FocusLost) settingsUI_.extDetails->record({}, prefersReducedMotion());
        }
        if (ev.type == InputEvent::FocusLost || ev.type == InputEvent::FocusGained) {
            auxiliaryTrafficPress_ = -1;
            bar_.input(ev);
            if (ev.type == InputEvent::FocusLost) {
                if (auxiliaryWindow_ == AuxiliaryWindow::PrivacyReport) {
                    privacyReportInput(ev);
                } else {
                    settingsHomepage_.input(ev, time_);
                    settingsUI_.setHomepageBtn.input(ev);
                    settingsUI_.setDefaultBtn.input(ev);
                    settingsToolbar_.input(ev);
                    if (settingsTab_ == 6) tabSettingsInput(ev, {}, settingsSurfaceRect());
                    // Auxiliary windows finish focus dispatch here, before normal modal routing.
                    if (websiteData_.isOpen()) websiteData_.input(ev);
                    if (clearHistorySheet_.isOpen()) clearHistoryInput(ev);
                    if (describeSheet_.isOpen()) describePanelInput(ev);
                    if (describedEditorSheet_.isOpen()) describedEditorInput(ev);
                    if (profilesSettingsPane_.hasModalOpen())
                        profilesSettingsPane_.input(ev, {}, settingsSurfaceRect(), profile_->profiles, bookmarksStore_, extensionStore_);
                    if (settingsUI_.helpAlert.isOpen()) settingsUI_.helpAlert.input(ev, time_);
                    if (clearHistoryHelpAlert_.isOpen()) clearHistoryHelpAlert_.input(ev, time_);
                    if (extensionManagementAlert_.isOpen()) extensionManagementAlert_.input(ev, time_);
                }
            }
            return;
        }
        int light = lg::hitTestTrafficLights(mouse_, 9, 9, &windowCfg_.trafficLights);
        if (ev.type == InputEvent::MouseDown && light >= 0) {
            auxiliaryTrafficPress_ = light;
            return;
        }
        if (ev.type == InputEvent::MouseUp && auxiliaryTrafficPress_ >= 0) {
            if (light == auxiliaryTrafficPress_ && bar_.windowAction) bar_.windowAction(light);
            auxiliaryTrafficPress_ = -1;
            return;
        }
        if (extensionManagementAlert_.isOpen()) { extensionManagementAlert_.input(ev,time_); return; }
        if (describeSheet_.isOpen() && describePanelInput(ev)) return;
        if (describedEditorSheet_.isOpen() && describedEditorInput(ev)) return;
        if (addExtensionsMenu_.isOpen()) { extensionSettingsInput(ev); return; }
        if (isPermissionDialogOpen()) { permissionAlert_.input(ev); return; }
        if (isDownloadPromptOpen()) { handleDownloadPromptInput(ev); return; }
        if (clearHistoryHelpAlert_.isOpen()) { clearHistoryHelpAlert_.input(ev,time_); return; }
        if (clearHistorySheet_.isOpen()) { clearHistoryInput(ev); return; }
        if (auxiliaryWindow_ == AuxiliaryWindow::PrivacyReport) {
            if (ev.type == InputEvent::KeyDown && ev.keyCode == KeyCode::Escape && !reportFocused_) { closeWindow(); return; }
            privacyReportInput(ev);
            return;
        }
        if (ev.type == InputEvent::KeyDown && !settingsHomepage_.state().focused) {
            std::vector<int> order{0,6,8,1,7,2,10,3,4,5};
            if (settingsStore_.data().showDevelopMenu) order.push_back(9);
            if (ev.ctrl && !ev.cmd && ev.keyCode == KeyCode::Tab) {
                auto at = std::find(order.begin(),order.end(),settingsTab_);
                int i = int(at-order.begin()) + (ev.shift ? -1 : 1);
                setSettingsTab(order[(i+int(order.size()))%int(order.size())]);
                return;
            }
            if (ev.cmd && ev.ch >= '1' && ev.ch <= '9' && size_t(ev.ch-'1') < order.size()) {
                setSettingsTab(order[ev.ch-'1']); return;
            }
        }
    }

    if (ev.type == InputEvent::PointerLeave) addressHovered_ = -1;
    else if (ev.type == InputEvent::MouseMove && (!bar_.editing() || !bar_.addressPanel().contains(mouse_)))
        addressHovered_ = -1;
    if (ev.type == InputEvent::FocusLost || ev.type == InputEvent::Cancel) {
        addressHovered_ = -1;
        sidebarHeaderPress_ = 0;
        clearUiPressState();
        resetGestures(true);
        startPress_ = {};
        setFavoriteOption(false);
        startMenu_.close();
        findMatchPopup_.blur();
        pressedFavorite_ = FavoriteTarget::None;
        pointerDown_ = false;
        favoritesMenu_.close();
    }
    // On macOS ordinary hover events have no modifier payload. Only
    // flagsChanged or an event with modifiers can release Option.
    bool hasModifiers = ev.type == E::MouseMove;
#ifdef __APPLE__
    hasModifiers = hasModifiers && ev.alt;
#endif
    if (hasModifiers || ev.type == E::KeyDown || ev.type == E::MouseDown || ev.type == E::MouseUp)
        setFavoriteOption(ev.alt);
    if ((webFullscreen_ || (ev.type == InputEvent::GestureContacts && fullscreenZoom_.isRubberBanding())) &&
        (ev.type == InputEvent::FocusLost || ev.type == InputEvent::Cancel ||
         ev.type == InputEvent::GestureContacts || ev.type == InputEvent::Magnify ||
         ev.type == InputEvent::SmartMagnify || ev.type == InputEvent::Scroll) &&
        !isFileDialogOpen() && !jsAlert_.isOpen() && !isPermissionDialogOpen() && !webContextMenu_.isOpen()) {
        int idx = findTabIndexBySlotId(fullscreenSlot_);
        if (idx < 0 && bar_.selected >= 0 && bar_.selected < static_cast<int>(webTabs_.size())) idx = bar_.selected;
        if (idx >= 0 && idx == bar_.selected && webTabs_[idx].tab) {
            auto action = fullscreenZoom_.input(ev, vpW_, vpH_);
            if (!action.script.empty()) webTabs_[idx].tab->executeJavaScriptInAllFrames(action.script);
            if (action.consumed) return;
        }
    }
    if (extensionManagementAlert_.isOpen()) { extensionManagementAlert_.input(ev,time_); return; }
    if (describeSheet_.isOpen() && describePanelInput(ev)) return;
    if (describedEditorSheet_.isOpen() && describedEditorInput(ev)) return;
    if (addExtensionsMenu_.isOpen()) { extensionSettingsInput(ev); return; }
    if (isPermissionDialogOpen()) { permissionAlert_.input(ev); return; }
    if (isDownloadPromptOpen()) { handleDownloadPromptInput(ev); return; }
    if (websiteData_.isOpen()) { websiteData_.input(ev); return; }
    if (notifyPanel_.isOpen() && notifyPanel_.input(ev,notificationTime())) return;
    if (customizeSheet_.isOpen()) {
        customizeSheet_.input(ev, bar_);
        bar_.customizing = customizeSheet_.isOpen();
        bar_.layout(vpW_, vpH_);
        return;
    }
    if (privacyPopoverOpen_ && privacyPopoverInput(ev)) return;
    if (favoriteDialogInput(ev)) return;
    if (favoritesMenu_.isOpen()) {
        int id = favoritesMenu_.input(ev);
        if (id > 0 && id <= int(favorites_.size())) openFavorite(favorites_[id - 1].url, ev.cmd || ev.ctrl);
        return;
    }

    // 00. Web right-click context menu intercepts input when open
    if (webContextMenu_.isOpen()) {
        if (ev.type == InputEvent::ContextMenu && webContextMenu_.bounds().inset(-24.f).contains({ev.x, ev.y}))
            return;
        int id = webContextMenu_.input(ev);
        if (id > 0) triggerWebContextMenuAction(id);
        else if (!webContextMenu_.isOpen() && bar_.selected >= 0 &&
                 bar_.selected < int(webTabs_.size()) && webTabs_[bar_.selected].tab)
            webTabs_[bar_.selected].tab->cancelContextMenu();
        return;
    }
    if (shareMenu_.isOpen()) {
        int id = shareMenu_.input(ev);
        if (id > 0) triggerShareMenuAction(id);
        return;
    }

    if (jsAlert_.isOpen()) {
        jsAlert_.input(ev, time_);
        return;
    }

    // 00b. File Upload Chooser ModalSheet intercepts input
    if (fileDialogSheet_.isOpen()) {
        if (ev.type == InputEvent::Cancel || ev.type == InputEvent::FocusLost) {
            fileDialogPressKind_ = 0; fileDialogPressIndex_ = -1;
            fileDialogEdit_.handleMouseUp();
        }
        if (importScan_) {
            continueSheetDrag(fileDialogSheet_, ev);
            if (importJob_) {
                if (ev.type == E::MouseDown) fileDialogSheet_.input(ev);
                return;
            }
            if (ev.type == InputEvent::FocusGained && importNeedsAccess()) {
                if (selectedBrowserProfiles_.empty()) beginProfileImport(importDirectory_);
                else refreshImportProfiles(selectedBrowserProfiles_.front().browser, importDirectory_);
                return;
            }
            ElementContext context{};
            context.vpW = vpW_; context.vpH = vpH_; context.darkMode = darkMode_;
            if (selectedBrowserProfiles_.size() > 1 && importProfilePopup_.input(ev, context)) return;
            auto sh = fileDialogSheet_.frame();
            const float firstRow = sh.y + 45 + (selectedBrowserProfiles_.size() > 1 ? 24 : 0);
            if (importActions_.input(ev)) {
                fileDialogPressKind_ = 0;
                fileDialogPressIndex_ = -1;
                return;
            }
            if (ev.type == InputEvent::KeyDown && ev.keyCode == KeyCode::Escape) { fileDialogPressKind_ = 0; answerFileDialog({}); }
            else if (ev.type == InputEvent::KeyDown && ev.keyCode == KeyCode::Return) { fileDialogPressKind_ = 0; finishProfileImport(); }
            else if (ev.type == InputEvent::MouseDown) {
                fileDialogPressKind_ = 0; fileDialogPressIndex_ = -1;
                int rowIndex = 0;
                for (int i = 0; i < 4; ++i) {
                    if (i >= 2 && !importItemCount(i)) continue;
                    Rect row{sh.x + 98, firstRow + rowIndex++ * 24.f, sh.w - 120, 24};
                    if (row.contains(mouse_) && importItemCount(i)) { fileDialogPressKind_ = 1; fileDialogPressIndex_ = i; break; }
                }
                if (!fileDialogPressKind_) fileDialogSheet_.input(ev);
            } else if (ev.type == InputEvent::MouseUp && fileDialogPressKind_ != 0) {
                int kind = std::exchange(fileDialogPressKind_, 0);
                int idx = std::exchange(fileDialogPressIndex_, -1);
                if (kind == 1 && idx >= 0 && idx < 4 && importItemCount(idx)) {
                    int rowIndex = 0;
                    for (int i = 0; i < 4; ++i) {
                        if (i >= 2 && !importItemCount(i)) continue;
                        Rect row{sh.x + 98, firstRow + rowIndex++ * 24.f, sh.w - 120, 24};
                        if (i == idx && row.contains(mouse_)) { importSelection_[i] = !importSelection_[i]; break; }
                    }
                }
            }
            return;
        }
        if (ev.type == InputEvent::KeyDown) {
            if (ev.keyCode == KeyCode::Escape) { fileDialogPressKind_ = 0; answerFileDialog({}); return; }
            if (fileDialogInputFocused_) {
                auto act = fileDialogEdit_.handleKey(ev, time_);
                if (act == TextEditAction::Submitted) {
                    if (!fileDialogEdit_.text.empty()) answerFileDialog({fileDialogEdit_.text});
                    else answerFileDialog({});
                    return;
                }
                if (act == TextEditAction::Cancelled) { answerFileDialog({}); return; }
                return;
            }
            return;
        }
        Rect sh = fileDialogSheet_.frame();
        Rect chooseR = {sh.right() - 104.0f, sh.bottom() - 38.0f, 84.0f, 26.0f};
        Rect cancelR = {sh.right() - 190.0f, sh.bottom() - 38.0f, 78.0f, 26.0f};
        if (ev.type == InputEvent::MouseDown) {
            fileDialogPressKind_ = 0; fileDialogPressIndex_ = -1;
            Rect inpR = {sh.x + 24.0f, sh.y + 88.0f, sh.w - 48.0f, 28.0f};
            if (inpR.contains(mouse_)) {
                fileDialogInputFocused_ = true;
                fileDialogEdit_.handleMouseDown(mouse_.x, ev.clickCount, ev.shift, time_);
                return;
            }
            if (chooseR.contains(mouse_)) { fileDialogPressKind_ = 4; return; }
            if (cancelR.contains(mouse_)) { fileDialogPressKind_ = 5; return; }
        }
        if (ev.type == InputEvent::MouseMove && fileDialogEdit_.mouseSelecting) {
            fileDialogEdit_.handleMouseDrag(ev.x, time_);
            return;
        }
        if (ev.type == InputEvent::MouseUp) {
            fileDialogEdit_.handleMouseUp();
            int kind = std::exchange(fileDialogPressKind_, 0);
            if (kind == 4 && chooseR.contains(mouse_)) {
                if (!fileDialogEdit_.text.empty()) answerFileDialog({fileDialogEdit_.text});
                else answerFileDialog({});
                return;
            }
            if (kind == 5 && cancelR.contains(mouse_)) { answerFileDialog({}); return; }
        }
        if (fileDialogSheet_.input(ev)) return;
        return;
    }

    if (!tabOverviewOpen_ && !bar_.editing() && !bar_.menuOpen() && !privacySheetOpen_ && !settingsSheetOpen_ &&
        !activeTabIsStartPage() && !activeTabIsHistoryPage() && bar_.selected >= 0 && bar_.selected < int(webTabs_.size())) {
        auto& slot = webTabs_[bar_.selected];
        auto action = webFullscreen_ ? PageBannerAction::None : slot.failure.bannerInput(ev, pageBannerBounds());
        if (action == PageBannerAction::Reload && slot.tab && !slot.tab->terminateUnresponsiveRenderer()) slot.tab->reload();
        if (action != PageBannerAction::None) return;
        if (slot.failure.error() && ev.type != InputEvent::KeyDown && ev.type != InputEvent::Scroll &&
            webBounds().contains({ev.x, ev.y})) return;
    }

    // 0. Sidebar context menu intercepts input when open
    if (sidebarMenu_.isOpen()) {
        int id = sidebarMenu_.input(ev);
        if (id == 1) sidebarMode_ = SidebarMode::FavoritesFolder;
        else if (id == 2) {
            bookmarkCurrentPage();
        } else if (id == 3) {
            bookmarkSearchEdit_.setText("");
        } else if (id==4 || id==5 || (id >= 100 && id - 100 < int(importProfiles_.size()))) {
            if (id >= 100) openBrowserProfileImport(importProfiles_[id - 100].browser);
            else openBookmarkFileDialog(id == 4);
        }
        return;
    }

    if (clearHistoryHelpAlert_.isOpen()) { clearHistoryHelpAlert_.input(ev,time_); return; }
    if (clearHistorySheet_.isOpen()) { clearHistoryInput(ev); return; }
    if (addressFavPress_.source >= 0 && bar_.editing() &&
        (ev.type == E::MouseMove || ev.type == E::MouseUp || ev.type == E::MiddleMouseUp ||
         ev.type == E::Cancel || ev.type == E::FocusLost)) {
        handleAddressPanelInput(ev, bar_.addressPanel());
        if (ev.type != E::Cancel && ev.type != E::FocusLost) return;
    }
    if (!blocksWebPointer && !bar_.editing() && handleDevToolsDivider(ev)) return;
    if (toolbarPopupOpen && bar_.input(ev)) return;
    auto cefMods = [](const InputEvent& e) -> uint32_t {
        uint32_t m = 0;
        if (e.shift) m |= (1u << 1);
        if (e.ctrl)  m |= (1u << 2);
        if (e.alt)   m |= (1u << 3);
        if (e.cmd)   m |= (1u << 7);
        return m;
    };
    // Keep press, move and release in the displaced page's coordinates.
    const float pullOffset = webFullscreen_ ? 0.f : pullRefresh_.overscrollOffset();
    if (!blocksWebPointer && (releasedLeft || releasedMiddle || (ev.type == E::MouseMove && webLeftPressSlot_))) {
        const uint64_t slot = releasedLeft ? releasedLeft : releasedMiddle ? releasedMiddle : webLeftPressSlot_;
        const int index = findTabIndexBySlotId(slot);
        if (index >= 0 && webTabs_[index].tab) {
            const auto bounds = webBounds();
            const int x = int(std::round(ev.x - bounds.x));
            const int y = int(std::round(ev.y - bounds.y - (index == bar_.selected ? pullOffset : 0.f)));
            auto& tab = webTabs_[index].tab;
            if (ev.type == E::MouseMove) tab->sendMouseMove(x, y, false, 16u | cefMods(ev));
            else tab->sendMouseClick(x, y, releasedMiddle ? 2 : 0, true, std::max(1, ev.clickCount), cefMods(ev));
            return;
        }
    }

    // 0b. Settings ModalSheet intercepts input while open
    if (settingsSheet_.isOpen()) {
        if (settingsUI_.helpAlert.isOpen()) {
            settingsUI_.helpAlert.input(ev, time_);
            return;
        }
#ifdef __APPLE__
        const bool settingsPrimary = ev.cmd && !ev.ctrl;
#else
        const bool settingsPrimary = (ev.ctrl || ev.cmd) && !(ev.ctrl && ev.alt);
#endif
        if (ev.type == InputEvent::KeyDown && settingsPrimary) {
            char sc = (ev.ch >= 1 && ev.ch <= 26)
                ? static_cast<char>('a' + ev.ch - 1)
                : static_cast<char>(std::tolower(static_cast<unsigned char>(ev.ch)));
            if (sc == ',' || sc == 'w') { setSettingsSheetOpen(false); return; }
        }
        Rect sh = settingsSurfaceRect();
        ElementContext pctx{};
        pctx.vpW = vpW_; pctx.vpH = vpH_; pctx.time = time_; pctx.mouse = mouse_;
        pctx.darkMode = (darkMix_.value >= 0.5f); pctx.pointerDown = pointerDown_; pctx.windowActive = bar_.active();
        pctx.reducedMotion = prefersReducedMotion();

        if (settingsTab_ == 11 && profilesSettingsPane_.hasModalOpen()) {
            profilesSettingsPane_.input(ev, pctx, sh, profile_->profiles, bookmarksStore_, extensionStore_);
            return;
        }
        syncSettingsToolbar(sh);
        if (ev.type != InputEvent::MouseDown && ev.type != InputEvent::KeyDown && settingsToolbar_.input(ev)) {
            if (ev.type == InputEvent::MouseUp && !prefersReducedMotion())
                settingsToolbarReleaseUntil_ = time_ + 0.65f;
            return;
        }

        if (settingsTab_ == 10 && aiSettingsPane_.input(ev, pctx, profile_->aiProviders, *profile_->aiGate, settingsStore_)) return;
        if (settingsTab_ == 11 && profilesSettingsPane_.input(ev, pctx, sh, profile_->profiles, bookmarksStore_, extensionStore_)) return;
        if (settingsTab_ == 4 && extensionSettingsInput(ev)) return;
        if (settingsTab_ == 3 && websiteSettingsPaneInput(ev, pctx, sh)) return;
        if (settingsTab_ == 6 && tabSettingsInput(ev, pctx, sh)) return;
        if (settingsFormsInput(ev, pctx, sh)) return;
        if (ev.type == InputEvent::KeyDown && settingsToolbar_.input(ev)) return;
        if (auxiliaryWindow_ == AuxiliaryWindow::Settings &&
            ev.type == InputEvent::KeyDown && ev.keyCode == KeyCode::Escape) {
            closeWindow();
            return;
        }

        if (ev.type == InputEvent::MouseDown && settingsToolbar_.input(ev)) return;
        if (auxiliaryWindow_ == AuxiliaryWindow::Settings || settingsSheet_.input(ev)) return;
    }

    if (privacySheet_.isOpen()) {
        if (ev.type == InputEvent::KeyDown) {
#ifdef __APPLE__
            const bool primary = ev.cmd && !ev.ctrl;
#else
            const bool primary = (ev.ctrl || ev.cmd) && !(ev.ctrl && ev.alt);
#endif
            char sc = (ev.ch >= 1 && ev.ch <= 26)
                ? static_cast<char>('a' + ev.ch - 1)
                : static_cast<char>(std::tolower(static_cast<unsigned char>(ev.ch)));
            if (ev.keyCode == KeyCode::Escape && privacyReportInput(ev)) return;
            if ((primary && sc == 'w') || ev.keyCode == KeyCode::Escape) {
                setPrivacySheetOpen(false);
                return;
            }
        }
        if (privacySheet_.input(ev)) return;
    }
    if (transientPopoverInput(ev)) return;
    if (!webFullscreen_ && findBarOpen_ && (findMatchPopup_.isOpen() ||
        (ev.type == E::MouseDown && ev.y >= describedBannerBounds().bottom()) || ev.type == E::MouseMove || ev.type == E::PointerLeave)) {
        findMatchPopup_.frame = FindBarLayout(findBarRect()).match;
        ElementContext menuContext{};
        menuContext.vpW = vpW_; menuContext.vpH = vpH_;
        menuContext.time = time_; menuContext.mouse = mouse_;
        if (findMatchPopup_.input(ev, menuContext)) return;
    }
    if (!webFullscreen_ && !tabOverviewOpen_ && describedBannerInput(ev)) return;
    if (!webFullscreen_ && !tabOverviewOpen_ && notifyBanner_.input(ev)) return;

    // Handle window focus changes cleanly (CEF focus sync + forward to toolbar to clear hover tooltips)
    if (ev.type == InputEvent::FocusLost || ev.type == InputEvent::FocusGained) {
        if(ev.type==InputEvent::FocusLost) { historyMenu_.close(); historyOutline_.input(ev); }
        bool gained = (ev.type == InputEvent::FocusGained);
        if (gained) syncTranslateControls();
        if (bar_.selected >= 0 && bar_.selected < (int)webTabs_.size() && webTabs_[bar_.selected].tab) {
            bool webFocused = gained && !bar_.editing() && !findBarFocused_ && !overviewSearchFocused_ &&
                              !bookmarkSearchFocused_ && !historySearchFocused_ && !settingsSheetOpen_ &&
                              !notifyPanel_.isOpen();
            webTabs_[bar_.selected].tab->setFocus(webFocused);
        }
        separateStrip_.input(ev,bar_);
        verticalRail_.input(ev,bar_);
        bar_.input(ev);
        return;
    }

    auto normShortcutChar = [](const InputEvent& e) -> char {
        if ((e.cmd || e.ctrl) && e.ch >= 1 && e.ch <= 26) {
            return static_cast<char>('a' + e.ch - 1);
        }
        if (e.ch != 0) return static_cast<char>(std::tolower(static_cast<unsigned char>(e.ch)));
        if (!e.text.empty() && static_cast<unsigned char>(e.text[0]) < 128) {
            return static_cast<char>(std::tolower(static_cast<unsigned char>(e.text[0])));
        }
        return 0;
    };

#ifdef __APPLE__
    const bool primaryMod = ev.cmd && !ev.ctrl;
#else
    const bool primaryMod = (ev.ctrl || ev.cmd) && !(ev.ctrl && ev.alt);
#endif
    if (ev.type == InputEvent::KeyDown && ev.cmd && ev.ctrl && !bar_.menuOpen()) {
        char key = normShortcutChar(ev);
        if (key == '1' || key == '2') {
            if (!tabOverviewOpen_) {
                sidebarMode_ = key == '2' ? SidebarMode::ReadingList : SidebarMode::Bookmarks;
                bookmarkSearchFocused_ = false;
                sidebarScroll_ = 0;
                if (!sidebarOpen_) setSidebarOpen(true);
            }
            return;
        }
    }
    if (ev.type == InputEvent::KeyDown && primaryMod && !bar_.menuOpen()) {
        char key = normShortcutChar(ev);
        if (key == 'h' && ev.shift && !ev.alt) { toolbarAction(ToolbarItem::home); return; }
        if (key == 'b' && ev.shift && !ev.alt) {
            auto& enabled = settingsStore_.data().showFavoritesBar;
            enabled = !enabled;
            settingsStore_.save();
            resizeWebTabs();
            return;
        }
        if (key == 'b' && ev.alt && !ev.shift) {
            if (!tabOverviewOpen_) {
                sidebarMode_ = SidebarMode::Bookmarks;
                bookmarkSearchFocused_ = false;
                sidebarScroll_ = 0;
                if (!sidebarOpen_) setSidebarOpen(true);
            }
            return;
        }
        if (key == 'd' && !ev.alt) {
            if (!ev.shift) bookmarkCurrentPage();
            else if (bar_.selected >= 0 && bar_.selected < int(bar_.tabs.size())) {
                const auto& tab = bar_.tabs[bar_.selected];
                addToReadingList(tab.title, tab.address);
            }
            return;
        }
        if (key == 'f' && !ev.shift && !ev.alt) {
            setFindBarOpen(true);
            return;
        }
        if (key == 'w' && !ev.alt) {
            if (closeFocusedDevTools()) return;
            auto close = ev;
            close.ch = key;
            bar_.input(close);
            return;
        }
        if (key == 'r' && !(ev.shift && ev.alt)) {
            if (ev.shift) toggleReaderMode();
            else reloadTabs(ev.alt);
            return;
        }
        if (key == 't' && ev.shift && !ev.alt) { reopenLastClosedTab(); return; }
    }

    // Show Sidebar shares its shortcut with extension autofill.
    if (ev.type == InputEvent::KeyDown && primaryMod && ev.shift && normShortcutChar(ev) == 'l') {
#ifdef __APPLE__
        if (!blocksWebPointer && handleExtensionShortcut(ev)) return;
#endif
        if (!tabOverviewOpen_) setSidebarOpen(!sidebarOpen_);
        return;
    }

    // 1b. Pre-toolbar global shortcuts that BrowserToolbar would otherwise consume (e.g. Cmd/Ctrl+Shift+T vs Cmd/Ctrl+T)
    if (ev.type == InputEvent::KeyDown && primaryMod && !bar_.editing() &&
        !findBarFocused_ && !historySearchFocused_ && !bookmarkSearchFocused_ && !settingsHomepage_.state().focused) {
        char kc = normShortcutChar(ev);
        if (ev.shift && kc == 'k') { duplicateTab(bar_.selected); return; }
        if (ev.shift && kc == 'c') { copyActiveUrl(); return; }
        if (kc == 'g') { findNext(!ev.shift); return; }
    }

    if ((startPress_.source != -1 || startRecentDetail_.pressedPart != 0 ||
         ev.type == InputEvent::ContextMenu || ev.type == InputEvent::MiddleMouseDown) && startInput(ev)) return;

    if (sidebarHeaderPress_) {
        if (ev.type == InputEvent::MouseMove) return;
        if (ev.type == InputEvent::MouseUp) {
            const int pressed = sidebarHeaderPress_;
            sidebarHeaderPress_ = 0;
            if (!sidebarOpen_ || sidebarMode_ == SidebarMode::Tabs) return;
            if (pressed == 1 && sidebarBackBtnRect_.contains(mouse_)) {
                bookmarkSearchFocused_ = false;
                bookmarkSearchEdit_.setText("");
                const bool inSubFolder = sidebarMode_ == SidebarMode::TopicsFolder ||
                                         sidebarMode_ == SidebarMode::RecentlySavedFolder ||
                                         sidebarMode_ == SidebarMode::FavoritesFolder ||
                                         sidebarMode_ == SidebarMode::TabGroupFavoritesFolder;
                sidebarMode_ = inSubFolder ? SidebarMode::Bookmarks : SidebarMode::Tabs;
            } else if (pressed == 2 && isBookmarkSidebarMode() && sidebarMoreBtnRect_.contains(mouse_)) {
                std::vector<ContextMenu::Item> items = {
                    {"Show Favorites", 1},
                    {"Add Current Page to Bookmarks", 2, bar_.tabs[bar_.selected].isWebPage()},
                    {}, {"Clear Search", 3}, {},
                    {"Import Browsing Data from File or Folder…", 4},
                    {"Export Bookmarks to HTML…", 5},
                };
                importProfiles_ = discoverImportProfiles();
                ContextMenu::Item importBrowser{"Import from Browser"};
                for (int i = 0; i < int(importProfiles_.size()); ++i) {
                    const auto& profile = importProfiles_[i];
                    if (i == 0 || importProfiles_[i - 1].browser != profile.browser)
                        importBrowser.children.push_back({profile.browser, 100 + i});
                }
                if (!importBrowser.children.empty()) items.insert(items.end() - 2, std::move(importBrowser));
                const float sbMenuW = measureContextMenuWidth(sidebarMenu_, items, rendererRef_);
        sidebarMenu_.open({sidebarMoreBtnRect_.x, sidebarMoreBtnRect_.bottom() + 4.0f}, std::move(items), vpW_, vpH_, false, sbMenuW);
            }
            return;
        }
    }

    if (ev.type == InputEvent::KeyDown && ev.keyCode == KeyCode::Escape &&
        bar_.editing() && addressRows_.empty() && addressRecentDetail_.open) {
        closeRecentDetail(true, false);
        return;
    }

    if (ev.type == InputEvent::MouseMove || ev.type == InputEvent::MouseUp ||
        ev.type == InputEvent::PointerLeave || ev.type == InputEvent::Cancel ||
        (ev.type == InputEvent::KeyDown && ev.keyCode == KeyCode::Escape)) {
        if (bar_.capturesPointer() && bar_.input(ev)) return;
        if (separateStrip_.capturesPointer() && separateStrip_.input(ev, bar_)) return;
        if (verticalRail_.capturesPointer() && verticalRail_.input(ev, bar_)) return;
    }
    if (historyMenu_.isOpen()) { historyPageInput(ev); return; }
    if (activeTabIsHistoryPage() && !tabOverviewOpen_ && !bar_.editing() &&
        !bar_.menuOpen() && ev.type != InputEvent::KeyDown && ev.type != InputEvent::Scroll && historyPageInput(ev)) return;

    if (uiPressKind_ != 0 && ev.type == InputEvent::MouseMove) return;
    if (uiPressKind_ == 0) {
        // 2. Forward to BrowserToolbar FIRST (handles traffic lights, tabs, drag-reorder, menus, address bar, downloads!)
        if (!webFullscreen_ && ev.type == E::MouseDown && ev.cmd &&
            customizeSheet_.beginCommandDrag(ev, bar_, vpW_)) {
            bar_.input(InputEvent::signal(E::Cancel));
            return;
        }
        if ((!webFullscreen_ || ev.type == InputEvent::KeyDown) && bar_.input(ev)) {
            if (ev.type == InputEvent::MouseDown) {
                overviewSearchFocused_ = false;
                findBarFocused_ = false;
            }
            return;
        }

        if (!webFullscreen_ && !bar_.menuOpen()) {
            if (stripHeight_ && separateStrip_.input(ev,bar_)) return;
            if (railWidth_ && verticalRail_.input(ev,bar_)) return;
        }
        if (bar_.favoritesBarVisible && !webFullscreen_ && handleFavoritesInput(ev)) return;
    }
    if (activeTabIsHistoryPage() && !tabOverviewOpen_ && ev.type==InputEvent::KeyDown && historyPageInput(ev)) return;
    const auto web = webBounds();
    const Vec2 pointer{ev.x, ev.y};
    const bool liveWeb = !activeTabIsStartPage() && !activeTabIsHistoryPage() && !tabOverviewOpen_ &&
        bar_.selected >= 0 && bar_.selected < int(webTabs_.size()) && webTabs_[bar_.selected].tab;
    auto* webTab = liveWeb ? webTabs_[bar_.selected].tab.get() : nullptr;
    const uint64_t webSlot = liveWeb ? webTabs_[bar_.selected].slotId : 0;
    const int webX = int(std::round(pointer.x - web.x));
    const int webY = int(std::round(pointer.y - web.y - pullOffset));
    if (webTab && !blocksWebPointer && web.contains(pointer) &&
        (ev.type == E::MouseDown || ev.type == E::MiddleMouseDown || ev.type == E::ContextMenu)) {
        if (webY < 0) return;
        if (webTabs_[bar_.selected].refreshCover)
            releaseNavigationCoverForInput(webTabs_[bar_.selected]);
    }
    if (ev.type == E::ContextMenu) {
        if (webTab && !blocksWebPointer && web.contains(pointer)) {
#ifdef __APPLE__
            if (webTab->hasNativeChildView()) macFinishWebContextPress(tabWindowHandle_);
#endif
            webTab->setFocus(true);
            webTab->sendMouseMove(webX, webY, false);
            webHoverSlot_ = webSlot;
            webTab->sendMouseClick(webX, webY, 1, false, 1);
            webTab->sendMouseClick(webX, webY, 1, true, 1);
        }
        return;
    }

    if (ev.type == InputEvent::MouseMove && pointerDown_) {
        if (overviewSearchFocused_ && overviewSearchEdit_.mouseSelecting) overviewSearchEdit_.handleMouseDrag(ev.x, time_);
        if (findBarFocused_ && findBarEdit_.mouseSelecting) findBarEdit_.handleMouseDrag(ev.x, time_);
        if (bookmarkSearchFocused_ && bookmarkSearchEdit_.mouseSelecting) bookmarkSearchEdit_.handleMouseDrag(ev.x, time_);
        if (historySearchFocused_ && historySearchEdit_.mouseSelecting) historySearchEdit_.handleMouseDrag(ev.x, time_);
        return;
    }
    if (ev.type == InputEvent::MouseMove && !pointerDown_) {
        if (webTab && !blocksWebPointer && web.contains(pointer)) {
            webTab->sendMouseMove(webX, webY, false);
            webHoverSlot_ = webSlot;
#ifdef __APPLE__
            updateLiveText(true);
#endif
        }
    }
    if (ev.type == InputEvent::MouseUp) {
        overviewSearchEdit_.handleMouseUp();
        findBarEdit_.handleMouseUp();
        bookmarkSearchEdit_.handleMouseUp();
        historySearchEdit_.handleMouseUp();
        int kind = std::exchange(uiPressKind_, 0);
        int idx = std::exchange(uiPressIndex_, -1);
        if (kind == 0) return;
        // Find-on-Page bar buttons (1..4)
        if (!webFullscreen_ && findBarOpen_ && !findBarHiding_ && kind >= 1 && kind <= 4) {
            const FindBarLayout row(findBarRect());
            if (kind == 1 && row.prev.contains(mouse_)) findNext(false);
            else if (kind == 2 && row.next.contains(mouse_)) findNext(true);
            else if (kind == 3 && row.done.contains(mouse_)) setFindBarOpen(false);
            else if (kind == 4 && row.clear.inset(-3.f).contains(mouse_)) {
                findBarEdit_.setText("");
                findBarFocused_ = true;
                updateFindQuery();
            }
            return;
        }
        // Sidebar buttons/items (10..13)
        if (!webFullscreen_ && currentSidebarProgress() > 0.5f && sidebarLayout_.viewport.contains(mouse_)) {
            if (kind == 10 && sidebarMode_ == SidebarMode::Tabs) {
                for (const auto& [tabIdx, cr] : sidebarCloseBtnRects_) {
                    if (tabIdx == idx && cr.inset(-3.0f).contains(mouse_) && tabIdx >= 0 && tabIdx < (int)bar_.tabs.size()) {
                        closeTab(tabIdx);
                        syncHistoriesSize();
                        syncNavState();
                        break;
                    }
                }
                return;
            }
            if (kind == 14 && sidebarMode_ == SidebarMode::Tabs) {
                for (const auto& [tabIdx, ar] : sidebarAudioBtnRects_) {
                    if (tabIdx == idx && ar.inset(-3.0f).contains(mouse_) && tabIdx >= 0 && tabIdx < (int)bar_.tabs.size()) {
                        toggleMuteTab(tabIdx);
                        break;
                    }
                }
                return;
            }
            if ((kind == 11 || kind == 12) && sidebarMode_ == SidebarMode::Bookmarks) {
                auto& shelf = kind == 11 ? bookmarkTopics_ : bookmarkRecent_;
                if (idx == -10 || idx == -20) {
                    const int wantDir = (idx == -10) ? -1 : 1;
                    if (shelf.hitArrow(mouse_) == wantDir)
                        shelf.stepBy(float(wantDir) * shelf.stepSize);
                } else if (idx >= 0 && idx < int(bookmarks_.size()) && shelf.hit(mouse_) == idx) {
                    const auto destination = bookmarks_[idx];
                    navigateActiveTab(destination.url, destination.title);
                }
                return;
            }
            if (kind == 15 && sidebarMode_ == SidebarMode::TopicsFolder) {
                for (const auto& card : sidebarTopicCards_) {
                    if (card.entry == idx && card.bounds.contains(mouse_) &&
                        idx >= 0 && idx < int(bookmarks_.size())) {
                        const auto destination = bookmarks_[idx];
                        navigateActiveTab(destination.url, destination.title);
                        break;
                    }
                }
                return;
            }
            if (kind == 13) {
                int hitIdx = sidebarLayout_.hitTest(mouse_, sidebarItems_);
                if (hitIdx == idx && hitIdx >= 0 && hitIdx < (int)sidebarItems_.size()) {
                    activateSidebarItem(sidebarItems_[hitIdx]);
                }
                return;
            }
        }
        // Tab Overview buttons/cards (20..23)
        if (tabOverviewOpen_ && !overviewAnimating_ && kind >= 20 && kind <= 23) {
            if (kind == 20 && overviewClearBtnRect_.w > 0 && overviewClearBtnRect_.inset(-3.0f).contains(mouse_)) {
                clearOverviewCloseAnimations();
                overviewSearchEdit_.setText("");
                overviewScrollY_ = 0;
                return;
            }
            const auto hit = hitOverviewCardAt(mouse_);
            if (kind == 21 || kind == 22) {
                if (hit.index == idx && idx >= 0) {
                    if (kind == 21 && hit.close) closeTab(idx);
                    else if (kind == 22 && !hit.close) closeOverviewSelecting(idx);
                }
                return;
            }
            if (kind == 23 && hit.add) {
                const std::string prevAddr = (bar_.selected >= 0 && bar_.selected < int(bar_.tabs.size()))
                    ? bar_.tabs[bar_.selected].address : std::string{};
                bar_.newTab();
                syncHistoriesSize();
                syncWebTabsSize();
                syncStoresToUi();
                openDefaultPage(settingsStore_.data().newTabsOpenWith, prevAddr);
                pinchCard_ = bar_.selected;
                setTabOverviewOpen(false);
                syncNavState();
                return;
            }
        }
        // Start Page Edit & Privacy Show More buttons (30..31)
        if (activeTabIsStartPage()) {
            if (kind == 30 && startPageEditButtonRect().contains(mouse_)) {
                setEditPopoverOpen(!editPopoverOpen_);
                return;
            }
            if (kind == 31 && !privateMode_ && settingsStore_.data().showPrivacyReportInStartPage && privacyShowMoreRect().contains(mouse_)) {
                setPrivacySheetOpen(true);
                return;
            }
        }
        return;
    }
    if (ev.type == InputEvent::MiddleMouseDown || ev.type == InputEvent::MiddleMouseUp) {
        const Vec2 point{ev.x, ev.y};
        if (tabOverviewOpen_) {
            sidebarMiddleDown_ = 0;
            if (!overviewAnimating_) {
                const int hitIdx = hitOverviewCardAt(point).index;
                if (ev.type == InputEvent::MiddleMouseDown) {
                    syncWebTabsSize();
                    if (hitIdx >= 0 && hitIdx < int(webTabs_.size()) && bar_.tabs.size() > 1) {
                        if (webTabs_[hitIdx].slotId == 0) webTabs_[hitIdx].slotId = nextTabSlotId_++;
                        overviewMiddleDownSlot_ = webTabs_[hitIdx].slotId;
                    } else {
                        overviewMiddleDownSlot_ = 0;
                    }
                } else {
                    const uint64_t pressedSlot = std::exchange(overviewMiddleDownSlot_, 0);
                    if (pressedSlot != 0 && bar_.tabs.size() > 1 && hitIdx >= 0 &&
                        hitIdx < int(webTabs_.size()) && webTabs_[hitIdx].slotId == pressedSlot) {
                        closeTab(hitIdx);
                    }
                }
            } else {
                overviewMiddleDownSlot_ = 0;
            }
            return;
        }
        const int row = sidebarLayout_.hitTest(point, sidebarItems_);
        if (!webFullscreen_ && sidebarMode_ == SidebarMode::Tabs && row > 0 && row <= int(webTabs_.size()) &&
            sidebarItems_[row].id.starts_with("tab:")) {
            const auto id = webTabs_[row - 1].slotId;
            if (ev.type == InputEvent::MiddleMouseDown) sidebarMiddleDown_ = id;
            else {
                if (id && id == sidebarMiddleDown_) closeTab(row - 1);
                sidebarMiddleDown_ = 0;
            }
            return;
        }
        if (sidebarMiddleDown_) { sidebarMiddleDown_ = 0; return; }
        if (ev.type == E::MiddleMouseDown && webTab && !blocksWebPointer && web.contains(pointer)) {
            webMiddlePressSlot_ = webSlot;
            webTab->setFocus(true);
            webTab->sendMouseClick(webX, webY, 2, false, 1, cefMods(ev));
        }
        return;
    }
    if (ev.type == InputEvent::Magnify || ev.type == InputEvent::GestureContacts) {
        if (!webFullscreen_) pageMagnify(ev);
        return;
    }
    if (ev.type == InputEvent::Swipe) {
        if (!bar_.editing() && !webFullscreen_ && !pinch_.active() &&
            !tabOverviewOpen_ && !overviewAnimating_ && !elastic_.isOverscrolling() &&
            !pullRefresh_.isOwningGesture())
            pageSwipe(ev);
        return;
    }
    if (ev.type == InputEvent::Scroll) {
        if (tabOverviewOpen_ || overviewAnimating_) {
            if (!overviewAnimating_) {
                const auto grid = computeOverviewGrid(contentBounds());
                const int count = int(overviewVisibleTabs().size()) + (overviewSearchEdit_.text.empty() ? 1 : 0);
                const float current = pageTop() + 63.f - grid.topY;
                const float maxScroll = count ? std::max(0.f, grid.cardRect(count - 1).bottom() + current + 60.f - vpH_) : 0.f;
                overviewScrollY_ = clampf(current - ev.dy * (scrollUsesPoints(ev) ? 1.f : 40.f), 0.f, maxScroll);
            }
            return;
        }
        if (!webFullscreen_ && !elastic_.isOverscrolling() && !pullRefresh_.isOwningGesture() &&
            (pullRefresh_.isScrollingDuringRefresh() || pullRefresh_.overscrollOffset() == 0) &&
            sidebarLayout_.bounds.contains({ev.x, ev.y}) && sidebarOpen_) {
            if (sidebarMode_ == SidebarMode::Bookmarks && sidebarLayout_.viewport.contains({ev.x, ev.y})) {
                const float dx = ev.shift && !ev.dx ? ev.dy : ev.dx;
                if (dx && (ev.shift || std::abs(dx) > std::abs(ev.dy))) {
                    for (auto* shelf : {&bookmarkTopics_, &bookmarkRecent_}) {
                        if (shelf->limit > 0 && shelf->frame.contains({ev.x, ev.y})) {
                            shelf->scrollImmediate(-dx * (scrollUsesPoints(ev) ? 1.f : 40.f));
                            return;
                        }
                    }
                }
            }
            sidebarScroll_ = clampf(sidebarScroll_ - ev.dy * (scrollUsesPoints(ev) ? 1.f : Metrics::kSidebarRowH),
                                    0, sidebarLayout_.maxScroll);
            return;
        }
        auto pageEvent = ev;
        orientShiftWheel(pageEvent);
        // A wheel over the focused address field still scrolls the active
        // page. Give the renderer a point inside its viewport.
        if (bar_.editing() && !web.contains(pointer) &&
            bar_.tabRect(bar_.selected).contains(pointer)) {
            pageEvent.x = clampf(ev.x, web.x, web.right() - 1.f);
            pageEvent.y = web.center().y;
        }
        if (webTab && !webTabs_[bar_.selected].failure.error() && web.contains({pageEvent.x, pageEvent.y}) &&
            (ev.phase == ScrollPhase::MayBegin || ev.phase == ScrollPhase::Began)) {
            const float zoom = std::max(.25f, zoomPercent_ * .01f);
            webTab->probeScrollState(int(std::round((pageEvent.x - web.x) / zoom)),
                                     int(std::round(std::max(0.f, pageEvent.y - web.y - pullOffset) / zoom)));
        }
        if (!bar_.editing() && !webFullscreen_ && !pinch_.active() &&
            !elastic_.isOverscrolling() && !pullRefresh_.isOwningGesture() && pageSwipe(pageEvent)) return;
        if (activeTabIsHistoryPage()) {
            // Let the swipe recognizer see the whole contact, including a
            // release over the outline. The list still owns vertical scroll.
            historyPageInput(pageEvent);
            return;
        }
        if (activeTabIsStartPage()) {
            startPageScroll(pageEvent);
        } else if (webTab) {
            if (!web.contains({pageEvent.x, pageEvent.y}) && !elastic_.isElasticInteractionActive() &&
                !pullRefresh_.isOwningGesture() &&
                (pullRefresh_.isScrollingDuringRefresh() || pullRefresh_.overscrollOffset() == 0)) {
#if defined(__APPLE__) || defined(_WIN32)
                if (ev.precise) webTab->sendTrackpadScroll(0, 0, 0, 0, ScrollPhase::Cancelled);
#endif
                return;
            }
            const int lx = int(std::round(pageEvent.x - web.x));
            const int ly = int(std::round(pageEvent.y - web.y));
            pageScroll(pageEvent, lx, ly, detentsY);
        }
        return;
    }

    if (ev.type == InputEvent::KeyDown) {
        const bool mod = primaryMod;
        if (overviewSearchFocused_) {
            const auto query = overviewSearchEdit_.text;
            auto act = overviewSearchEdit_.handleKey(ev, time_);
            if (query != overviewSearchEdit_.text) {
                clearOverviewCloseAnimations();
                overviewScrollY_ = 0;
            }
            if (act == TextEditAction::Submitted || act == TextEditAction::Cancelled) overviewSearchFocused_ = false;
            return;
        }
        if (findBarFocused_) {
            char fc = normShortcutChar(ev);
            if (mod && !ev.alt && fc == 'g') { findNext(!ev.shift); return; }
            if (mod && !ev.alt && !ev.shift && fc == 'l') { findBarFocused_ = false; bar_.focusAddress(); return; }
            std::string prevQuery = findBarEdit_.text;
            auto act = findBarEdit_.handleKey(ev, time_);
            if (act == TextEditAction::Cancelled) { findBarFocused_ = false; setFindBarOpen(false); }
            else if (act == TextEditAction::Submitted) { findNext(!ev.shift); }
            else if (findBarEdit_.text != prevQuery) updateFindQuery();
            return;
        }
        if (bookmarkSearchFocused_) {
            auto act = bookmarkSearchEdit_.handleKey(ev, time_);
            sidebarScroll_ = 0;
            if (act == TextEditAction::Cancelled || act == TextEditAction::Submitted) bookmarkSearchFocused_ = false;
            return;
        }
        if (historySearchFocused_) {
            auto act = historySearchEdit_.handleKey(ev, time_);
            if (act == TextEditAction::Cancelled || act == TextEditAction::Submitted) historySearchFocused_ = false;
            return;
        }
        if (ev.keyCode == KeyCode::Escape) {
            if (activeTabIsStartPage() && startRecentDetail_.open) {
                closeRecentDetail(false, false);
                return;
            }
            if (bar_.selected >= 0 && bar_.selected < (int)webTabs_.size() && !webTabs_[bar_.selected].pickerHost.empty()) {
                finishDistractionControl(false);
                return;
            }
            if ((fullscreenHost_ && fullscreenHost_->isFullscreenActive()) || webFullscreen_) {
                WebTab* activeTab = (bar_.selected >= 0 && bar_.selected < (int)webTabs_.size())
                    ? webTabs_[bar_.selected].tab.get() : nullptr;
                if (fullscreenHost_ && fullscreenHost_->isFullscreenActive()) {
                    fullscreenHost_->requestUserExit(activeTab);
                } else {
                    setWebFullscreen(false);
                    if (activeTab) activeTab->exitHTMLFullscreen();
                }
                return;
            }
            if (findBarOpen_) {
                setFindBarOpen(false);
                return;
            }
            if (tabOverviewOpen_) { setTabOverviewOpen(false); return; }
            // Otherwise fall through so Escape is delivered to the live web page (modals, menus, autocomplete)
        }
        if (!bar_.editing() && !tabOverviewOpen_ && activeTabIsStartPage() && startKeyboardScroll(ev)) return;
        char c = normShortcutChar(ev);
        if (mod && !ev.alt && ev.shift && c == '\\') { setTabOverviewOpen(!tabOverviewOpen_); return; }
        if (mod && !ev.alt && c == 'n') {
            auto child = std::make_shared<SafariumApp>(ev.shift, profile_, activeProfileId_);
            const bool canUsePage = ev.shift == privateMode_ && bar_.selected >= 0 && bar_.selected < int(bar_.tabs.size());
            child->openInitialTabs(false, canUsePage ? bar_.tabs[bar_.selected].address : std::string{});
            openWindow(child, WindowKind::Independent);
            return;
        }
        if (mod && !ev.alt && !ev.shift && c == 'y') { openHistoryPage(); return; }
        if (mod && !ev.alt && !ev.shift && c == ',') { setSettingsSheetOpen(!settingsSheetOpen_); return; }
        if (mod && !ev.alt && !ev.shift && c == 't') { bar_.newTab(); return; }
        if (mod && !ev.alt && ev.shift && c == 'c') { copyActiveUrl(); return; }
        if (mod && !ev.alt && c == 'g') { findNext(!ev.shift); return; }
        if (mod && !ev.alt && !ev.shift && c == 'l') { bar_.focusAddress(); return; }
        if (mod && !ev.alt && !ev.shift && c == 'p') { printActivePage(); return; }
        if (mod && !ev.alt && !ev.shift && c == '[') { if (bar_.onAction) bar_.onAction(BrowserToolbar::Action::Back, bar_.selected); return; }
        if (mod && !ev.alt && !ev.shift && c == ']') { if (bar_.onAction) bar_.onAction(BrowserToolbar::Action::Forward, bar_.selected); return; }
#ifdef __APPLE__
        if (ev.cmd && ev.ctrl && !ev.alt && !ev.shift && c == 'd') {
            if (const char* e = std::getenv("SAFARIUM_LOOKUP_DEBUG"); e && e[0] == '1') {
                std::fprintf(stderr, "[lk-key] Cmd+Ctrl+D mouse=(%.1f,%.1f)\n", mouse_.x, mouse_.y);
            }
            performMacLookUpAtPoint(mouse_.x, mouse_.y);
            return;
        }
        if (ev.cmd && !ev.ctrl && !ev.alt && !ev.shift &&
            (ev.keyCode == KeyCode::LeftArrow || ev.keyCode == KeyCode::RightArrow)) {
            const bool editableInWeb = !activeTabIsStartPage() && !activeTabIsHistoryPage() && !tabOverviewOpen_ &&
                bar_.selected >= 0 && bar_.selected < (int)webTabs_.size() && webTabs_[bar_.selected].tab &&
                webTabs_[bar_.selected].tab->isEditableFocused();
            if (!editableInWeb) {
                if (bar_.onAction) {
                    bar_.onAction(ev.keyCode == KeyCode::LeftArrow ? BrowserToolbar::Action::Back
                                                                   : BrowserToolbar::Action::Forward,
                                  bar_.selected);
                }
                return;
            }
        }
#endif
        if (mod && !ev.alt && (c == '=' || c == '+')) { stepZoom(true); return; }
        if (mod && !ev.alt && !ev.shift && c == '-') { stepZoom(false); return; }
        if (mod && !ev.alt && !ev.shift && c == '0') { applyZoomToActiveTab(100); return; }
        if (primaryMod && ev.alt && !ev.shift && c == 'i') { openDevToolsForActiveTab(); return; }
        if (mod && !ev.alt && !ev.shift && settingsStore_.data().cmdNumberSwitch && c >= '1' && c <= '9') {
            int idx = (c == '9') ? ((int)bar_.tabs.size() - 1) : (c - '1');
            if (idx >= 0 && idx < (int)bar_.tabs.size()) selectTab(idx);
            return;
        }
#ifdef __APPLE__
        if (!blocksWebPointer && handleExtensionShortcut(ev)) return;
#endif
        if (!activeTabIsStartPage() && !activeTabIsHistoryPage() && !tabOverviewOpen_ &&
            bar_.selected >= 0 && bar_.selected < (int)webTabs_.size() && webTabs_[bar_.selected].tab) {
            auto& tab = webTabs_[bar_.selected].tab;
            sendBrowserKey(tab.get(), ev);
            return;
        }
        return;
    }

    if (ev.type == InputEvent::MouseDown) {
        uiPressKind_ = 0; uiPressIndex_ = -1;
        overviewSearchFocused_ = false;
        bookmarkSearchFocused_ = false;
        historySearchFocused_ = false;
        if (!webFullscreen_ && findBarOpen_ && mouse_.y >= describedBannerBounds().bottom() && findBarRect().contains(mouse_)) {
            const FindBarLayout row(findBarRect());
            if (row.prev.contains(mouse_)) uiPressKind_ = 1;
            else if (row.next.contains(mouse_)) uiPressKind_ = 2;
            else if (row.done.contains(mouse_)) uiPressKind_ = 3;
            else if (row.search.contains(mouse_)) {
                findBarFocused_ = true;
                if (!findBarEdit_.text.empty() && row.clear.inset(-3.f).contains(mouse_)) uiPressKind_ = 4;
                else findBarEdit_.handleMouseDown(mouse_.x, ev.clickCount, ev.shift, time_);
            }
            return;
        }
        findBarFocused_ = false;

        // Sidebar clicks via LiquidGlassCPP SidebarLayout::hitTest + activateSidebarItem
        if (!webFullscreen_ && currentSidebarProgress() > 0.5f && sidebarLayout_.viewport.contains(mouse_)) {
            // Check hover close buttons on live tab rows first
            if (sidebarMode_ == SidebarMode::Tabs) {
                for (const auto& [tabIdx, ar] : sidebarAudioBtnRects_) {
                    if (ar.inset(-3.0f).contains(mouse_) && tabIdx >= 0 && tabIdx < (int)bar_.tabs.size()) {
                        uiPressKind_ = 14; uiPressIndex_ = tabIdx;
                        return;
                    }
                }
                for (const auto& [tabIdx, cr] : sidebarCloseBtnRects_) {
                    if (cr.inset(-3.0f).contains(mouse_) && tabIdx >= 0 && tabIdx < (int)bar_.tabs.size()) {
                        uiPressKind_ = 10; uiPressIndex_ = tabIdx;
                        return;
                    }
                }
            }
            // Separate < Back and ... More buttons in Bookmarks sub-views / ReadingList
            if (sidebarMode_ != SidebarMode::Tabs) {
                if (sidebarBackBtnRect_.w > 0 && sidebarBackBtnRect_.contains(mouse_)) {
                    sidebarHeaderPress_ = 1;
                    return;
                }
                if (isBookmarkSidebarMode() && sidebarMoreBtnRect_.w > 0 && sidebarMoreBtnRect_.contains(mouse_)) {
                    sidebarHeaderPress_ = 2;
                    return;
                }
            }
            // Check Bookmarks interactive controls (Search field, Topics/Recent shelves & arrows, Topics 2-col grid)
            if (isBookmarkSidebarMode()) {
                if (bookmarkSearchRect_.w > 0 && bookmarkSearchRect_.contains(mouse_)) {
                    bookmarkSearchFocused_ = true;
                    bookmarkSearchEdit_.handleMouseDown(mouse_.x, ev.clickCount, ev.shift, time_);
                    return;
                }
                if (sidebarMode_ == SidebarMode::Bookmarks) {
                    for (auto* shelf : {&bookmarkTopics_, &bookmarkRecent_}) {
                        if (int dir = shelf->hitArrow(mouse_); dir != 0) {
                            uiPressKind_ = shelf == &bookmarkTopics_ ? 11 : 12;
                            uiPressIndex_ = dir < 0 ? -10 : -20;
                            return;
                        }
                        if (int i = shelf->hit(mouse_); i >= 0) {
                            uiPressKind_ = shelf == &bookmarkTopics_ ? 11 : 12;
                            uiPressIndex_ = i;
                            return;
                        }
                    }
                } else if (sidebarMode_ == SidebarMode::TopicsFolder) {
                    for (const auto& card : sidebarTopicCards_) {
                        if (card.bounds.contains(mouse_) && card.entry >= 0) {
                            uiPressKind_ = 15;
                            uiPressIndex_ = card.entry;
                            return;
                        }
                    }
                }
            }
            int hitIdx = sidebarLayout_.hitTest(mouse_, sidebarItems_);
            if (hitIdx >= 0 && hitIdx < (int)sidebarItems_.size()) {
                uiPressKind_ = 13; uiPressIndex_ = hitIdx;
            }
            return;
        }

        // Tab Overview clicks
        if (tabOverviewOpen_ && !overviewAnimating_) {
            Rect sr = overviewSearchRect();
            if (sr.contains(mouse_)) {
                if (overviewClearBtnRect_.w > 0 && overviewClearBtnRect_.inset(-3.0f).contains(mouse_)) {
                    uiPressKind_ = 20;
                } else {
                    overviewSearchFocused_ = true;
                    overviewSearchEdit_.handleMouseDown(mouse_.x, ev.clickCount, ev.shift, time_);
                }
                return;
            }
            const auto hit = hitOverviewCardAt(mouse_);
            if (hit.index >= 0) {
                uiPressKind_ = hit.close ? 21 : 22;
                uiPressIndex_ = hit.index;
            } else if (hit.add) {
                uiPressKind_ = 23;
            }
            return;
        }

        // Start Page clicks (Favorites, Recently Viewed, Privacy Show More, Edit)
        if (activeTabIsStartPage()) {
            if (!startRecentDetail_.open && startPageEditButtonRect().contains(mouse_)) {
                uiPressKind_ = 30;
                return;
            }
            if (!startRecentDetail_.open && !privateMode_ && settingsStore_.data().showPrivacyReportInStartPage && privacyShowMoreRect().contains(mouse_)) {
                uiPressKind_ = 31;
                return;
            }
            if (startInput(ev)) return;
        } else if (webTab && !blocksWebPointer && web.contains(pointer)) {
            lastDownloadClickOrigin_ = pointer;
            webLeftPressSlot_ = webSlot;
            webTabs_[bar_.selected].nativeRevealUntil = 0.f;
            // Pointer down precedes same-document routing and lazy content
            // replacement. Refresh before the click reaches the renderer.
            if (webTab->hasNativeChildView() && !webTabs_[bar_.selected].isLoading)
                webTab->requestBackgroundSnapshot();
#ifdef __APPLE__
            if (!liveText_) updateLiveText(true);
#endif
            webTab->setFocus(true);
            webTab->sendMouseClick(webX, webY, 0, false, std::max(1, ev.clickCount), cefMods(ev));
        }
    }
}

std::vector<ReadingItem> SafariumApp::addressReadingList() const {
    if (!readingList_.empty() || privateMode_) return readingList_;
    return {{"MacBook Pro - Apple", "apple.com", "https://www.apple.com/macbook-pro/"},
            {"GitHub — Build and ship software", "github.com", "https://github.com/"},
            {"WebKit — Open Source Browser Engine", "webkit.org", "https://webkit.org/"}};
}

size_t SafariumApp::addressFavoriteCount() const {
    return settingsStore_.data().showFavoritesInSearch ? favorites_.size() : 0;
}

float SafariumApp::addressFavoritesRows() const {
    int count = int(addressFavoriteCount());
    for (const auto& exit : addressFavoriteExits_) count = std::max(count, exit.previousCount);
    const float rows = float((count + 5) / 6);
    const float collapsed = std::min(2.f, rows);
    return collapsed + (rows - collapsed) * addressPopoverExpand_.value;
}

void SafariumApp::updateAddressFavoritesHeight() {
    if (activeTabIsStartPage()) {
        bar_.addressPanelHeight = 0;
        return;
    }
    const float contentW = std::max(120.f, bar_.addressPanel().w - 76.f);
    const float iconSz = std::min(66.f, (contentW - 40.f) / 6.f);
    const float rowStep = iconSz + 38.f;
    float height = addressFavoriteCount() == 0 && addressFavoriteExits_.empty() ? 30.f : 70.f + addressFavoritesRows() * rowStep + 10.f;
    if (!recents_.empty()) height += 216.f;
    const auto reading = addressReadingList();
    const size_t rlCount = std::min<size_t>(6, reading.size());
    const size_t rlRows = (rlCount + 1) / 2;
    height += rlCount == 0 ? 14.f : 38.f + float(rlRows) * 118.f;
    const float detailT = clampf(addressRecentDetail_.progress.value, 0.f, 1.f);
    if (detailT > 0.001f) {
        height = lerpf(height, addressRecentDetailHeight(), detailT);
    }
    bar_.addressPanelHeight = height;
    auto& detail = addressRecentDetail_;
    if (!detail.open && detail.savedOverviewScrollY > 0.f) {
        // A short detail can still be growing back to the overview. Keep
        // painting the saved position until the scroll range can hold it.
        if (detailT <= .001f || height - bar_.addressPanel().h >= detail.savedOverviewScrollY)
            bar_.resetAddressPanelScroll(std::exchange(detail.savedOverviewScrollY, 0.f));
    }
}

namespace {

size_t caseInsensitivePrefixBytes(std::string_view candidate, std::string_view typed) {
    if (typed.empty() || candidate.size() < typed.size()) return 0;
    // UTF-8 prefix match returning the candidate byte offset.
    auto nextCodepoint = [](std::string_view s, size_t& idx) -> uint32_t {
        unsigned char c0 = static_cast<unsigned char>(s[idx]);
        if (c0 < 0x80u) { ++idx; return c0; }
        if ((c0 & 0xE0u) == 0xC0u && idx + 1 < s.size()) {
            uint32_t cp = ((c0 & 0x1Fu) << 6) | (static_cast<unsigned char>(s[idx + 1]) & 0x3Fu);
            idx += 2;
            return cp;
        }
        if ((c0 & 0xF0u) == 0xE0u && idx + 2 < s.size()) {
            uint32_t cp = ((c0 & 0x0Fu) << 12) |
                          ((static_cast<unsigned char>(s[idx + 1]) & 0x3Fu) << 6) |
                          (static_cast<unsigned char>(s[idx + 2]) & 0x3Fu);
            idx += 3;
            return cp;
        }
        if ((c0 & 0xF8u) == 0xF0u && idx + 3 < s.size()) {
            uint32_t cp = ((c0 & 0x07u) << 18) |
                          ((static_cast<unsigned char>(s[idx + 1]) & 0x3Fu) << 12) |
                          ((static_cast<unsigned char>(s[idx + 2]) & 0x3Fu) << 6) |
                          (static_cast<unsigned char>(s[idx + 3]) & 0x3Fu);
            idx += 4;
            return cp;
        }
        ++idx;
        return c0;
    };
    auto fold = [](uint32_t cp) -> uint32_t {
        if (cp >= 'A' && cp <= 'Z') return cp + 32;
        if (cp == 0x0130u || cp == 0x0131u) return 'i';
        if (cp >= 0xC0u && cp <= 0xDEu && cp != 0xD7u) return cp + 32;
        if (cp == 0x015Eu) return 0x015Fu;
        if (cp == 0x011Eu) return 0x011Fu;
        return cp;
    };
    size_t ci = 0, ti = 0;
    while (ti < typed.size()) {
        if (ci >= candidate.size()) return 0;
        if (fold(nextCodepoint(candidate, ci)) != fold(nextCodepoint(typed, ti))) return 0;
    }
    return ci;
}

std::string preferredURLCompletionForQuery(const std::string& rawUrl, std::string_view typedQuery) {
    if (rawUrl.empty()) return {};
    std::string full = rawUrl;
    const size_t schemePos = full.find("://");
    if (schemePos != std::string::npos && full.ends_with('/') &&
        full.find_first_of("/?#", schemePos + 3) == full.size() - 1) {
        full.pop_back();
    }
    std::string hostAndPath = (schemePos != std::string::npos) ? full.substr(schemePos + 3) : full;
    std::string clean = hostAndPath;
    if (clean.starts_with("www.") && clean.size() > 4) clean.erase(0, 4);

    size_t a = typedQuery.find_first_not_of(" \t\r\n");
    size_t b = typedQuery.find_last_not_of(" \t\r\n");
    std::string_view trimmed = (a != std::string_view::npos && b >= a) ? typedQuery.substr(a, b - a + 1) : std::string_view{};
    if (!trimmed.empty()) {
        for (const std::string* cand : {&clean, &hostAndPath, &full}) {
            if (!cand->empty() && caseInsensitivePrefixBytes(*cand, trimmed) > 0) return *cand;
        }
    }
    return clean.empty() ? full : clean;
}

bool queryLooksLikeDirectURL(std::string_view q) {
    size_t a = q.find_first_not_of(" \t\r\n");
    if (a == std::string_view::npos) return false;
    q.remove_prefix(a);
    if (q.find(' ') != std::string_view::npos) return false;
    if (q.find("://") != std::string_view::npos || q.starts_with("localhost") || q.starts_with("about:")) return true;
    const size_t dot = q.find('.');
    return dot != std::string_view::npos && dot > 0 && dot + 1 < q.size();
}

} // namespace

void SafariumApp::applyAddressSuggestionAutoFill(int index, bool explicitMove) {
    const auto engineId = settingsStore_.data().effectiveSearchEngine(privateMode_);
    const std::string engineName = BrowserSettingsStore::searchEngineInfo(engineId).name;
    const std::string searchSuffix = " — Search " + engineName;

    if (index < 0 || index >= int(addressRows_.size())) {
        if (!addressUserTyped_.empty()) {
            const bool isUrl = queryLooksLikeDirectURL(addressUserTyped_);
            if (explicitMove) {
                bar_.setAddressCompletion(addressUserTyped_, addressUserTyped_.size(),
                                          isUrl ? std::string{} : searchSuffix, false,
                                          {}, isUrl ? "sf:globe" : "sf:magnifyingglass");
            } else {
                bar_.setAddressVisualHint(isUrl ? std::string{} : searchSuffix,
                                          {}, isUrl ? "sf:globe" : "sf:magnifyingglass");
            }
        } else {
            bar_.clearAddressCompletion();
        }
        return;
    }

    const auto& item = addressRows_[index].item;
    const bool isSearch = (item.kind == SuggestionKind::Search);
    std::string candidate = isSearch
        ? item.title
        : preferredURLCompletionForQuery(item.url, addressUserTyped_);
    if (candidate.empty()) candidate = item.title;

    std::string suffix;
    if (isSearch) {
        suffix = searchSuffix;
    } else if (item.kind == SuggestionKind::TopHit) {
        if (bar_.goldenGateSuggestions) {
            // A title prefix may be the only match. Return still commits the row URL.
            if (!queryLooksLikeDirectURL(addressUserTyped_) &&
                !caseInsensitivePrefixBytes(candidate, addressUserTyped_) &&
                caseInsensitivePrefixBytes(item.title, addressUserTyped_)) {
                candidate = item.title;
                suffix = " — " + item.subtitle;
            } else if (item.title != candidate && item.title != item.subtitle) {
                suffix = " — " + item.title;
            }
        } else if (!item.subtitle.empty() && item.subtitle != candidate && item.subtitle != candidate + "/")
            suffix = " — " + item.subtitle;
    } else if (!item.title.empty() && item.title != candidate) {
        suffix = " — " + item.title;
    }

    lg::ToolbarArtwork iconArt{};
    std::string symbol = isSearch ? "sf:magnifyingglass" : "sf:globe";
    if (!isSearch && !item.url.empty()) {
        const std::string host = BrowserSettingsStore::normalizeHost(item.url);
        if (domainFavicon(host)) {
            iconArt = makeDomainArtwork(host);
            symbol.clear();
        }
    }

    const size_t matchBytes = caseInsensitivePrefixBytes(candidate, addressUserTyped_);
    if (!explicitMove) {
        const bool caretAtEnd = !bar_.addressHasSelection() && bar_.addressCaretByte() == addressUserTyped_.size();
        // Initial typing at end of field: auto-fill Top Hit URL completions when a suffix exists;
        // otherwise preserve the user's exact caret/scroll state and only update the visual hint.
        if (caretAtEnd && !isSearch && item.kind == SuggestionKind::TopHit &&
            matchBytes > 0 && candidate.size() > matchBytes && !addressSuppressAutoTopHit_) {
            std::string display = addressUserTyped_ + candidate.substr(matchBytes);
            bar_.setAddressCompletion(std::move(display), addressUserTyped_.size(),
                                      std::move(suffix), true, std::move(iconArt), std::move(symbol));
        } else {
            if (!caretAtEnd || (!isSearch && item.kind == SuggestionKind::TopHit &&
                                (addressSuppressAutoTopHit_ || matchBytes == 0))) {
                addressSelected_ = -1;
            }
            const bool isUrl = queryLooksLikeDirectURL(addressUserTyped_);
            bar_.setAddressVisualHint(isSearch ? searchSuffix : std::move(suffix),
                                      std::move(iconArt),
                                      iconArt ? std::string{} : (isUrl ? "sf:globe" : "sf:magnifyingglass"));
        }
        return;
    }

    // Explicit Up/Down arrow navigation: auto-fill every selected suggestion row 1:1 with reference video.
    if (matchBytes > 0) {
        std::string display = addressUserTyped_ + candidate.substr(matchBytes);
        bar_.setAddressCompletion(std::move(display), addressUserTyped_.size(),
                                  std::move(suffix), true, std::move(iconArt), std::move(symbol));
    } else {
        bar_.setAddressCompletion(candidate, 0,
                                  std::move(suffix), true, std::move(iconArt), std::move(symbol));
    }
    bar_.scrollAddressRowIntoView(addressRows_[index].y, addressRows_[index].y + addressRows_[index].height);
}

void SafariumApp::updateAddressSuggestions(const std::string& text) {
    if (addressRecentDetail_.active() && text.find_first_not_of(" \t\r\n") != std::string::npos)
        closeRecentDetail(true, true);
    if (!addressUserTyped_.empty() && text.size() < addressUserTyped_.size())
        addressSuppressAutoTopHit_ = true;
    addressQuery_ = text;
    addressUserTyped_ = text;
    addressRows_.clear();
    // A release over a new result must not complete a press on the old list.
    addressPressKind_ = 0;
    addressPressIndex_ = -1;
    bar_.goldenGateSuggestions = false;
    addressSelected_ = -1;
    addressHovered_ = -1;
    addressLastPointer_ = mouse_;
    if (text.empty()) addressSuppressAutoTopHit_ = false;
    if (text.find_first_not_of(" \t\r\n") == std::string::npos) {
        bar_.clearAddressCompletion();
        updateAddressFavoritesHeight();
        return;
    }
    syncWebTabsSize();
    std::vector<OpenTabSuggestion> open;
    for (int i = 0; i < int(bar_.tabs.size()); ++i) {
        const auto& tab = bar_.tabs[i];
        if (tab.isWebPage()) open.push_back({webTabs_[i].slotId, tab.title, tab.address, i == bar_.selected});
    }
    auto engine = settingsStore_.data().effectiveSearchEngine(privateMode_);
    const bool goldenGate = settingsStore_.data().goldenGateSuggestionLayout;
    const bool includeSearch = settingsStore_.data().includeSearchSuggestions;
    const size_t learnedSearchLimit = includeSearch ? (goldenGate ? 8 : 4) : 0;
    auto results = SuggestionEngine::suggest(text, activeHistoryStore(), bookmarksStore_, engine,
                                             goldenGate ? 10 : 9, privateMode_, open, &activeSuggestionUsage(), learnedSearchLimit);

    // AddressBarPopoverView: each section shares a header. Use these same
    // row positions for drawing, pointer hits, and the panel's fitted height.
    float y = goldenGate ? 8.f : 6.f;
    std::string section;
    for (auto& item : results) {
        if (item.kind == SuggestionKind::Search && !includeSearch) continue;
        std::string header;
        float height = 40;
        switch (item.kind) {
            case SuggestionKind::TopHit: height = item.subtitle.empty() ? 36 : 48; break;
            case SuggestionKind::SwitchToTab: header = "Switch to Tab"; height = 42; break;
            case SuggestionKind::Search: header = item.subtitle + " Suggestions"; height = 28; break;
            case SuggestionKind::History:
            case SuggestionKind::Bookmark: header = "Bookmarks and History"; height = 42; break;
        }
        if (header == section) header.clear();
        else section = header;
        if (goldenGate) {
            height = 40.f;
            if (item.kind == SuggestionKind::TopHit) {
                if (!item.pageTitle.empty()) item.title = item.pageTitle;
                item.subtitle = preferredURLCompletionForQuery(item.url, {});
            } else if (item.kind == SuggestionKind::Search) {
                item.subtitle = item.lastVisit > 0 ? HistoryStore::formatRelativeTime(item.lastVisit, true) : "";
            } else if (item.kind == SuggestionKind::History && item.lastVisit > 0) {
                auto when = HistoryStore::formatRelativeTime(item.lastVisit, true);
                if (when == "Just now" || when == "Yesterday") when[0] = char(std::tolower(when[0]));
                item.subtitle = BrowserSettingsStore::normalizeHost(item.url) + " • Visited " + when;
            }
        }
        // Only headers between sections need space above them for the previous row.
        const bool firstSection = addressRows_.empty();
        const float headerHeight = goldenGate ? (firstSection ? 20.f : 36.f) : (firstSection ? 19.f : 28.f);
        const float top = y + (header.empty() ? 0.f : headerHeight);
        if (!goldenGate && top + height + 8 > vpH_ - 57) break;
        addressRows_.push_back({std::move(item), std::move(header), top, height});
        y = top + height;
    }
    bar_.goldenGateSuggestions = goldenGate && !addressRows_.empty();
    bar_.addressPanelHeight = addressRows_.empty() ? 0 : y + 8;
    if (!addressRows_.empty() && bar_.editing()) {
        Rect panel = bar_.addressPanel();
        if (panel.contains(mouse_)) {
            const float localY = mouse_.y - (panel.y - bar_.addressPanelScrollY());
            for (int i = 0; i < int(addressRows_.size()); ++i) {
                if (localY >= addressRows_[i].y && localY < addressRows_[i].y + addressRows_[i].height) {
                    addressHovered_ = i;
                    break;
                }
            }
        }
        const bool caretAtEnd = !bar_.addressHasSelection() && bar_.addressCaretByte() == text.size();
        // A Switch to Tab row can precede the search row. Hiding search
        // suggestions can also put an unrelated bookmark or history match first.
        const auto first = addressRows_.front().item.kind;
        if (caretAtEnd && (first == SuggestionKind::Search ||
                          (first == SuggestionKind::TopHit && !addressSuppressAutoTopHit_)))
            addressSelected_ = 0;
        applyAddressSuggestionAutoFill(addressSelected_, false);
    }
}

bool SafariumApp::handleAddressKey(const InputEvent& ev) {
    if (ev.keyCode == KeyCode::Backspace || ev.keyCode == KeyCode::ForwardDelete) {
        addressSuppressAutoTopHit_ = true;
        return false;
    }
    if (!ev.text.empty() && !ev.cmd && !ev.ctrl) {
        addressSuppressAutoTopHit_ = false;
    }
    int count = int(addressRows_.size());
    if (!count) return false;
    if (ev.keyCode == KeyCode::DownArrow) {
        const int next = std::min(count - 1, addressSelected_ + 1);
        addressSelected_ = next;
        addressHovered_ = -1;
        addressLastPointer_ = mouse_;
        applyAddressSuggestionAutoFill(addressSelected_, true);
        return true;
    }
    if (ev.keyCode == KeyCode::UpArrow) {
        const int next = std::max(-1, addressSelected_ - 1);
        addressSelected_ = next;
        addressHovered_ = -1;
        addressLastPointer_ = mouse_;
        applyAddressSuggestionAutoFill(addressSelected_, true);
        return true;
    }
    if (ev.keyCode == KeyCode::Return || ev.keyCode == KeyCode::KeypadEnter) {
        if (addressSelected_ < 0) return false;
        commitAddressRow(addressSelected_);
        return true;
    }
    return false;
}

void SafariumApp::commitAddressRow(int index) {
    if (index < 0 || index >= int(addressRows_.size())) return;
    const auto item = addressRows_[index].item;
    // Bare localhost, about:blank, etc. have no separate domain row.
    const auto& input = item.kind == SuggestionKind::Search && index == 0 ? item.title : item.url;
    // The selected row handles Return before the editor's normal submit path.
    // Finish editing without learning the callback as a search or URL.
    if (item.kind != SuggestionKind::SwitchToTab && bar_.onAppLink && bar_.onAppLink(input)) {
        if (bar_.editing()) {
            auto esc = InputEvent::signal(InputEvent::KeyDown);
            esc.keyCode = KeyCode::Escape;
            bar_.input(esc);
        }
        return;
    }
    if (item.kind == SuggestionKind::Search)
        activeSuggestionUsage().recordSearchSelection(addressQuery_, item.title, privateMode_);
    else
        activeSuggestionUsage().recordURLSelection(addressQuery_, item.url, item.title, privateMode_);
    if (item.kind == SuggestionKind::SwitchToTab) {
        const int target = findTabIndexBySlotId(item.slotId);
        if (target >= 0 && target < int(bar_.tabs.size()) && bar_.tabs[target].address == item.url) selectTab(target);
        else navigateActiveTab(item.url);
    } else {
        navigateActiveTab(input);
    }
}

static constexpr float showAllPressedOpacity = .52f;

static std::string fitPanelLabel(Renderer& renderer, const std::string& text, float maxW, float size, FontWeight weight) {
    if (text.empty() || renderer.measureTextWidth(text, size, weight) <= maxW) return text;
    const std::string ell = "…";
    const float ellW = renderer.measureTextWidth(ell, size, weight);
    size_t cut = text.size();
    while (cut > 0) {
        --cut;
        while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0u) == 0x80u) --cut;
        if (renderer.measureTextWidth(text.substr(0, cut), size, weight) + ellW <= maxW)
            return text.substr(0, cut) + ell;
    }
    return ell;
}

void SafariumApp::drawReadingCard(const ElementContext& ctx, DrawList& out, const ReadingItem& entry,
                                   Rect card, int tier, Vec4 boxClip, Vec4 fill, Vec4 border,
                                   Vec4 cardTitleInk, Vec4 cardSubInk) {
    auto& rects = tier == 2 ? out.uiOverlayRects : out.uiMainRects;
    rects.push_back(makeRectCmd(ctx, card, 20.f, fill, border, .5f, {}, 0, 0, boxClip));
    constexpr float thumbSz = 76.f, thumbPad = 14.f;
    auto wrapTwoLines = [&](const std::string& raw, float maxW, float fontSize, FontWeight weight)
        -> std::pair<std::string, std::string> {
        if (raw.empty() || maxW <= 8.f) return {{}, {}};
        if (rendererRef_->measureTextWidth(raw, fontSize, weight) <= maxW) return {raw, {}};
        size_t breakPos = 0, lastSpace = std::string::npos;
        for (size_t i = 0; i < raw.size();) {
            size_t next = i + 1;
            while (next < raw.size() && (static_cast<unsigned char>(raw[next]) & 0xC0u) == 0x80u) ++next;
            if (raw[i] == ' ') lastSpace = i;
            if (rendererRef_->measureTextWidth(raw.substr(0, next), fontSize, weight) > maxW) break;
            breakPos = next;
            i = next;
        }
        if (lastSpace != std::string::npos && lastSpace > 0 && lastSpace <= breakPos) {
            std::string l1 = raw.substr(0, lastSpace);
            size_t rStart = lastSpace + 1;
            while (rStart < raw.size() && raw[rStart] == ' ') ++rStart;
            std::string l2 = fitPanelLabel(*rendererRef_, raw.substr(rStart), maxW, fontSize, weight);
            return {std::move(l1), std::move(l2)};
        }
        if (breakPos == 0) return {fitPanelLabel(*rendererRef_, raw, maxW, fontSize, weight), {}};
        return {raw.substr(0, breakPos), fitPanelLabel(*rendererRef_, raw.substr(breakPos), maxW, fontSize, weight)};
    };

    auto excerptForEntry = [&](const ReadingItem& entry) -> std::string {
        const std::string& url = entry.summary;
        auto scheme = url.find("://");
        if (scheme == std::string::npos) return {};
        auto slash = url.find('/', scheme + 3);
        if (slash == std::string::npos || slash + 1 >= url.size()) return {};
        std::string tail = url.substr(slash + 1);
        while (!tail.empty() && tail.back() == '/') tail.pop_back();
        for (char& ch : tail) {
            if (ch == '/' || ch == '-' || ch == '_') ch = ' ';
        }
        return tail;
    };

    Rect thumb{card.x + thumbPad, card.y + thumbPad, thumbSz, thumbSz};
    Image thumbImg = (!privateMode_ && !entry.summary.empty()) ? activeThumbnailCache().get(entry.summary) : Image{};
    if (thumbImg) {
        ImageStyle st;
        st.layer = tier == 2 ? ImageLayer::Overlay : ImageLayer::Main;
        st.scale = ImageScale::Fill;
        st.radius = 12.f;
        st.clipRect = boxClip;
        out.drawImage(thumbImg, thumb, st);
    } else if (auto icon = domainFavicon(entry.domain)) {
        icon.draw(out, thumb.inset(16.f), ctx.darkMode, tier, boxClip);
    } else {
        drawDomainIcon(ctx, out, *rendererRef_, entry.domain, "", entry.brandColor, thumb, 12.f, tier, boxClip, 1.f, true);
    }
    const float textX = thumb.right() + 14.f;
    const float textW = std::max(40.f, card.right() - textX - 14.f);
    auto [t1, t2] = wrapTwoLines(entry.title, textW, 13.f, FontWeight::Semibold);
    float ty = card.y + 22.f;
    if (!t1.empty()) {
        putTextCmd(ctx, out, t1, textX, ty, 13.f, FontWeight::Semibold, cardTitleInk, 0, tier, boxClip);
        ty += 16.5f;
    }
    if (!t2.empty()) {
        putTextCmd(ctx, out, t2, textX, ty, 13.f, FontWeight::Semibold, cardTitleInk, 0, tier, boxClip);
        ty += 16.5f;
    }
    const std::string excerpt = !entry.description.empty() ? entry.description : (tier == 2 ? excerptForEntry(entry) : std::string{});
    if (!excerpt.empty() && ty + 14.f < card.bottom() - 24.f) {
        ty += 2.f;
        auto [e1, e2] = wrapTwoLines(excerpt, textW, 11.5f, FontWeight::Regular);
        if (!e1.empty()) {
            putTextCmd(ctx, out, e1, textX, ty, 11.5f, FontWeight::Regular, cardSubInk, 0, tier, boxClip);
            ty += 14.5f;
        }
        if (!e2.empty() && ty < card.bottom() - 24.f) {
            putTextCmd(ctx, out, e2, textX, ty, 11.5f, FontWeight::Regular, cardSubInk, 0, tier, boxClip);
        }
    }
    putTextCmd(ctx, out, fitPanelLabel(*rendererRef_, entry.domain, textW, 11.5f, FontWeight::Regular),
               textX, card.bottom() - 20.f, 11.5f, FontWeight::Regular, cardSubInk, 0, tier, boxClip);
}

void SafariumApp::drawAddressPanelContent(const ElementContext& ctx, DrawList& out, Rect box) {
    if (!rendererRef_) return;
    // The toolbar resolves the window appearance and page tint before drawing.
    const bool dark = ctx.darkMode;
    Vec4 boxClip = {box.x + 1.0f, box.y + 1.0f, std::max(0.0f, box.w - 2.0f), std::max(0.0f, box.h - 2.0f)};

    const bool tracking = pointerDown_ && bar_.editing() && box.contains(mouse_);
    auto pressed = [&](int kind, int index, Rect target) {
        return tracking && addressPressKind_ == kind && addressPressIndex_ == index && target.contains(mouse_);
    };
    // Keep the clip and glass fixed. Translate all rows, including suggestions.
    const Rect panelBox = box;
    box.y -= bar_.addressPanelScrollY();
    if (!addressRows_.empty()) {
        std::vector<std::string> tokens;
        {
            std::string trimmed;
            size_t a = addressQuery_.find_first_not_of(" \t\r\n");
            size_t b = addressQuery_.find_last_not_of(" \t\r\n");
            if (a != std::string::npos && b >= a) trimmed = addressQuery_.substr(a, b - a + 1);
            size_t i = 0;
            while (i < trimmed.size()) {
                while (i < trimmed.size() && std::isspace(static_cast<unsigned char>(trimmed[i]))) ++i;
                size_t j = i;
                while (j < trimmed.size() && !std::isspace(static_cast<unsigned char>(trimmed[j]))) ++j;
                if (j > i) {
                    std::string tok = trimmed.substr(i, j - i);
                    for (char& ch : tok) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                    tokens.push_back(std::move(tok));
                }
                i = j;
            }
        }
        std::string fullQueryLower;
        {
            size_t a = addressQuery_.find_first_not_of(" \t\r\n");
            size_t b = addressQuery_.find_last_not_of(" \t\r\n");
            if (a != std::string::npos && b >= a) {
                fullQueryLower = addressQuery_.substr(a, b - a + 1);
                for (char& ch : fullQueryLower) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            }
        }
        auto drawHighlightedRuns = [&](const std::string& text, float x, float y, float size,
                                       FontWeight baseWeight, FontWeight hiWeight, Vec4 color,
                                       bool prefixOnly) {
            if (text.empty() || tokens.empty() || baseWeight == hiWeight) {
                putTextCmd(ctx, out, text, x, y, size, baseWeight, color, 0, 2, boxClip);
                return;
            }
            std::string lower = text;
            for (char& ch : lower) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            std::vector<bool> boldMask(text.size(), false);
            if (prefixOnly) {
                if (!fullQueryLower.empty() && lower.rfind(fullQueryLower, 0) == 0) {
                    for (size_t k = 0; k < std::min(text.size(), fullQueryLower.size()); ++k) boldMask[k] = true;
                } else {
                    for (const auto& tok : tokens) {
                        size_t hit = lower.find(tok);
                        if (hit != std::string::npos)
                            for (size_t k = hit; k < std::min(text.size(), hit + tok.size()); ++k) boldMask[k] = true;
                    }
                }
            } else {
                for (const auto& tok : tokens) {
                    size_t pos = 0;
                    while ((pos = lower.find(tok, pos)) != std::string::npos) {
                        for (size_t k = pos; k < std::min(text.size(), pos + tok.size()); ++k) boldMask[k] = true;
                        pos += tok.size();
                    }
                }
            }
            float curX = x;
            size_t i = 0;
            while (i < text.size()) {
                bool hi = boldMask[i];
                size_t j = i + 1;
                while (j < text.size() && boldMask[j] == hi) ++j;
                std::string run = text.substr(i, j - i);
                FontWeight w = hi ? hiWeight : baseWeight;
                putTextCmd(ctx, out, run, curX, y, size, w, color, 0, 2, boxClip);
                curX += rendererRef_->measureTextWidth(run, size, w);
                i = j;
            }
        };
        const bool hdrAllowed = !(settingsStore_.data().refractiveGlassToolbar && settingsStore_.data().disableToolbarGlassHDR) && ctx.windowActive && ctx.displayHeadroom > 1.02f;
        const float topHitExp = hdrAllowed ? std::min(ctx.displayHeadroom, 1.65f) : 1.0f;
        const float hdrWhite = hdrAllowed ? (1.055f * std::pow(topHitExp, 1.0f / 2.4f) - 0.055f) : 1.0f;
        const bool goldenGate = bar_.goldenGateSuggestions;
        const Vec4 selBlue = Vec4::rgba(0.11f, 0.45f, 0.96f, 0.96f);
        for (int i = 0; i < int(addressRows_.size()); ++i) {
            const auto& row = addressRows_[i];
            const auto& item = row.item;
            bool selected = i == addressSelected_;
            bool search = item.kind == SuggestionKind::Search;
            bool top = item.kind == SuggestionKind::TopHit;
            const bool twoLine = (goldenGate || !search) && !item.subtitle.empty();
            const float padX = goldenGate ? 10.f : top ? 6.f : 8.f;
            Rect r{box.x + padX, box.y + row.y, box.w - padX * 2.f, row.height};
            if (!row.header.empty())
                putTextCmd(ctx, out, row.header, box.x + (goldenGate ? 20.f : 18.f), r.y - (goldenGate ? 14.f : 10.f),
                           goldenGate ? 12.f : 11.5f, goldenGate ? FontWeight::Semibold : FontWeight::Medium,
                           dark ? Vec4::rgba(1, 1, 1, 0.60f) : Vec4::rgba(0, 0, 0, 0.44f), 0, 2, boxClip);
            if (selected)
                out.uiOverlayRects.push_back(makeRectCmd(ctx, r, goldenGate ? 12.f : top ? std::min(20.f, r.h * 0.45f) : search ? 12.f : 15.f,
                                                         pressed(1, i, r) ? Vec4::hex(0x075ABE) : selBlue,
                                                         {}, 0, {}, 0, 0, boxClip));
            const bool primarySuggestion = (i == 0 && top);
            const float labelWhite = (selected && primarySuggestion) ? hdrWhite : 1.0f;
            const Vec4 primary = selected
                ? Vec4{labelWhite, labelWhite, labelWhite, 1.0f}
                : (dark ? Vec4::rgba(1, 1, 1, 0.94f) : Vec4::rgba(0, 0, 0, 0.88f));
            const Vec4 secondary = selected
                ? Vec4{labelWhite, labelWhite, labelWhite, 0.84f}
                : (dark ? Vec4::rgba(1, 1, 1, 0.64f) : Vec4::rgba(0, 0, 0, 0.46f));
            const Vec4 iconInk = selected
                ? Vec4{1.0f, 1.0f, 1.0f, 1.0f}
                : (dark ? Vec4::rgba(1, 1, 1, 0.72f) : Vec4::rgba(0, 0, 0, 0.55f));
            const float iconSize = goldenGate ? 26.f : top ? 20.f : (twoLine ? 18.f : 14.f);
            const float iconX = goldenGate ? box.x + 30.f : r.x + (top ? 24.f : 22.f);
            const Rect iconRect{iconX - iconSize * .5f, r.center().y - iconSize * .5f, iconSize, iconSize};
            bool drewFavicon = false;
            if (!search && !item.url.empty()) {
                const std::string host = BrowserSettingsStore::normalizeHost(item.url);
                if (auto icon = domainFavicon(host)) {
                    icon.draw(out, iconRect, dark || selected, 2, boxClip);
                    drewFavicon = true;
                }
            }
            if (!drewFavicon) {
                if (goldenGate) {
                    const Rect tile{iconX - 14.f, r.center().y - 14.f, 28.f, 28.f};
                    const auto fill = selected || dark ? Vec4::hex(0xffffff, .09f) : Vec4::hex(0x000000, .045f);
                    out.uiOverlayRects.push_back(makeRectCmd(ctx, tile, 7.f, fill, {}, 0, {}, 0, 0, boxClip));
                }
                auto symbol = search ? (twoLine ? "sf:clock" : "sf:magnifyingglass") :
                              item.kind == SuggestionKind::SwitchToTab ? "sf:globe" :
                              item.kind == SuggestionKind::Bookmark ? "sf:book" :
                              item.kind == SuggestionKind::History ? "sf:clock" : "sf:globe";
                putTextCmd(ctx, out, symbol, iconX, r.center().y, goldenGate || twoLine ? 15.f : 12.5f,
                           FontWeight::Regular, iconInk, 1, 2, boxClip);
            }
            const float textX = goldenGate ? box.x + 56.f : r.x + (top ? 43.f : 41.f);
            if (goldenGate) {
                const float width = std::max(0.f, r.right() - textX - 10.f);
                const auto weight = top ? FontWeight::Semibold : FontWeight::Regular;
                const auto title = rendererRef_->fitText(item.title, width, 13.f, weight);
                const float center = r.center().y;
                const float titleY = center - (twoLine ? 7.f : 0.f);
                const size_t match = search && !selected ? caseInsensitivePrefixBytes(title, addressQuery_) : 0;
                if (match && match < title.size()) {
                    const auto prefix = title.substr(0, match);
                    putTextCmd(ctx, out, prefix, textX, titleY, 13.f, weight, primary, 0, 2, boxClip);
                    const float x = textX + rendererRef_->measureTextWidth(prefix, 13.f, weight);
                    putTextCmd(ctx, out, title.substr(match), x, titleY, 13.f, weight, secondary, 0, 2, boxClip);
                } else {
                    putTextCmd(ctx, out, title, textX, titleY, 13.f, weight, primary, 0, 2, boxClip);
                }
                if (twoLine) {
                    const auto sub = rendererRef_->fitText(item.subtitle, width, 11.f, FontWeight::Regular);
                    putTextCmd(ctx, out, sub, textX, center + 8.f, 11.f, FontWeight::Regular, secondary, 0, 2, boxClip);
                }
                continue;
            }
            const float trailingPad = selected ? 36.f : 16.f;
            const float textW = std::max(40.f, r.right() - textX - trailingPad);
            const float titleSize = top ? 13.0f : 12.5f;
            auto title = fitToolbarLabel(*rendererRef_, item.title, textW);
            drawHighlightedRuns(title, textX, r.center().y - (twoLine ? 8.f : 0.f), titleSize,
                                top ? FontWeight::Semibold : FontWeight::Regular, FontWeight::Bold, primary, search);
            if (twoLine) {
                auto sub = fitToolbarLabel(*rendererRef_, item.subtitle, textW);
                drawHighlightedRuns(sub, textX, r.center().y + 8.5f, 11.0f,
                                    FontWeight::Regular, FontWeight::Semibold, secondary, false);
            }
            if (selected)
                putTextCmd(ctx, out, "sf:return", r.right() - 18.f, r.center().y, 11.0f, FontWeight::Medium,
                           Vec4{1.0f, 1.0f, 1.0f, 0.90f}, 1, 2, boxClip);
        }
        return;
    }

    const float detailT = clampf(addressRecentDetail_.progress.value, 0.f, 1.f);
    const float homeAlpha = clampf(1.f - detailT * 1.35f, 0.f, 1.f);
    const float detailAlpha = clampf((detailT - 0.12f) / 0.88f, 0.f, 1.f);
    const bool reduced = prefersReducedMotion();
    const float homeDx = reduced ? 0.f : -detailT * 34.f;
    const float detailDx = reduced ? 0.f : (1.f - detailT) * 42.f;
    const float homeScale = reduced ? 1.f : (1.f - detailT * 0.025f);
    const float detailScale = reduced ? 1.f : (0.975f + 0.025f * detailT);
    const Vec2 animOrigin{panelBox.center().x, panelBox.y + std::min(panelBox.h, 300.f) * 0.45f};

    if (homeAlpha > 0.002f) {
    box = panelBox;
    box.y -= addressRecentDetail_.open || addressRecentDetail_.savedOverviewScrollY > 0.f
        ? addressRecentDetail_.savedOverviewScrollY : bar_.addressPanelScrollY();
    const size_t ovRectStart = out.uiOverlayRects.size();
    const size_t ovImgStart = out.images.size();
    const size_t ovTextStart = out.texts.size();

    const float sidePad = 38.0f;
    const float contentW = std::max(120.0f, box.w - sidePad * 2.0f);
    const int cols = 6;
    const float iconSz = std::min(66.0f, (contentW - 40.0f) / (float)cols);
    const float iconR = iconSz * 0.33f;
    const float colStep = (cols > 1) ? (contentW - iconSz) / (float)(cols - 1) : 0.0f;
    const float rowStep = iconSz + 38.0f;
    const auto reading = addressReadingList();
    float y = box.y + 30.0f;
    const Vec4 headerInk = dark ? Vec4::rgba(1.f, 1.f, 1.f, 0.92f) : Vec4::hex(0x434444);
    const Vec4 labelInk = dark ? Vec4::rgba(1.f, 1.f, 1.f, 0.90f) : Vec4::hex(0x1d1d1f);
    const Vec4 cardTitleInk = dark ? Vec4::rgba(1.f, 1.f, 1.f, 0.94f) : Vec4::hex(0x222222);
    const Vec4 cardSubInk = dark ? Vec4::rgba(1.f, 1.f, 1.f, 0.64f) : Vec4::hex(0x7A7D82);
    Vec4 showAllBlue = dark ? Vec4::rgba(0.25f, 0.61f, 1.0f, 0.96f) : Vec4::hex(0x007AFF);

    if (addressFavoriteCount() != 0 || !addressFavoriteExits_.empty()) {
        putTextCmd(ctx, out, "Favorites", box.x + sidePad, y + 11.0f, 19.5f, FontWeight::Bold, headerInk, 0, 2, boxClip);
        if (addressFavoriteCount() > 12) {
            if (pressed(2, 0, {box.right() - sidePad - 96.f, y - 2.f, 96.f, 26.f}))
                showAllBlue.w *= showAllPressedOpacity;
            const std::string toggleTxt = addressPopoverShowAll_ ? "Show Less" : "Show All";
            const char* chevSym = addressPopoverShowAll_ ? "sf:chevron.up" : "sf:chevron.right";
            putTextCmd(ctx, out, chevSym, box.right() - sidePad - 4.0f, y + 12.0f, 9.5f, FontWeight::Medium, showAllBlue, 1, 2, boxClip);
            putTextCmd(ctx, out, toggleTxt, box.right() - sidePad - 13.0f, y + 12.0f, 12.5f, FontWeight::Regular, showAllBlue, 2, 2, boxClip);
        }
        y += 40.0f;

        const float expT = addressPopoverExpand_.value;
        const float gridBottom = y + addressFavoritesRows() * rowStep;
        const int totalFavs = (int)addressFavoriteCount();
        const int dragged = (addressFavPress_.dragging && addressFavPress_.source >= 0 && addressFavPress_.source < totalFavs)
            ? addressFavPress_.source : -1;
        addressTileMotion_.resize(favorites_.size());
        bool anySettling = false;
        for (int i = 0; i < totalFavs && i < int(addressTileMotion_.size()); ++i) {
            if (addressTileMotion_[i].lift.initialized && addressTileMotion_[i].lift.value > 0.004f) {
                anySettling = true;
                break;
            }
        }
        const int visibleCount = (expT > 0.02f || dragged >= 0 || anySettling) ? totalFavs : std::min(12, totalFavs);
        const float maxLabelW = iconSz + 10.0f;
        auto drawFavTile = [&](int i, FavoriteExit* exit = nullptr) {
            int slot = i;
            if (dragged >= 0) {
                if (i > dragged && i <= addressFavPress_.target) --slot;
                if (i < dragged && i >= addressFavPress_.target) ++slot;
            }
            const int row = slot / cols, col = slot % cols;
            auto& motion = exit ? exit->motion : addressTileMotion_[i];
            const float liftTarget = (i == dragged) ? 1.0f : 0.0f;
            if (!motion.lift.initialized) motion.lift.snap(liftTarget);
            else if (std::abs(motion.lift.target - liftTarget) > 0.001f)
                motion.lift.animateTo(liftTarget, i == dragged ? 0.18f : 0.22f);
            const float lift = motion.lift.value;
            float rowAlpha = (row >= 2 && i != dragged) ? std::max(expT, lift) : 1.0f;
            if (rowAlpha <= 0.01f) return;
            // The panel can resize while the field stays focused. Ease the
            // reorder in grid slots, then use this frame's pitch for drawing.
            auto place = [&](TimedFloat& axis, int target, float step, float cursor) {
                if (exit) return axis.value * step;
                if (i == dragged) axis.snap(cursor / step);
                else if (ctx.reducedMotion) axis.snap(float(target));
                else if (!axis.initialized || axis.target != float(target)) axis.animateTo(float(target), .22f);
                return axis.value * step;
            };
            Rect icoR{
                box.x + sidePad + place(motion.x, col, colStep, mouse_.x - addressFavPress_.grab.x - box.x - sidePad),
                y + place(motion.y, row, rowStep, mouse_.y - addressFavPress_.grab.y - y),
                iconSz,
                iconSz
            };
            const ScopedPopoverTransform fade(out, exit ? exit->transform(icoR.center()) : PopoverTransform{});
            if (lift > 0.004f) {
                const float sScale = iconSz / Metrics::kFavIconSize;
                const float inset = 5.0f * sScale;
                const Rect shadowR = icoR.inset(inset);
                const float shadowRad = std::max(4.0f, iconR - inset);
                const float shadowBlur = (10.0f + 8.0f * lift) * sScale;
                const float shadowOffY = 5.0f * sScale * lift;
                const float shadowAlpha = (dark ? 0.42f : 0.28f) * lift * rowAlpha;
                out.uiOverlayRects.push_back(makeRectCmd(ctx, shadowR, shadowRad, {}, {}, 0.0f,
                                                         Vec4::rgba(0.0f, 0.0f, 0.0f, shadowAlpha),
                                                         shadowBlur, shadowOffY, boxClip));
            }
            Vec4 tileClip = boxClip;
            if (i != dragged && !motion.raised()) tileClip.w = std::min(tileClip.w, gridBottom - tileClip.y);
            if (tileClip.w <= 0 || icoR.bottom() + 28.f < tileClip.y || icoR.y - 10.f > tileClip.y + tileClip.w) return;
            drewFavorites_ = true;
            const auto& favorite = exit ? exit->site : favorites_[i];
            const auto pose = exit ? exit->pose : i == dragged ? FavoritePose{} : favoriteJiggle_.pose(i);
            Rect visual = icoR;
            visual.x += pose.offset.x;
            visual.y += pose.offset.y;
            drawDomainIcon(ctx, out, *rendererRef_, favorite.domain, favorite.monogram,
                           favorite.brandColor, visual, iconR, 2, tileClip, rowAlpha, true, pose.angle);
            if (!exit && i == addressFavPress_.source && !addressFavPress_.middle && !addressFavPress_.dragging &&
                !addressFavPress_.badge && Rect{icoR.x, icoR.y, iconSz, iconSz + 28.f}.contains(mouse_)) {
                out.uiOverlayRects.push_back(makeRectCmd(ctx, visual, iconR,
                    Vec4::rgba(0, 0, 0, dark ? .30f : .22f), {}, 0, {}, 0, 0, tileClip));
            }
            drawFavoriteBadge(ctx, out, pose, icoR, dark, true, tileClip, rowAlpha);
            Vec4 ink = labelInk;
            ink.w *= rowAlpha;
            constexpr float kFavFontPt = 10.75f;
            constexpr FontWeight kFavFontWeight = FontWeight::Regular;
            const std::string full = favorite.fullTitle();
            auto emitLabel = [&](const std::string& txt, float ly) {
                putTextCmd(ctx, out, txt, icoR.center().x, ly, kFavFontPt, kFavFontWeight, ink, 1, 2, tileClip);
                out.texts.back().toolbarCoverage = true;
            };
            if (rendererRef_->measureTextWidth(full, kFavFontPt, kFavFontWeight) <= maxLabelW) {
                emitLabel(full, icoR.bottom() + 13.5f);
            } else {
                // Split into up to 2 balanced wrapped lines with tail ellipsis on line 2.
                size_t bestSpace = std::string::npos;
                for (size_t sp = full.find(' '); sp != std::string::npos; sp = full.find(' ', sp + 1)) {
                    if (rendererRef_->measureTextWidth(full.substr(0, sp), kFavFontPt, kFavFontWeight) <= maxLabelW)
                        bestSpace = sp;
                    else break;
                }
                if (bestSpace != std::string::npos) {
                    std::string l1 = full.substr(0, bestSpace);
                    std::string l2 = fitPanelLabel(*rendererRef_, full.substr(bestSpace + 1), maxLabelW, kFavFontPt, kFavFontWeight);
                    emitLabel(l1, icoR.bottom() + 13.5f);
                    emitLabel(l2, icoR.bottom() + 27.0f);
                } else {
                    std::string l1 = fitPanelLabel(*rendererRef_, full, maxLabelW, kFavFontPt, kFavFontWeight);
                    emitLabel(l1, icoR.bottom() + 13.5f);
                }
            }
        };
        auto isFavSettling = [&](int i) {
            return i < int(addressTileMotion_.size()) && addressTileMotion_[i].raised();
        };
        for (auto& exit : addressFavoriteExits_) drawFavTile(exit.index, &exit);
        for (int i = 0; i < visibleCount; ++i) if (i != dragged && !isFavSettling(i)) drawFavTile(i);
        for (int i = 0; i < visibleCount; ++i) if (i != dragged && isFavSettling(i)) drawFavTile(i);
        if (dragged >= 0 && dragged < visibleCount) drawFavTile(dragged);
        y = gridBottom + 10.f;
    }

    const Vec4 pressedFill = dark ? Vec4::rgba(1, 1, 1, .20f) : Vec4::rgba(0, 0, 0, .09f);
    if (!recents_.empty()) {
        putTextCmd(ctx, out, "Recently Viewed", box.x + sidePad, y + 11.0f, 19.5f, FontWeight::Bold, headerInk, 0, 2, boxClip);
        y += 38.0f;
        const float cardGap = 14.0f;
        const float cardW = std::min(226.0f, (contentW - cardGap) * 0.5f);
        const float cardH = 156.0f;
        const Vec4 cardFill = dark ? Vec4::rgba(1.0f, 1.0f, 1.0f, 0.085f) : Vec4::rgba(1.0f, 1.0f, 1.0f, 0.78f);
        const Vec4 cardBorder = dark ? Vec4{} : Vec4::rgba(0.0f, 0.0f, 0.0f, 0.05f);
        for (int i = 0; i < 2 && i < (int)recents_.size(); ++i) {
            Rect cr = {box.x + sidePad + i * (cardW + cardGap), y, cardW, cardH};
            out.uiOverlayRects.push_back(makeRectCmd(ctx, cr, 22.0f, pressed(4, i, cr) ? pressedFill : cardFill, cardBorder, 0.5f, {}, 0.0f, 0.0f, boxClip));
            Rect icoR = {cr.x + 14.5f, cr.y + 14.5f, 33.0f, 33.0f};
            drawDomainIcon(ctx, out, *rendererRef_, recents_[i].domain, "", recents_[i].brandColor, icoR, 33.0f * 0.33f, 2, boxClip, 1.0f);
            const std::string dom = recents_[i].domain.empty() ? recents_[i].title : recents_[i].domain;
            putTextCmd(ctx, out, fitPanelLabel(*rendererRef_, dom, cr.w - 29.f, 13.0f, FontWeight::Semibold),
                       cr.x + 14.5f, cr.y + 65.5f, 13.0f, FontWeight::Semibold, cardTitleInk, 0, 2, boxClip);
            putTextCmd(ctx, out, "sf:clock", cr.x + 20.5f, cr.y + 102.0f, 11.0f, FontWeight::Regular, cardSubInk, 1, 2, boxClip);
            putTextCmd(ctx, out, recents_[i].timeAgo.empty() ? "Just now" : recents_[i].timeAgo,
                       cr.x + 30.5f, cr.y + 102.0f, 10.5f, FontWeight::Regular, cardSubInk, 0, 2, boxClip);
            const auto pillText = recentPillLabel(recents_[i]);
            Rect pill = recentPill(cr, pillText);
            const bool pillHot = pressed(7, i, pill);
            const Vec4 pillBg = dark ? Vec4::rgba(1.0f, 1.0f, 1.0f, pillHot ? 0.22f : 0.12f)
                                     : Vec4::rgba(0.0f, 0.0f, 0.0f, pillHot ? 0.12f : 0.045f);
            out.uiOverlayRects.push_back(makeRectCmd(ctx, pill, 11.0f, pillBg, {}, 0.0f, {}, 0.0f, 0.0f, boxClip));
            putTextCmd(ctx, out, pillText, pill.x + 9.0f, pill.center().y, 10.5f, FontWeight::Semibold, cardTitleInk, 0, 2, boxClip);
            putTextCmd(ctx, out, "sf:chevron.right", pill.right() - 11.0f, pill.center().y, 8.5f, FontWeight::Semibold, cardTitleInk, 1, 2, boxClip);
        }
        y += cardH + 22.f;
    }
    if (!reading.empty()) {
        putTextCmd(ctx, out, "Reading List", box.x + sidePad, y + 11.f, 19.5f, FontWeight::Bold, headerInk, 0, 2, boxClip);
        Rect rlShowAllR{box.right() - sidePad - 96.f, y - 2.f, 96.f, 26.f};
        Vec4 rlShowAllColor = themeFor(ctx).accentBlue;
        if (pressed(6, 0, rlShowAllR)) rlShowAllColor.w *= showAllPressedOpacity;
        putTextCmd(ctx, out, "sf:chevron.right", box.right() - sidePad - 4.0f, y + 12.0f, 9.5f, FontWeight::Medium, rlShowAllColor, 1, 2, boxClip);
        putTextCmd(ctx, out, "Show All", box.right() - sidePad - 13.0f, y + 12.0f, 12.5f, FontWeight::Regular, rlShowAllColor, 2, 2, boxClip);
        y += 38.f;

        const float rlGap = 14.f;
        const float rlCardW = (contentW - rlGap) * 0.5f;
        const float rlCardH = 104.f;
        const float rlRowStep = rlCardH + rlGap;
        const Vec4 rowFill = dark ? Vec4::rgba(1, 1, 1, 0.085f) : Vec4::rgba(1, 1, 1, 0.78f);
        const Vec4 rowBorder = dark ? Vec4{} : Vec4::rgba(0, 0, 0, 0.04f);

        const size_t rlCount = std::min<size_t>(6, reading.size());
        for (size_t i = 0; i < rlCount; ++i) {
            const auto& entry = reading[i];
            const int col = int(i % 2);
            const int rowIdx = int(i / 2);
            Rect card{box.x + sidePad + float(col) * (rlCardW + rlGap), y + float(rowIdx) * rlRowStep, rlCardW, rlCardH};
            drawReadingCard(ctx, out, entry, card, 2, boxClip, pressed(5, int(i), card) ? pressedFill : rowFill,
                            rowBorder, cardTitleInk, cardSubInk);
        }
    }
    transformStartOrPanelLayer(out, true, ovRectStart, ovImgStart, ovTextStart,
                               homeAlpha, homeDx, 0.f, homeScale, animOrigin, boxClip);
    }

    if (detailAlpha > 0.002f) {
        refreshRecentDetailPages(addressRecentDetail_);
        Rect detailBox = panelBox;
        detailBox.y -= addressRecentDetail_.open ? bar_.addressPanelScrollY() : addressRecentDetail_.closingScrollY;
        const float dPad = 24.f;
        const Rect detailArea{detailBox.x + dPad, detailBox.y + 20.f,
                              std::max(120.f, detailBox.w - dPad * 2.f),
                              std::max(1.f, addressRecentDetailHeight() - 40.f)};
        drawRecentDetailView(ctx, out, *rendererRef_, addressRecentDetail_, detailArea, boxClip,
                             true, dark, dark ? 1.f : 0.f, 0.f, themeFor(ctx),
                             detailAlpha, detailDx, detailScale, animOrigin);
    }
}

void SafariumApp::handleAddressPanelInput(const InputEvent& ev, Rect box) {
    if (ev.type == InputEvent::PointerLeave) {
        addressHovered_ = -1;
        return;
    }
    if (ev.type == InputEvent::Cancel || ev.type == InputEvent::FocusLost || ev.type == InputEvent::Scroll) {
        addressRecentDetail_.cancelPress();
        if (!addressRecentDetail_.open) addressRecentDetail_.savedOverviewScrollY = 0.f;
        addressPressKind_ = 0; addressPressIndex_ = -1;
        addressHovered_ = -1;
        addressFavPress_ = {};
        return;
    }
    box.y -= !addressRecentDetail_.open && addressRecentDetail_.savedOverviewScrollY > 0.f
        ? addressRecentDetail_.savedOverviewScrollY : bar_.addressPanelScrollY();
    Vec2 p{ev.x, ev.y};
    if (!addressRows_.empty()) {
        if (ev.type != InputEvent::MouseMove && ev.type != InputEvent::MouseDown && ev.type != InputEvent::MouseUp) return;
        const bool movedEnoughToSelect = ev.type != InputEvent::MouseMove || (p - addressLastPointer_).lenSq() >= 1.f;
        if (movedEnoughToSelect) addressLastPointer_ = p;
        for (int i = 0; i < int(addressRows_.size()); ++i) {
            const auto& row = addressRows_[i];
            if (!Rect{box.x, box.y + row.y, box.w, row.height}.contains(p)) continue;
            addressHovered_ = i;
            if (ev.type != InputEvent::MouseUp && movedEnoughToSelect) addressSelected_ = i;
            if (ev.type == InputEvent::MouseDown) { addressPressKind_ = 1; addressPressIndex_ = i; }
            else if (ev.type == InputEvent::MouseUp) {
                const bool activate = addressPressKind_ == 1 && addressPressIndex_ == i;
                addressPressKind_ = 0;
                addressPressIndex_ = -1;
                if (activate) commitAddressRow(i);
            }
            return;
        }
        if (ev.type == InputEvent::MouseMove) addressHovered_ = -1;
        if (ev.type == InputEvent::MouseUp) { addressPressKind_ = 0; addressPressIndex_ = -1; }
        return;
    }
    if (addressRecentDetail_.open) {
        refreshRecentDetailPages(addressRecentDetail_);
        const float dPad = 24.f;
        const Rect detailArea{box.x + dPad, box.y + 20.f,
                              std::max(120.f, box.w - dPad * 2.f),
                              std::max(1.f, addressRecentDetailHeight() - 40.f)};
        handleRecentDetailInput(ev, addressRecentDetail_, detailArea, true);
        return;
    }
    const float sidePad = 38.0f;
    const float contentW = std::max(120.0f, box.w - sidePad * 2.0f);
    const int cols = 6;
    const float iconSz = std::min(66.0f, (contentW - 40.0f) / (float)cols);
    const float colStep = (cols > 1) ? (contentW - iconSz) / (float)(cols - 1) : 0.0f;
    const float rowStep = iconSz + 38.0f;
    const auto reading = addressReadingList();
    const float topY = box.y + 30.0f;
    Rect showAllR = {box.right() - sidePad - 96.0f, topY - 2.0f, 96.0f, 26.0f};
    const float gridY = topY + 40.0f;
    const int totalFavs = (int)addressFavoriteCount();
    const int visibleCount = (addressPopoverShowAll_ || addressFavPress_.dragging) ? totalFavs : std::min(12, totalFavs);
    const float gridBottom = gridY + addressFavoritesRows() * rowStep;
    const float below = totalFavs == 0 && addressFavoriteExits_.empty() ? topY : gridBottom + 10.f;
    const float ry = below + 38.f;
    const float cardGap = 14.0f;
    const float cardW = std::min(226.0f, (contentW - cardGap) * 0.5f);
    const float readingY = below + (recents_.empty() ? 0.f : 216.f) + 38.f;

    auto favRect = [&](int i) -> Rect {
        const Vec2 origin{box.x + sidePad, gridY};
        const Rect slot{origin.x + (i % cols) * colStep, gridY + (i / cols) * rowStep, iconSz, iconSz};
        if (i >= int(addressTileMotion_.size())) return slot;
        return addressTileMotion_[i].presented(slot, origin, {colStep, rowStep});
    };
    auto badgeHit = [&](int i) {
        return favoriteJiggle_.hit(i, favRect(i), p);
    };
    auto favoriteAtPoint = [&] {
        if (p.y > gridBottom) return -1;
        return hitFavorite(addressTileMotion_, visibleCount, [&](int i) {
            const auto r = favRect(i);
            return Rect{r.x, r.y, iconSz, iconSz + 28.f}.contains(p) || badgeHit(i);
        });
    };

    // Active Favorite drag/click matching Start Page physics (5 pt threshold, smooth reflow, Option-delete).
    if (addressFavPress_.source >= 0) {
        const int index = addressFavPress_.source;
        if (index >= int(favorites_.size()) || favorites_[index].url != addressFavPress_.url) {
            addressFavPress_ = {};
        } else if (ev.type == InputEvent::MouseMove) {
            if (!addressFavPress_.middle && !addressFavPress_.badge) {
                if (!addressFavPress_.dragging && std::hypot(p.x - addressFavPress_.down.x, p.y - addressFavPress_.down.y) < 5.f)
                    return;
                if (!addressFavPress_.dragging) {
                    addressFavPress_.dragging = true;
                    addressTileMotion_.resize(favorites_.size());
                    if (index < int(addressTileMotion_.size())) {
                        if (!addressTileMotion_[index].lift.initialized) addressTileMotion_[index].lift.snap(0.0f);
                        addressTileMotion_[index].lift.animateTo(1.0f, 0.18f);
                    }
                }
                const float originX = box.x + sidePad;
                const float centerX = p.x - addressFavPress_.grab.x + iconSz * .5f - originX;
                const float centerY = p.y - addressFavPress_.grab.y + iconSz * .5f - gridY;
                int col = std::clamp(int(std::floor(centerX / std::max(1.f, colStep))), 0, cols - 1);
                int row = std::max(0, int(std::floor(centerY / std::max(1.f, rowStep))));
                addressFavPress_.target = std::min(int(favorites_.size()) - 1, row * cols + col);
            }
            return;
        } else if (ev.type == (addressFavPress_.middle ? InputEvent::MiddleMouseUp : InputEvent::MouseUp)) {
            auto press = addressFavPress_;
            addressFavPress_ = {};
            addressPressKind_ = 0; addressPressIndex_ = -1;
            if (press.dragging) {
                int settledIdx = index;
                if (bookmarksStore_.moveFavorite(index, press.target, press.url, favoritesFolder_)) {
                    if (int(addressTileMotion_.size()) > std::max(index, press.target)) {
                        auto moving = addressTileMotion_[index];
                        addressTileMotion_.erase(addressTileMotion_.begin() + index);
                        addressTileMotion_.insert(addressTileMotion_.begin() + press.target, moving);
                    }
                    settledIdx = press.target;
                    savedPagesChanged();
                }
                if (settledIdx >= 0 && settledIdx < int(addressTileMotion_.size()) && addressTileMotion_[settledIdx].lift.initialized)
                    addressTileMotion_[settledIdx].lift.animateTo(0.0f, 0.22f);
            } else if (favoriteAtPoint() != index) {
                return;
            } else if (press.badge) {
                if (badgeHit(index)) removeFavorite(index, press.url, true);
            } else if (Rect{favRect(index).x, favRect(index).y, iconSz, iconSz + 28.f}.contains(p)) {
                bar_.input(InputEvent::signal(InputEvent::Cancel));
                std::string targetUrl = press.url.empty() ? ("https://www." + favorites_[index].domain) : press.url;
                if (press.middle || ev.cmd || ev.ctrl) openFavorite(targetUrl, true);
                else navigateActiveTab(targetUrl, favorites_[index].title);
            }
            return;
        }
    }

    if (ev.type != InputEvent::MouseDown && ev.type != InputEvent::MiddleMouseDown && ev.type != InputEvent::MouseUp)
        return;

    auto hitTarget = [&]() -> std::pair<int, int> {
        if (addressFavoriteCount() > 12 && showAllR.contains(p)) return {2, 0};
        if (const int i = favoriteAtPoint(); i >= 0) return {3, i};
        for (int i = 0; i < 2 && i < (int)recents_.size(); ++i) {
            Rect cr = {box.x + sidePad + i * (cardW + cardGap), ry, cardW, 156.0f};
            if (recentPill(cr, recentPillLabel(recents_[i])).contains(p)) return {7, i};
            if (cr.contains(p)) return {4, i};
        }
        if (!reading.empty()) {
            const float rlHeaderY = readingY - 38.f;
            if (Rect{box.right() - sidePad - 96.f, rlHeaderY - 2.f, 96.f, 26.f}.contains(p)) return {6, 0};
            const float rlGap = 14.f;
            const float rlCardW = (contentW - rlGap) * 0.5f;
            const float rlCardH = 104.f;
            const float rlRowStep = rlCardH + rlGap;
            const size_t rlCount = std::min<size_t>(6, reading.size());
            for (size_t i = 0; i < rlCount; ++i) {
                Rect card{box.x + sidePad + float(i % 2) * (rlCardW + rlGap),
                          readingY + float(i / 2) * rlRowStep, rlCardW, rlCardH};
                if (card.contains(p)) return {5, int(i)};
            }
        }
        return {0, -1};
    };

    if (ev.type == InputEvent::MouseDown || ev.type == InputEvent::MiddleMouseDown) {
        auto [k, idx] = hitTarget();
        if (k == 3 && idx >= 0 && idx < int(favorites_.size())) {
            Rect r = favRect(idx);
            addressFavPress_ = {};
            addressFavPress_.source = addressFavPress_.target = idx;
            addressFavPress_.middle = (ev.type == InputEvent::MiddleMouseDown);
            addressFavPress_.badge = (ev.type == InputEvent::MouseDown && badgeHit(idx));
            addressFavPress_.down = p;
            addressFavPress_.grab = {p.x - r.x, p.y - r.y};
            addressFavPress_.url = favorites_[idx].url;
        }
        if (ev.type == InputEvent::MouseDown) {
            addressPressKind_ = k;
            addressPressIndex_ = idx;
            if (k == 4 || k == 7) addressPressedRecentUrl_ = recents_[idx].url;
        }
        return;
    }
    int kind = std::exchange(addressPressKind_, 0);
    int idx = std::exchange(addressPressIndex_, -1);
    auto [curKind, curIdx] = hitTarget();
    if (kind == 0 || kind != curKind || idx != curIdx) return;
    if ((kind == 4 || kind == 7) && recents_[idx].url != addressPressedRecentUrl_) return;
    if (kind == 2) {
        addressPopoverShowAll_ = !addressPopoverShowAll_;
        addressPopoverExpand_.animateTo(addressPopoverShowAll_ ? 1.0f : 0.0f, 0.28f);
        updateAddressFavoritesHeight();
    } else if ((kind == 4 || kind == 7) && idx >= 0 && idx < int(recents_.size())) {
        openRecentDetail(recents_[idx], true);
    } else if (kind == 5 && idx >= 0 && idx < int(reading.size())) {
        bar_.input(InputEvent::signal(InputEvent::Cancel));
        navigateActiveTab(reading[idx].summary, reading[idx].title);
    } else if (kind == 6) {
        bar_.input(InputEvent::signal(InputEvent::Cancel));
        setSidebarOpen(true);
        sidebarMode_ = SidebarMode::ReadingList;
    }
}

void SafariumApp::drawBackdrop(const ElementContext& ctx, DrawList& out, Renderer&) {
    float dm = darkMix_.value;
    out.backdrop.viewportW = vpW_;
    out.backdrop.viewportH = vpH_;
    out.backdrop.scrollY = scrollY_;
    out.backdrop.darkMode = (dm >= 0.5f) ? 1u : 0u;
    out.backdrop.sidebarWidth = currentSidebarVisibleW();

    const bool overview = tabOverviewOpen_ || overviewAnimating_ || overviewCardProgress_ > 0.002f;
    const bool showStartBackground = overview || activeTabIsStartPage() ||
        (bar_.selected >= 0 && bar_.selected < int(webTabs_.size()) &&
         webTabs_[bar_.selected].shellCover == WebTabSlot::ShellCover::start);
    const auto wallpaper = showStartBackground ? startWallpaper() : Image{};
    const auto* activeProf = (!privateMode_ && profile_ && profile_->profiles.isEnabled())
        ? profile_->profiles.activeOrDefault(activeProfileId_) : nullptr;
    const bool profileThemedStart = showStartBackground && !wallpaper && activeProf &&
                                    !activeProf->isPersonal() && activeProf->colorHex != 0;
    // The Start Page keeps its window material through a drag and cancellation.
    const bool blur = showStartBackground && !wallpaper && !profileThemedStart && !webFullscreen_;
    configureBrowserBackdrop(out.backdrop, blur, 0.f, time_);
    if (blur) return;

    Vec4 fill;
    if (profileThemedStart) {
        const Vec4 base = Vec4::hex(activeProf->colorHex);
        const Vec4 lightTint = lerpVec4(base, Vec4::hex(0xdce2e6), 0.16f);
        const Vec4 darkTint = lerpVec4(base, Vec4::hex(0x1c1c1e), 0.62f);
        fill = lerpVec4(lightTint, darkTint, dm);
    } else {
        const auto light = Vec4::hex(showStartBackground ? 0xDFDFE1 : 0xFFFFFF);
        fill = showStartBackground && !wallpaper ? light : lerpVec4(light, Vec4::hex(0x1C1C1E), dm);
    }
    out.backdropRects.push_back(makeRectCmd(ctx, {0, 0, vpW_, vpH_}, 0, fill));
#ifdef __APPLE__
    if (profileThemedStart && !activeProf->symbol.empty() && vpW_ > 8.f && vpH_ > 8.f) {
        static std::string cachedSym;
        static uint32_t cachedColor = 0;
        static bool cachedDark = false;
        static int cachedW = 0, cachedH = 0;
        static Image cachedPattern;
        const int targetW = int(std::ceil(vpW_));
        const int targetH = int(std::ceil(vpH_));
        const bool isDark = dm >= 0.5f;
        if (!cachedPattern || cachedSym != activeProf->symbol || cachedColor != activeProf->colorHex ||
            cachedDark != isDark || std::abs(cachedW - targetW) > 16 || std::abs(cachedH - targetH) > 16) {
            int pw = 0, ph = 0;
            auto px = macRenderProfilePatternBackdropRGBA(
                activeProf->symbol, targetW, targetH, 2.f,
                fill.x, fill.y, fill.z, isDark, pw, ph);
            if (!px.empty() && pw > 0 && ph > 0) {
                cachedPattern = Image::fromPixels(pw, ph, std::move(px), PixelFormat::PremultipliedRGBA8);
                cachedSym = activeProf->symbol;
                cachedColor = activeProf->colorHex;
                cachedDark = isDark;
                cachedW = targetW;
                cachedH = targetH;
            }
        }
        if (cachedPattern) {
            ImageStyle st;
            st.layer = ImageLayer::Backdrop;
            st.scale = ImageScale::Stretch;
            out.drawImage(cachedPattern, {0, 0, vpW_, vpH_}, st);
        }
    }
#endif
    if (wallpaper) {
        ImageStyle st;
        st.layer = ImageLayer::Backdrop;
        st.scale = ImageScale::Fill;
        out.drawImage(wallpaper, {0, 0, vpW_, vpH_}, st);
        out.backdropRects.push_back(makeRectCmd(ctx, {0, 0, vpW_, vpH_}, 0, Vec4::rgba(0, 0, 0, .14f)));
    }
}

void SafariumApp::drawStartPage(const ElementContext& ctx, DrawList& out, Renderer& renderer, const ThemeColors& tc, float startReveal) {
    float dm = darkMix_.value;
    Rect cb = contentBounds();
    startScroll_.frame = {cb.x, pageTop(), cb.w, std::max(1.0f, vpH_ - pageTop())};
    const auto unscrolled = startLayout(0);
    if (startRecentDetail_.open) refreshRecentDetailPages(startRecentDetail_);
    const float detailColW = unscrolled.width;
    const float detailContentH = startRecentDetailContentHeight(detailColW);
    const float detailAvailH = std::max(1.f, vpH_ - pageTop() - 48.f);
    const float detailBaseTop = detailContentH < detailAvailH
        ? pageTop() + std::max(Metrics::kStartTopPadding, (detailAvailH - detailContentH) * 0.42f)
        : pageTop() + Metrics::kStartTopPadding;
    const float contentH = startRecentDetail_.open
        ? std::max(startScroll_.frame.h, detailBaseTop + detailContentH + 48.f - pageTop())
        : startOverviewContentHeight(unscrolled);
    startScroll_.contentSize = {cb.w, contentH};
    startScroll_.tick(0);
    scrollY_ = startScroll_.offset().y;
    const float detailT = clampf(startRecentDetail_.progress.value, 0.f, 1.f);
    const float homeAlpha = clampf(1.f - detailT * 1.35f, 0.f, 1.f);
    const float detailAlpha = clampf((detailT - 0.12f) / 0.88f, 0.f, 1.f);
    const bool reduced = prefersReducedMotion();
    const float homeDx = reduced ? 0.f : -detailT * 34.f;
    const float detailDx = reduced ? 0.f : (1.f - detailT) * 42.f;
    const float homeScale = reduced ? 1.f : (1.f - detailT * 0.025f);
    const float detailScale = reduced ? 1.f : (0.975f + 0.025f * detailT);
    const Vec2 animOrigin{cb.center().x, cb.y + cb.h * 0.45f};
    const auto layout = startLayout(startRecentDetail_.open ? startRecentDetail_.savedOverviewScrollY : startPageVisualScrollY());
    float colW = layout.width, colX = layout.x;
    float y = layout.favoritesY;
    Vec4 pageClip = {cb.x, 0.0f, cb.w, vpH_};
    const size_t startRectBegin = out.uiMainRects.size();
    const size_t startImgBegin = out.images.size();
    const size_t startTextBegin = out.texts.size();

    const bool hasWallpaper = static_cast<bool>(startWallpaper());
    const auto* activeProf = (!privateMode_ && profile_ && profile_->profiles.isEnabled())
        ? profile_->profiles.activeOrDefault(activeProfileId_) : nullptr;
    const bool customProfile = activeProf && !activeProf->isPersonal();
    const bool profileThemed = !hasWallpaper && customProfile && activeProf->colorHex != 0;
    // Start Page without a custom wallpaper is always light (or dark-tinted for dark-mode themed profile).
    const bool startDark = (hasWallpaper || profileThemed) && ctx.darkMode;
    const float startDm = (hasWallpaper || profileThemed) ? dm : 0.0f;
    ElementContext startCtx = ctx;
    if (!hasWallpaper) startCtx.darkMode = false;
    Vec4 hdrInk = lerpVec4(
        lerpVec4(Vec4::hex(0x434444), Vec4::rgba(1, 1, 1, 0.94f), startDm),
        Vec4::hex(0x434444), startReveal);
    Vec4 primaryInk = lerpVec4(
        lerpVec4(Vec4::rgba(0.133f, 0.133f, 0.133f, 1.0f), Vec4::rgba(1, 1, 1, 0.94f), startDm),
        Vec4::rgba(0.110f, 0.114f, 0.122f, 0.96f), startReveal);
    Vec4 secondaryInk = lerpVec4(
        lerpVec4(Vec4::rgba(0.44f, 0.45f, 0.47f, 1.0f), Vec4::rgba(1, 1, 1, 0.62f), startDm),
        Vec4::rgba(0.24f, 0.25f, 0.27f, 0.84f), startReveal);
    Vec4 cardBg = lerpVec4(
        lerpVec4(Vec4::rgba(1.0f, 1.0f, 1.0f, 0.84f), Vec4::rgba(0.16f, 0.165f, 0.18f, 0.86f), startDm),
        Vec4::rgba(1.0f, 1.0f, 1.0f, 0.30f), startReveal);
    Vec4 cardBorder = lerpVec4(
        lerpVec4(Vec4::rgba(0, 0, 0, 0.06f), Vec4::rgba(1, 1, 1, 0.11f), startDm),
        Vec4::rgba(1.0f, 1.0f, 1.0f, 0.22f), startReveal);
    Vec4 tileBg = lerpVec4(
        lerpVec4(Vec4::rgba(0, 0, 0, 0.035f), Vec4::rgba(1, 1, 1, 0.07f), startDm),
        Vec4::rgba(0.0f, 0.0f, 0.0f, 0.045f), startReveal);

    if (homeAlpha > 0.002f) {
    if (privateMode_) {
        const auto banner = layout.privateBanner;
        out.uiMainRects.push_back(makeRectCmd(ctx, banner, 20.f, Vec4::hex(0x343434), {}, 0, {}, 0, 0, pageClip));
        putTextCmd(ctx, out, "Private Browsing", banner.center().x, banner.y + 31.f, 26.f, FontWeight::Bold,
                   Vec4::hex(0xffffff), 1, 1, pageClip);
        for (size_t line = 0; line < privateMessageLines_.size(); ++line)
            putTextCmd(ctx, out, privateMessageLines_[line], banner.center().x, banner.y + 66.f + line * 16.f,
                       13.f, FontWeight::Regular, Vec4::hex(0xffffff, .72f), 1, 1, pageClip);
    }
    if (settingsStore_.data().showFavoritesInStartPage) {
        std::string favTitle = "Favorites";
        if (customProfile && !activeProf->name.empty()) {
            const std::string suffix = " - Favorites";
            const float available = colW - (favorites_.size() > 16 ? 84.f : 0.f)
                - renderer.measureTextWidth(suffix, 20.f, FontWeight::Bold);
            favTitle = renderer.fitText(activeProf->name, available, 20.f, FontWeight::Bold) + suffix;
        }
        putTextCmd(ctx, out, favTitle, colX, y + 13, 20.0f, FontWeight::Bold, hdrInk, 0, 1, pageClip);
        if (favorites_.size() > 16) {
            bool expanded = startShowAll_ || startPress_.dragging;
            auto tint = startWallpaper() ? Vec4::rgba(1,1,1,.88f) : Vec4::hex(0x007aff);
            if (startPress_.source == -2 && Rect{colX + colW - 84, y, 84, 26}.contains(mouse_))
                tint.w *= showAllPressedOpacity;
            putTextCmd(ctx, out, expanded ? "Show Less" : "Show All", colX + colW - 13, y + 13, 13.0f, FontWeight::Regular, tint, 2, 1, pageClip);
            putTextCmd(ctx, out, expanded ? "sf:chevron.up" : "sf:chevron.right", colX + colW - 4, y + 13, 10.0f, FontWeight::Medium, tint, 1, 1, pageClip);
        }
        drawStartTiles(startCtx, out, renderer, layout, pageClip);
    }

    if (layout.recent) {
        y = layout.recentY;
        putTextCmd(ctx, out, "Recently Viewed", colX, y + 13.0f, 20.0f, FontWeight::Bold, hdrInk, 0, 1, pageClip);
        for (int i = 0; i < (int)recents_.size() && i < 3; ++i) {
            auto cardR = layout.card(i);
            const auto pillText = recentPillLabel(recents_[i]);
            auto pillR = recentPill(cardR, pillText);
            bool cardPressed = startPress_.recent && startPress_.source == i && !startPress_.pill && cardR.contains(mouse_) && !pillR.contains(mouse_);
            bool pillHovered = !startPress_.recent && pillR.contains(mouse_);
            bool pillPressed = startPress_.recent && startPress_.source == i && startPress_.pill && pillR.contains(mouse_);
            out.uiMainRects.push_back(makeRectCmd(ctx, cardR, Metrics::kRecentCardRadius,
                Vec4::rgba(1, 1, 1, startDark ? .10f : (.78f + (.30f - .78f) * startReveal)), {}, 0, {}, 0, 0, pageClip));
            if (cardPressed) {
                auto overlay = startDark ? Vec4::rgba(1, 1, 1, .10f) : Vec4::rgba(0, 0, 0, .08f);
                out.uiMainRects.push_back(makeRectCmd(ctx, cardR, Metrics::kRecentCardRadius, overlay, {}, 0, {}, 0, 0, pageClip));
            }
            Rect icoR = {cardR.x + 14.5f, cardR.y + 15.0f, Metrics::kRecentIconSize, Metrics::kRecentIconSize};
            drawDomainIcon(ctx, out, renderer, recents_[i].domain, "", recents_[i].brandColor,
                           icoR, Metrics::kRecentIconSize * 0.33f, 1, pageClip);

            putTextCmd(ctx, out, recents_[i].domain, cardR.x + 14.5f, cardR.y + 67.0f,
                       13.0f, FontWeight::Semibold, primaryInk, 0, 1, pageClip);
            putTextCmd(ctx, out, "sf:clock", cardR.x + 20.0f, cardR.y + 98.0f,
                       10.5f, FontWeight::Regular, secondaryInk, 1, 1, pageClip);
            putTextCmd(ctx, out, recents_[i].timeAgo.empty() ? "Just now" : recents_[i].timeAgo, cardR.x + 30.0f, cardR.y + 98.0f,
                       10.5f, FontWeight::Regular, secondaryInk, 0, 1, pageClip);

            auto pillBg = startDark
                ? Vec4::rgba(1, 1, 1, pillPressed ? .24f : (pillHovered ? .18f : .12f))
                : Vec4::rgba(0, 0, 0, pillPressed ? .14f : (pillHovered ? .085f : .045f));
            out.uiMainRects.push_back(makeRectCmd(ctx, pillR, 11, pillBg, {}, 0, {}, 0, 0, pageClip));
            putTextCmd(ctx, out, pillText, pillR.x + 9, pillR.center().y, 10.5f, FontWeight::Semibold, primaryInk, 0, 1, pageClip);
            putTextCmd(ctx, out, "sf:chevron.right", pillR.right() - 11, pillR.center().y, 8.5f, FontWeight::Semibold, primaryInk, 1, 1, pageClip);
        }
    }
    auto drawLink = [&](Rect pillR, const std::string& title, bool pressed) {
        const auto fill = startDark ? Vec4::rgba(1, 1, 1, .10f) :
            Vec4::rgba(1, 1, 1, .76f + (.34f - .76f) * startReveal);
        out.uiMainRects.push_back(makeRectCmd(ctx, pillR, 20.f, fill, {}, 0, {}, 0, 0, pageClip));
        if (pressed && pillR.contains(mouse_)) {
            const auto tint = startDark ? Vec4::rgba(1, 1, 1, .10f) : Vec4::rgba(0, 0, 0, .07f);
            out.uiMainRects.push_back(makeRectCmd(ctx, pillR, 20.f, tint, {}, 0, {}, 0, 0, pageClip));
        }
        auto fitted = fitToolbarLabel(renderer, title, std::max(24.f, pillR.w - 33.f));
        putTextCmd(ctx, out, fitted, pillR.x + 16.5f, pillR.center().y, 13.f, FontWeight::Regular, primaryInk, 0, 1, pageClip);
    };
    if (layout.suggestionCount) {
        putTextCmd(ctx, out, "Suggestions", colX, layout.suggestionsY + 12, 20, FontWeight::Bold, hdrInk, 0, 1, pageClip);
        for (int i = 0; i < layout.suggestionCount; ++i)
            drawLink(layout.suggestionPill(i), frequentSites_[i].host, startPress_.suggestion && startPress_.source == i);
    }
    if (layout.closed) {
        y = layout.closedY;
        putTextCmd(ctx, out, "Recently Closed Tabs", colX, y + 12.0f, 20.0f, FontWeight::Bold, hdrInk, 0, 1, pageClip);
        const Rect clearR = layout.clearClosedBtn();
        Vec4 clearCol = startDark ? Vec4::rgba(1.0f, 1.0f, 1.0f, 0.88f) : tc.accentBlue;
        if (startPress_.source == -3 && clearR.contains(mouse_)) clearCol.w *= 0.55f;
        putTextCmd(ctx, out, "sf:xmark.square.fill", colX + colW - 6.5f, y + 12.0f, 12.5f, FontWeight::Regular, clearCol, 1, 1, pageClip);
        putTextCmd(ctx, out, "Clear All", colX + colW - 19.0f, y + 12.0f, 13.0f, FontWeight::Regular, clearCol, 2, 1, pageClip);
        for (int i = 0; i < layout.closedCount; ++i) {
            std::string title = bar_.recentlyClosed[i].title;
            if (title.empty()) {
                title = BrowserSettingsStore::normalizeHost(bar_.recentlyClosed[i].address);
                if (title.empty()) title = bar_.recentlyClosed[i].address;
            }
            drawLink(layout.closedPill(i), title, startPress_.closedTab && startPress_.source == i);
        }
    }
    if (layout.readingCount) {
        y = layout.readingY;
        putTextCmd(ctx, out, "Reading List", colX, y + 12.f, 20.f, FontWeight::Bold, hdrInk, 0, 1, pageClip);
        const auto show = layout.showReadingList();
        auto link = startDark ? Vec4::rgba(1, 1, 1, .88f) : tc.accentBlue;
        if (startPress_.source == -4 && show.contains(mouse_)) link.w *= .55f;
        putTextCmd(ctx, out, "sf:chevron.right", show.right() - 4, y + 12, 9.5f, FontWeight::Medium, link, 1, 1, pageClip);
        putTextCmd(ctx, out, "Show All", show.right() - 13, y + 12, 13.f, FontWeight::Regular, link, 2, 1, pageClip);
        for (int i = 0; i < layout.readingCount; ++i) {
            const auto card = layout.readingCard(i);
            if (card.bottom() < 0 || card.y >= ctx.vpH) continue;
            const bool pressed = startPress_.reading && startPress_.source == i && card.contains(mouse_);
            drawReadingCard(startCtx, out, readingList_[i], card, 1, pageClip,
                            pressed ? lerpVec4(cardBg, hdrInk, .12f) : cardBg, cardBorder, primaryInk, secondaryInk);
        }
    }
    if (layout.privacy) {
        y = layout.privacyY;
        if (customProfile && !activeProf->symbol.empty()) {
            putTextCmd(ctx, out, activeProf->symbol, colX + 9.f, y + 12.0f, 17.5f, FontWeight::Semibold, hdrInk, 1, 1, pageClip);
            putTextCmd(ctx, out, "Privacy Report", colX + 26.f, y + 12.0f, 20.0f, FontWeight::Bold, hdrInk, 0, 1, pageClip);
        } else {
            putTextCmd(ctx, out, "Privacy Report", colX, y + 12.0f, 20.0f, FontWeight::Bold, hdrInk, 0, 1, pageClip);
        }
        y = layout.privacyY + 50;

        Rect privR = {colX, y, colW, Metrics::kPrivacyCardH};
        out.uiMainRects.push_back(makeRectCmd(ctx, privR, Metrics::kPrivacyCardRadius, cardBg, cardBorder, 0.5f,
                                              {}, 0.0f, 0.0f, pageClip));

        bool tracking = settingsStore_.data().preventCrossSiteTracking;
        putTextCmd(ctx, out, "sf:shield.lefthalf.filled", privR.x + 40.0f, privR.y + 34.0f,
                   28.0f, FontWeight::Regular, tracking ? Vec4::rgba(0.20f, 0.78f, 0.35f, 1.0f) : secondaryInk, 1, 1, pageClip);

        putTextCmd(ctx, out, tracking ? "Safarium prevents trackers from" : "Cross-site tracking prevention", privR.x + 24.0f, privR.y + 76.0f,
                   13.0f, FontWeight::Medium, primaryInk, 0, 1, pageClip);
        putTextCmd(ctx, out, tracking ? "profiling you." : "is turned off.", privR.x + 24.0f, privR.y + 93.0f,
                   13.0f, FontWeight::Medium, primaryInk, 0, 1, pageClip);

        putTextCmd(ctx, out, "Show More", privR.x + 24.0f, privR.bottom() - 20.0f,
                   13.0f, FontWeight::Regular, tc.accentBlue, 0, 1, pageClip);

        float rx = privR.x + std::min(Metrics::kPrivacyRightColX, colW * 0.42f);
        float rw = privR.right() - rx - 20.0f;
        putTextCmd(ctx, out, "Last 30 days", rx, privR.y + 18.0f,
                   12.0f, FontWeight::Regular, secondaryInk, 0, 1, pageClip);

        float statGap = 10.0f;
        float statW = (rw - statGap) * 0.5f;
        Rect stat1 = {rx, privR.y + 30.0f, statW, Metrics::kPrivacyStatH};
        Rect stat2 = {rx + statW + statGap, privR.y + 30.0f, statW, Metrics::kPrivacyStatH};
        out.uiMainRects.push_back(makeRectCmd(ctx, stat1, 16.0f, tileBg, {}, 0.0f, {}, 0.0f, 0.0f, pageClip));
        out.uiMainRects.push_back(makeRectCmd(ctx, stat2, 16.0f, tileBg, {}, 0.0f, {}, 0.0f, 0.0f, pageClip));

        putTextCmd(ctx, out, "Trackers prevented from", stat1.x + 12.0f, stat1.y + 17.0f, 11.5f, FontWeight::Regular, secondaryInk, 0, 1, pageClip);
        putTextCmd(ctx, out, "profiling you", stat1.x + 12.0f, stat1.y + 31.0f, 11.5f, FontWeight::Regular, secondaryInk, 0, 1, pageClip);
        const auto report = privacyEngine_.snapshot();
        const auto& ps = *report;
        std::string preventedStr = std::to_string(ps.trackersPrevented);
        std::string pctStr = std::to_string(ps.websitesVisited > 0 ? ps.websitesPercent : 0) + "%";

        putTextCmd(ctx, out, preventedStr, stat1.x + 12.0f, stat1.bottom() - 20.0f, 22.0f, FontWeight::Bold, primaryInk, 0, 1, pageClip);

        putTextCmd(ctx, out, "Websites that", stat2.x + 12.0f, stat2.y + 17.0f, 11.5f, FontWeight::Regular, secondaryInk, 0, 1, pageClip);
        putTextCmd(ctx, out, "contacted trackers", stat2.x + 12.0f, stat2.y + 31.0f, 11.5f, FontWeight::Regular, secondaryInk, 0, 1, pageClip);
        putTextCmd(ctx, out, pctStr, stat2.x + 12.0f, stat2.bottom() - 20.0f, 22.0f, FontWeight::Bold, primaryInk, 0, 1, pageClip);

        Rect mostBox = {rx, stat1.bottom() + 8.0f, rw, 60.0f};
        out.uiMainRects.push_back(makeRectCmd(ctx, mostBox, 16.0f, tileBg, {}, 0.0f, {}, 0.0f, 0.0f, pageClip));
        putTextCmd(ctx, out, "Most contacted tracker", mostBox.x + 12.0f, mostBox.y + 14.0f, 11.0f, FontWeight::Regular, secondaryInk, 0, 1, pageClip);
        if (!ps.mostContactedTracker.empty()) {
            int n = ps.mostContactedWebsites;
            int blocked = ps.topTrackers.empty() ? 0 : ps.topTrackers.front().secondaryCount;
            std::string detail = n ? std::to_string(n) + (n == 1 ? " website" : " websites") :
                "(" + std::to_string(blocked) + (blocked == 1 ? " blocked request)" : " blocked requests)");
            putTextCmd(ctx, out, ps.mostContactedTracker + " was prevented from profiling you" + (n ? " across" : ""), mostBox.x + 12.0f, mostBox.y + 32.0f, 12.5f, FontWeight::Bold, primaryInk, 0, 1, pageClip);
            putTextCmd(ctx, out, detail, mostBox.x + 12.0f, mostBox.y + 47.0f, 12.5f, FontWeight::Bold, primaryInk, 0, 1, pageClip);
        } else {
            putTextCmd(ctx, out, "No trackers prevented in the last 30 days", mostBox.x + 12, mostBox.y + 35, 12.5f, FontWeight::Bold, primaryInk, 0, 1, pageClip);
        }
    }
    transformStartOrPanelLayer(out, false, startRectBegin, startImgBegin, startTextBegin,
                               homeAlpha, homeDx, 0.f, homeScale, animOrigin, pageClip);
    }

    if (detailAlpha > 0.002f) {
        const float dTop = detailBaseTop - (startRecentDetail_.open ? startPageVisualScrollY() : startRecentDetail_.closingScrollY);
        drawRecentDetailView(startCtx, out, renderer, startRecentDetail_,
                             {colX, dTop, colW, detailContentH}, pageClip,
                             false, startDark, startDm, startReveal, tc,
                             detailAlpha, detailDx, detailScale, animOrigin);
    }

    // Promote Start Page scrollable content to Backdrop tier (Pass 1) so scrolled tiles and cards
    // genuinely flow under and blur behind drawScrollEdgeEffect and the floating toolbar pills.
    const size_t baseBackdropRects = out.backdropRects.size();
    for (size_t i = startImgBegin; i < out.images.size(); ++i) {
        if (out.images[i].style.layer == ImageLayer::Main) {
            out.images[i].style.layer = ImageLayer::Backdrop;
            out.images[i].afterRects = baseBackdropRects +
                (out.images[i].afterRects >= startRectBegin ? out.images[i].afterRects - startRectBegin : 0);
        }
    }
    if (out.uiMainRects.size() > startRectBegin) {
        out.backdropRects.insert(out.backdropRects.end(),
                                 out.uiMainRects.begin() + startRectBegin, out.uiMainRects.end());
        out.uiMainRects.resize(startRectBegin);
    }
    for (size_t i = startTextBegin; i < out.texts.size(); ++i) {
        if (out.texts[i].tier == 1) {
            out.texts[i].tier = 0;
            out.texts[i].snapToPixels = false;
        }
    }

    if (homeAlpha > 0.002f && layout.defaultBrowserBanner.w > 0 &&
        layout.defaultBrowserBanner.bottom() > pageTop()) {
        const auto banner = layout.defaultBrowserBanner;
        const Vec4 bannerClip{cb.x, pageTop(), cb.w, std::max(0.f, vpH_ - pageTop())};
        const float radius = std::min(28.f, banner.h * 0.5f);
        auto bannerGlass = makeGlassCmd(startCtx, banner, radius, GlassVariant::Regular, {}, bannerClip);
        bannerGlass.transparency = 1.f - homeAlpha;
        out.glassMain.push_back(bannerGlass);

        const auto closeR = layout.defaultBrowserClose;
        const auto closeState = glassPress_.button(startCtx, closeR, startPress_.source == -5);
        if (closeState.hovered || closeState.pressed) {
            drawGlassButtonFace(startCtx, out, closeR, closeState, false, bannerClip, {}, homeAlpha);
        }
        auto closeInk = startDark ? Vec4::rgba(1.f, 1.f, 1.f, .52f * homeAlpha) : Vec4::rgba(0.f, 0.f, 0.f, .42f * homeAlpha);
        if (closeState.hovered) closeInk.w = std::min(homeAlpha, closeInk.w * 1.4f);
        putTextCmd(startCtx, out, "sf:xmark", closeR.center().x + closeState.offset.x,
                   closeR.center().y + closeState.offset.y, 10.5f, FontWeight::Medium, closeInk, 1, 1, bannerClip);

        if (auto appIcon = currentAppIcon()) {
            const Rect iconR{banner.x + 44.f, banner.center().y - 17.f, 34.f, 34.f};
            ImageStyle st;
            st.layer = ImageLayer::Main;
            st.radius = 8.f;
            st.opacity = homeAlpha;
            st.clipRect = bannerClip;
            out.drawImage(appIcon, iconR, st);
        }

        const float textX = banner.x + 88.f;
        const float firstLineY = banner.center().y - (std::max<size_t>(1, defaultBannerLines_.size()) - 1) * 8.5f;
        const std::string boldPrefix = settingsStore_.data().effectiveAppName() + ".";
        const float boldW = renderer.measureTextWidth(boldPrefix, 13.f, FontWeight::Bold);
        auto ink = primaryInk;
        ink.w *= homeAlpha;
        putTextCmd(startCtx, out, boldPrefix, textX, firstLineY, 13.f, FontWeight::Bold, ink, 0, 1, bannerClip);
        if (!defaultBannerLines_.empty())
            putTextCmd(startCtx, out, defaultBannerLines_[0], textX + boldW, firstLineY, 13.f, FontWeight::Regular, ink, 0, 1, bannerClip);
        for (size_t line = 1; line < defaultBannerLines_.size(); ++line)
            putTextCmd(startCtx, out, defaultBannerLines_[line], textX, firstLineY + line * 17.f,
                       13.f, FontWeight::Regular, ink, 0, 1, bannerClip);

        const auto ctaR = layout.defaultBrowserBtn;
        const auto ctaState = glassPress_.button(startCtx, ctaR, startPress_.source == -6, !defaultBrowserPending_);
        const size_t glassBefore = out.glassMain.size();
        const size_t textBefore = out.texts.size();
        drawGlassCapsuleButton(startCtx, out, ctaR, "Set as Default Browser", ctaState, true, false, bannerClip);
        if (homeAlpha < .999f) {
            for (size_t gi = glassBefore; gi < out.glassMain.size(); ++gi)
                out.glassMain[gi].transparency = 1.f - (1.f - out.glassMain[gi].transparency) * homeAlpha;
            for (size_t ti = textBefore; ti < out.texts.size(); ++ti)
                out.texts[ti].color.w *= homeAlpha;
        }
    }
    if (homeAlpha > 0.002f) {
        Rect editR = startPageEditButtonRect();
        const Vec4 editTranslucent = editR.contains(mouse_)
            ? Vec4::rgba(0.28f, 0.28f, 0.31f, 0.84f)
            : Vec4::rgba(0.35f, 0.35f, 0.38f, 0.76f);
        const Vec4 editOpaque = editR.contains(mouse_)
            ? Vec4::rgba(0.38f, 0.38f, 0.41f, 0.92f)
            : Vec4::rgba(0.44f, 0.44f, 0.47f, 0.86f);
        Vec4 editBg = lerpVec4(editOpaque, editTranslucent, startReveal);
        editBg.w *= homeAlpha;
        out.uiMainRects.push_back(makeRectCmd(ctx, editR, 13.0f, editBg));
        putTextCmd(ctx, out, "Edit", editR.center().x, editR.center().y, 12.5f, FontWeight::Medium, Vec4::rgba(1, 1, 1, homeAlpha), 1, 1);
    }
    startScroll_.draw(ctx, out);
}

// A compositor capture can still contain a previous frame or the player's
// progress strip. Feed the header color into the normal tint and ink transition.
static std::optional<Vec4> videoToolbarColor(const WebTabSlot& slot) {
    if (!slot.hasPlayableVideo || slot.readerMode) return {};
    const auto header = slot.domFixedHeaderColor;
    if (slot.hasDomFixedHeader && header.w >= 1.f) return header;
    if (slot.pageBackground.w <= 0.f) return {};
    if (!slot.hasDomFixedHeader) return slot.pageBackground;
    auto color = lerpVec4(slot.pageBackground, header, clampf(header.w, 0.f, 1.f));
    color.w = 1.f;
    return color;
}

// A docked gradient can cover the document without supplying a solid color.
// Scrolling past a flat edge also replaces the masthead with the canvas veil.
static bool usesToolbarCanvas(const WebTabSlot& slot) {
    return slot.pageBackground.w > 0.f &&
        (slot.hasFullWidthOpaqueStickyHeader || (slot.viewport.y > .5f && slot.hasDomEdgeColor));
}

std::optional<bool> SafariumApp::fixedToolbarAppearance(const WebTabSlot& slot) const {
    if (slot.readerMode) return {};
    if (slot.viewportScale > 1.005f || pinch_.active() || slot.pinchMetricsPending || slot.viewport.pinching ||
        overshoot_.returning || slot.domFixedOverlay || slot.viewport.viewportOverlay || slot.reloadHold)
        return slot.toolbarDark;
    // Ignore moving pixels, but let controls follow a change of actual backing
    // when a header docks, undocks or gives way to the page canvas.
    if ((slot.viewport.y > 1.f || slot.viewport.x > 1.f) &&
        !slot.hasDomFixedHeader && !usesToolbarCanvas(slot) && !videoToolbarColor(slot))
        return slot.toolbarDark;
    return {};
}

void SafariumApp::setHoveredLink(const std::string& url, bool immediate) {
    if (!linkOpacity_.initialized) linkOpacity_.snap(0);
    const float target = url.empty() ? 0.f : 1.f;
    if (immediate || prefersReducedMotion()) {
        hoveredLink_ = url;
        linkOpacity_.snap(target);
    } else {
        if (!url.empty()) hoveredLink_ = url;
        if (target != linkOpacity_.target) linkOpacity_.animateTo(target, .12f);
    }
    wakeDisplay();
}

void SafariumApp::drawLinkStatus(const ElementContext& ctx, DrawList& out, Renderer& renderer) {
    if (hoveredLink_.empty() || linkOpacity_.value <= .001f || !ctx.windowActive || pointerDown_ ||
        !webHoverSlot_ || bar_.selected < 0 || bar_.selected >= int(webTabs_.size()) ||
        webTabs_[bar_.selected].slotId != webHoverSlot_ || webTabs_[bar_.selected].failure.error() ||
        pinch_.active() || swipe_.visuals() || pullRefresh_.isActive() || elastic_.isOverscrolling() ||
        hasActiveGlassOverlay() || isFileDialogOpen()) return;
    const Rect web = webBounds();
    constexpr float inset = 9, pad = 6, height = 20, size = 12;
    constexpr auto weight = FontWeight::Regular;
    const float available = web.w - 2 * (inset + pad);
    if (available < 32 || web.h < height + 2 * inset || !web.contains(mouse_)) return;
    const auto label = renderer.fitText(hoveredLink_, available, size, weight);
    const float width = std::min(available, std::ceil(renderer.measureTextWidth(label, size, weight)));
    const Rect box{web.x + inset, web.bottom() - height - inset, width + 2 * pad, height};
    const float alpha = linkOpacity_.value;
    DrawList::ScopedOverlayGroup group(out, DrawList::OverlayLayer::Tooltip);
    out.uiOverlayRects.push_back(makeRectCmd(ctx, box, 3.5f, Vec4::hex(ctx.darkMode ? 0x323234 : 0xffffff, .96f * alpha)));
    const auto scheme = label.find("://");
    const auto path = scheme == std::string::npos ? std::string::npos : label.find_first_of("/?#", scheme + 3);
    const auto origin = label.substr(0, path);
    const Vec4 clip{box.x, box.y, box.w, box.h};
    const float x = box.x + pad, y = box.center().y - .5f;
    putTextCmd(ctx, out, origin, x, y, size, weight, Vec4::hex(ctx.darkMode ? 0xe6e6e8 : 0x4b4b4b, alpha), 0, 2, clip);
    if (path != std::string::npos)
        putTextCmd(ctx, out, label.substr(path), x + renderer.measureTextWidth(origin, size, weight), y,
                   size, weight, Vec4::hex(ctx.darkMode ? 0xb4b4b8 : 0x747474, alpha), 0, 2, clip);
}

void SafariumApp::drawWebView(const ElementContext& ctx, DrawList& out, std::optional<Vec4>& topColor) {
    nativeLiveToolbarActive_ = false;
    nativeLiveToolbarOverlay_ = false;
    nativeLiveToolbarBounds_ = {};
    const Rect webR = webBounds();
    auto drawRefreshGap = [&](float shiftY, Vec4 background) {
        if (webFullscreen_ || !pullRefresh_.isActive() || shiftY <= 0.f) return;
        // Paint over any retained page pixels before the spinner. Clip both
        // to the same pixel-aligned edge as the page, including elastic travel.
        const Rect gap{webR.x, webR.y, webR.w, std::min(webR.h, shiftY)};
        pullRefresh_.draw(ctx, out, gap, pullRefresh_.canvasColor(background));
    };
    const auto divider = devToolsDivider();
    if (divider.w > 0) {
        out.uiMainRects.push_back(makeRectCmd(ctx, divider, 0,
            Vec4::hex(ctx.darkMode ? 0x373737 : 0xbcbcbc)));
        if (devToolsDividerDragging_ || divider.inset(-4.f).contains(mouse_))
            out.cursorShape = divider.w > divider.h ? CursorShape::ResizeUpDown : CursorShape::ResizeLeftRight;
    }

#ifdef __APPLE__
    auto presentNativePage = [&](WebTab& tab, Rect clip, Rect dest, float layoutW, float layoutH,
                                 float scale, Vec4 background, bool punchFullClip) {
        const float left = std::max(clip.x, dest.x), top = std::max(clip.y, dest.y);
        const Rect visible{left, top, std::max(0.f, std::min(clip.right(), dest.right()) - left),
                            std::max(0.f, std::min(clip.bottom(), dest.bottom()) - top)};
        const Rect layout{dest.x, dest.y, layoutW, layoutH};
        if (!tab.syncNativeChildView(tabWindowHandle_, clip, layout, visible.w > .5f && visible.h > .5f,
                                     background, scale)) return false;
        out.underlayPunchoutRect = punchFullClip ? clip : visible;
        return true;
    };
    auto configureLiveToolbarBackdropRects = [&](Vec4 sideColor, Vec4 bgColor) {
        out.backdrop.style = uint32_t(BackdropStyle::BehindWindowBlur);
        out.backdropRects.clear();
        if (webR.x > 0.5f) {
            out.backdropRects.push_back(makeRectCmd(ctx, {0.f, 0.f, webR.x, vpH_}, 0.f, sideColor));
        }
        if (webR.y > 0.5f && webR.w > 0.5f) {
            out.backdropRects.push_back(makeRectCmd(ctx, {webR.x, 0.f, webR.w, webR.y}, 0.f, sideColor));
        }
        if (webR.right() < vpW_ - 0.5f) {
            out.backdropRects.push_back(makeRectCmd(ctx, {webR.right(), 0.f, vpW_ - webR.right(), vpH_}, 0.f, bgColor));
        }
        if (webR.bottom() < vpH_ - 0.5f) {
            out.backdropRects.push_back(makeRectCmd(ctx, {webR.x, webR.bottom(), webR.w, vpH_ - webR.bottom()}, 0.f, bgColor));
        }
        if (webR.h > 0.5f) {
            out.backdropRects.push_back(makeRectCmd(ctx, {webR.x, webR.y, webR.w, webR.h}, 0.f, bgColor));
        }
    };
#endif

    syncWebTabsSize();
    if (bar_.selected >= 0 && bar_.selected < (int)webTabs_.size()) {
        auto& slot = webTabs_[bar_.selected];
        if (rendererRef_) {
            if (!webFullscreen_ && slot.failure.bannerHeight()) slot.failure.drawBanner(ctx, out, *rendererRef_, pageBannerBounds());
            if (slot.failure.error()) {
                const float shift = webFullscreen_ ? 0.f : pullRefresh_.overscrollOffset() + elastic_.overscrollY();
                slot.failure.drawError(ctx, out, *rendererRef_, webR, settingsStore_.data().effectiveAppName(), shift);
                drawRefreshGap(shift, PageFailureState::background());
                return;
            }
        }
        if (!slot.tab && WebEngine::shared().canCreateTabs() &&
            bar_.selected < (int)bar_.tabs.size()) {
            const auto& u = bar_.tabs[bar_.selected].address;
            if (!u.empty() && u.rfind("safarium://", 0) != 0) {
                ensureWebTabFor(bar_.selected, u);
            }
        }
        if (slot.tab && rendererRef_ && slot.tab->drawNativePage(ctx,out,*rendererRef_,webR)) return;
        if (slot.tab && slot.tab->consumeFrame(slot.frame)) revealSwipeIfReady(slot);
        // The tick or load callback may already have consumed the new paint.
        // Check each revision once regardless of where it arrived.
        if (slot.reloadHold && slot.reloadHoldCommitted && slot.frame &&
            paintRevision(slot.frame) != slot.reloadHoldCommitPaintRev) {
            slot.reloadHoldCommitPaintRev = paintRevision(slot.frame);
            const bool waitForReady = (slot.historyHold || slot.shellCover != WebTabSlot::ShellCover::none) &&
                !slot.navigationReady && time_ - slot.reloadHoldStartedAt < .75f;
            const bool painted = !waitForReady && isMeaningfulThumbnailFrame(slot.frame);
            if (!painted && slot.refreshCover) slot.refreshCover->firstValidPaint.reset();
            if (painted && replacementPainted(slot)) {
                const bool swapped = slot.tab && slot.tab->hasNativeChildView() &&
                    slot.reloadHoldStartNavRev != slot.navigationRevision;
                clearReloadHold(slot);
                // The remote child can still be fading in over its white
                // canvas. Show the new compositor pixels during that interval.
                if (swapped) slot.nativeRevealUntil = time_ + .16f;
            }
        }
        if (slot.reloadHold && !slot.refreshCover && slot.shellCover == WebTabSlot::ShellCover::none &&
            (!slot.isLoading && !slot.reloadHoldCommitted &&
                                time_ - slot.reloadHoldStartedAt >= 0.25f)) {
            slot.reloadHoldCommitted = true;
            slot.reloadHoldCommitPaintRev = paintRevision(slot.frame);
            slot.reloadHoldNextCapture = time_;
        }
        if (slot.reloadHold && (time_ - slot.reloadHoldStartedAt >= slot.coverLifetime() ||
                                webFullscreen_ || swipe_.visuals() || slot.failure.error())) {
            clearReloadHold(slot);
        }
        if (slot.shellCover != WebTabSlot::ShellCover::none && rendererRef_) {
            const auto kind = slot.shellCover == WebTabSlot::ShellCover::start
                ? NativePreview::start : NativePreview::history;
            const bool blurred = out.backdrop.style == uint32_t(BackdropStyle::BehindWindowBlur);
            drawNativePreview(kind, ctx, out, *rendererRef_, blurred ? 1.f : 0.f);
            return;
        }
        if (drawSwipe(ctx, out, webR, slot)) {
            // Tint the toolbar with the same document as the swipe. The live
            // surface can be blank while the cached page is still on screen.
            const auto visual = *swipe_.visuals();
            const auto background = slot.pageBackground.w > 0 ? slot.pageBackground :
                Vec4::hex(ctx.darkMode ? 0x161618 : 0xffffff);
            const auto destination = swipeDestination_.image
                ? webTopEdgeColor(swipeDestination_.image, background) : background;
            if (visual.committed) {
                topColor = destination;
            } else {
                const int dirty = slot.tab && slot.frame.hasNativeSurface() ? slot.tab->lastPaintDirtyMinY() : 0;
                const auto current = webTopEdgeColor(slot.frame, background, 0.f, dirty,
                    slotTopEdgeKey(this, slot.slotId, slot.navigationRevision));
                topColor = lerpVec4(current, destination, visual.progress);
            }
            if (!webFullscreen_ && webR.y > 0.f)
                out.backdropRects.push_back(makeRectCmd(ctx, {webR.x, 0.f, webR.w, webR.y}, 0.f, *topColor));
            return;
        }
        if (slot.frame) {
            const bool blocked = bar_.menuOpen() || bar_.downloads.isOpen() || sidebarMenu_.isOpen() ||
                favoritesMenu_.isOpen() || historyMenu_.isOpen() || startMenu_.isOpen() ||
                webContextMenu_.isOpen() || shareMenu_.isOpen() || privacyPopoverOpen_ ||
                websiteSettingsOpen_ || editPopoverOpen_ || activeExtensionPopoverIdx_ >= 0 ||
                notifyPanel_.isOpen() || describeSheet_.isOpen() || describedEditorSheet_.isOpen() ||
                extensionManagementAlert_.isOpen() || customizeSheet_.isOpen() || settingsSheetOpen_ ||
                privacySheetOpen_ || tabOverviewOpen_ || bar_.editing();
            if (!blocked && webR.contains(mouse_)) out.cursorShape = slot.cursorShape;
            ImageStyle st;
            st.layer = ImageLayer::Backdrop;
            st.scale = ImageScale::Stretch;
            st.opacity = 1.0f;
            const float scale = webFullscreen_ ? 1 : std::min(1.f,overshoot_.value);
            auto pageBg = slot.readerMode ? readerSurround() :
                slot.refreshCover && slot.refreshCover->background.w > 0 ? slot.refreshCover->background :
                slot.pageBackground.w > 0 ? slot.pageBackground : Vec4::hex(ctx.darkMode ? 0x161618 : 0xffffff);
            const float pixelScale = slot.lastResizeScale > 0 ? slot.lastResizeScale : webDeviceScale();
            const bool nativeChild = [&]() {
#ifdef __APPLE__
                return slot.tab && slot.tab->hasNativeChildView() && tabWindowHandle_ != 0;
#else
                return false;
#endif
            }();
            const float frameWidth = nativeChild ? webR.w : (slot.frame.width() / pixelScale);
            const float frameHeight = nativeChild ? webR.h : (slot.frame.height() / pixelScale);
            if (nativeChild) pageBg = pullRefresh_.canvasColor(pageBg);
            const float rawShiftY = webFullscreen_ ? 0.f : pullRefresh_.overscrollOffset() + elastic_.overscrollY();
            const float shiftY = (nativeChild && pixelScale > 0.f)
                ? (std::round(rawShiftY * pixelScale) / pixelScale)
                : rawShiftY;
            const bool nativeOvershootActive = nativeChild &&
                (std::abs(shiftY) > 0.25f || pullRefresh_.isActive() || elastic_.isOverscrolling());
            if (!webFullscreen_) {
                // Fill full height behind toolbar with page background so scroll-under-toolbar blur
                // carries the page's color seamlessly.
                out.backdropRects.push_back(makeRectCmd(ctx, {webR.x, 0.f, webR.w, vpH_}, 0.f, pageBg));
            } else {
                // Cinema-black backdrop eliminates white bars/flashes in fullscreen mode.
                out.backdropRects.push_back(makeRectCmd(ctx, webR, 0.f, Vec4::rgba(0.f, 0.f, 0.f, 1.f)));
            }
            const float pull = std::clamp(shiftY, 0.f, webR.h);
            const bool zooming = pinch_.active() || slot.pinchMetricsPending || slot.viewport.pinching;
            const int slotDirtyMinY = (slot.tab && slot.frame.hasNativeSurface()) ? slot.tab->lastPaintDirtyMinY() : 0;
            const auto videoColor = videoToolbarColor(slot);
            Vec4 chromeColor = videoColor.value_or(pageBg);
            bool hasDocumentChromeColor = videoColor.has_value();
            std::span<const uint8_t> preReadTopPixels;
            const size_t chromeIndex = out.backdropRects.size();
            const bool drawChrome = !webFullscreen_ && webR.y > 1.f;
            // The exposed canvas belongs to the gap, not the toolbar. Leave
            // both the displayed tint and the backing rows at the page edge.
            auto& edgeColor = toolbarEdge_;
            if (!drawChrome || edgeColor.slot != slot.slotId || edgeColor.navigation != slot.navigationRevision)
                edgeColor = {slot.slotId, slot.navigationRevision};
            const bool displaced = drawChrome && pull > 0 && !pullRefresh_.isScrollingDuringRefresh();
            const bool recapture = nativeChild && edgeColor.displaced && !displaced && shiftY == 0;
            edgeColor.displaced = displaced;
            if (recapture) {
                edgeColor.lastDisplacedPaint = paintRevision(slot.frame);
                edgeColor.refreshDeadline = time_ + .35f;
            }
            if (displaced || shiftY < 0 || edgeColor.lastDisplacedPaint != paintRevision(slot.frame))
                edgeColor.refreshDeadline = 0;
            if (slot.refreshCover && slot.refreshCover->titleBar.w > 0)
                edgeColor.displayed = slot.refreshCover->titleBar;
            const bool keepEdge = edgeColor.displayed.w > 0 &&
                (slot.refreshCover || displaced || time_ < edgeColor.refreshDeadline);
            const Rect frameDest{webR.x + (overshootAnchor_.x-webR.x)*(1-scale),
                                 webR.y + shiftY
                                     + (overshootAnchor_.y-webR.y)*(1-scale),
                                 frameWidth*scale, frameHeight*scale};
            const float chromeBackdropH = nativeChild ? webR.y : (webR.y + pull);
            if (drawChrome)
                out.backdropRects.push_back(makeRectCmd(ctx, {webR.x, 0.f, webR.w, chromeBackdropH}, 0.f, chromeColor));
            const bool compact = !bar_.favoritesBarVisible && !stripHeight_;
            const float underlap = compact && applicationMenuBarInset() == 0 &&
                settingsStore_.data().refractiveGlassToolbar ? toolbarGlassUnderlap : 0.f;
            const bool underToolbar = !webFullscreen_ && (notifyBanner_.height() > 0
                ? webR.y == toolbarBackdropBottom() && !findBarOpen_ && !findBarHiding_
                : webR.y == chromeBottom() - underlap);
            const bool overlayActive = !webFullscreen_ &&
                (slot.readerMode || slot.viewport.viewportOverlay || slot.domFixedOverlay);
            // A canvas color is also reported behind gradients and images.
            // Sample the visible document at the origin and whenever the DOM
            // can't identify a flat scrolling edge.
            const bool canvasVeil = !overlayActive && usesToolbarCanvas(slot);
            const bool showArrival = nativeChild && time_ < slot.nativeRevealUntil && !zooming &&
                (!nativeOvershootActive || (pullRefresh_.isActive() && !pullRefresh_.isScrollingDuringRefresh())) &&
                isMeaningfulThumbnailFrame(slot.frame);
            const bool holdReloadCover = ((slot.reloadHold && slot.reloadHoldFrame) || showArrival) &&
                !webFullscreen_ && !swipe_.visuals() && !slot.failure.error();
#ifdef __APPLE__
            const bool holdOverviewExitCover = overviewExitCoverFrames_ > 0 &&
                !webFullscreen_ && !swipe_.visuals() && !slot.failure.error();
            const bool useNativeTopInset = nativeChild && !webFullscreen_ && macSupportsNativeTopContentInset();
            if (nativeChild && slot.tab) {
                const int targetInset = useNativeTopInset ? int(std::lround(toolbarBackdropBottom())) : 0;
                slot.tab->setNativeTopContentInset(targetInset, settingsStore_.data().refractiveGlassToolbar);
            }
            const int nativeTopInset = (useNativeTopInset && slot.tab) ? slot.tab->nativeTopContentInset() : 0;
            const bool useLiveNativeToolbar = useNativeTopInset && drawChrome && !holdReloadCover &&
                !holdOverviewExitCover && !swipe_.visuals() && !slot.failure.error() &&
                !findBarOpen_ && !findBarHiding_ && pageBannerBounds().h <= 0.5f &&
                !zooming &&
                !tabOverviewOpen_ && !overviewAnimating_ && overviewCardProgress_ <= 0.002f;
#else
            const bool holdOverviewExitCover = false;
            const bool useLiveNativeToolbar = false;
#endif
            const auto& exitFrame = holdOverviewExitCover ? resolveOverviewReturnImage(bar_.selected) : slot.frame;
            const Image& presentedFrame = holdReloadCover && slot.reloadHoldFrame ? slot.reloadHoldFrame :
                                          exitFrame ? exitFrame : slot.frame;
            const float vpScale = slot.viewport.scale > .01f ? slot.viewport.scale : slot.viewportScale;
            bool nativeFrameScaleMismatch = false;
            bool nativeFrameAtScale = false;
#ifdef __APPLE__
            CefCaptureViewport capture;
            if (nativeChild) {
                if (auto surface = slot.frame.nativeSurface()) capture = macCaptureViewport(*surface);
                const float delta = std::abs(capture.scale - vpScale);
                nativeFrameScaleMismatch = capture.scale > .01f && delta > .01f;
                nativeFrameAtScale = delta < .001f;
            }
#endif
            // Both materials need actual document rows during a pinch. Native
            // captures resume on release, sometimes after the last scale update.
            const bool changingScale = zooming || nativeFrameScaleMismatch;
            const bool magnified = vpScale > 1.005f;
            const bool useZoomGlassBacking = !useLiveNativeToolbar && !overlayActive &&
                !holdReloadCover && !holdOverviewExitCover && (changingScale || magnified);
            // The last scroll update can arrive with pinch pickup. Use it to
            // advance the retained rows until the scale actually changes.
            const bool pickupAtSameScale = zooming && nativeFrameAtScale && slot.viewport.height > 0.f &&
                std::abs(toolbarHistory_.scale - slot.frame.height() * vpScale / slot.viewport.height) < .001f;
            const bool settledNativeGlass = useZoomGlassBacking && nativeFrameAtScale && (!zooming || pickupAtSameScale);
            const bool skipTopReadback = scale < .999f || overshoot_.returning || changingScale;
            auto drawZoomGlass = [&] {
                if (keepEdge || !underToolbar || slot.failure.error()) return;
                ToolbarGlassBacking::FrameParams bp;
                bp.slotId = slot.slotId;
                bp.navRevision = slot.navigationRevision;
                bp.zoomPercent = zoomPercent_;
                bp.webR = webR;
                bp.pixelScale = pixelScale;
                bp.shiftY = shiftY;
                bp.overshootScale = scale;
                bp.underToolbar = true;
                bp.pinching = changingScale;
                bp.viewport = slot.viewport;
                toolbarGlassBacking_.updateAndDraw(slot.frame, bp, out);
            };
            if (useLiveNativeToolbar || overlayActive) {
                toolbarGlassBacking_.reset();
                if (useLiveNativeToolbar) {
                    toolbarHistory_ = {};
                    toolbarReflection_.reset();
                }
            } else if (useZoomGlassBacking && !settledNativeGlass) {
                drawZoomGlass();
                // The snapshot starts at the old viewport. Keep the rows just
                // above it in document coordinates until they leave the bar.
                const auto& h = toolbarHistory_;
                if (underToolbar && !keepEdge && !slot.failure.error() && h.strip &&
                    h.slot == slot.slotId && h.navigation == slot.navigationRevision &&
                    h.zoomPercent == zoomPercent_ && h.width == slot.frame.width() &&
                    h.height == slot.frame.height() && h.scale > 0 && slot.viewport.height > 0) {
                    const float pointsPerCss = webR.h * vpScale / slot.viewport.height;
                    const float row = pointsPerCss / h.scale;
                    const float bottom = webR.y + shiftY + (h.displayedOffset / h.scale - slot.viewport.y) * pointsPerCss;
                    const float top = std::max(0.f, bottom - std::min(h.available, h.displayedOffset) * row);
                    const float end = std::min(webR.y, bottom);
                    if (end > top) {
                        auto glass = st;
                        glass.clipRect = {webR.x, top, webR.w, end - top};
                        const float x = webR.x + (h.x - slot.viewport.x) * pointsPerCss;
                        const float height = h.strip.height() * row;
                        out.drawImage(h.strip, {x, bottom - height, h.width * row, height}, glass);
                    }
                }
            } else {
            if (!settledNativeGlass) toolbarGlassBacking_.reset();
            bool drewRows = false;
            auto& history = toolbarHistory_;
            const int depth = int(std::round(webR.y * 2));
            if (!keepEdge && !nativeOvershootActive && underToolbar && depth > 0 && (!zooming || pickupAtSameScale) &&
                slot.frame.height() >= depth && scale == 1 && !slot.failure.error()) {
                const int width = slot.frame.width();
                const int height = slot.frame.height();
                // A single CEF paint can combine several wheel events. Cover
                // a 230-point jump plus enough overlap for motion matching.
                const int toolbarDepth = int(2 * (Metrics::kToolbarHeight - underlap));
                const int ahead = std::min(height, (nativeChild && magnified ? 12 : 6) * toolbarDepth);
                const size_t stride = size_t(width) * 4;
                const float ratio = slot.viewport.height > 0 ? height * vpScale / slot.viewport.height : 2.f;
                const int liveOffset = int(std::round(slot.viewport.y * ratio));
                int offset = liveOffset;
                float headerHeight = slot.viewport.fixedHeaderHeight;
                const bool liveScroll = nativeChild && !holdReloadCover &&
                    (slot.viewport.fixedHeaderHeight > 1.f || !slot.hasDomFixedHeader);
#ifdef __APPLE__
                // The compositor can paint between the request and the live
                // viewport update. Exclude the rows covered at either end of
                // a zoomed pan, even when the viewport also moved sideways.
                if (magnified && settledNativeGlass)
                    headerHeight = std::max(headerHeight, capture.fixedHeaderHeight);
                // Keep decoded rows at the document position that requested
                // them. The viewport may have advanced during JPEG decoding.
                if (liveScroll && std::abs(capture.scale - vpScale) < .001f && std::abs(capture.x - slot.viewport.x) < .5f)
                    offset = int(std::round(capture.y * ratio));
#endif
                // When a wide fixed/sticky header sits at top:0 (e.g. Reddit),
                // capture scrolling document rows right below it at their true
                // document coordinate (offset + fixedH) so they emerge blurred
                // behind the toolbar once they clear the fixed header, just like
                // native Safari's topContentInset pocket.
                const int fixedH = ((!magnified || nativeChild) && headerHeight > 1.f)
                    ? std::clamp(int(std::ceil(headerHeight * ratio)) + 2,
                                 0, std::max(0, height - 48))
                    : 0;
                const int readH = std::min(height, fixedH + ahead);
                const int matchAhead = std::max(0, readH - fixedH);
                const bool scaleChanged = std::abs(history.scale - ratio) > .01f;
                const int dxPx = history.width == width ? int(std::round((slot.viewport.x - history.x) * ratio)) : 0;
                if (history.slot != slot.slotId || history.navigation != slot.navigationRevision ||
                    history.width != width || history.height != height || history.rows.size() != stride * depth ||
                    scaleChanged || std::abs(dxPx) >= width / 2 || history.zoomPercent != zoomPercent_) {
                    history = {slot.slotId, slot.navigationRevision, width, height, offset, 0,
                               slot.viewport.x, ratio, zoomPercent_, fixedH, {}, {}};
                    history.rows.resize(stride * depth);
                    history.previousPaint.resize(stride * readH);
                } else if (history.fixedHeaderPx != fixedH || history.previousPaint.size() != stride * readH) {
                    // An expanding header can cover the cards on the very
                    // paint that scrolls them away. Save the part we saw,
                    // using the old header's bottom in document coordinates.
                    if (history.paintRevision && history.fixedHeaderPx && fixedH && offset > 0) {
                        const int first = history.offset + history.fixedHeaderPx;
                        const int available = int(history.previousPaint.size() / stride) - history.fixedHeaderPx;
                        const int covered = std::min(offset + fixedH - first, available);
                        if (covered > 0)
                            history.retained.store(first, int(std::round(history.x * ratio)), width,
                                history.previousPaint.data() + history.fixedHeaderPx * stride, covered);
                    }
                    history.fixedHeaderPx = fixedH;
                    history.previousPaint.assign(stride * readH, 0);
                    history.paintRevision = 0;
                }
                // Telemetry and recoil can advance between paints. Reuse the
                // exact scanlines but keep processing the live viewport below.
                static thread_local std::vector<uint8_t> toolbarTopRows;
                std::span<const uint8_t> pixels;
                const auto revision = paintRevision(slot.frame);
                const bool samePaint = revision && history.paintRevision == revision;
                int pixelHeight = height;
                const int dirtyMinY = (slot.tab && slot.frame.hasNativeSurface()) ? slot.tab->lastPaintDirtyMinY() : 0;
                const bool topRowsClean = history.paintRevision != 0 &&
                                          history.previousPaint.size() >= size_t(readH) * stride &&
                                          dirtyMinY >= readH && offset == history.offset && dxPx == 0;
                if (slot.frame.hasNativeSurface() || slot.frame.hasNativeBGRAStorage()) {
                    pixelHeight = readH;
                    if (samePaint || topRowsClean)
                        pixels = history.previousPaint;
                    else if (!slot.frame.readTopRowsRGBA(readH, toolbarTopRows))
                        pixels = {};
                    else
                        pixels = toolbarTopRows;
                } else {
                    pixels = slot.frame.pixels();
                }
                if (pixels.size() >= size_t(readH) * stride && matchAhead > 0) {
                const int x = int(std::round(slot.viewport.x * ratio));
                const int previousX = int(std::round(history.x * ratio));
                history.x = slot.viewport.x;
                auto* rows = history.rows.data();
                // CEF reports the scroll position and paints asynchronously.
                // Align overlapping scanlines before advancing the cached strip.
                auto* previous = history.previousPaint.data();
                const uint8_t* prevContent = previous + size_t(fixedH) * stride;
                const uint8_t* currContent = pixels.data() + size_t(fixedH) * stride;
                const bool seeded = history.paintRevision != 0;
                int delta = offset - history.offset;
                const bool changed = seeded && !samePaint && !topRowsClean &&
                    std::memcmp(prevContent, currContent, size_t(matchAhead) * stride) != 0;
                bool matched = false;
                // A fixed sidebar stays in screen coordinates. Exclude unchanged
                // edge columns from motion matching and extend only their top
                // background into the newly exposed rows, never their icons.
                auto fixedEdge = [&](bool right) {
                    int span = width / 4;
                    for (int y = 0; y < matchAhead && span; ++y) {
                        auto agrees = [&](int n) {
                            const size_t at = size_t(y) * stride + (right ? width - n : 0) * 4;
                            return std::memcmp(prevContent + at, currContent + at, n * 4) == 0;
                        };
                        if (agrees(span)) continue;
                        // Prefix/suffix equality is monotonic. Find the same
                        // eight-pixel decrement without rescanning every size.
                        int lo = 0, hi = (span + 7) / 8;
                        while (hi - lo > 1) {
                            const int mid = (lo + hi) / 2;
                            if (agrees(span - mid * 8)) hi = mid;
                            else lo = mid;
                        }
                        span = std::max(0, span - 8 * hi);
                    }
                    // Below a pinned bar, two white margins can match while
                    // a wide card is still hidden behind it. Only mask a rail
                    // with stationary detail beyond the header's shadow.
                    if (fixedH && span && matchAhead > 16) {
                        const auto* edge = currContent + 16 * stride + (right ? width - span : 0) * 4;
                        for (int y = 17; y < matchAhead; ++y)
                            if (std::memcmp(edge, edge + size_t(y - 16) * stride, span * 4))
                                return span;
                        return 0;
                    }
                    return span;
                };
                if (changed && offset > 0) {
                    history.fixedLeft = fixedEdge(false);
                    history.fixedRight = fixedEdge(true);
                }
                const int left = history.fixedLeft, right = history.fixedRight;
                // The native view scrolls at display cadence. Keep the capture's
                // origin stable so the next paint still matches the right rows.
                if (!seeded) {
                    // Returning from zoom or resizing the fixed-header read window:
                    // sync to the live scroll offset without discarding valid retained rows.
                    history.offset = offset;
                    delta = 0;
                } else if (liveScroll && samePaint) {
                    delta = 0;
                } else if (offset <= 0 && history.offset > 0 && samePaint && !dxPx) {
                    // Scroll telemetry can reach zero before the first row is
                    // on screen. Keep the known header for this paint instead
                    // of sampling the still-scrolled content as document row 0.
                    delta = 0;
                } else if (offset <= 0) {
                    // A repaint or navigation at the top can resemble a scroll.
                    // Seed the next comparison with this frame, without keeping
                    // any pixels from above the document origin.
                    if (history.offset != 0) history.retained = {};
                    history.available = 0;
                    history.fixedLeft = history.fixedRight = 0;
                    history.offset = offset;
                    delta = 0;
                } else if (!changed) {
                    // Advance over a solid stretch even if the paint repeats.
                    // Stationary JPEG edges below the pinned bar can make a
                    // blank stretch look textured. Wait only until the next
                    // native snapshot confirms the identical content.
                    if (!nativeChild || !fixedH || samePaint) {
                        const auto* center = prevContent + left * 4;
                        for (int y = 1; delta && y < matchAhead; ++y)
                            if (std::memcmp(center, center + size_t(y) * stride, (width - left - right) * 4) != 0)
                                delta = 0;
                    }
                } else if (std::abs(delta) <= matchAhead && !dxPx) {
                    if (auto dy = paintedScrollDelta(prevContent, currContent, width, matchAhead, left, right,
                                                     history.offset, delta, liveScroll)) {
                        delta = *dy;
                        matched = true;
                    }
                }
                // Store only pixels that were actually painted. A jump can
                // cross more than the overlap, leaving a gap in the index.
                const bool pinned = delta && changed && !matched && !dxPx &&
                    hasStationaryHeader(prevContent, currContent, width, std::min(matchAhead, depth * 2), left, right);
                const bool stale = std::abs(delta) > matchAhead &&
                    !history.retained.agrees(offset + fixedH, x, width, currContent, matchAhead, left, right);
                if (pinned || stale) {
                    history.retained = {};
                } else if (delta > 0) {
                    history.retained.store(history.offset + fixedH, previousX, width,
                                           prevContent, std::min(delta, matchAhead));
                }
                // Do not consume a position reported ahead of its CEF paint.
                history.offset += delta;
                if (fixedH > 0 && !pinned && !stale && delta < 0) {
                    // Capture rows emerging from beneath a fixed header on upward scroll
                    // so subsequent downward scrolls stay continuous.
                    history.retained.store(history.offset + fixedH, x, width,
                                           currContent, std::min(-delta, matchAhead));
                }
                // While a JPEG is in flight, scroll through the retained rows.
                // If the viewport passes the bottom of the captured header,
                // index just the newly crossed part of the last visible paint.
                int display = history.offset;
                if (liveScroll && !dxPx && liveOffset >= 0 && liveOffset <= history.offset + readH) {
                    const int first = history.offset + fixedH;
                    const int start = std::max(first, history.displayedOffset);
                    if (liveOffset > start)
                        history.retained.store(start, x, width, currContent + size_t(start - first) * stride,
                                               liveOffset - start);
                    display = liveOffset;
                }
                const bool refresh = display != history.displayedOffset || delta || dxPx || !history.strip || !seeded;
                history.displayedOffset = display;
                if (refresh)
                    history.available = history.retained.restore(display, x, width, depth, rows,
                                                                 fixedH > 0 ? currContent : pixels.data(), left, right);
                const int count = history.available;
                const int visibleRows = (fixedH > 0 || magnified)
                    ? std::clamp(count, 0, std::min(depth, display))
                    : std::clamp(display, 0, depth);
                if (visibleRows && (refresh || (count < visibleRows && changed))) {
                    if (count < visibleRows)
                        extendToolbarEdge(rows, width, depth, count, pixels.data(), left, right, slot.pageBackground,
                                          settingsStore_.data().refractiveGlassToolbar);
                    auto data = std::span<const uint8_t>(rows, depth * stride);
                    bool updatedStrip = false;
#ifdef __APPLE__
                    if (!history.stripPool) history.stripPool = std::make_shared<MacRGBAStripPool>();
                    if (auto surf = history.stripPool->upload(width, depth, rows, stride)) {
                        updatedStrip = history.strip.updateNativeSurface(width, depth, std::move(surf));
                    }
#endif
                    if (!updatedStrip && !history.strip.update(data, PixelFormat::PremultipliedRGBA8))
                        history.strip = Image::fromPixels(width, depth, data, PixelFormat::PremultipliedRGBA8);
                    if (!fixedH && !settingsStore_.data().refractiveGlassToolbar)
                        toolbarReflection_.stripChanged();
                }
                if (changed || !seeded || (fixedH && !samePaint && !topRowsClean)) {
                    if (pixels.data() == toolbarTopRows.data() && toolbarTopRows.size() == size_t(readH) * stride)
                        history.previousPaint.swap(toolbarTopRows);
                    else
                        std::memcpy(previous, pixels.data(), size_t(readH) * stride);
                }
                history.paintRevision = revision;
                preReadTopPixels = pixels;
                const float rawSeam = webR.y + shiftY;
                const float seam = nativeChild ? std::min(webR.y, rawSeam) : rawSeam;
                const float uncovered = seam - visibleRows * .5f;
                if (!videoColor && !magnified && !canvasVeil && uncovered > 0.f && (fixedH > 0 || count >= display)) {
                    const auto* origin = (fixedH == 0 && visibleRows) ? rows + (depth - visibleRows) * stride : pixels.data();
                    const int originRows = (fixedH == 0 && visibleRows) ? visibleRows : pixelHeight;
                    chromeColor = documentTopColors(origin, width, originRows, pageBg, 0.f, history.headerColors);
                    hasDocumentChromeColor = true;
                    auto edge = st;
                    edge.clipRect = {webR.x, 0.f, webR.w, uncovered};
                    out.drawImage(history.headerColors, {webR.x, 0.f, frameWidth, uncovered}, edge);
                }
                if (visibleRows && shiftY <= 0 && seam > 0 &&
                    (!settledNativeGlass || visibleRows >= std::min(depth, display))) {
                    auto glass = st;
                    const float visible = std::min(seam, visibleRows * .5f);
                    glass.clipRect = {webR.x, seam - visible, webR.w, visible};
                    out.drawImage(history.strip, {webR.x, shiftY, frameWidth, webR.y}, glass);
                    drewRows = true;
                }
                }
            } else if (keepEdge) {
                if (history.slot == slot.slotId && history.navigation == slot.navigationRevision &&
                    history.width > 0) {
                    const int visibleRows = history.fixedHeaderPx > 0
                        ? std::clamp(history.available, 0, std::min(depth, history.displayedOffset))
                        : std::clamp(history.displayedOffset, 0, depth);
                    const float rawSeam = webR.y;
                    const float seam = nativeChild ? std::min(webR.y, rawSeam) : rawSeam;
                    const float uncovered = seam - visibleRows * .5f;
                    if (!videoColor && uncovered > 0.f && history.headerColors) {
                        auto edge = st;
                        edge.clipRect = {webR.x, 0.f, webR.w, uncovered};
                        out.drawImage(history.headerColors, {webR.x, 0.f, frameWidth, uncovered}, edge);
                    }
                    if (visibleRows > 0 && seam > 0.f && history.strip) {
                        auto glass = st;
                        const float visible = std::min(seam, visibleRows * .5f);
                        glass.clipRect = {webR.x, seam - visible, webR.w, visible};
                        out.drawImage(history.strip, {webR.x, 0.f, frameWidth, webR.y}, glass);
                    }
                }
            } else if (history.width && !keepEdge && !nativeOvershootActive) {
                history = {};
            }
            if (settledNativeGlass && !drewRows) drawZoomGlass();
            }
            if (slot.readerMode) {
                chromeColor = pageBg;
            } else if (keepEdge) {
                chromeColor = edgeColor.displayed;
            } else if (!webFullscreen_) {
                if (slot.hasDomFixedHeader && !videoColor) {
                    const float a = std::clamp(slot.domFixedHeaderColor.w, 0.f, 1.f);
                    chromeColor = Vec4::rgba(
                        slot.domFixedHeaderColor.x * a + pageBg.x * (1.f - a),
                        slot.domFixedHeaderColor.y * a + pageBg.y * (1.f - a),
                        slot.domFixedHeaderColor.z * a + pageBg.z * (1.f - a),
                        1.f);
                } else if (canvasVeil && !videoColor) {
                    chromeColor = pageBg;
                } else if (useLiveNativeToolbar && !videoColor) {
                    if (slot.hasDomEdgeColor && !overlayActive) {
                        chromeColor = slot.domEdgeColor;
                    } else {
                        chromeColor = webTopEdgeColor(presentedFrame, pageBg, 0.f, holdReloadCover ? 0 : slotDirtyMinY,
                                                      slotTopEdgeKey(this, slot.slotId, slot.navigationRevision),
                                                      skipTopReadback, preReadTopPixels);
                    }
                } else if (!hasDocumentChromeColor) {
                    chromeColor = webTopEdgeColor(presentedFrame, pageBg, 0.f, holdReloadCover ? 0 : slotDirtyMinY,
                                                  slotTopEdgeKey(this, slot.slotId, slot.navigationRevision),
                                                  skipTopReadback, preReadTopPixels);
                }
                const safarium::OverlayChromeKeeper::Color fallbackBg = slot.pageBackground.w > 0.f
                    ? safarium::OverlayChromeKeeper::Color{slot.pageBackground.x, slot.pageBackground.y,
                                                           slot.pageBackground.z, slot.pageBackground.w}
                    : safarium::OverlayChromeKeeper::Color{0.f, 0.f, 0.f, 0.f};
                const auto resolved = slot.overlayChrome.resolve(
                    {chromeColor.x, chromeColor.y, chromeColor.z, chromeColor.w},
                    slot.navigationRevision, slot.viewport.y, overlayActive || changingScale || magnified,
                    notificationTime(), fallbackBg);
                chromeColor = Vec4::rgba(resolved.r, resolved.g, resolved.b, resolved.a);
            }
            if (drawChrome) {
                // Offscreen rendering uses this same fill in the exposed
                // rubber-band gap. Keep it synchronized with the page paint.
                // Native pages have a separate gap and async toolbar captures.
                const auto pageFill = chromeColor;
                if (slot.readerMode || useLiveNativeToolbar || prefersReducedMotion()) toolbarReflection_.reset();
                else if (!keepEdge) {
                    auto& reflection = toolbarReflection_;
                    reflection.beginDocument(slotTopEdgeKey(this, slot.slotId, slot.navigationRevision));
                    const auto& history = toolbarHistory_;
                    // Under pinned navigation the strip is already aligned
                    // with the document. Ease the tint, but don't trail the
                    // moving cards with a second, delayed copy.
                    const bool full = !nativeOvershootActive && !history.fixedHeaderPx && !overlayActive && !useZoomGlassBacking &&
                        !settingsStore_.data().refractiveGlassToolbar && history.strip &&
                        history.available >= history.strip.height() &&
                        history.displayedOffset >= history.strip.height() && scale == 1.f && !zooming;
                    reflection.update(time_, chromeColor, full ? history.strip : Image{},
                                      {webR.x, 0, webR.w, webR.y}, out, fixedToolbarAppearance(slot));
                }
                edgeColor.displayed = nativeChild ? chromeColor : pageFill;
                topColor = chromeColor;
                out.backdropRects[chromeIndex].fillColor = edgeColor.displayed;
                if (slot.hasFullWidthOpaqueStickyHeader && !slot.isLoading && !holdReloadCover) {
                    slot.stickyHeaderSettled = true;
                }
            }
            // During a bottom bounce the off-screen frame supplies the pixels
            // behind compact refractive glass. Native children own their inset.
            const bool glassBounce = !nativeChild && underToolbar && underlap > 0.f && shiftY < 0.f;
            const float clipTop = glassBounce ? 0.f : webR.y;
            const Rect frameClip{webR.x, clipTop, webR.w, webR.bottom() - clipTop};
            st.clipRect = {frameClip.x, frameClip.y, frameClip.w, frameClip.h};
            bool punchedNative = false;
#ifdef __APPLE__
            if (nativeChild) {
                const float insetF = float(nativeTopInset);
                const float nativeTopY = webR.y - insetF;
                const float nativeLayoutW = slot.lastResizeW > 0 ? float(slot.lastResizeW) : webR.w;
                const float nativeLayoutH = (slot.lastResizeH > 0 ? float(slot.lastResizeH) : webR.h) + insetF;
                const Rect nativeDest{
                    webR.x + (overshootAnchor_.x - webR.x) * (1.f - scale),
                    nativeTopY + shiftY + (overshootAnchor_.y - nativeTopY) * (1.f - scale),
                    nativeLayoutW * scale,
                    nativeLayoutH * scale
                };
                Rect nativeClip = useLiveNativeToolbar
                    ? Rect{webR.x, 0.f, webR.w, webR.bottom()}
                    : frameClip;
                const bool clipShiftPunchout = insetF > 0.5f && (!useLiveNativeToolbar || shiftY > 0.25f || scale < 0.999f);
                if (clipShiftPunchout) {
                    // Keep the native underlay anchored at frameClip (y = webR.y) with opaque pageBg
                    // so CoreAnimation vs Metal frame lag during pull-to-refresh or pinch overshoot
                    // can never expose a transparent seam at the moving content edge.
                    nativeClip = frameClip;
                }
                if (holdReloadCover || holdOverviewExitCover) {
                    // Keep the native CEF child sized and alive behind Metal while
                    // Metal covers the white reload/overview-exit flash with the last good frame.
                    const Rect layout{nativeDest.x, nativeDest.y, nativeLayoutW, nativeLayoutH};
                    slot.tab->syncNativeChildView(tabWindowHandle_, nativeClip, layout,
                                                  nativeClip.w > .5f && nativeClip.h > .5f, pageBg, scale);
                } else {
                    punchedNative = presentNativePage(*slot.tab, nativeClip, nativeDest,
                                                      nativeLayoutW, nativeLayoutH, scale, pageBg,
                                                      useLiveNativeToolbar && !clipShiftPunchout);
                    if (punchedNative && clipShiftPunchout) {
                        const float contentLeft = std::max(frameClip.x, nativeDest.x);
                        const float contentRight = std::min(frameClip.right(), nativeDest.right());
                        const float contentTop = std::max(frameClip.y, nativeDest.y + insetF * scale);
                        const float contentBottom = std::min(frameClip.bottom(), nativeDest.bottom());
                        out.underlayPunchoutRect = {contentLeft, contentTop,
                                                    std::max(0.f, contentRight - contentLeft),
                                                    std::max(0.f, contentBottom - contentTop)};
                    }
                    if (punchedNative && useLiveNativeToolbar) {
                        nativeLiveToolbarActive_ = true;
                        nativeLiveToolbarOverlay_ = overlayActive;
                        nativeLiveToolbarBounds_ = {webR.x, 0.f, webR.w, webR.y};
                        configureLiveToolbarBackdropRects(chromeColor, pageBg);
                    }
                }
            }
            // A fixed header can settle without repainting the document layer.
            // Sample after restoring the child, even when the page goes idle.
            if (recapture) slot.tab->requestBackgroundSnapshot();
#endif
            if (!punchedNative || !nativeOvershootActive) {
                out.drawImage(presentedFrame, frameDest, st);
            }
            drawRefreshGap(shiftY, nativeChild ? pageBg : chromeColor);
            if (dust_.active()) dust_.draw(ctx,out,webR,time_);
            return;
        }
    }

    // Clean native page backdrop while CEF paints its first frame
    Vec4 pageBg = ctx.darkMode ? Vec4::hex(0x161618) : Vec4::hex(0xFFFFFF);
    out.backdropRects.push_back(makeRectCmd(ctx, {webR.x, 0.f, webR.w, vpH_}, 0.0f, pageBg));
#ifdef __APPLE__
    if (bar_.selected >= 0 && bar_.selected < (int)webTabs_.size()) {
        auto& slot = webTabs_[bar_.selected];
        if (slot.tab && slot.tab->hasNativeChildView() && tabWindowHandle_ != 0 && !slot.failure.error()) {
            const bool blocked = bar_.menuOpen() || bar_.downloads.isOpen() || sidebarMenu_.isOpen() ||
                favoritesMenu_.isOpen() || historyMenu_.isOpen() || startMenu_.isOpen() ||
                webContextMenu_.isOpen() || shareMenu_.isOpen() || privacyPopoverOpen_ ||
                websiteSettingsOpen_ || editPopoverOpen_ || activeExtensionPopoverIdx_ >= 0 ||
                notifyPanel_.isOpen() || describeSheet_.isOpen() || describedEditorSheet_.isOpen() ||
                extensionManagementAlert_.isOpen() || customizeSheet_.isOpen() || settingsSheetOpen_ ||
                privacySheetOpen_ || tabOverviewOpen_ || bar_.editing();
            if (!blocked && webR.contains(mouse_)) out.cursorShape = slot.cursorShape;
            if (slot.readerMode || slot.pageBackground.w > 0.f) {
                pageBg = slot.readerMode ? readerSurround() : slot.pageBackground;
                out.backdropRects.back().fillColor = pageBg;
            }
            const bool useNativeTopInset = !webFullscreen_ && macSupportsNativeTopContentInset();
            const int targetInset = useNativeTopInset ? int(std::lround(toolbarBackdropBottom())) : 0;
            slot.tab->setNativeTopContentInset(targetInset, settingsStore_.data().refractiveGlassToolbar);
            const int nativeTopInset = useNativeTopInset ? slot.tab->nativeTopContentInset() : 0;
            const float insetF = float(nativeTopInset);
            const float pixelScale = slot.lastResizeScale > 0 ? slot.lastResizeScale : webDeviceScale();
            const float scale = webFullscreen_ ? 1.f : std::min(1.f, overshoot_.value);
            const float rawShiftY = webFullscreen_ ? 0.f : pullRefresh_.overscrollOffset() + elastic_.overscrollY();
            const float shiftY = pixelScale > 0.f ? (std::round(rawShiftY * pixelScale) / pixelScale) : rawShiftY;
            const bool overlayActive = !webFullscreen_ &&
                (slot.readerMode || slot.viewport.viewportOverlay || slot.domFixedOverlay);
            Vec4 initChromeColor = pageBg;
            if (slot.readerMode) {
                topColor = pageBg;
                toolbarReflection_.reset();
            } else if (!webFullscreen_) {
                if (const auto videoColor = videoToolbarColor(slot)) {
                    initChromeColor = *videoColor;
                } else if (slot.hasDomFixedHeader) {
                    const float a = std::clamp(slot.domFixedHeaderColor.w, 0.f, 1.f);
                    initChromeColor = Vec4::rgba(
                        slot.domFixedHeaderColor.x * a + pageBg.x * (1.f - a),
                        slot.domFixedHeaderColor.y * a + pageBg.y * (1.f - a),
                        slot.domFixedHeaderColor.z * a + pageBg.z * (1.f - a),
                        1.f);
                } else if (!overlayActive && usesToolbarCanvas(slot)) {
                    initChromeColor = pageBg;
                } else if (slot.hasDomEdgeColor) {
                    initChromeColor = slot.domEdgeColor;
                }
                const safarium::OverlayChromeKeeper::Color fallbackBg = slot.pageBackground.w > 0.f
                    ? safarium::OverlayChromeKeeper::Color{slot.pageBackground.x, slot.pageBackground.y,
                                                           slot.pageBackground.z, slot.pageBackground.w}
                    : safarium::OverlayChromeKeeper::Color{0.f, 0.f, 0.f, 0.f};
                const auto resolved = slot.overlayChrome.resolve(
                    {initChromeColor.x, initChromeColor.y, initChromeColor.z, initChromeColor.w},
                    slot.navigationRevision, slot.viewport.y, overlayActive || pinch_.active() ||
                    slot.pinchMetricsPending || slot.viewport.pinching || slot.viewportScale > 1.005f,
                    notificationTime(), fallbackBg);
                initChromeColor = Vec4::rgba(resolved.r, resolved.g, resolved.b, resolved.a);
                topColor = initChromeColor;
                // A warm native tab is visible before its first new capture.
                // Keep its backing color and controls on the same document.
                toolbarReflection_.beginDocument(slotTopEdgeKey(this, slot.slotId, slot.navigationRevision));
            }
            const bool returning = slot.reloadHold && slot.reloadHoldFrame;
            const bool holdCover = (returning || overviewExitCoverFrames_ > 0) && !webFullscreen_ && !swipe_.visuals();
            const bool useLiveNativeToolbar = useNativeTopInset && webR.y > 1.f && !holdCover &&
                !swipe_.visuals() && !tabOverviewOpen_ && !overviewAnimating_ && overviewCardProgress_ <= 0.002f;
            const Rect frameClip = useNativeTopInset ? Rect{webR.x, 0.f, webR.w, webR.bottom()} : webR;
            const float nativeTopY = webR.y - insetF;
            const float nativeLayoutH = webR.h + insetF;
            const Rect frameDest{webR.x + (overshootAnchor_.x - webR.x) * (1.f - scale),
                                 nativeTopY + shiftY + (overshootAnchor_.y - nativeTopY) * (1.f - scale),
                                 webR.w * scale, nativeLayoutH * scale};
            if (holdCover) {
                const Rect layout{frameDest.x, frameDest.y, webR.w, nativeLayoutH};
                slot.tab->syncNativeChildView(tabWindowHandle_, frameClip, layout,
                                              frameClip.w > .5f && frameClip.h > .5f, pageBg, scale);
                const auto& cover = returning ? slot.reloadHoldFrame : resolveOverviewReturnImage(bar_.selected);
                const auto& thumb = cover ? cover : tabThumbnailImage(bar_.selected);
                if (thumb) {
                    if (returning) topColor = webTopEdgeColor(thumb, pageBg);
                    ImageStyle st;
                    st.layer = ImageLayer::Backdrop;
                    st.scale = ImageScale::Stretch;
                    st.opacity = 1.0f;
                    st.clipRect = {webR.x, webR.y, webR.w, webR.h};
                    // The live frame can disappear during a reload. Keep its
                    // replacement attached to the same moving page edge.
                    out.drawImage(thumb, {webR.x, webR.y + shiftY, webR.w, webR.h}, st);
                }
            } else {
                const bool punched = presentNativePage(*slot.tab, frameClip, frameDest,
                                                       webR.w, nativeLayoutH, scale, pageBg,
                                                       useLiveNativeToolbar);
                if (punched && useLiveNativeToolbar) {
                    nativeLiveToolbarActive_ = true;
                    nativeLiveToolbarOverlay_ = overlayActive;
                    nativeLiveToolbarBounds_ = {webR.x, 0.f, webR.w, webR.y};
                    configureLiveToolbarBackdropRects(initChromeColor, pageBg);
                }
            }
            if (topColor && webR.y > 1.f && !nativeLiveToolbarActive_)
                out.backdropRects.push_back(makeRectCmd(ctx, {webR.x, 0.f, webR.w, webR.y}, 0.f, *topColor));
            drawRefreshGap(shiftY, pageBg);
            return;
        }
    }
#endif
    drawRefreshGap(pullRefresh_.overscrollOffset() + elastic_.overscrollY(), pageBg);
}

// Measure visible labels only. Keep UTF-8 boundaries intact when wrapping or
// eliding domains and imported page titles.
static std::string fitSidebarText(Renderer& renderer, const std::string& text, float width,
                                  float size, FontWeight weight, bool elide = true) {
    if (renderer.measureTextWidth(text, size, weight) <= width) return text;
    const float room = width - (elide ? renderer.measureTextWidth("…", size, weight) : 0.f);
    size_t lo = 0, hi = text.size();
    while (lo + 1 < hi) {
        size_t mid = (lo + hi) / 2;
        while (mid < hi && (text[mid] & 0xc0) == 0x80) ++mid;
        if (mid == hi) {
            --mid;
            while (mid > lo && (text[mid] & 0xc0) == 0x80) --mid;
            if (mid == lo) break;
        }
        if (renderer.measureTextWidth(text.substr(0, mid), size, weight) <= room) lo = mid;
        else hi = mid;
    }
    return text.substr(0, lo) + (elide ? "…" : "");
}

static void drawSidebarLines(const ElementContext& ctx, Renderer& renderer, const SidebarCustomContext& sc,
                             const std::string& text, float x, float y, float width, float size,
                             FontWeight weight, Vec4 ink, Vec4 clip) {
    const auto first = fitSidebarText(renderer, text, width, size, weight, false);
    if (first == text) {
        putTextCmd(ctx,sc.drawList,text,x,y,size,weight,ink,0,sc.tier,clip);
        return;
    }
    size_t end = first.size();
    const auto space = text.rfind(' ', end);
    if (space != std::string::npos && space > 0) {
        end = space;
        putTextCmd(ctx,sc.drawList,text.substr(0,end),x,y,size,weight,ink,0,sc.tier,clip);
        const auto next = text.find_first_not_of(' ',end);
        if (next != std::string::npos)
            putTextCmd(ctx,sc.drawList,fitSidebarText(renderer,text.substr(next),width,size,weight),
                       x,y+13.5f,size,weight,ink,0,sc.tier,clip);
        return;
    }
    // Single unbroken token (e.g. a long domain): ellipsize cleanly instead of splitting mid-word.
    putTextCmd(ctx,sc.drawList,fitSidebarText(renderer,text,width,size,weight),x,y,size,weight,ink,0,sc.tier,clip);
}

void SafariumApp::buildSidebarModel(const ElementContext& ctx, Renderer& renderer) {
    sidebarItems_.clear();
    sidebarCloseBtnRects_.clear();
    sidebarAudioBtnRects_.clear();
    sidebarTopicCards_.clear();
    sidebarSelectedIdx_ = -1;
    bookmarkSearchRect_ = {};
    bookmarkTopics_.frame = bookmarkRecent_.frame = {};

    const bool dark = ctx.darkMode;
    ThemeColors tc = makeThemeColors(dark);
    Vec4 primaryInk   = dark ? Vec4::rgba(1, 1, 1, 0.92f) : Vec4::rgba(0, 0, 0, 1.0f);
    Vec4 secondaryInk = dark ? Vec4::rgba(1, 1, 1, 0.52f) : Vec4::rgba(0.44f, 0.44f, 0.46f, 0.92f);
    Vec4 accentBlue   = dark ? Vec4::rgba(0.04f, 0.518f, 1.0f, 1.0f) : Vec4::rgba(0.0f, 0.478f, 1.0f, 1.0f);
    Vec4 selPill      = dark ? Vec4::rgba(1, 1, 1, 0.13f) : Vec4::rgba(0, 0, 0, 0.085f);
    Vec4 hoverPill    = dark ? Vec4::rgba(1, 1, 1, 0.07f) : Vec4::rgba(0, 0, 0, 0.05f);

    // 1:1 SafariSidebarView.swift: centered 22pt SF Symbol slot intersected with sidebar viewport clip.
    auto makeSymbolLeading = [&ctx](const std::string& sfName, float ptSize, FontWeight weight, Vec4 color) -> SidebarRenderFn {
        return [&ctx, sfName, ptSize, weight, color](const SidebarCustomContext& sc) {
            Vec4 wideClip = sidebarClip({sc.rect.x - 6.0f, sc.rect.y, sc.rect.w + 12.0f, sc.rect.h}, sc.clip);
            if (wideClip.z <= 0.f || wideClip.w <= 0.f) return;
            putTextCmd(ctx, sc.drawList, sfName, sc.rect.center().x, sc.rect.center().y,
                       ptSize, weight, color, 1, sc.tier, wideClip);
        };
    };

    auto makeDomainLeading = [this, &ctx, &renderer](const std::string& domain, const std::string& mono, uint32_t brand, float iconSz) -> SidebarRenderFn {
        return [this, &ctx, &renderer, domain, mono, brand, iconSz](const SidebarCustomContext& sc) {
            Rect ir = {sc.rect.center().x - iconSz * 0.5f, sc.rect.center().y - iconSz * 0.5f, iconSz, iconSz};
            drawDomainIcon(ctx, sc.drawList, renderer, domain, mono, brand, ir, 4.0f, sc.tier, sc.clip);
        };
    };

    sidebarBackBtnRect_ = {};
    sidebarMoreBtnRect_ = {};
    auto makeBackHeader = [&](const std::string& id, const std::string& title, bool showMore, std::function<void()>) {
        SidebarItem back;
        back.id = id;
        back.label = fitSidebarText(renderer, title, showMore ? 132.f : 166.f, 15.0f, FontWeight::Bold);
        back.selectable = false; // Individual < and ... buttons handle their own hit-testing!
        back.style.height = 34.0f;
        back.style.padLeft = 2.0f;
        back.style.padRight = 2.0f;
        constexpr float diameter = 26.0f;
        back.style.iconSize = diameter;
        back.style.iconGap = 10.0f;
        back.style.fontWeight = FontWeight::Bold;
        back.style.fontSize = 15.0f;
        back.style.labelColor = dark ? primaryInk : Vec4::hex(0x2e2e30);
        back.style.hoverFillColor = Vec4{};
        auto headerButton = [&](bool more) -> SidebarRenderFn {
            return [this, &ctx, more, dark](const SidebarCustomContext& sc) {
                const float radius = diameter * 0.5f;
                Rect& button = more ? sidebarMoreBtnRect_ : sidebarBackBtnRect_;
                button = {more ? sc.rect.right() - diameter : sc.rect.x, sc.rect.center().y - radius, diameter, diameter};
                const bool hovered = button.contains(mouse_);
                const bool pressed = sidebarHeaderPress_ == (more ? 2 : 1) || (more && sidebarMenu_.isOpen());
                // Flat soft-gray circular buttons matching Safari's Bookmarks sidebar header (#d6d6d6 on #e8e8e9).
                const Vec4 circleFill = dark
                    ? Vec4::rgba(1.f, 1.f, 1.f, pressed ? 0.22f : hovered ? 0.16f : 0.11f)
                    : Vec4::rgba(0.f, 0.f, 0.f, pressed ? 0.16f : hovered ? 0.12f : 0.085f);
                const Vec4 glyphInk = dark ? Vec4::rgba(1.f, 1.f, 1.f, 0.88f) : Vec4::hex(0x353537);
                sc.drawList.uiOverlayRects.push_back(makeRectCmd(ctx, button, radius, circleFill, {}, 0, {}, 0, 0, sc.clip));
                putTextCmd(ctx, sc.drawList, more ? "sf:ellipsis" : "sf:chevron.backward",
                           button.center().x - (more ? 0.0f : 0.5f), button.center().y,
                           more ? 13.0f : 12.0f, more ? FontWeight::Medium : FontWeight::Semibold,
                           glyphInk, 1, sc.tier, sc.clip);
            };
        };
        back.customLeading = headerButton(false);
        if (showMore) back.customTrailing = headerButton(true);
        sidebarItems_.push_back(std::move(back));
    };

    if (sidebarMode_ == SidebarMode::Tabs) {
        // 1. Selected `N Tabs` row (SafariSidebarView.swift: y=52..84, 32pt tall, radius 10, iconX=19, labelX=49)
        SidebarItem hdr;
        hdr.id = "tabs_header";
        hdr.label = std::to_string(bar_.tabs.size()) + (bar_.tabs.size() == 1 ? " Tab" : " Tabs");
        hdr.customLeading = makeSymbolLeading("sf:laptopcomputer", 16.0f, FontWeight::Medium, accentBlue);
        hdr.style.height = Metrics::kSidebarRowH;
        hdr.style.cornerRadius = 10.0f;
        hdr.style.padLeft = 9.0f;
        hdr.style.iconSize = 22.0f;
        hdr.style.iconGap = 8.0f;
        hdr.style.fontSize = 13.5f;
        hdr.style.fontWeight = FontWeight::Semibold;
        hdr.style.selectedFontWeight = FontWeight::Semibold;
        hdr.style.labelColor = primaryInk;
        hdr.style.selectedLabelColor = primaryInk;
        hdr.style.selectedFillColor = selPill;
        sidebarSelectedIdx_ = (int)sidebarItems_.size();
        sidebarItems_.push_back(std::move(hdr));

        // 2. Indented live tab rows (SafariSidebarView.swift: clear at rest, subtle hover, 18x18 favicon at x=41, label at x=65, hover xmark)
        for (int i = 0; i < (int)bar_.tabs.size(); ++i) {
            SidebarItem it;
            it.id = "tab:" + std::to_string(i);
            const auto& tab = bar_.tabs[i];
            it.indentLevel = 1;
            it.style.height = Metrics::kSidebarRowH;
            it.style.cornerRadius = 8.0f;
            it.style.indentWidth = 22.0f;
            it.style.padLeft = 9.0f;
            it.style.iconSize = 18.0f;
            it.style.iconGap = 6.0f;
            it.style.fontSize = 13.5f;
            it.style.fontWeight = FontWeight::Regular;
            it.style.labelColor = primaryInk;
            it.style.hoverFillColor = hoverPill;
            if (auto icon = tabFavicon(i)) {
                it.customLeading = [icon, dark](const SidebarCustomContext& sc) {
                    icon.draw(sc.drawList, {sc.rect.center().x - 9.f, sc.rect.center().y - 9.f, 18.f, 18.f},
                              dark, sc.tier, sc.clip);
                };
            } else
                it.customLeading = makeSymbolLeading("sf:globe", 15.f, FontWeight::Regular, secondaryInk);
            {
                const bool tabMuted = isTabMuted(i);
                const bool tabAudible = isTabAudioPlaying(i);
                const float audioInset = tabMuted || tabAudible ? 38.f : 0.f;
                it.style.padRight = 4.f + audioInset;
                // The sidebar's 13.5 pt label is wider than the 13 pt toolbar label.
                it.label = renderer.fitText(tab.title.empty() ? extractDomain(tab.address) : tab.title,
                                            123.f - audioInset, *it.style.fontSize, *it.style.fontWeight);
                it.customTrailing = [this, &ctx, i, secondaryInk, accentBlue, tabMuted, tabAudible](const SidebarCustomContext& sc) {
                    Rect cr = {sc.rect.right() - 22.0f, sc.rect.center().y - 9.0f, 18.0f, 18.0f};
                    sidebarCloseBtnRects_.push_back({i, cr});
                    if (sc.hovered) {
                        putTextCmd(ctx, sc.drawList, "sf:xmark", cr.center().x, cr.center().y,
                                   10.0f, FontWeight::Medium, secondaryInk, 1, sc.tier, sc.clip);
                    }
                    if (tabMuted || tabAudible) {
                        const float ax = sc.hovered ? (cr.x - 20.0f) : (sc.rect.right() - 22.0f);
                        Rect ar = {ax, sc.rect.center().y - 9.0f, 18.0f, 18.0f};
                        sidebarAudioBtnRects_.push_back({i, ar});
                        putTextCmd(ctx, sc.drawList, tabMuted ? "sf:speaker.slash.fill" : "sf:speaker.wave.2.fill",
                                   ar.center().x, ar.center().y, 11.5f, FontWeight::Medium, accentBlue, 1, sc.tier, sc.clip);
                    }
                };
            }
            it.onSelect = [this, i]() {
                selectTab(i);
                setTabOverviewOpen(false);
            };
            sidebarItems_.push_back(std::move(it));
        }

        // 3. `Saved` section (13pt top gap, 12pt semibold secondary at x=17)
        SidebarItem savedHdr = SidebarItem::sectionHeader("Saved");
        savedHdr.style.height = 30.0f;
        savedHdr.style.padLeft = 7.0f;
        savedHdr.style.fontSize = 12.0f;
        savedHdr.style.fontWeight = FontWeight::Semibold;
        savedHdr.style.labelColor = secondaryInk;
        sidebarItems_.push_back(std::move(savedHdr));

        SidebarItem bm;
        bm.id = "saved:bookmarks";
        bm.label = "Bookmarks";
        bm.customLeading = makeSymbolLeading("sf:book", 16.5f, FontWeight::Regular, accentBlue);
        bm.style.height = Metrics::kSidebarRowH;
        bm.style.cornerRadius = 10.0f;
        bm.style.padLeft = 9.0f;
        bm.style.iconSize = 22.0f;
        bm.style.iconGap = 8.0f;
        bm.style.fontSize = 13.5f;
        bm.style.labelColor = primaryInk;
        bm.style.hoverFillColor = hoverPill;
        bm.onSelect = [this]() { sidebarMode_ = SidebarMode::Bookmarks; };
        sidebarItems_.push_back(std::move(bm));

        SidebarItem rl;
        rl.id = "saved:reading_list";
        rl.label = "Reading List";
        rl.customLeading = makeSymbolLeading("sf:eyeglasses", 16.5f, FontWeight::Regular, accentBlue);
        rl.style.height = Metrics::kSidebarRowH;
        rl.style.cornerRadius = 10.0f;
        rl.style.padLeft = 9.0f;
        rl.style.iconSize = 22.0f;
        rl.style.iconGap = 8.0f;
        rl.style.fontSize = 13.5f;
        rl.style.labelColor = primaryInk;
        rl.style.hoverFillColor = hoverPill;
        rl.onSelect = [this]() { sidebarMode_ = SidebarMode::ReadingList; };
        sidebarItems_.push_back(std::move(rl));

        // 4. `Tab Groups` section (shown when multiple tab groups exist)
        const auto& groups = activeTabGroupStore().groups();
        if (!privateMode_ && groups.size() > 1) {
            SidebarItem grpHdr = SidebarItem::sectionHeader("Tab Groups");
            grpHdr.style.height = 30.0f;
            grpHdr.style.padLeft = 7.0f;
            grpHdr.style.fontSize = 12.0f;
            grpHdr.style.fontWeight = FontWeight::Semibold;
            grpHdr.style.labelColor = secondaryInk;
            sidebarItems_.push_back(std::move(grpHdr));

            int activeGrp = activeTabGroupIndex();
            for (int gi = 0; gi < (int)groups.size(); ++gi) {
                SidebarItem gr;
                gr.id = "tabgroup:" + std::to_string(gi);
                int cnt = (gi == activeGrp) ? (int)bar_.tabs.size() : std::max(1, (int)tabGroupAt(gi).tabs.size());
                gr.label = ellipsizeLabel(groups[gi].name, 15) + " (" + std::to_string(cnt) + ")";
                gr.customLeading = makeSymbolLeading(
                    gi == activeGrp ? "sf:square.stack.fill" : "sf:square.stack",
                    15.5f, FontWeight::Medium, gi == activeGrp ? accentBlue : secondaryInk);
                gr.style.height = Metrics::kSidebarRowH;
                gr.style.cornerRadius = 10.0f;
                gr.style.padLeft = 9.0f;
                gr.style.iconSize = 22.0f;
                gr.style.iconGap = 8.0f;
                gr.style.fontSize = 13.5f;
                gr.style.fontWeight = (gi == activeGrp) ? FontWeight::Semibold : FontWeight::Regular;
                gr.style.labelColor = primaryInk;
                gr.style.hoverFillColor = hoverPill;
                if (gi == activeGrp) {
                    gr.customTrailing = [&ctx, accentBlue](const SidebarCustomContext& sc) {
                        putTextCmd(ctx, sc.drawList, "sf:checkmark", sc.rect.right() - 12.0f, sc.rect.center().y,
                                   12.0f, FontWeight::Semibold, accentBlue, 1, sc.tier, sc.clip);
                    };
                }
                gr.onSelect = [this, gi]() { switchTabGroup(gi); };
                sidebarItems_.push_back(std::move(gr));
            }
        }
    } else if (isBookmarkSidebarMode()) {
        const std::string headerTitle =
            sidebarMode_ == SidebarMode::TopicsFolder ? "Topics" :
            sidebarMode_ == SidebarMode::FavoritesFolder ? "Favorites" :
            sidebarMode_ == SidebarMode::TabGroupFavoritesFolder ? "Tab Group Favorites" :
            "Bookmarks";
        const std::string searchPlaceholder =
            sidebarMode_ == SidebarMode::TopicsFolder ? "Search Topics" :
            sidebarMode_ == SidebarMode::RecentlySavedFolder ? "Search Recently Saved" :
            sidebarMode_ == SidebarMode::FavoritesFolder ? "Search Favorites" :
            sidebarMode_ == SidebarMode::TabGroupFavoritesFolder ? "Search Tab Group Favorites" :
            "Search Bookmarks";
        makeBackHeader("bm:back", headerTitle, true, [this]() {
            bookmarkSearchFocused_ = false;
            bookmarkSearchEdit_.setText("");
            sidebarMode_ = sidebarMode_ == SidebarMode::Bookmarks ? SidebarMode::Tabs : SidebarMode::Bookmarks;
        });

        std::string query = bookmarkSearchEdit_.text;
        const auto first = query.find_first_not_of(" \t\r\n");
        if (first == std::string::npos) query.clear();
        else query = query.substr(first, query.find_last_not_of(" \t\r\n") - first + 1);
        auto lowercase = [](std::string value) {
            for (char& c : value) c = char(std::tolower(static_cast<unsigned char>(c)));
            return value;
        };
        query = lowercase(query);
        const bool browsing = query.empty();
        const Vec4 ink = dark ? primaryInk : Vec4::hex(0x2c2c2e);
        const Vec4 domainInk = dark ? Vec4::rgba(1, 1, 1, 0.72f) : Vec4::hex(0x555558);
        const Vec4 muted = dark ? Vec4::rgba(1, 1, 1, 0.54f) : Vec4::hex(0x7c7c80);
        const Vec4 sectionInk = dark ? Vec4::rgba(1, 1, 1, 0.56f) : Vec4::hex(0x6c6c70);
        const Vec4 cardFill = dark ? Vec4::rgba(1, 1, 1, 0.095f) : Vec4::hex(0xFFFFFF);
        const Vec4 cardHoverFill = dark ? Vec4::rgba(1, 1, 1, 0.145f) : Vec4::hex(0xFAFAFC);
        const Vec4 cardBorder = dark ? Vec4::rgba(1, 1, 1, 0.10f) : Vec4::rgba(0, 0, 0, 0.055f);
        const Vec4 cardShadow = dark ? Vec4::rgba(0, 0, 0, 0.22f) : Vec4::rgba(0, 0, 0, 0.055f);

        auto tile = [this, &ctx, &renderer](const SidebarCustomContext& sc, const std::string& domain,
                                           const std::string& mono, unsigned color, Rect box, float radius, Vec4 clip) {
            const bool artwork = touchArtwork_.contains(domain);
            drawDomainIcon(ctx, sc.drawList, renderer, domain, mono, color, box, radius, sc.tier, clip, 1, artwork);
        };
        const Vec4 deckRim = dark ? Vec4::hex(0x363638) : Vec4::hex(0xFFFFFF);
        auto drawTopicDeck = [this, &ctx, tile, deckRim](const SidebarCustomContext& sc, const BookmarkEntry& b,
                                                         float startX, float topY, float iconSz, float step,
                                                         float radius, Vec4 clip) -> float {
            std::vector<std::string> domains;
            for (const auto& group : bookmarkTopics) {
                if (group[0] == b.domain) {
                    for (const auto& d : group)
                        if (!d.empty()) domains.emplace_back(d);
                    break;
                }
            }
            if (domains.empty()) domains.push_back(b.domain);
            // Fan back-to-front left-to-right with crisp opaque separation rim.
            const int count = std::min(3, int(domains.size()));
            for (int k = count - 1; k >= 0; --k) {
                const float x = startX + float(count - 1 - k) * step;
                const Rect box{x, topY, iconSz, iconSz};
                if (k < count - 1) {
                    sc.drawList.uiOverlayRects.push_back(
                        makeRectCmd(ctx, box.inset(-1.75f), radius + 1.75f, deckRim, {}, 0, {}, 0, 0, clip));
                }
                const std::string& dom = domains[size_t(k)];
                if (k > 0 && !touchArtwork_.contains(dom) && !domainFavicon(dom)) {
                    // Occluded fallback cards render a clean brand tile without colliding background letters.
                    Vec4 bg = Vec4::hex(b.color);
                    if (k == 2) bg = lerpVec4(bg, Vec4::rgba(0.18f, 0.22f, 0.30f, 1.f), 0.24f);
                    else bg = lerpVec4(bg, Vec4::rgba(0.95f, 0.96f, 0.98f, 1.f), 0.14f);
                    sc.drawList.uiOverlayRects.push_back(makeRectCmd(ctx, box, radius, bg, {}, 0, {}, 0, 0, clip));
                } else {
                    tile(sc, dom, "", b.color, box, radius, clip);
                }
            }
            return startX + float(std::max(0, count - 1)) * step + iconSz;
        };

        // Pill search bar shared across all Bookmarks sub-views (h=29pt, full pill)
        SidebarItem search;
        search.id = "bm:search";
        search.selectable = false;
        search.style.height = 44.0f;
        search.style.padLeft = search.style.padRight = 2.0f;
        search.customContent = [this, &ctx, &renderer, tc, dark, primaryInk, muted, searchPlaceholder](const SidebarCustomContext& sc) {
            const Rect field{sc.rect.x, sc.rect.y + 7.f, sc.rect.w, 29.f};
            bookmarkSearchRect_ = field;
            const auto fill = dark ? Vec4::rgba(1, 1, 1, .09f) : Vec4::rgba(0, 0, 0, .055f);
            sc.drawList.uiOverlayRects.push_back(makeRectCmd(ctx, field, 14.5f, fill, {}, 0, {}, 0, 0, sc.clip));
            putTextCmd(ctx, sc.drawList, "sf:magnifyingglass", field.x + 15.5f, field.center().y,
                       13.0f, FontWeight::Regular, muted, 1, sc.tier, sc.clip);
            Vec4 clip = sidebarClip({field.x + 28.f, field.y, field.w - 36.f, field.h}, sc.clip);
            if (clip.z > 0 && clip.w > 0)
                drawEditableTextContent(ctx, sc.drawList, renderer, tc, field, bookmarkSearchEdit_,
                    searchPlaceholder, bookmarkSearchFocused_, field.x + 30.f, 13.0f, FontWeight::Regular,
                    primaryInk, muted, clip, sc.tier, true);
        };
        sidebarItems_.push_back(std::move(search));

        auto heading = [&](const std::string& id, const std::string& text, float height,
                           bool chevron = false, std::function<void()> onClick = {}) {
            if (!chevron) {
                auto item = SidebarItem::sectionHeader(text);
                item.style.height = height;
                item.style.padLeft = 4.0f;
                item.style.fontSize = 12.5f;
                item.style.fontWeight = FontWeight::Semibold;
                item.style.labelColor = sectionInk;
                sidebarItems_.push_back(std::move(item));
                return;
            }
            SidebarItem item;
            item.id = id;
            item.selectable = true;
            item.style.height = height;
            item.style.padLeft = 4.0f;
            item.style.padRight = 4.0f;
            item.style.hoverFillColor = Vec4{};
            item.customContent = [&ctx, &renderer, text, sectionInk, ink](const SidebarCustomContext& sc) {
                const Vec4 col = sc.hovered ? ink : sectionInk;
                const float ty = sc.rect.y + sc.rect.h - 11.f;
                putTextCmd(ctx, sc.drawList, text, sc.rect.x, ty, 12.5f, FontWeight::Semibold, col, 0, sc.tier, sc.clip);
                const float tw = renderer.measureTextWidth(text, 12.5f, FontWeight::Semibold);
                putTextCmd(ctx, sc.drawList, "sf:chevron.right", sc.rect.x + tw + 7.5f, ty,
                           9.5f, FontWeight::Bold, col, 1, sc.tier, sc.clip);
            };
            item.onSelect = std::move(onClick);
            sidebarItems_.push_back(std::move(item));
        };

        auto addRichBookmarkRow = [&](const std::string& id, const std::string& title, const std::string& domain,
                                      const std::string& url, const std::string& mono, unsigned color,
                                      std::string snippet) {
            SidebarItem item;
            item.id = id;
            item.label = title;
            item.subtitle = domain;
            item.style.height = snippet.empty() ? 54.0f : 80.0f;
            item.style.cornerRadius = 8.0f;
            item.style.padLeft = item.style.padRight = 4.0f;
            item.style.hoverFillColor = hoverPill;
            item.customContent = [&ctx, &renderer, title, domain, url, mono, color, snippet,
                                  tile, ink, domainInk, muted, dark](const SidebarCustomContext& sc) {
                const Rect r = sc.rect;
                const Rect iconBox{r.x + 2.f, r.y + 8.f, 34.f, 34.f};
                const Vec4 backing = dark ? Vec4::rgba(1, 1, 1, 0.08f) : Vec4::hex(0xFFFFFF);
                const Vec4 rim = dark ? Vec4::rgba(1, 1, 1, 0.10f) : Vec4::rgba(0, 0, 0, 0.06f);
                sc.drawList.uiOverlayRects.push_back(
                    makeRectCmd(ctx, iconBox, 8.0f, backing, rim, 0.5f, {}, 0, 0, sc.clip));
                tile(sc, domain, mono, color, iconBox, 8.0f, sc.clip);
                const float x = r.x + 44.f;
                const float availW = std::max(16.f, r.right() - x - 2.f);
                putTextCmd(ctx, sc.drawList,
                           fitSidebarText(renderer, title.empty() ? url : title, availW, 12.5f, FontWeight::Semibold),
                           x, r.y + 15.f, 12.5f, FontWeight::Semibold, ink, 0, sc.tier, sc.clip);
                tile(sc, domain, mono, color, {x, r.y + 26.f, 12.f, 12.f}, 3.0f, sc.clip);
                putTextCmd(ctx, sc.drawList,
                           fitSidebarText(renderer, domain, std::max(10.f, availW - 17.f), 11.5f, FontWeight::Regular),
                           x + 17.f, r.y + 32.f, 11.5f, FontWeight::Regular, domainInk, 0, sc.tier, sc.clip);
                if (!snippet.empty()) {
                    drawSidebarLines(ctx, renderer, sc, snippet, x, r.y + 49.f, availW,
                                     11.0f, FontWeight::Regular, muted, sc.clip);
                }
            };
            const std::string targetUrl = url.empty() ? ("https://www." + domain) : url;
            item.onSelect = [this, targetUrl, title]() { navigateActiveTab(targetUrl, title); };
            sidebarItems_.push_back(std::move(item));
        };

        if (sidebarMode_ == SidebarMode::Bookmarks) {
            auto drawShelfArrows = [this, &ctx, dark](const SidebarCustomContext& sc, const BookmarkShelf& strip, Vec4 clip) {
                if (strip.hoverAlpha <= 0.01f) return;
                // Use OverlayLayer::Popover (above sidebar's Panel layer) so the frosted blur
                // samples the completed bookmark cards and icons directly underneath the arrow.
                DrawList::ScopedOverlayGroup arrowGroup(sc.drawList, DrawList::OverlayLayer::Popover);
                auto drawArrow = [&](Rect ar, bool left) {
                    const bool hot = ar.inset(-3.f).contains(mouse_);
                    const bool pressed = ((uiPressKind_ == 11 && &strip == &bookmarkTopics_) ||
                                          (uiPressKind_ == 12 && &strip == &bookmarkRecent_)) &&
                                         uiPressIndex_ == (left ? -10 : -20) && hot;
                    auto glass = makeGlassCmd(ctx, ar, ar.w * 0.5f, GlassVariant::Inactive, {}, clip, 0.0f, 0.0f);
                    // Rounded SDF frosted blur path (refractionHeight < -0.5 evaluates evalGlassGroupSDF
                    // and samples sampleDualBlur4 with zero lens warp, zero specular rim, and zero square corners).
                    glass.blurMix = 0.82f;
                    glass.refractionHeight = -1.0f;
                    glass.refractionAmount = 0.001f;
                    glass.dispersion = 0.0f;
                    glass.bleedAmount = 0.0f;
                    glass.rimHighlightAmount = 0.0f;
                    glass.hdrHoverShine = 0.0f;
                    glass.hdrPressShine = 0.0f;
                    glass.hdrMaxHeadroom = 1.0f;
                    glass.hdrRestingExposure = 1.0f;
                    glass.hdrRestingRimStrength = 0.0f;
                    glass.hdrRestingSheenOpacity = 0.0f;
                    glass.fillColor = dark
                        ? Vec4::rgba(0.16f, 0.16f, 0.18f, pressed ? 0.24f : (hot ? 0.16f : 0.10f))
                        : Vec4::rgba(1.00f, 1.00f, 1.00f, pressed ? 0.22f : (hot ? 0.14f : 0.08f));
                    glass.shadowAlpha = 0.0f;
                    glass.transparency = 1.0f - strip.hoverAlpha;
                    sc.drawList.glassOverlay.push_back(glass);
                    const Vec4 borderCol = dark
                        ? Vec4::rgba(1, 1, 1, 0.14f * strip.hoverAlpha)
                        : Vec4::rgba(0, 0, 0, 0.08f * strip.hoverAlpha);
                    sc.drawList.uiOverlayRects.push_back(
                        makeRectCmd(ctx, ar, ar.w * 0.5f, {}, borderCol, 0.5f,
                                    Vec4::rgba(0, 0, 0, (dark ? 0.18f : 0.07f) * strip.hoverAlpha),
                                    4.0f, 1.0f, clip));
                    Vec4 arrowInk = dark
                        ? Vec4::rgba(1, 1, 1, (hot ? 0.96f : 0.86f) * strip.hoverAlpha)
                        : Vec4::rgba(0.18f, 0.18f, 0.20f, (hot ? 0.96f : 0.82f) * strip.hoverAlpha);
                    putTextCmd(ctx, sc.drawList, left ? "sf:chevron.left" : "sf:chevron.right",
                               ar.center().x + (left ? -0.5f : 0.5f), ar.center().y,
                               11.5f, FontWeight::Semibold, arrowInk, 1, sc.tier, clip);
                };
                if (strip.canScrollLeft()) drawArrow(strip.leftArrowRect, true);
                if (strip.canScrollRight()) drawArrow(strip.rightArrowRect, false);
            };

            auto shelf = [&](BookmarkShelf& strip, bool topics) {
                if (strip.entries.empty()) return;
                heading(topics ? "bm:hdr_topics" : "bm:hdr_recent",
                        topics ? "Topics" : "Recently Saved", 30.f, true, [this, topics]() {
                            bookmarkSearchFocused_ = false;
                            bookmarkSearchEdit_.setText("");
                            sidebarMode_ = topics ? SidebarMode::TopicsFolder : SidebarMode::RecentlySavedFolder;
                        });
                SidebarItem item;
                item.id = topics ? "bm:topics" : "bm:recent";
                item.selectable = false;
                item.style.height = topics ? 50.f : 112.f;
                item.style.padLeft = 2.f;
                item.style.padRight = 0.f;
                item.customContent = [this, &ctx, &renderer, &strip, topics, tile, drawTopicDeck, drawShelfArrows,
                                      cardFill, cardHoverFill, cardBorder, cardShadow, ink, muted, dark](const SidebarCustomContext& sc) {
                    strip.layout({sc.rect.x, sc.rect.y + 2.f, sc.rect.w, topics ? 44.f : 104.f},
                                 topics ? 136.f : 106.f, 9.f);
                    const auto clip = sidebarClip(strip.frame, sc.clip);
                    if (clip.z <= 0 || clip.w <= 0) return;
                    const bool overArrow = strip.hitArrow(mouse_) != 0;
                    for (const auto& link : strip.links) {
                        if (link.entry < 0 || link.entry >= int(bookmarks_.size())) continue;
                        const auto& b = bookmarks_[link.entry];
                        const Rect r = link.bounds;
                        const bool hover = !overArrow && strip.hit(mouse_) == link.entry;
                        if (topics) {
                            sc.drawList.uiOverlayRects.push_back(
                                makeRectCmd(ctx, r, 13.f, hover ? cardHoverFill : cardFill, cardBorder, 0.5f,
                                            cardShadow, 4.f, 1.f, clip));
                            const float afterIcons = drawTopicDeck(sc, b, r.x + 8.f, r.center().y - 13.f, 26.f, 9.f, 6.5f, clip);
                            const float textX = afterIcons + 8.f;
                            const auto label = fitSidebarText(renderer, b.domain, std::max(12.f, r.right() - textX - 8.f),
                                                              12.f, FontWeight::Semibold);
                            putTextCmd(ctx, sc.drawList, label, textX, r.center().y, 12.f, FontWeight::Semibold, ink, 0, sc.tier, clip);
                            continue;
                        }
                        // Recently Saved card: full-bleed tinted brand card or crisp white card
                        bool useTintedCard = false;
                        Vec4 tint = cardFill;
                        if (auto it = touchArtwork_.find(b.domain); it != touchArtwork_.end() && it->second.accent) {
                            tint = Vec4::hex(*it->second.accent);
                            useTintedCard = true;
                        } else if (b.domain == "reddit.com") {
                            tint = Vec4::hex(0xD94E2A);
                            useTintedCard = true;
                        } else if (b.domain == "news.ycombinator.com") {
                            tint = Vec4::hex(0xE06019);
                            useTintedCard = true;
                        } else if (!b.builtIn && b.color != 0x007AFF && b.color != 0xFFFFFF) {
                            tint = Vec4::hex(b.color);
                            useTintedCard = true;
                        }
                        if (useTintedCard) {
                            const float luma = 0.2126f * tint.x + 0.7152f * tint.y + 0.0722f * tint.z;
                            if (luma > 0.78f) useTintedCard = false;
                        }
                        const Vec4 bg = useTintedCard ? tint : (hover ? cardHoverFill : cardFill);
                        const Vec4 titleCol = useTintedCard ? Vec4::rgba(1, 1, 1, 0.96f) : ink;
                        const Vec4 subCol = useTintedCard ? Vec4::rgba(1, 1, 1, 0.76f) : muted;
                        sc.drawList.uiOverlayRects.push_back(
                            makeRectCmd(ctx, r, 13.f, bg, cardBorder, 0.5f, cardShadow, 5.f, 1.5f, clip));
                        auto upperClip = sidebarClip({r.x, r.y, r.w, 50.f}, clip);
                        if (upperClip.z > 0 && upperClip.w > 0) {
                            if (!useTintedCard) {
                                const Vec4 upperBg = dark ? Vec4::rgba(1, 1, 1, 0.04f) : Vec4::rgba(0, 0, 0, 0.025f);
                                sc.drawList.uiOverlayRects.push_back(
                                    makeRectCmd(ctx, {r.x, r.y, r.w, 60.f}, 13.f, upperBg, {}, 0, {}, 0, 0, upperClip));
                            }
                            tile(sc, b.domain, "", b.color, {r.center().x - 19.f, r.y + 7.f, 38.f, 38.f}, 9.f, upperClip);
                        }
                        drawSidebarLines(ctx, renderer, sc, b.title, r.x + 8.f, r.y + 59.f, r.w - 16.f,
                                         11.5f, FontWeight::Semibold, titleCol, clip);
                        putTextCmd(ctx, sc.drawList, fitSidebarText(renderer, b.domain, r.w - 16.f, 10.5f, FontWeight::Regular),
                                   r.x + 8.f, r.bottom() - 11.f, 10.5f, FontWeight::Regular, subCol, 0, sc.tier, clip);
                    }
                    drawShelfArrows(sc, strip, clip);
                };
                sidebarItems_.push_back(std::move(item));
            };

            if (browsing) {
                shelf(bookmarkTopics_, true);
                shelf(bookmarkRecent_, false);
                heading("bm:hdr_folders", "Folders", 30.f, false);

                auto addFolderRow = [&](const std::string& id, const std::string& label, const std::string& symbol,
                                        size_t count, SidebarMode targetMode) {
                    SidebarItem row;
                    row.id = id;
                    row.label = label;
                    row.style.height = 32.0f;
                    row.style.cornerRadius = 8.0f;
                    row.style.padLeft = 6.0f;
                    row.style.padRight = 6.0f;
                    row.style.iconSize = 22.0f;
                    row.style.iconGap = 8.0f;
                    row.style.fontSize = 13.0f;
                    row.style.fontWeight = FontWeight::Regular;
                    row.style.labelColor = ink;
                    row.style.hoverFillColor = hoverPill;
                    row.customLeading = [&ctx, symbol, accentBlue, dark](const SidebarCustomContext& sc) {
                        const Rect badge{sc.rect.center().x - 11.f, sc.rect.center().y - 11.f, 22.f, 22.f};
                        const Vec4 badgeBg = dark
                            ? Vec4::rgba(0.04f, 0.518f, 1.0f, 0.22f)
                            : Vec4::rgba(0.0f, 0.478f, 1.0f, 0.14f);
                        sc.drawList.uiOverlayRects.push_back(makeRectCmd(ctx, badge, 5.5f, badgeBg, {}, 0, {}, 0, 0, sc.clip));
                        putTextCmd(ctx, sc.drawList, symbol, badge.center().x, badge.center().y,
                                   11.5f, FontWeight::Medium, accentBlue, 1, sc.tier, sc.clip);
                    };
                    row.customTrailing = [&ctx, count, muted](const SidebarCustomContext& sc) {
                        putTextCmd(ctx, sc.drawList, std::to_string(count), sc.rect.right() - 16.f,
                                   sc.rect.center().y, 12.5f, FontWeight::Regular, muted, 2, sc.tier, sc.clip);
                        putTextCmd(ctx, sc.drawList, "sf:chevron.right", sc.rect.right() - 5.f,
                                   sc.rect.center().y, 9.5f, FontWeight::Semibold, muted, 1, sc.tier, sc.clip);
                    };
                    row.onSelect = [this, targetMode]() {
                        bookmarkSearchFocused_ = false;
                        bookmarkSearchEdit_.setText("");
                        sidebarMode_ = targetMode;
                    };
                    sidebarItems_.push_back(std::move(row));
                };
                addFolderRow("bm:favorites", "Favorites", "sf:star.fill", favorites_.size(), SidebarMode::FavoritesFolder);
                addFolderRow("bm:tab_group_favorites", "Tab Group Favorites", "sf:star.square.on.square.fill", 0, SidebarMode::TabGroupFavoritesFolder);
            }
            heading("bm:hdr_bookmarks", "Bookmarks", 32.f, false);
            const auto before = sidebarItems_.size();
            for (size_t i = 0; i < bookmarks_.size(); ++i) {
                const auto& b = bookmarks_[i];
                if (!browsing && lowercase(b.title).find(query) == std::string::npos &&
                    lowercase(b.url).find(query) == std::string::npos &&
                    lowercase(b.domain).find(query) == std::string::npos) continue;
                addRichBookmarkRow("bm:" + std::to_string(i), b.title, b.domain, b.url, "", b.color,
                                   std::string(bookmarkSnippet(b)));
            }
            if (sidebarItems_.size() == before) heading("bm:empty", browsing ? "No Bookmarks" : "No Results", 26.f, false);
        } else if (sidebarMode_ == SidebarMode::TopicsFolder) {
            std::vector<int> matching;
            for (int idx : bookmarkTopics_.entries) {
                if (idx < 0 || idx >= int(bookmarks_.size())) continue;
                const auto& b = bookmarks_[idx];
                if (!browsing && lowercase(b.domain).find(query) == std::string::npos &&
                    lowercase(b.title).find(query) == std::string::npos) continue;
                matching.push_back(idx);
            }
            for (size_t rowStart = 0; rowStart < matching.size(); rowStart += 2) {
                const int leftIdx = matching[rowStart];
                const int rightIdx = (rowStart + 1 < matching.size()) ? matching[rowStart + 1] : -1;
                SidebarItem row;
                row.id = "bm:topic_row:" + std::to_string(rowStart);
                row.selectable = false;
                row.style.height = 110.0f;
                row.style.padLeft = 2.0f;
                row.style.padRight = 2.0f;
                row.customContent = [this, &ctx, &renderer, leftIdx, rightIdx, drawTopicDeck,
                                     cardFill, cardHoverFill, cardBorder, cardShadow, ink](const SidebarCustomContext& sc) {
                    const float gap = 10.f;
                    const float cardW = std::floor((sc.rect.w - gap) * 0.5f);
                    const float cardH = 100.f;
                    auto drawCard = [&](int entryIdx, float x) {
                        if (entryIdx < 0 || entryIdx >= int(bookmarks_.size())) return;
                        const auto& b = bookmarks_[entryIdx];
                        const Rect cr{x, sc.rect.y + 4.f, cardW, cardH};
                        sidebarTopicCards_.push_back({cr, entryIdx});
                        const bool hot = cr.contains(mouse_);
                        sc.drawList.uiOverlayRects.push_back(
                            makeRectCmd(ctx, cr, 14.f, hot ? cardHoverFill : cardFill, cardBorder, 0.5f,
                                        cardShadow, 5.f, 1.5f, sc.clip));
                        drawTopicDeck(sc, b, cr.x + 12.f, cr.y + 12.f, 38.f, 14.f, 8.f, sc.clip);
                        drawSidebarLines(ctx, renderer, sc, b.domain, cr.x + 10.f, cr.y + 66.f, cr.w - 20.f,
                                         12.f, FontWeight::Semibold, ink, sc.clip);
                    };
                    drawCard(leftIdx, sc.rect.x);
                    if (rightIdx >= 0) drawCard(rightIdx, sc.rect.x + cardW + gap);
                };
                sidebarItems_.push_back(std::move(row));
            }
            if (matching.empty()) heading("bm:topics_empty", "No Topics", 28.f, false);
        } else if (sidebarMode_ == SidebarMode::RecentlySavedFolder) {
            const auto before = sidebarItems_.size();
            for (int idx : bookmarkRecent_.entries) {
                if (idx < 0 || idx >= int(bookmarks_.size())) continue;
                const auto& b = bookmarks_[idx];
                if (!browsing && lowercase(b.title).find(query) == std::string::npos &&
                    lowercase(b.url).find(query) == std::string::npos &&
                    lowercase(b.domain).find(query) == std::string::npos) continue;
                addRichBookmarkRow("bm:rec:" + std::to_string(idx), b.title, b.domain, b.url, "", b.color,
                                   std::string(bookmarkSnippet(b)));
            }
            if (sidebarItems_.size() == before) heading("bm:rec_empty", browsing ? "No Recently Saved" : "No Results", 28.f, false);
        } else if (sidebarMode_ == SidebarMode::FavoritesFolder) {
            const auto before = sidebarItems_.size();
            for (size_t i = 0; i < favorites_.size(); ++i) {
                const auto& f = favorites_[i];
                const std::string fullTitle = f.fullTitle();
                if (!browsing && lowercase(fullTitle).find(query) == std::string::npos &&
                    lowercase(f.domain).find(query) == std::string::npos &&
                    lowercase(f.url).find(query) == std::string::npos) continue;
                const std::string favSnippet = !f.description.empty()
                    ? f.description
                    : (isRootBookmarkUrl(f.url) ? std::string(siteSnippet(f.domain)) : std::string{});
                addRichBookmarkRow("fav:" + std::to_string(i), fullTitle, f.domain, f.url, f.monogram, f.brandColor,
                                   favSnippet);
            }
            if (sidebarItems_.size() == before) heading("fav:empty", browsing ? "No Favorites" : "No Results", 28.f, false);
        } else if (sidebarMode_ == SidebarMode::TabGroupFavoritesFolder) {
            SidebarItem empty;
            empty.id = "tgf:empty";
            empty.selectable = false;
            empty.style.height = std::max(240.f, vpH_ - 180.f);
            empty.style.padLeft = 14.f;
            empty.style.padRight = 14.f;
            const Vec4 emptyInk = dark ? Vec4::rgba(1, 1, 1, 0.45f) : Vec4::hex(0x8e8e93);
            empty.customContent = [&ctx, emptyInk](const SidebarCustomContext& sc) {
                const float cy = sc.rect.center().y - 14.f;
                putTextCmd(ctx, sc.drawList, "No Bookmarks in Tab Group", sc.rect.center().x, cy,
                           13.0f, FontWeight::Regular, emptyInk, 1, sc.tier, sc.clip);
                putTextCmd(ctx, sc.drawList, "Favorites", sc.rect.center().x, cy + 17.5f,
                           13.0f, FontWeight::Regular, emptyInk, 1, sc.tier, sc.clip);
            };
            sidebarItems_.push_back(std::move(empty));
        }
    } else if (sidebarMode_ == SidebarMode::ReadingList) {
        makeBackHeader("rl:back", "Reading List", false, [this]() { sidebarMode_ = SidebarMode::Tabs; });

        SidebarItem unHdr = SidebarItem::sectionHeader("Unread");
        unHdr.style.padLeft = 7.0f;
        unHdr.style.fontSize = 12.0f;
        unHdr.style.fontWeight = FontWeight::Semibold;
        unHdr.style.labelColor = secondaryInk;
        sidebarItems_.push_back(std::move(unHdr));

        if (readingList_.empty()) {
            SidebarItem emptyIt;
            emptyIt.id = "rl:empty";
            emptyIt.selectable = false;
            emptyIt.label = "No Reading List items";
            emptyIt.style.height = 36.0f;
            emptyIt.style.padLeft = 10.0f;
            emptyIt.style.fontSize = 12.5f;
            emptyIt.style.labelColor = secondaryInk;
            sidebarItems_.push_back(std::move(emptyIt));
        }
        for (size_t i = 0; i < readingList_.size(); ++i) {
            const auto& r = readingList_[i];
            SidebarItem it;
            it.id = "rl:" + std::to_string(i);
            it.label = ellipsizeLabel(r.title, 20);
            it.subtitle = ellipsizeLabel(r.domain, 24);
            it.style.height = 44.0f;
            it.style.iconSize = 24.0f;
            it.style.labelColor = primaryInk;
            it.style.subtitleColor = secondaryInk;
            it.style.hoverFillColor = hoverPill;
            it.customLeading = makeDomainLeading(r.domain, "", r.brandColor, 24.0f);
            std::string targetUrl = r.summary.empty() ? ("https://" + r.domain) : r.summary;
            it.onSelect = [this, targetUrl, title = r.title]() {
                navigateActiveTab(targetUrl, title);
            };
            sidebarItems_.push_back(std::move(it));
        }
    }
}

void SafariumApp::drawSidebar(const ElementContext& ctx, DrawList& out, Renderer& renderer, const ThemeColors& tc) {
    sidebarCfg_.insetTop = 6.f + (applicationMenuBarInset() > 0 ? chromeBottom() : Metrics::kToolbarHeight);
    float visT = currentSidebarProgress();
    if (visT <= 0.005f) {
        sidebarLayout_ = {};
        return;
    }

    // 1:1 SafariSidebarView.swift: 240pt docked split sidebar + 0.5pt separator at x = 239.5pt
    // Backing on backdrop tier so BrowserToolbar's traffic lights & sidebar toggle sit cleanly in the top 52pt.
    float visW = Metrics::kSidebarWidth * visT;
    float sbX = -Metrics::kSidebarWidth * (1.0f - visT);
    Rect sbR = {sbX, 0.0f, Metrics::kSidebarWidth, vpH_};
    Vec4 sbClip = {0.0f, 0.0f, visW, vpH_};
    Vec4 sepCol = ctx.darkMode ? Vec4::rgba(1, 1, 1, 0.12f) : Vec4::rgba(0, 0, 0, 0.14f);
    out.backdropRects.push_back(makeRectCmd(ctx, sbR, 0.0f, tc.sidebarBg, {}, 0.0f, {}, 0.0f, 0.0f, sbClip));
    out.backdropRects.push_back(makeRectCmd(ctx, {sbR.right() - 0.5f, 0.0f, 0.5f, vpH_}, 0.0f, sepCol, {}, 0.0f, {}, 0.0f, 0.0f, sbClip));
    buildSidebarModel(ctx, renderer);

    SidebarMetrics m;
    m.floating = false;
    m.inset = 10.0f;
    m.top = applicationMenuBarInset() > 0 ? chromeBottom() : Metrics::kToolbarHeight;
    m.bottom = 14.0f;
    m.spacing = 0.0f;
    m.rowHeight = Metrics::kSidebarRowH;
    if (lastSidebarMode_ != sidebarMode_) sidebarScroll_ = 0;
    lastSidebarMode_ = sidebarMode_;
    m.scroll = sidebarScroll_;
    sidebarLayout_ = layoutSidebar(sbR, sidebarItems_, sidebarCfg_, m);
    if (sidebarMode_ == SidebarMode::Bookmarks) {
        // Let the next card peek through right up to the sidebar divider.
        // The same frame controls both drawing and clicks on partial cards.
        for (size_t i = 0; i < sidebarItems_.size(); ++i) {
            const auto& id = sidebarItems_[i].id;
            if (id == "bm:topics" || id == "bm:recent")
                sidebarLayout_.rows[i].w += m.inset - sidebarCfg_.dividerWidth;
            if (id == "bm:favorites") break;
        }
    }
    sidebarScroll_ = sidebarLayout_.scroll;

    SidebarState st;
    st.selected = sidebarSelectedIdx_;
    const size_t t0 = out.texts.size();
    const size_t r0 = out.uiOverlayRects.size();
    const size_t mr0 = out.uiMainRects.size();
    const size_t b0 = out.backdropRects.size();
    const size_t g0 = out.glassOverlay.size();
    const size_t gm0 = out.glassMain.size();
    const size_t gl0 = out.glassTopLens.size();
    const size_t i0 = out.images.size();
    drawSidebarContent(ctx, out, tc, sidebarLayout_, sidebarItems_, sidebarCfg_, st);

    // Guarantee every command emitted inside the sliding sidebar is clipped to the non-negative
    // visible sidebar region [0, visW] x [0, vpH_]. This prevents negative clipRect.x values during
    // sidebar open/close from expanding scissor widths in Metal text rendering, while preserving
    // vector indices for overlayStarts and image anchors.
    auto clampClip = [sbClip](Vec4& clip) -> bool {
        const float left = (clip.z > 0.f && clip.w > 0.f) ? std::max(clip.x, sbClip.x) : sbClip.x;
        const float top = (clip.z > 0.f && clip.w > 0.f) ? std::max(clip.y, sbClip.y) : sbClip.y;
        const float right = (clip.z > 0.f && clip.w > 0.f)
            ? std::min(clip.x + clip.z, sbClip.x + sbClip.z) : (sbClip.x + sbClip.z);
        const float bottom = (clip.z > 0.f && clip.w > 0.f)
            ? std::min(clip.y + clip.w, sbClip.y + sbClip.w) : (sbClip.y + sbClip.w);
        if (right <= left || bottom <= top) return false;
        clip = {left, top, right - left, bottom - top};
        return true;
    };
    auto clampRects = [&](std::vector<UIRectCmdGPU>& rects, size_t start) {
        for (size_t k = start; k < rects.size(); ++k) {
            if (!clampClip(rects[k].clipRect)) {
                rects[k].x = -1e6f; rects[k].y = -1e6f; rects[k].w = 0.f; rects[k].h = 0.f;
                rects[k].fillColor.w = 0.f; rects[k].borderColor.w = 0.f; rects[k].shadowColor.w = 0.f;
                rects[k].clipRect = sbClip;
            }
        }
    };
    auto clampGlass = [&](std::vector<GlassCmdGPU>& glasses, size_t start) {
        for (size_t k = start; k < glasses.size(); ++k) {
            if (!clampClip(glasses[k].clipRect)) {
                glasses[k].shapeCount = 1;
                glasses[k].shapes[0] = {-1e6f, -1e6f, 0.f, 0.f, 0.f, 1.f, 1.f, 1.f};
                glasses[k].transparency = 1.f;
                glasses[k].shadowAlpha = 0.f;
                glasses[k].clipRect = sbClip;
            }
        }
    };
    for (size_t k = t0; k < out.texts.size(); ++k) {
        if (!clampClip(out.texts[k].clipRect)) {
            out.texts[k].text.clear();
            out.texts[k].color.w = 0.f;
            out.texts[k].clipRect = sbClip;
        }
    }
    clampRects(out.uiOverlayRects, r0);
    clampRects(out.uiMainRects, mr0);
    clampRects(out.backdropRects, b0);
    clampGlass(out.glassOverlay, g0);
    clampGlass(out.glassMain, gm0);
    clampGlass(out.glassTopLens, gl0);
    for (size_t k = i0; k < out.images.size(); ++k) {
        if (!clampClip(out.images[k].style.clipRect)) {
            out.images[k].frame = {-1e6f, -1e6f, 0.f, 0.f};
            out.images[k].style.clipRect = sbClip;
        }
    }
}

void SafariumApp::drawNativePreview(NativePreview kind, ElementContext ctx, DrawList& page, Renderer& renderer, float startReveal) {
    ctx.mouse = {-1000,-1000};
    ctx.pointerDown = false;
    const auto theme = makeThemeColors(ctx.darkMode);
    const auto full = overviewPageRect();
    if (kind == NativePreview::start) {
        auto wallpaper = startWallpaper();
        const auto bg = wallpaper
            ? lerpVec4(Vec4::hex(0xDFDFE1), Vec4::hex(0x1C1C1E), darkMix_.value)
            : Vec4::hex(0xDFDFE1, 1.f - startReveal);
        page.backdropRects.push_back(makeRectCmd(ctx,full,0,bg));
        if (wallpaper) {
            ImageStyle style;
            style.layer = ImageLayer::Backdrop;
            style.scale = ImageScale::Fill;
            style.clipRect = {full.x, full.y, full.w, full.h};
            page.drawImage(wallpaper,{0.f, 0.f, vpW_, vpH_},style);
            page.backdropRects.push_back(makeRectCmd(ctx,full,0,Vec4::rgba(0,0,0,.14f)));
        }
        drawStartPage(ctx, page, renderer, theme, startReveal);
    } else {
        page.backdropRects.push_back(makeRectCmd(ctx,full,0,Vec4::hex(ctx.darkMode ? 0x1c1c1e : 0xffffff)));
        drawHistoryPage(ctx,page,renderer,theme);
    }
}

void SafariumApp::appendPage(DrawList& out, const DrawList& page, Rect body, Vec4 bodyClip, float opacity) const {
    const Rect full = overviewPageRect();
    const float scale = body.w / std::max(1.f,full.w);
    auto transform = [&](Rect r) {
        return Rect{body.x+(r.x-full.x)*scale,body.y+(r.y-full.y)*scale,r.w*scale,r.h*scale};
    };
    auto clip = [&](Vec4 c) {
        Rect r = c.z>0 && c.w>0 ? transform({c.x,c.y,c.z,c.w}) :
            Rect{bodyClip.x,bodyClip.y,bodyClip.z,bodyClip.w};
        float x=std::max(r.x,bodyClip.x), y=std::max(r.y,bodyClip.y);
        return Vec4{x,y,std::max(0.f,std::min(r.right(),bodyClip.x+bodyClip.z)-x),
                    std::max(0.f,std::min(r.bottom(),bodyClip.y+bodyClip.w)-y)};
    };
    auto appendRects = [&](const std::vector<UIRectCmdGPU>& rects,ImageLayer layer) {
        const auto offset = out.uiMainRects.size();
        // Preserve the library's image/rectangle ordering on the thumbnail surface.
        std::vector<size_t> indices{offset};
        for (auto r : rects) {
            auto c=clip(r.clipRect);
            if(c.z>0 && c.w>0) {
                auto screen=transform({r.x,r.y,r.w,r.h});
                r.x=screen.x;r.y=screen.y;r.w=screen.w;r.h=screen.h;
                r.radius*=scale;r.borderWidth*=scale;r.shadowBlur*=scale;r.shadowOffsetY*=scale;
                r.fillColor.w*=opacity;r.borderColor.w*=opacity;r.shadowColor.w*=opacity;
                r.clipRect=c;
                out.uiMainRects.push_back(r);
            }
            indices.push_back(out.uiMainRects.size());
        }
        for(auto image:page.images) if(image.style.layer==layer) {
            auto c=clip(image.style.clipRect);
            if(c.z<=0||c.w<=0)continue;
            image.frame=transform(image.frame);image.style.clipRect=c;
            image.style.radius*=scale;image.style.opacity*=opacity;image.style.layer=ImageLayer::Main;
            image.afterRects=indices[std::min(image.afterRects,indices.size()-1)];
            out.images.push_back(std::move(image));
        }
    };
    appendRects(page.backdropRects,ImageLayer::Backdrop);
    appendRects(page.uiMainRects,ImageLayer::Main);
    appendRects(page.uiOverlayRects,ImageLayer::Overlay);
    for(auto label:page.texts) {
        auto c=clip(label.clipRect);
        if(c.z<=0||c.w<=0)continue;
        label.x=body.x+(label.x-full.x)*scale;
        label.y=body.y+(label.y-full.y)*scale;
        label.drawScale*=scale;label.color.w*=opacity;label.clipRect=c;label.tier=1;
        out.texts.push_back(std::move(label));
    }
}

// Text is composited after the card backgrounds. During a close, a card
// wrapping to the preceding row can cover part of a label on each side.
// Keep the exposed pieces of the original text without moving its baseline.
static void coverOverviewLabels(DrawList& out, size_t first, Rect card) {
    const auto end = out.texts.size();
    for (size_t i = first; i < end; ++i) {
        const auto& label = out.texts[i];
        const auto clip = label.clipRect;
        const float right = clip.x + clip.z, bottom = clip.y + clip.w;
        const float l = std::max(clip.x, card.x), r = std::min(right, card.right());
        const float t = std::max(clip.y, card.y), b = std::min(bottom, card.bottom());
        if (l >= r || t >= b) continue;
        // Many labels share a full-page clip. Skip unrelated lines and
        // symbols before splitting any text commands.
        const float margin = 2.f * label.sizePt * std::max(label.drawScale, label.drawScaleY) + 2.f;
        const float y = label.y;
        if (y + margin <= t || y - margin >= b) continue;
        if (label.text.starts_with("sf:") && (label.x + margin <= l || label.x - margin >= r)) continue;
        bool exposed = false;
        auto keep = [&](float x0, float y0, float x1, float y1) {
            if (x1 <= x0 || y1 <= y0 || y + margin <= y0 || y - margin >= y1) return;
            if (exposed) out.texts.push_back(out.texts[i]);
            auto& run = exposed ? out.texts.back() : out.texts[i];
            run.clipRect = {x0, y0, x1 - x0, y1 - y0};
            exposed = true;
        };
        keep(clip.x, clip.y, right, t);
        keep(clip.x, b, right, bottom);
        keep(clip.x, t, l, b);
        keep(r, t, right, b);
        if (!exposed) out.texts[i].clipRect = {-2, -2, 1, 1};
    }
}

void SafariumApp::drawTabOverview(const ElementContext& ctx, DrawList& out, Renderer& renderer, const ThemeColors& tc) {
    float p = clampf(overviewCardProgress_, 0.0f, 1.0f);
    if (!tabOverviewOpen_ && !overviewAnimating_ && p <= 0.002f) return;

    float dm = ctx.darkMode ? 1.0f : 0.0f;
    Rect cb = contentBounds();
    OverviewGridLayout g = computeOverviewGrid(cb);

    float bgAlpha = clampf(p * 3.0f, 0.0f, 1.0f);
    Vec4 ovBg = lerpVec4(Vec4::rgba(0.894f, 0.894f, 0.894f, bgAlpha),
                         Vec4::rgba(0.110f, 0.110f, 0.118f, bgAlpha), dm);
    // Tint the live backdrop. A solid overview canvas would hide it even with blur enabled.
    const bool liveBlur = out.backdrop.style == uint32_t(BackdropStyle::BehindWindowBlur);
    const float tint = ctx.darkMode ? .90f : .48f;
    ovBg.w = tint * p;
    // The Swift overview has a separate toolbar backdrop. Painting it in
    // the main UI layer covers the glass surfaces while leaving their icons.
    out.backdropRects.push_back(makeRectCmd(ctx, {cb.x, 0.f, cb.w, pageTop()}, 0.f, ovBg));
    out.uiMainRects.push_back(makeRectCmd(ctx, {cb.x, pageTop(), cb.w, vpH_ - pageTop()}, 0.f, ovBg));

    float kCur = overviewAnimating_ ? overviewKCur_ : 1.0f;
    Rect anchorDoc = overviewAnimating_ ? overviewAnchorDoc_ : Rect{0, 0, 1, 1};
    Rect zoomRect = overviewAnimating_ ? overviewZoomRect_ : anchorDoc;
    auto xform = [&](const Rect& r) -> Rect {
        if (!overviewAnimating_) return r;
        return {zoomRect.x + kCur * (r.x - anchorDoc.x),
                zoomRect.y + kCur * (r.y - anchorDoc.y),
                r.w * kCur, r.h * kCur};
    };

    Vec4 ovClip = {cb.x, pageTop(), cb.w, vpH_ - pageTop()};
    const float underlap = std::max(0.f, pageTop() - webBounds().y);
    const float cardRadius = Metrics::kOverviewCardRadius * kCur * clampf(p * 2.f, 0.f, 1.f);

    // Reuse the real native page drawing commands for the thumbnail. Transform their
    // coordinates and clips uniformly around the same page surface as Chromium.
    std::optional<DrawList> startPage, historyPage, zoomStartPage;
    const auto firstLabel = out.texts.size();
    const bool reflowing = overviewReflowElapsed_ < overviewReflowDuration_;
    const float curOverviewScroll = pageTop() + 63.0f - g.topY;
    if (!overviewClosingGhosts_.empty()) {
        for (const auto& gh : overviewClosingGhosts_) {
            const float u = clampf(gh.elapsed / std::max(0.001f, gh.duration), 0.0f, 1.0f);
            const float ease = evalCubicBezier(u, 0.22f, 1.0f, 0.36f, 1.0f);
            const float ghostAlpha = (1.0f - ease) * bgAlpha;
            if (ghostAlpha <= 0.005f) continue;
            const float shrink = 1.0f - 0.12f * ease;
            const float ghostScale = shrink * kCur;
            Rect baseR = gh.rect;
            baseR.y -= (curOverviewScroll - gh.scrollAtCapture);
            const Vec2 ctr = baseR.center();
            const float gw = baseR.w * shrink, ghH = baseR.h * shrink;
            const Rect cardR = xform({ctr.x - gw * 0.5f, ctr.y - ghH * 0.5f, gw, ghH});
            if (cardR.right() < cb.x - 40.0f || cardR.x > vpW_ + 40.0f ||
                cardR.bottom() < pageTop() - 40.0f || cardR.y > vpH_ + 40.0f) continue;
            const float hh = Metrics::kOverviewCardHeaderH * ghostScale;
            const Rect bodyR{cardR.x, cardR.y + hh, cardR.w, std::max(4.0f, cardR.h - hh)};
            const float gRadius = cardRadius * shrink;
            Vec4 cardBg = lerpVec4(Vec4::rgba(1.0f, 1.0f, 1.0f, ghostAlpha),
                                   Vec4::rgba(0.173f, 0.173f, 0.180f, ghostAlpha), dm);
            out.uiMainRects.push_back(makeRectCmd(ctx, cardR, gRadius, cardBg, {}, 0.0f,
                                                  Vec4::rgba(0, 0, 0, 0.05f * ghostAlpha), 4.0f, 1.0f, ovClip));
            if (bodyR.y > ovClip.y && cardR.y < vpH_) {
                Vec4 titleCol = lerpVec4(Vec4::rgba(0.15f, 0.15f, 0.17f, ghostAlpha),
                                         Vec4::rgba(1, 1, 1, 0.92f * ghostAlpha), dm);
                const auto domain = extractDomain(gh.tab.address);
                const float maxTitleW = std::max(16.f, baseR.w - 56.f);
                const std::string& rawTitle = gh.tab.title.empty() ? domain : gh.tab.title;
                const std::string fittedTitle = fitOverviewCardTitle(renderer, rawTitle, maxTitleW);
                const float left = std::max(cb.x, cardR.x + 26.f * ghostScale);
                const float top = std::max(ovClip.y, cardR.y);
                const float right = std::min(cb.right(), cardR.right() - 26.f * ghostScale);
                if (right > left) {
                    const Vec4 titleClip{left, top, right - left, std::min(bodyR.y, vpH_) - top};
                    putTextCmd(ctx, out, fittedTitle, cardR.center().x, bodyR.y - hh * 0.5f,
                               12.0f, FontWeight::Semibold, titleCol, 1, 1, titleClip, ghostScale);
                }
            }
            Vec4 bodyClip = {std::max(ovClip.x, bodyR.x), std::max(ovClip.y, bodyR.y),
                             std::max(0.0f, std::min(ovClip.x + ovClip.z, bodyR.right()) - std::max(ovClip.x, bodyR.x)),
                             std::max(0.0f, std::min(ovClip.y + ovClip.w, bodyR.bottom()) - std::max(ovClip.y, bodyR.y))};
            if (bodyClip.z <= 0 || bodyClip.w <= 0) continue;
            if (gh.tab.address.empty() || gh.tab.address == "safarium://history") {
                const bool start = gh.tab.address.empty();
                auto& cached = start ? startPage : historyPage;
                if (!cached) {
                    cached.emplace();
                    drawNativePreview(start ? NativePreview::start : NativePreview::history, ctx, *cached, renderer);
                }
                appendPage(out, *cached, bodyR, bodyClip, ghostAlpha);
            } else {
                Vec4 pageBg = lerpVec4(Vec4::rgba(0.96f, 0.96f, 0.97f, ghostAlpha),
                                       Vec4::rgba(0.14f, 0.14f, 0.15f, ghostAlpha), dm);
                out.uiMainRects.push_back(makeRectCmd(ctx, cardR, gRadius, pageBg, {}, 0.0f, {}, 0.0f, 0.0f, bodyClip));
                if (gh.thumbnail) {
                    ImageStyle st;
                    st.layer = ImageLayer::Main;
                    st.scale = ImageScale::Stretch;
                    st.opacity = ghostAlpha;
                    const float scale = bodyR.w / gh.thumbnail.width();
                    const float sourceW = float(gh.thumbnail.width());
                    const float sourceY = std::min(underlap * sourceW / cb.w, float(gh.thumbnail.height() - 1));
                    const float sourceH = std::min(gh.thumbnail.height() - sourceY, bodyR.h / scale);
                    st.source = {0, sourceY, sourceW, sourceH};
                    st.clipRect = bodyClip;
                    st.radius = gRadius;
                    out.drawImage(gh.thumbnail, {bodyR.x, bodyR.y, bodyR.w, sourceH * scale}, st);
                }
            }
        }
    }
    auto visTabs = overviewVisibleTabs();
    std::vector<int> order(visTabs.size());
    for(int i=0;i<int(order.size());++i)order[i]=i;
    if(overviewAnimating_) {
        auto target=std::find(visTabs.begin(),visTabs.end(),pinchCard_);
        if(target!=visTabs.end()) {
            const int pos=int(target-visTabs.begin());
            std::erase(order,pos);order.push_back(pos);
        }
    }
    for (int slot : order) {
        int i = visTabs[slot];
        bool isZoomCard = overviewAnimating_ && (i == (pinchCard_ >= 0 ? pinchCard_ : bar_.selected));
        const Rect baseCardR = overviewVisualCardRect(slot, i, g);
        Rect cardR = xform(baseCardR);
        const float hh = Metrics::kOverviewCardHeaderH * kCur;
        Rect bodyR = {cardR.x, cardR.y + hh, cardR.w, std::max(4.0f, cardR.h - hh)};
        if (isZoomCard) bodyR = overviewZoomRect_;
        // The header travels with the page and emerges from under the toolbar.
        cardR = {bodyR.x,bodyR.y-hh,bodyR.w,bodyR.h+hh};
        if (cardR.right() < cb.x - 40.0f || cardR.x > vpW_ + 40.0f ||
            cardR.bottom() < pageTop() - 40.0f || cardR.y > vpH_ + 40.0f) {
            continue;
        }
        if (reflowing) coverOverviewLabels(out, firstLabel, cardR);
        bool hov = (!overviewAnimating_ && p > 0.95f) && cardR.contains(mouse_);
        float cardA = isZoomCard ? 1.0f : bgAlpha;
        const float startReveal = isZoomCard && liveBlur && bar_.tabs[i].address.empty() ? 1.f - p : 0.f;

        Vec4 cardBg = lerpVec4(Vec4::rgba(1.0f, 1.0f, 1.0f, cardA),
                               Vec4::rgba(0.173f, 0.173f, 0.180f, cardA), dm);
        Vec4 shadowCol = Vec4::rgba(0, 0, 0, 0.05f * p);
        cardBg.w *= 1.f - startReveal;
        out.uiMainRects.push_back(makeRectCmd(ctx, cardR, cardRadius, cardBg, {}, 0.0f, shadowCol,
                                              4.0f, 1.0f, ovClip));

        const auto icon = tabFavicon(i);
        if (bodyR.y > ovClip.y && cardR.y < vpH_) {
            Vec4 titleCol = lerpVec4(Vec4::rgba(0.15f, 0.15f, 0.17f, cardA),
                                     Vec4::rgba(1, 1, 1, 0.92f * cardA), dm);
            const float sidePad = (bar_.tabs.size() > 1 ? 26.f : 10.f);
            const auto domain = extractDomain(bar_.tabs[i].address);
            const float iconSpace = icon ? 19.f : 0.f;
            const float maxTitleW = std::max(16.f, baseCardR.w - sidePad * 2.f - iconSpace - 4.f);
            const std::string& rawTitle = bar_.tabs[i].title.empty() ? domain : bar_.tabs[i].title;
            const std::string fittedTitle = fitOverviewCardTitle(renderer, rawTitle, maxTitleW);
            const float left = std::max(cb.x, cardR.x + sidePad*kCur);
            const float top = std::max(ovClip.y, cardR.y);
            const float right = std::min(cb.right(), cardR.right() - sidePad*kCur);
            const float titleY = bodyR.y - hh * .5f;
            if (right > left) {
                const Vec4 titleClip{left, top, right-left, std::min(bodyR.y, vpH_)-top};
                const float titleX = cardR.center().x + iconSpace * kCur * .5f;
                if (iconSpace > 0) {
                    const float textW = renderer.measureTextWidth(fittedTitle, 12.f, FontWeight::Semibold);
                    icon.draw(out, {titleX - (textW*.5f + iconSpace)*kCur, titleY - 7*kCur, 14*kCur, 14*kCur},
                              dm >= .5f, 1, titleClip, cardA);
                }
                putTextCmd(ctx, out, fittedTitle, titleX, titleY, 12.0f, FontWeight::Semibold,
                           titleCol, 1, 1, titleClip, kCur);
            }

            if (bar_.tabs.size() > 1) {
                Rect closeR = {cardR.x + 6.0f * kCur, bodyR.y - (hh + 16.f*kCur)*.5f, 16.0f * kCur, 16.0f * kCur};
                Vec4 xCol = lerpVec4(Vec4::rgba(0, 0, 0, (hov ? 1.0f : 0.62f) * cardA),
                                     Vec4::rgba(1, 1, 1, (hov ? 1.0f : 0.76f) * cardA), dm);
                putTextCmd(ctx, out, "sf:xmark", closeR.center().x, closeR.center().y,
                           10.0f, FontWeight::Semibold, xCol, 1, 1, ovClip, kCur);
            }
        }

        Vec4 bodyClip = {std::max(ovClip.x, bodyR.x), std::max(ovClip.y, bodyR.y),
                         std::max(0.0f, std::min(ovClip.x + ovClip.z, bodyR.right()) - std::max(ovClip.x, bodyR.x)),
                         std::max(0.0f, std::min(ovClip.y + ovClip.w, bodyR.bottom()) - std::max(ovClip.y, bodyR.y))};
        if (bodyClip.z <= 0 || bodyClip.w <= 0) continue;
        if (bar_.tabs[i].address.empty() || bar_.tabs[i].address == "safarium://history") {
            const bool start=bar_.tabs[i].address.empty();
            auto& cached = startReveal > 0.f ? zoomStartPage : (start ? startPage : historyPage);
            if (!cached) {
                cached.emplace();
                drawNativePreview(start ? NativePreview::start : NativePreview::history, ctx, *cached, renderer, startReveal);
            }
            appendPage(out,*cached,bodyR,bodyClip,cardA);
        } else {
            if(i<int(webTabs_.size())&&webTabs_[i].tab){
                DrawList native;
                if(webTabs_[i].tab->drawNativePage(ctx,native,renderer,overviewPageRect())){
                    appendPage(out,native,bodyR,bodyClip,cardA);continue;
                }
            }
            Vec4 pageBg = lerpVec4(Vec4::rgba(0.96f, 0.96f, 0.97f, cardA),
                                   Vec4::rgba(0.14f, 0.14f, 0.15f, cardA), dm);
            out.uiMainRects.push_back(makeRectCmd(ctx, cardR, cardRadius, pageBg, {}, 0.0f, {}, 0.0f, 0.0f, bodyClip));
            if (i < int(webTabs_.size())) {
                hydrateThumbnailFromCache(i);
                if (!webTabs_[i].tab && (isZoomCard || !webTabs_[i].thumbnail) && WebEngine::shared().canCreateTabs())
                    ensureWebTabFor(i, bar_.tabs[i].address);
                if (webTabs_[i].tab) {
                    if (webTabs_[i].tab->consumeFrame(webTabs_[i].frame) && isMeaningfulThumbnailFrame(webTabs_[i].frame)) {
                        updateAndPersistThumbnail(i, false);
                        if (i != bar_.selected && !isZoomCard) releaseBackgroundTabFrame(i);
                    }
                    if (isZoomCard) {
                        requestOverviewReturnSnapshotIfNeeded(i);
                    } else if (!webTabs_[i].frame && (!webTabs_[i].thumbnail || webTabs_[i].thumbnailStale) && !webTabs_[i].failure.error()) {
                        requestSlotBackgroundSnapshot(i, false);
                    }
                }
            }
            const auto& preview = isZoomCard ? resolveOverviewReturnImage(i) : tabThumbnailImage(i);
            const auto& image = preview ? preview : tabThumbnailImage(i);
            if (image) {
                ImageStyle st;
                st.layer = ImageLayer::Main;
                st.scale = ImageScale::Stretch;
                st.opacity = cardA;
                // Exclude rows drawn behind the glass so visible page pixels
                // stay in place when switching to and from the live viewport.
                const float scale = bodyR.w / image.width();
                const float sourceW = float(image.width());
                const float sourceY = std::min(underlap * sourceW / cb.w, float(image.height() - 1));
                const float sourceH = std::min(image.height() - sourceY, bodyR.h / scale);
                st.source = {0, sourceY, sourceW, sourceH};
                st.clipRect = bodyClip;
                st.radius = cardRadius;
                Rect imageFrame{bodyR.x,bodyR.y,bodyR.w,sourceH*scale};
                out.drawImage(image, imageFrame, st);
                // Only the outer card corners are rounded. Fill the square
                // thumbnail/header seam without covering its rounded bottom.
                if (cardRadius > 0 && hh >= cardRadius) {
                    st.radius = 0;
                    st.clipRect.w = std::max(0.f, std::min(bodyClip.y + bodyClip.w, bodyR.y + cardRadius) - bodyClip.y);
                    if (st.clipRect.w > 0) out.drawImage(image, imageFrame, st);
                }
            } else {
                std::string dom = extractDomain(bar_.tabs[i].address);
                float iconSz = std::clamp(bodyR.w * 0.18f, 22.0f, 44.0f);
                Rect ir = {bodyR.center().x - iconSz * 0.5f, bodyR.center().y - iconSz * 0.7f, iconSz, iconSz};
                std::string mono = dom.empty() ? "W" : dom.substr(0, 1);
                if (icon) icon.draw(out, ir, dm >= .5f, 1, bodyClip, cardA);
                else drawDomainIcon(ctx, out, renderer, dom, mono, 0x007AFF, ir, iconSz * 0.22f, 1, bodyClip, cardA);
                putTextCmd(ctx, out, dom.empty() ? bar_.tabs[i].title : dom,
                           bodyR.center().x, ir.bottom() + 14.0f, 11.5f, FontWeight::Medium, tc.textSecondary, 1, 1, bodyClip);
            }
        }
    }

    if (overviewSearchEdit_.text.empty()) {
        const Rect basePlusR = overviewVisualPlusRect((int)visTabs.size(), g);
        Rect plusR = xform(basePlusR);
        if (reflowing) coverOverviewLabels(out, firstLabel, plusR);
        Vec4 plusBg = lerpVec4(Vec4::rgba(0.808f, 0.808f, 0.808f, bgAlpha),
                               Vec4::rgba(0.173f, 0.173f, 0.180f, bgAlpha), dm);
        Vec4 plusInk = lerpVec4(Vec4::rgba(0.365f, 0.365f, 0.380f, bgAlpha),
                                Vec4::rgba(0.596f, 0.596f, 0.616f, bgAlpha), dm);
        out.uiMainRects.push_back(makeRectCmd(ctx, plusR, cardRadius, plusBg, {}, 0.0f, {}, 0.0f, 0.0f, ovClip));
        const float plusSize = clampf(basePlusR.w * .15f, 34.f, 68.f);
        putTextCmd(ctx, out, "sf:plus", plusR.center().x, plusR.center().y, plusSize,
                   FontWeight::Regular, plusInk, 1, 1, ovClip, kCur);
    }

    float searchAlpha = clampf((p - 0.82f) / 0.18f, 0.0f, 1.0f);
    if (interactiveOverview_) searchAlpha = 0.f;
    else if (overviewAnimating_ && overviewReleaseVelocity_)
        searchAlpha = tabOverviewOpen_ ? clampf((overviewElapsed_ - .16f) / .12f, 0.f, 1.f) : 0.f;
    if (searchAlpha > 0.02f) {
        Rect sr = overviewSearchRect();
        const auto fill = lerpVec4(Vec4::rgba(.988f, .988f, .988f, searchAlpha), Vec4::rgba(1, 1, 1, .14f * searchAlpha), dm);
        const auto border = lerpVec4(Vec4::rgba(0, 0, 0, .14f * searchAlpha), Vec4::rgba(1, 1, 1, .18f * searchAlpha), dm);
        const auto icon = lerpVec4(Vec4::rgba(0, 0, 0, .45f * searchAlpha), Vec4::rgba(1, 1, 1, .75f * searchAlpha), dm);
        const auto ink = lerpVec4(Vec4::rgba(0, 0, 0, searchAlpha), Vec4::rgba(1, 1, 1, searchAlpha), dm);
        const auto placeholder = lerpVec4(Vec4::rgba(0, 0, 0, .44f * searchAlpha), Vec4::rgba(1, 1, 1, .62f * searchAlpha), dm);
        out.uiOverlayRects.push_back(makeRectCmd(ctx, sr, 13, fill, border, .5f));
        putTextCmd(ctx, out, "sf:magnifyingglass", sr.x + 14, sr.center().y, 11.5f, FontWeight::Medium, icon, 1, 2);
        overviewClearBtnRect_ = overviewSearchEdit_.text.empty() ? Rect{} : Rect{sr.right() - 23, sr.center().y - 8, 16, 16};
        const float right = overviewClearBtnRect_.w > 0 ? overviewClearBtnRect_.x : sr.right() - 8;
        const Vec4 clip{sr.x + 26, sr.y, std::max(0.f, right - sr.x - 26), sr.h};
        drawEditableTextContent(ctx, out, renderer, tc, sr, overviewSearchEdit_, "Search Tabs", overviewSearchFocused_,
                                sr.x + 26, 12, FontWeight::Regular, ink, placeholder, clip, 2, true);
        if (overviewClearBtnRect_.w > 0)
            putTextCmd(ctx, out, "sf:xmark.circle.fill", overviewClearBtnRect_.center().x, sr.center().y, 11.5f,
                       FontWeight::Regular, icon, 1, 2);
    }
}

void SafariumApp::drawFindBar(const ElementContext& ctx, DrawList& out, Renderer& renderer, const ThemeColors& tc) {
    if (webFullscreen_ || (!findBarOpen_ && !findBarHiding_) || findBarAlpha_ <= .01f) return;
    const Rect fb = findBarRect();
    const FindBarLayout row(fb);
    const float cy = fb.center().y;
    const bool dark = ctx.darkMode;
    // PageFindBarView clips the entire sliding host, including the field and focus ring.
    const Rect clip{fb.x, describedBannerBounds().bottom(), fb.w, Metrics::kFindBarH};
    const ScopedPopoverTransform slide(out, {{}, 1.f, findBarAlpha_}, clip);
    const Vec4 tint = dark ? Vec4::rgba(.145f, .145f, .155f, .86f) : Vec4::rgba(.990f, .992f, .996f, .90f);
    // The toolbar surface samples outside its clip. Limit its actual footprint too.
    const Rect visible{fb.x, clip.y, fb.w, fb.bottom() - clip.y};
    drawToolbarBackdrop(ctx, out, visible, false, 0, tint);
    auto ink = [dark](float alpha) { return Vec4::hex(dark ? 0xffffff : 0, alpha); };
    auto fill = [&](Rect r, float radius, Vec4 color) {
        out.uiOverlayRects.push_back(makeRectCmd(ctx, r, radius, color));
    };
    fill({fb.x, fb.y, fb.w, .5f}, 0, ink(dark ? .10f : .08f));
    fill({fb.x, fb.bottom() - .5f, fb.w, .5f}, 0, ink(dark ? .14f : .12f));

    findMatchPopup_.frame = row.match;
    findMatchPopup_.draw(ctx, out, &renderer);
    SearchBarConfig field{};
    field.fontSize = 12.5f;
    field.placeholder = "Search";
    field.glass.effectIsInteractive = false;
    field.showClearButton = false;
    field.focusRingColor = tc.accentBlue;
    field.focusRingWidth = 2.f;
    const bool hasQuery = !findBarEdit_.text.empty();
    std::string count;
    if (hasQuery && bar_.selected >= 0 && bar_.selected < int(webTabs_.size()) && webTabs_[bar_.selected].tab) {
        const auto& slot = webTabs_[bar_.selected];
        count = std::to_string(slot.findTotal > 0 ? std::max(1, slot.findActive) : 0) +
                " of " + std::to_string(slot.findTotal);
    }
    if (hasQuery) field.trailingInset = 18.f + renderer.measureTextWidth(count, 11.5f, FontWeight::Regular);
    drawGlassSearchBar(glassPress_.field(ctx, row.search), out, renderer, tc, row.search, findBarEdit_, findBarFocused_,
                       findBarFocusAnim_.value, field.placeholder, true, &field);
    const Vec4 border = ink(.14f);
    out.uiOverlayRects.push_back(makeRectCmd(ctx, row.search, 11.f, {}, border, .5f));
    if (hasQuery) {
        const bool down = uiPressKind_ == 4 && row.clear.inset(-3).contains(mouse_);
        putTextCmd(ctx, out, "sf:xmark.circle.fill", row.clear.center().x, cy, 13.f, FontWeight::Regular,
                   down ? tc.textPrimary : tc.textSecondary, 1, 2);
        if (!count.empty()) putTextCmd(ctx, out, count, row.clear.x - 6, cy, 11.5f, FontWeight::Regular, tc.textSecondary, 2, 2);
    }

    const bool navigating = uiPressKind_ == 1 || uiPressKind_ == 2;
    const Rect hit = navigating ? (uiPressKind_ == 1 ? row.prev : row.next) : row.nav;
    auto nav = glassPress_.button(ctx, hit, navigating);
    const Vec2 navOff = (nav.enabled && ctx.windowActive) ? nav.offset : Vec2{};
    drawGlassButtonFace(ctx, out, row.nav, nav, true);
    fill({row.nav.center().x - .25f + navOff.x, row.nav.y + 4 + navOff.y, .5f, row.nav.h - 8}, 0, border);
    putTextCmd(ctx, out, "sf:chevron.left", row.prev.center().x + navOff.x, cy + navOff.y, 10.5f, FontWeight::Semibold, tc.textPrimary, 1, 2);
    putTextCmd(ctx, out, "sf:chevron.right", row.next.center().x + navOff.x, cy + navOff.y, 10.5f, FontWeight::Semibold, tc.textPrimary, 1, 2);
    drawGlassCapsuleButton(ctx, out, row.done, "Done", glassPress_.button(ctx, row.done, uiPressKind_ == 3));
}

void SafariumApp::drawWebsiteSettingsPopover(const ElementContext& toolbar, DrawList& out, const ThemeColors& theme) {
    auto ctx = toolbar;
    auto tc = theme;
    if (ctx.darkMode) {
        tc.textPrimary = Vec4::hex(0xffffff, .96f);
        tc.textSecondary = Vec4::hex(0xffffff, .78f);
        tc.separator = Vec4::hex(0xffffff, .16f);
    }
    const auto box = websiteSettingsBoxRect();
    const auto beak = websiteSettingsTransform(box).anchor;
    const auto xf = drawToolbarPopover(ctx, out, box, beak, websiteSettingsAnim_.value);
    const ScopedPopoverTransform content(out, xf, box);
    putTextCmd(ctx, out, "When visiting " + websiteSettingsHost_ + ":", box.center().x, box.y + 23,
               13, FontWeight::Semibold, tc.textPrimary, 1, 2);
    for (float y : {100.f, 208.f})
        out.uiOverlayRects.push_back(makeRectCmd(ctx, {box.x + 16, box.y + y, 328, .5f}, 0, tc.separator));
    const char* labels[] = {"Page Zoom:","Auto-Play:","Pop-up Windows:","Camera:","Microphone:","Screen Sharing:","Location:"};
    const float rows[] = {112,142,172,220,250,280,310};
    for (int i = 0; i < 7; ++i)
        putTextCmd(ctx, out, labels[i], box.x + 136, box.y + rows[i] + 12, 13, FontWeight::Regular,
                   tc.textSecondary, 2, 2);
    layoutWebsiteSettingsPopups(box);
    GlassStyleOverride glass;
    applyDarkOverlayGlass(ctx, glass, OverlayMaterial::Menu);
    const Vec4 popupIdle = ctx.darkMode ? Vec4::rgba(1.f, 1.f, 1.f, .13f) : Vec4::rgba(0.f, 0.f, 0.f, .065f);
    const Vec4 popupPressed = ctx.darkMode ? Vec4::rgba(1.f, 1.f, 1.f, .21f) : Vec4::rgba(0.f, 0.f, 0.f, .12f);
    auto styleWsPopup = [&](PopUpButton& popup) {
        popup.contextMenu.glassStyle = glass;
        popup.config.idleColor = popupIdle;
        popup.config.pressedColor = popupPressed;
    };
    styleWsPopup(wsZoomPopup_);
    for (auto& popup : wsPolicyPopups_) styleWsPopup(popup);
    const char* checks[] = {"Enable content blockers", "Adaptive Dark Mode"};
    bool values[] = {wsContentBlockers_, wsAdaptiveDark_};
    CheckboxRadioConfig wsCheckCfg;
    wsCheckCfg.borderColor = Vec4::rgba(0.f, 0.f, 0.f, 0.f);
    for (int i = 0; i < 2; ++i) {
        const float p = wsCheckAnim_[i];
        const float t = prefersReducedMotion() ? (values[i] ? 1.f : 0.f) : (p * p * (3.f - 2.f * p));
        drawCheckbox(ctx, out, tc, box.x + 92, box.y + 44 + i * 25.f, values[i], checks[i],
                     {}, &wsCheckCfg, {}, false, true, t);
    }
    if (!wsZoomPopup_.isOpen()) wsZoomPopup_.draw(ctx, out, rendererRef_);
    for (auto& popup : wsPolicyPopups_) if (!popup.isOpen()) popup.draw(ctx, out, rendererRef_);
    if (wsZoomPopup_.isOpen()) wsZoomPopup_.draw(ctx, out, rendererRef_);
    for (auto& popup : wsPolicyPopups_) if (popup.isOpen()) popup.draw(ctx, out, rendererRef_);
}

void SafariumApp::drawStartPageEditPopover(const ElementContext& ctx, DrawList& out, Renderer& renderer, const ThemeColors& tc) {
    if (editPopoverAnim_.value <= 0.02f) return;
    Rect box = editPopoverBoxRect();
    Vec2 anchor = {startPageEditButtonRect().center().x, box.bottom() + 11.0f};
    PopoverTransform xf = drawToolbarPopover(ctx, out, box, anchor, editPopoverAnim_.value);

    const ScopedPopoverTransform content(out, xf, box);
    const Vec4 txt = tc.textPrimary;
    const Vec4 sec = tc.textSecondary;
    const Vec4 iconInk = ctx.darkMode ? Vec4::rgba(1, 1, 1, .84f) : Vec4::rgba(0, 0, 0, .84f);
    const Vec4 sep = ctx.darkMode ? Vec4::rgba(1, 1, 1, .14f) : Vec4::rgba(0, 0, 0, .09f);
    const auto rows = startSections();
    const bool movable = !privateMode_ || rows[start_page::RecentlyViewed].visible;
    putTextCmd(ctx, out, movable ? "Drag to Reorder" : "Sections", box.x + 16, box.y + 20,
               12.f, FontWeight::Semibold, sec, 0, 2);
    auto divider = [&](float y) {
        out.uiOverlayRects.push_back(makeRectCmd(ctx, {box.x + 16, box.y + y, box.w - 32, 1}, 0.f, sep));
    };
    if (rows[frequentRow].visible) {
        divider(rows[frequentRow].y - 34);
        putTextCmd(ctx, out, "Show in Suggestions", box.x + 16, box.y + rows[frequentRow].y - 16,
                   12.f, FontWeight::Semibold, sec, 0, 2);
    }
    divider(rows[backgroundRow].y - 10);
    auto drawRow = [&](int i) {
        if (!rows[i].visible) return;
        const bool checked = settingsStore_.data().*rows[i].preference;
        const float cy = box.y + (i < start_page::Count ? startRowY_[i].value : rows[i].y) + 1;
        const float lift = i < start_page::Count ? startRowLift_[i].value : 0;
        const bool pressed = popoverPressKind_ == 3 && popoverPressIndex_ == i;
        if (lift > .001f || pressed) {
            const Rect r{box.x + 9, cy - 4, box.w - 18, 25};
            const auto fill = ctx.darkMode ? Vec4::rgba(.31f,.31f,.33f,.96f) : Vec4::rgba(1,1,1,.96f);
            auto color = lerpVec4(sep, fill, lift);
            if (!pressed) color.w *= lift;
            out.uiOverlayRects.push_back(makeRectCmd(ctx, r, 7, color, {}, 0, Vec4::rgba(0,0,0,.16f * lift), 6, 2));
        }
        const float p = editCheckAnim_[i];
        const float t = prefersReducedMotion() ? (checked ? 1.f : 0.f) : (p * p * (3.f - 2.f * p));
        CheckboxRadioConfig editCheckCfg;
        editCheckCfg.uncheckedColor = ctx.darkMode ? Vec4::rgba(1, 1, 1, .14f) : Vec4::rgba(0, 0, 0, .09f);
        editCheckCfg.borderColor = Vec4::rgba(0, 0, 0, 0);
        ControlState state;
        state.pressed = pressed && startReorder_.source < 0;
        drawCheckbox(ctx, out, tc, box.x + 16.f, cy, checked, "", {}, &editCheckCfg, state, false, true, t);
        putTextCmd(ctx, out, rows[i].sym, box.x + 48.0f, cy + 8.0f, 13.0f, FontWeight::Regular, iconInk, 1, 2);
        putTextCmd(ctx, out, rows[i].title, box.x + 63.0f, cy + 8.0f, 13.0f, FontWeight::Regular, txt, 0, 2);
    };
    for (int i = 0; i < startSectionCount; ++i)
        if (i != startReorder_.source) drawRow(i);
    if (startReorder_.source >= 0) drawRow(startReorder_.source);

    Rect gallery = wallpaperGalleryRect(box);
    Vec4 clip = {gallery.x, gallery.y, gallery.w, gallery.h};
    bool customSelected = showBackgroundImg_ && !settingsStore_.data().customWallpaperPath.empty();
    Rect addTile = wallpaperGalleryTile(gallery, 0, wallpaperOffset_);
    if (addTile.right() > gallery.x) {
        const Vec4 addFill = ctx.darkMode ? Vec4::rgba(1, 1, 1, .10f) : Vec4::rgba(0, 0, 0, .08f);
        const Vec4 addBorder = customSelected ? tc.accentBlue : (ctx.darkMode ? Vec4::rgba(1, 1, 1, .14f) : Vec4::rgba(0, 0, 0, .10f));
        const Vec4 addPlus = ctx.darkMode ? Vec4::rgba(1, 1, 1, .70f) : Vec4::rgba(0, 0, 0, .70f);
        out.uiOverlayRects.push_back(makeRectCmd(ctx, addTile, 11.0f, addFill,
            addBorder, customSelected ? 2.5f : 1.0f, {}, 0.0f, 0.0f, clip));
        putTextCmd(ctx, out, "sf:plus", addTile.center().x, addTile.center().y,
                   18.0f, FontWeight::Medium, addPlus, 1, 2, clip);
    }

    for (int i = 0; i < (int)wallpapers_.size(); ++i) {
        Rect wpR = wallpaperGalleryTile(gallery, i + 1, wallpaperOffset_);
        if (wpR.right() <= gallery.x || wpR.x >= gallery.right()) continue;
        (void)renderer;
        auto wit = images_.find("wp_thumb:" + wallpapers_[i].id);
        if (wit == images_.end() || !wit->second) wit = images_.find("wp_full:" + wallpapers_[i].id);
        if (wit != images_.end() && wit->second) {
            ImageStyle st;
            st.layer = ImageLayer::Overlay;
            st.scale = ImageScale::Fill;
            st.radius = 11.0f;
            st.clipRect = clip;
            out.drawImage(wit->second, wpR, st);
        } else {
            out.uiOverlayRects.push_back(makeRectCmd(ctx, wpR, 11.0f, tc.borderedIdle, {},
                0.0f, {}, 0.0f, 0.0f, clip));
        }
        if (showBackgroundImg_ && !customSelected && selectedWallpaperIdx_ == i) {
            out.uiOverlayRects.push_back(makeRectCmd(ctx, wpR, 11.0f, Vec4::rgba(0, 0, 0, 0),
                tc.accentBlue, 2.5f, {}, 0.0f, 0.0f, clip));
        }
    }
}

void SafariumApp::syncSettingsToolbar(Rect sheet) {
    if (settingsToolbar_.model.items().empty()) {
        settingsToolbar_.model.identifier = "com.safarium.settings.preference.toolbar";
        settingsToolbar_.model.config.height = 48;
        settingsToolbar_.style.labelSize = 12;
        struct Pane { int tag; const char* label; const char* symbol; };
        constexpr Pane panes[] = {
            {0,"General","sf:gearshape"}, {6,"Tabs","sf:square.on.square"},
            {8,"AutoFill","sf:rectangle.and.pencil.and.ellipsis"}, {1,"Search","sf:magnifyingglass"},
            {7,"Security","sf:lock"}, {2,"Privacy","sf:hand.raised"}, {10,"AI","sf:sparkles"},
            {3,"Websites","sf:globe"}, {11,"Profiles","sf:person"}, {4,"Extensions","sf:puzzlepiece.extension"},
            {5,"Advanced","sf:gearshape.2"}, {9,"Developer","sf:wrench.and.screwdriver"}
        };
        for (const auto& pane : panes) {
            lg::ToolbarItem item;
            item.id = std::string("com.safarium.settings.") + pane.label;
            item.label = item.paletteLabel = item.toolTip = item.accessibilityLabel = pane.label;
            item.icon.symbol = pane.symbol;
            item.icon.size = 19;
            item.icon.weight = FontWeight::Regular;
            item.icon.opacity = 1;
            item.tag = pane.tag;
            item.selectable = true;
            item.movable = false;
            item.action = [this, tag = pane.tag]() {
                if (settingsTab_ == tag) return;
                setSettingsTab(tag);
            };
            settingsToolbar_.model.append(std::move(item));
        }
    }
    const bool developer = settingsStore_.data().showDevelopMenu;
    settingsToolbar_.setItemVisible("com.safarium.settings.Developer", developer);
    if (!developer && settingsTab_ == 9) setSettingsTab(5);
    for (const auto& item : settingsToolbar_.model.items()) {
        if (item.tag == settingsTab_) { settingsToolbar_.model.select(item.id); break; }
    }
    settingsToolbar_.frame = {sheet.x + 16, sheet.y + 42, std::max(0.f,sheet.w - 32), 48};
}

void SafariumApp::drawSettingsSheet(const ElementContext& ctx, DrawList& out, const ThemeColors& tc) {
    if (!settingsSheet_.isRendered()) return;
    settingsSheet_.content = [this, tc](const ElementContext& c, DrawList& dl, Rect sh, ControlState) {
        syncSettingsToolbar(sh);
        if (auto selected = settingsToolbar_.model.selectedItemIdentifier()) {
            if (const auto* item = settingsToolbar_.model.find(*selected))
                putTextCmd(c, dl, item->label, sh.center().x, sh.y + 22.0f, 14.5f,
                           FontWeight::Semibold, tc.textPrimary, 1, 2);
        }
        settingsToolbar_.draw(c, dl, rendererRef_);
        dl.uiOverlayRects.push_back(makeRectCmd(c, {sh.x + 16.0f, sh.y + 96.0f, sh.w - 32.0f, 0.5f}, 0.0f, tc.separator));
        const size_t textStart = dl.texts.size(), imageStart = dl.images.size();
        const size_t mainStart = dl.uiMainRects.size(), overlayStart = dl.uiOverlayRects.size();
        const size_t glassStart = dl.glassMain.size(), overlayGlassStart = dl.glassOverlay.size();

        if (settingsTab_ == 6) {
            layoutSettingsForms(sh);
            drawTabSettings(c, dl, tc, sh);
        } else if (settingsTab_ == 10 && rendererRef_) {
            layoutSettingsForms(sh);
            aiSettingsPane_.draw(c, dl, *rendererRef_, tc, sh, profile_->aiProviders, *profile_->aiGate, settingsStore_);
        } else if (settingsTab_ == 11 && rendererRef_) {
            layoutSettingsForms(sh);
            profilesSettingsPane_.draw(c, dl, *rendererRef_, tc, sh, profile_->profiles, bookmarksStore_, extensionStore_);
        } else if (settingsTab_ == 3) {
            layoutSettingsForms(sh);
            drawWebsiteSettingsPane(c, dl, tc, sh);
        } else if (settingsTab_ == 4) {
            layoutSettingsForms(sh);
            drawExtensionSettingsPane(c, dl, tc, sh);
        } else {
            drawSettingsForms(c, dl, tc, sh);
        }

        if (settingsUI_.helpBtn.frame.w > 0) settingsUI_.helpBtn.draw(c, dl);
        if (auxiliaryWindow_ == AuxiliaryWindow::None && settingsUI_.doneBtn.frame.w > 0)
            settingsUI_.doneBtn.draw(c, dl);
        if (auxiliaryWindow_ == AuxiliaryWindow::Settings && settingsPaneOpacity_.initialized && settingsPaneOpacity_.value < 1.f) {
            const float alpha = settingsPaneOpacity_.value;
            for (size_t i=textStart; i<dl.texts.size(); ++i) dl.texts[i].color.w *= alpha;
            for (size_t i=imageStart; i<dl.images.size(); ++i) dl.images[i].style.opacity *= alpha;
            const auto fadeRects = [alpha](auto& rects, size_t start) {
                for (size_t i=start; i<rects.size(); ++i) {
                    rects[i].fillColor.w *= alpha;
                    rects[i].borderColor.w *= alpha;
                    rects[i].shadowColor.w *= alpha;
                }
            };
            const auto fadeGlass = [alpha](auto& glass, size_t start) {
                for (size_t i=start; i<glass.size(); ++i) {
                    glass[i].transparency = 1.f - (1.f - glass[i].transparency) * alpha;
                }
            };
            fadeRects(dl.uiMainRects,mainStart); fadeRects(dl.uiOverlayRects,overlayStart);
            fadeGlass(dl.glassMain,glassStart); fadeGlass(dl.glassOverlay,overlayGlassStart);
        }
        if (settingsTab_ == 11 && rendererRef_ && profilesSettingsPane_.hasModalRendered())
            profilesSettingsPane_.drawModals(c, dl, *rendererRef_, tc, sh);
    };
    if (auxiliaryWindow_ == AuxiliaryWindow::Settings) {
        settingsSheet_.content(ctx, out, settingsSurfaceRect(), {});
        if (rendererRef_) settingsToolbar_.drawToolTip(ctx, out, *rendererRef_);
        return;
    }
    settingsSheet_.margin = std::clamp((vpH_-settingsSheet_.size.y)*.5f, 12.f, 68.f);
    settingsSheet_.draw(ctx, out);
    if (rendererRef_) settingsToolbar_.drawToolTip(ctx, out, *rendererRef_);
}

float SafariumApp::extensionPopoverAnchorX() const {
    return bar_.extensions.cell(activeExtensionPopoverIdx_).center().x;
}

Rect SafariumApp::extensionPopoverBoxRect() const {
    float w = popupWidth_, h = popupHeight_;
    const float anchorX = extensionPopoverAnchorX();
    float x = clampf(anchorX - w * 0.5f, 12.0f, std::max(12.0f, vpW_ - w - 12.0f));
    return {x, Metrics::kToolbarHeight + 8.0f, w, h};
}

void SafariumApp::drawExtensionPopover(const ElementContext& ctx, DrawList& out, const ThemeColors& tc) {
    float a = extensionPopoverAnim_.value;
    if (a <= .02f || (activeExtensionPopoverIdx_ < 0 && !closingExtensionPopover_)) return;
    ExtensionPopoverSnapshot visual;
    if (activeExtensionPopoverIdx_ >= 0) {
        visual.box = extensionPopoverBoxRect();
        visual.anchor = {extensionPopoverAnchorX(), visual.box.y - 4.f};
        const auto* extension = toolbarExtensionForSlot(activeExtensionPopoverIdx_);
        visual.title = extension ? extension->name : "Extension";
        if (extension && !extension->version.empty()) visual.version = "v" + extension->version;
    } else {
        visual = *closingExtensionPopover_;
    }
    const Rect box = visual.box;
    const auto xf = drawToolbarPopover(ctx, out, box, visual.anchor, a);
    const ScopedPopoverTransform content(out, xf, box);
    const Rect webR = box;
    if (extensionPopupTab_) {
        extensionPopupTab_->consumeFrame(extensionPopupFrame_);
    }
    if (extensionPopupFrame_) {
        ImageStyle st;
        st.layer = ImageLayer::Overlay;
        st.scale = ImageScale::Stretch;
        st.radius = 22.0f;
        st.opacity = 1.0f;
        out.drawImage(extensionPopupFrame_, webR, st);
    } else if (!extensionPopupTab_ && popupHeight_ == 100) {
        putTextCmd(ctx, out, "No popup is available for this extension.", webR.center().x, webR.y + 24,
                   12.5f, FontWeight::Regular, tc.textSecondary, 1, 2);
        const Rect remove{webR.center().x - 80, webR.y + 52, 160, 26};
        drawGlassCapsuleButton(ctx, out, remove, "Remove Extension", glassPress_.button(ctx, remove, popoverPressKind_ == 3));
    } else {
        putTextCmd(ctx, out, "Loading extension popup…", webR.center().x, webR.center().y,
                   12.5f, FontWeight::Regular, tc.textSecondary, 1, 2);
    }
}

void SafariumApp::drawClearHistorySheet(const ElementContext& ctx, DrawList& out, const ThemeColors& tc) {
    if (!clearHistorySheet_.isRendered()) return;
    clearHistorySheet_.content = [this, tc](const ElementContext& c, DrawList& dl, Rect sh, ControlState) {
        const bool compact = sh.w < 390.f;
        const float x = sh.x + (compact ? 20.f : 90.f);
        if (!compact) {
            if (auto icon = currentAppIcon()) {
                ImageStyle style;
                style.layer = ImageLayer::Overlay;
                style.scale = ImageScale::Fit;
                dl.drawImage(icon, {sh.x + 16, sh.y + 16, 60, 60}, style);
            } else {
                putTextCmd(c, dl, "sf:clock", sh.x + 46, sh.y + 46, 38, FontWeight::Regular, tc.textSecondary, 1, 2);
            }
        }
        putTextCmd(c, dl, "Clear History?", x, sh.y + 28, 15, FontWeight::Bold, tc.textPrimary, 0, 2);
        putTextCmd(c, dl, "This also removes cookies and website data", x, sh.y + 52,
                   12.5f, FontWeight::Regular, tc.textPrimary, 0, 2);
        putTextCmd(c, dl, "for all sites. You may need to sign in again.", x, sh.y + 69,
                   12.5f, FontWeight::Regular, tc.textPrimary, 0, 2);
        putTextCmd(c, dl, "Time range", x, sh.y + 106, 13, FontWeight::Medium, tc.textPrimary, 0, 2);
        clearHistoryRangePopup_.frame = {x + 88, sh.y + 93, sh.right() - x - 108, 26};
        historyActions_.draw(c, dl, sh, 26, 116);
        clearHistoryRangePopup_.draw(c, dl, rendererRef_);
    };
    drawBrowserSheet(clearHistorySheet_, ctx, out);
    if (clearHistoryHelpAlert_.isOpen()) clearHistoryHelpAlert_.draw(ctx,out,*rendererRef_);
}

void SafariumApp::drawJsDialogSheet(const ElementContext& ctx, DrawList& out, const ThemeColors&) {
    if (jsAlert_.isRendered() && rendererRef_) jsAlert_.draw(ctx, out, *rendererRef_);
}

void SafariumApp::drawFileDialogSheet(const ElementContext& ctx, DrawList& out, const ThemeColors& tc) {
    if (!fileDialogSheet_.isRendered()) return;
    if (importScan_) {
        const bool hasData = hasImportData();
        const float profileHeight = selectedBrowserProfiles_.size() > 1 ? 24 : 0;
        const float rows = hasData ? (48.f + (importItemCount(2) ? 24.f : 0.f) + (importItemCount(3) ? 24.f : 0.f)) : 0.f;
        const float detail = (bookmarkFileError_.empty() ? 0.f : 32.f) + (importJob_ ? 14.f : 0.f);
        fileDialogSheet_.size = {424, std::max(156.f, std::max(80.f, 45 + profileHeight + rows + detail) + 62)};
        fileDialogSheet_.margin = 68;
        fileDialogSheet_.content = [this, tc, hasData, profileHeight, rows](const ElementContext& c, DrawList& dl, Rect sh, ControlState) {
            // ImportDataWindowController.swift uses a 58pt app icon with a globe fallback.
            putTextCmd(c, dl, "sf:globe", sh.x + 51, sh.y + 51, 58 * .72f, FontWeight::Regular,
                       tc.textSecondary, 1, 2);
            const auto x = sh.x + 98;
            const bool accessOnly = importNeedsAccess() && !hasData;
            putTextCmd(c, dl, accessOnly ? "Disk Access Required" : importScanning_ || hasData ? "Select the items to import:" : "No Data Found",
                       x, sh.y + 28, 13.5f, FontWeight::Bold, tc.textPrimary, 0, 2);
            if (profileHeight) {
                putTextCmd(c, dl, "Profile:", x, sh.y + 55, 12.5f, FontWeight::Regular, tc.textSecondary, 0, 2);
                importProfilePopup_.frame = {x + 44, sh.y + 44, sh.w - 164, 22};
                importProfilePopup_.setEnabled(!importJob_);
                importProfilePopup_.draw(c, dl, rendererRef_);
            }
            const char* labels[] = {"Bookmarks", "History", "Reading List", "Extensions"};
            CheckboxRadioConfig checkbox;
            checkbox.labelFontSize = 13;
            checkbox.borderColor = Vec4::rgba(0.f, 0.f, 0.f, 0.f);
            int rowIndex = 0;
            if (hasData) for (int i = 0; i < 4; ++i) {
                auto count = importItemCount(i);
                if (i >= 2 && !count) continue;
                const float y = sh.y + 45 + profileHeight + rowIndex++ * 24;
                ControlState state; state.enabled = count > 0 && !importJob_;
                const auto label = std::string(labels[i]) + " (" + (count ? std::to_string(count) :
                    importNeedsAccess() ? "Requires Disk Access" : "None") + ")";
                const float p = importCheckAnim_[i];
                const float t = prefersReducedMotion() ? (importSelection_[i] ? 1.f : 0.f) : (p * p * (3.f - 2.f * p));
                drawCheckbox(c, dl, tc, x, y + 4, importSelection_[i], label, {}, &checkbox, state, false, true, t);
            }
            auto lines = wrapTextLines(bookmarkFileError_, 43, 2);
            for (size_t i = 0; i < lines.size(); ++i)
                putTextCmd(c, dl, lines[i], x, sh.y + 50 + profileHeight + rows + i * 15, 12,
                           FontWeight::Regular, tc.textSecondary, 0, 2);
            if (importJob_) {
                drawProgressTrack(c, dl, {x, sh.y + 77 + profileHeight + rows, sh.w - 120, 5},
                                  std::max(.08f, importJob_->progress()));
            }
            const bool enabled = accessOnly || std::any_of(std::begin(importSelection_), std::end(importSelection_),
                                                          [](bool selected) { return selected; });
            importActions_.primary.config.label = accessOnly ? "Open System Settings" : "Import";
            importActions_.draw(c, dl, sh, importNeedsAccess() && hasData ? 166.f : 0.f,
                                accessOnly ? 166.f : 78.f, enabled, bool(importJob_));
        };
        drawBrowserSheet(fileDialogSheet_, ctx, out);
        return;
    }
    fileDialogSheet_.style = {};
    fileDialogSheet_.size = {460.0f, 178.0f};
    fileDialogSheet_.margin = 68.0f;
    fileDialogSheet_.content = [this, tc](const ElementContext& c, DrawList& dl, Rect sh, ControlState) {
        std::string title = fileDialogReq_.title.empty() ? "Choose File to Upload" : fileDialogReq_.title;
        putTextCmd(c, dl, title, sh.x + 24.0f, sh.y + 28.0f, 14.5f, FontWeight::Bold, tc.textPrimary, 0, 2);
        const char* hint = choosingWallpaper_ ? "Enter the image file path:" : "Enter a file path to upload to the webpage:";
        if (bookmarkFile_==BookmarkFile::Import) hint="Enter a bookmarks file or browser profile folder path.";
        if (bookmarkFile_==BookmarkFile::Export) hint="Enter a new HTML file path for your favorites.";
        putTextCmd(c, dl, bookmarkFileError_.empty() ? hint : bookmarkFileError_,
                   sh.x + 24.0f, sh.y + 56.0f, 12.0f, FontWeight::Regular, tc.textSecondary, 0, 2);
        Rect inpR = {sh.x + 24.0f, sh.y + 88.0f, sh.w - 48.0f, 28.0f};
        dl.uiOverlayRects.push_back(makeRectCmd(c, inpR, 6.0f,
            c.darkMode ? Vec4::rgba(0,0,0,0.35f) : Vec4::rgba(1,1,1,0.94f),
            fileDialogInputFocused_ ? tc.accentBlue : tc.separator,
            fileDialogInputFocused_ ? 1.5f : 0.75f));
        std::string shown = fileDialogEdit_.text;
        putTextCmd(c, dl, ellipsizeLabel(shown, 56), inpR.x + 8.0f, inpR.center().y,
                   12.0f, FontWeight::Regular,
                   fileDialogEdit_.text.empty() ? tc.textSecondary : tc.textPrimary, 0, 2);
        Rect cancelR = {sh.right() - 190.0f, sh.bottom() - 38.0f, 78.0f, 26.0f};
        drawGlassCapsuleButton(c, dl, cancelR, "Cancel", glassPress_.button(c, cancelR, fileDialogPressKind_ == 5));
        Rect chooseR = {sh.right() - 104.0f, sh.bottom() - 38.0f, 84.0f, 26.0f};
        auto label = bookmarkFile_==BookmarkFile::Import ? "Import" : bookmarkFile_==BookmarkFile::Export ? "Save" : "Choose";
        drawGlassCapsuleButton(c, dl, chooseR, label, glassPress_.button(c, chooseR, fileDialogPressKind_ == 4), true);
    };
    fileDialogSheet_.draw(ctx, out);
}

// Keep the recessed track subtly muted on near-white pages in Glass mode
// while preserving active-tab and toolbar-button resting HDR identical to Default mode.
static void balanceLightToolbar(GlassCmdGPU& glass, float amount) {
    if (glass.darkMode || glass.shapeCount != 1 || glass.hdrDisplayHeadroom <= 1.02f) return;
    if (glass.refractionHeight == -1.f && glass.refractionAmount > 0.f) {
        const auto tint = Vec4::hex(0xf1f1f3, glass.fillColor.w);
        glass.fillColor = lerpVec4(glass.fillColor, tint, amount);
        // The recessed track has no bright outline on a white page.
        auto& peak = glass.hdrMaxHeadroom;
        peak = lerpf(peak, std::min(peak, 1.015f), amount);
    } else if (glass.refractionHeight > 0.f && glass.hdrRestingExposure > 1.f && !glass.menuSurface && glass.tabContact <= 0.f) {
        glass.shadowAlpha *= 1.f - .6f * amount;
    }
}

void SafariumApp::buildDrawList(DrawList& out, Renderer& renderer) {
    singleTabPopupReady_ = false;
    drewFavorites_ = false;
    ensureAssetsLoaded(renderer);
    out.clear();
    out.backdrop.viewportW = vpW_;
    out.backdrop.viewportH = vpH_;
#ifdef __APPLE__
    ensureOwnTabWindowHandle();
    struct ScopedMacUnderlaySync {
        DrawList& dl;
        uintptr_t winHandle;
        bool& prevPunchout;
        uintptr_t previousPreview;
        uintptr_t& currentPreview;
        ~ScopedMacUnderlaySync() {
            // Also retire the view on frames that skip drawing the toolbar entirely.
            if (previousPreview && previousPreview != currentPreview)
                syncMacNativePreviewGlass(previousPreview, {}, false);
            const bool hasPunchout = dl.underlayPunchoutRect.w > 0.f && dl.underlayPunchoutRect.h > 0.f;
            if (!hasPunchout && winHandle != 0) {
                hideMacNativeWebUnderlay(winHandle);
            }
            prevPunchout = hasPunchout;
        }
    };
    const bool inOverviewNow = tabOverviewOpen_ || overviewAnimating_ || overviewCardProgress_ > 0.002f;
    if (inOverviewNow && !overviewWasActive_) {
        overviewExitCoverFrames_ = 0;
        if (prevHadUnderlayPunchout_) overviewEnterUnderlayHoldFrames_ = 2;
    } else if (!inOverviewNow && overviewWasActive_) {
        overviewEnterUnderlayHoldFrames_ = 0;
        overviewExitCoverFrames_ = 3;
    }
    overviewWasActive_ = inOverviewNow;
    if (overviewEnterUnderlayHoldFrames_ > 0) --overviewEnterUnderlayHoldFrames_;
    if (overviewExitCoverFrames_ > 0) --overviewExitCoverFrames_;

    // Metal covers the native child during a history swipe, reload hold, or Tab Overview handoff.
    // Hiding the underlay before the first opaque Metal frame presents, or punching through before
    // the restored underlay commits, exposes the behind-window backdrop for one frame.
    const bool holdingReloadCover = bar_.selected >= 0 && bar_.selected < int(webTabs_.size()) &&
        ((webTabs_[bar_.selected].reloadHold && webTabs_[bar_.selected].reloadHoldFrame) ||
         time_ < webTabs_[bar_.selected].nativeRevealUntil) &&
        !webFullscreen_ && !webTabs_[bar_.selected].failure.error();
    const bool holdOverviewUnderlay = overviewEnterUnderlayHoldFrames_ > 0 || overviewExitCoverFrames_ > 0;
    // A previous tab or navigation can still have a cover when the user
    // pinches straight back into the grid. Its live child must not show
    // through the translucent overview after the entry handoff.
    const bool keepPageBehindCover = !inOverviewNow && (swipe_.visuals() || holdingReloadCover);
    ScopedMacUnderlaySync macUnderlayGuard{
        out,
        (auxiliaryWindow_ != AuxiliaryWindow::None || keepPageBehindCover || holdOverviewUnderlay) ? 0 : tabWindowHandle_,
        prevHadUnderlayPunchout_, std::exchange(nativePreviewWindow_, 0), nativePreviewWindow_};
#endif
    if ((overviewReturn_.slot || overviewReturnSnapshotSlotId_) &&
        !tabOverviewOpen_ && !overviewAnimating_ && overviewExitCoverFrames_ == 0) {
        clearOverviewReturnCache();
    }

    ThemeColors tc = makeThemeColors(darkMix_.value >= 0.5f);
    ElementContext ctx{};
    ctx.vpW = vpW_;
    ctx.vpH = vpH_;
    ctx.time = time_;
    ctx.mouse = mouse_;
    ctx.darkMode = (darkMix_.value >= 0.5f);
    ctx.pointerDown = pointerDown_;
    ctx.showButtonFocusRings = false;
    ctx.windowActive = bar_.active();
    ctx.reducedMotion = prefersReducedMotion();
#ifdef __APPLE__
    if (!ctx.windowActive && profile_->nativeLifecycle)
        ctx.windowActive = extensions::ownsActivePanel(this);
#endif
    ctx.displayHeadroom = displayHeadroom();
    const auto& popoverCtx = ctx;
    auto finishMenus = [&] {
        const size_t firstBorder = out.uiOverlayRects.size();
        finishMenuOverlays(popoverCtx, out);
        if (!menuDismissal_) menuDismissal_ = std::make_unique<MenuDismissal>();
        menuDismissal_->finish(ctx, out, firstBorder);
    };
    const auto menuCtx = contextMenuAppearance(popoverCtx);
    auto drawWebMenu = [&] {
        if (!webContextMenu_.isOpen()) return;
        auto webCtx = ctx;
        webCtx.darkMode = webMenuDark_;
        webContextMenu_.draw(contextMenuAppearance(webCtx), out, &renderer);
    };
    if (privateLocked_) {
        if (menuDismissal_) menuDismissal_->clear();
        drawPrivateLock(ctx, out, renderer);
        finishMenuOverlays(popoverCtx, out);
        updateDisplayIdleState();
        return;
    }
    if (welcome_ && welcome_->drawFilm(ctx, out)) {
        if (bar_.lights.visible)
            drawTrafficLights(ctx, out, bar_.lights, mouse_.x < 80 && mouse_.y < 34, welcomeTrafficPress_);
        updateDisplayIdleState();
        return;
    }
    if (auxiliaryWindow_ != AuxiliaryWindow::None) {
        out.backdropRects.push_back(makeRectCmd(ctx, {0,0,vpW_,vpH_}, 0,
            ctx.darkMode ? Vec4::hex(0x242424) : Vec4::hex(0xfdfdfd)));
        if (auxiliaryWindow_ == AuxiliaryWindow::Settings) {
            drawSettingsSheet(ctx, out, tc);
            websiteData_.draw(ctx, out, renderer, tc);
            drawClearHistorySheet(ctx, out, tc);
        } else drawPrivacyReportSheet(ctx, out, tc);
        if (permissionAlert_.isRendered()) permissionAlert_.draw(ctx, out, renderer);
    if (isDownloadPromptOpen()) drawDownloadPermissionDialog(ctx, out, renderer);
        drawDescribePanel(ctx,out,renderer);
        drawDescribedEditor(ctx,out,renderer,tc);
        if (addExtensionsMenu_.isOpen()) addExtensionsMenu_.draw(menuCtx,out,&renderer);
        if (extensionManagementAlert_.isRendered()) extensionManagementAlert_.draw(ctx,out,renderer);
        if (privatePreferenceAlert_.isRendered()) privatePreferenceAlert_.draw(ctx, out, renderer);
        if (settingsUI_.helpAlert.isRendered()) settingsUI_.helpAlert.draw(ctx, out, renderer);
        drawTrafficLights(ctx, out, windowCfg_.trafficLights, mouse_.x < 80 && mouse_.y < 34, auxiliaryTrafficPress_);
        finishMenus();
        return;
    }

#ifdef __APPLE__
    constexpr float chromeRestoreDuration = .20f;
    const float restoreElapsed = time_ - fullscreenExitDeadline_;
    if (fullscreenExitFrame_) {
        const int idx = findTabIndexBySlotId(fullscreenExitSlot_);
        if (idx < 0 || idx != bar_.selected || !webTabs_[idx].tab || webTabs_[idx].failure.error() ||
            tabOverviewOpen_ || restoreElapsed >= chromeRestoreDuration) {
            fullscreenExitFrame_ = {};
        } else if (restoreElapsed < 0.f) {
            auto& slot = webTabs_[idx];
            slot.tab->consumeFrame(slot.frame);
            ImageStyle style;
            style.layer = ImageLayer::Backdrop;
            style.scale = ImageScale::Stretch;
            out.drawImage(fullscreenExitFrame_, {0, 0, vpW_, vpH_}, style);
            return;
        }
    }
#endif
    nativeLiveToolbarActive_ = false;
    nativeLiveToolbarOverlay_ = false;
    nativeLiveToolbarBounds_ = {};
    bar_.nativeToolbarBackdrop = false;
    std::optional<Vec4> webChromeColor;
    if (webFullscreen_ && !activeTabIsStartPage() && !activeTabIsHistoryPage()) {
#ifdef __APPLE__
        if (tabWindowHandle_ != 0) hideMacNativeToolbarBackdrop(tabWindowHandle_);
#endif
        bar_.dismissTabPreview();
        drawWebView(ctx, out, webChromeColor);
        drawJsDialogSheet(ctx, out, tc);
        drawFileDialogSheet(ctx, out, tc);
        drawWebMenu();
        if (permissionAlert_.isRendered()) permissionAlert_.draw(ctx, out, renderer);
        finishMenus();
        return;
    }

    drawBackdrop(ctx, out, renderer);

    const float overviewBlend = (tabOverviewOpen_ && !overviewAnimating_)
        ? 1.0f
        : (overviewAnimating_ || overviewCardProgress_ > 0.002f)
            ? clampf(overviewCardProgress_, 0.0f, 1.0f)
            : 0.0f;
    const int sampleIdx = (overviewAnimating_ && pinchCard_ >= 0 && pinchCard_ < int(bar_.tabs.size()))
        ? pinchCard_ : bar_.selected;
    const bool sampleIsStart = sampleIdx >= 0 && sampleIdx < int(bar_.tabs.size()) && bar_.tabs[sampleIdx].address.empty();
    const bool sampleIsHistory = sampleIdx >= 0 && sampleIdx < int(bar_.tabs.size()) && bar_.tabs[sampleIdx].address == "safarium://history";
    const bool sampleIsWeb = sampleIdx >= 0 && sampleIdx < int(bar_.tabs.size()) && !sampleIsStart && !sampleIsHistory;
    if (!tabOverviewOpen_ && !overviewAnimating_) {
        if ((sampleIsStart || sampleIsHistory) && swipe_.visuals() && sampleIdx < int(webTabs_.size())) {
            drawSwipe(ctx, out, webBounds(), webTabs_[sampleIdx]);
        } else if (activeTabIsStartPage()) {
            const float reveal = out.backdrop.style == uint32_t(BackdropStyle::BehindWindowBlur) ? 1.f : 0.f;
            if (!welcome_) drawStartPage(ctx, out, renderer, tc, reveal);
            else if (const float alpha = welcome_->pageOpacity(); alpha > .001f) {
                const auto before = out.backdropRects.size();
                const ScopedPopoverTransform fade(out, {{}, 1, alpha});
                drawStartPage(ctx, out, renderer, tc, reveal);
                // The Start Page promotes its scrollable rectangles to the backdrop.
                for (size_t i = before; i < out.backdropRects.size(); ++i) {
                    auto& rect = out.backdropRects[i];
                    rect.fillColor.w *= alpha;
                    rect.borderColor.w *= alpha;
                    rect.shadowColor.w *= alpha;
                }
            }
        } else if (activeTabIsHistoryPage()) {
            drawHistoryPage(ctx, out, renderer, tc);
        } else {
            drawWebView(ctx, out, webChromeColor);
        }
    }
    // Sample after drawWebView consumes the latest CEF paint. Toolbar
    // contrast and the backdrop must describe the same frame during recoil.
    Vec4 rawPageTop = (!webFullscreen_ && sampleIsStart && !startWallpaper())
        ? Vec4::hex(0xDFDFE1)
        : (ctx.darkMode ? Vec4::hex(0x161618) : Vec4::hex(0xffffff));
    bool sampledTop = false;
    if (!webFullscreen_ && sampleIsStart && !startWallpaper() && !privateMode_ && profile_ && profile_->profiles.isEnabled()) {
        if (const auto* prof = profile_->profiles.activeOrDefault(activeProfileId_);
            prof && !prof->isPersonal() && prof->colorHex != 0) {
            const Vec4 base = Vec4::hex(prof->colorHex);
            rawPageTop = lerpVec4(lerpVec4(base, Vec4::hex(0xdce2e6), 0.16f),
                                  lerpVec4(base, Vec4::hex(0x1c1c1e), 0.62f), darkMix_.value);
            sampledTop = true;
        }
    }
    if (!webFullscreen_ && sampleIsWeb && sampleIdx < int(webTabs_.size())) {
        const auto& slot = webTabs_[sampleIdx];
        if (slot.pageBackground.w > 0.f) {
            rawPageTop = slot.pageBackground;
            sampledTop = true;
        }
        if (slot.readerMode) {
            rawPageTop = readerSurround();
            sampledTop = true;
        } else if (webChromeColor && sampleIdx == bar_.selected) {
            rawPageTop = *webChromeColor;
            sampledTop = true;
        } else if (const Image& edgeImg = slot.frame ? slot.frame : slot.thumbnail) {
            const int topDirtyMinY = (slot.tab && edgeImg.hasNativeSurface()) ? slot.tab->lastPaintDirtyMinY() : 0;
            bool nativeScaleMismatch = false;
#ifdef __APPLE__
            if (slot.tab && slot.tab->hasNativeChildView() && edgeImg.hasNativeSurface()) {
                const auto cap = macCaptureViewport(*edgeImg.nativeSurface());
                const float vpScale = slot.viewport.scale > .01f ? slot.viewport.scale : slot.viewportScale;
                if (cap.scale > 0.01f && vpScale > 0.01f && std::abs(cap.scale - vpScale) > 0.01f)
                    nativeScaleMismatch = true;
            }
#endif
            const bool skipTopReadback = pinch_.active() || slot.pinchMetricsPending || slot.viewport.pinching ||
                overshoot_.value < 0.999f || overshoot_.returning || nativeScaleMismatch;
            rawPageTop = webTopEdgeColor(edgeImg, rawPageTop, 0.f, topDirtyMinY,
                                         slotTopEdgeKey(this, slot.slotId, slot.navigationRevision),
                                         skipTopReadback);
            sampledTop = true;
        }
    }

    if (!webChromeColor || swipe_.visuals()) {
        toolbarReflection_.reset();
        toolbarEdge_ = {};
    }
    ElementContext pageToolbarCtx = ctx;
    if (!webFullscreen_ && sampledTop) {
        pageToolbarCtx.adaptToBackdrop(rawPageTop);
        if (toolbarReflection_.active()) pageToolbarCtx.darkMode = toolbarReflection_.dark();
        if (sampleIsWeb && sampleIdx < int(webTabs_.size()) && !swipe_.visuals()) {
            auto& slot = webTabs_[sampleIdx];
            if (auto fixed = fixedToolbarAppearance(slot)) pageToolbarCtx.darkMode = *fixed;
            if (!slot.readerMode) slot.toolbarDark = pageToolbarCtx.darkMode;
            slot.darkPage = pageToolbarCtx.darkMode;
        }
    }
    // A different card can be expanding under the cursor. Its toolbar color
    // belongs to the destination, while the grid keeps its existing tint.
    if (!overviewAnimating_) overviewDark_.reset();
    if (tabOverviewOpen_ && !overviewDark_) overviewDark_ = pageToolbarCtx.darkMode;
    const bool overviewDark = overviewDark_.value_or(pageToolbarCtx.darkMode);
    const Vec4 ovBase = overviewDark
        ? Vec4::rgba(0.110f, 0.110f, 0.118f, 1.0f)
        : Vec4::rgba(0.894f, 0.894f, 0.894f, 1.0f);

    if (tabOverviewOpen_ || overviewAnimating_ || overviewCardProgress_ > 0.002f) {
        // Retain the page color near the live viewport, then expose the backdrop
        // under the overview toolbar as the card shrinks.
        if (!webFullscreen_ && !sampleIsStart && overviewBlend < 1.f) {
            const Rect cb = contentBounds();
            auto pageColor = rawPageTop;
            pageColor.w *= 1.f - overviewBlend;
            out.backdropRects.push_back(makeRectCmd(ctx, {cb.x, 0.f, cb.w, pageTop()}, 0.f, pageColor));
        }
        ElementContext overviewCtx = ctx;
        overviewCtx.darkMode = overviewDark;
        drawTabOverview(overviewCtx, out, renderer, makeThemeColors(overviewDark));
    }

    ElementContext toolbarCtx = ctx;
    const auto& toolbarPrefs = settingsStore_.data();
    const bool refractiveGlass = toolbarPrefs.refractiveGlassToolbar;
    toolbarCtx.frostedToolbar = !refractiveGlass;
    const float frost = toolbarPrefs.refractiveGlassFrost;
    if (refractiveGlass && toolbarPrefs.disableToolbarGlassHDR) {
        toolbarCtx.enableHoverHdrShine = false;
        toolbarCtx.enablePressHdrShine = false;
        toolbarCtx.hdrMaxHeadroom = 1.0f;
        toolbarCtx.displayHeadroom = 1.0f;
        toolbarCtx.hdrRestingExposure = 1.0f;
        toolbarCtx.hdrRestingRimStrength = 0.0f;
        toolbarCtx.hdrRestingSheenOpacity = 0.0f;
    }

    Vec4 topColor = rawPageTop;
    if (!webFullscreen_ && sampledTop) {
        Vec4 effectiveTop = overviewBlend > 0.001f ? lerpVec4(rawPageTop, ovBase, overviewBlend) : rawPageTop;
        toolbarCtx.adaptToBackdrop(effectiveTop);
        toolbarCtx.darkMode = pageToolbarCtx.darkMode;
        topColor = effectiveTop;
    } else if (!webFullscreen_ && overviewBlend > 0.001f) {
        Vec4 effectiveTop = lerpVec4(rawPageTop, ovBase, overviewBlend);
        toolbarCtx.adaptToBackdrop(effectiveTop);
        topColor = effectiveTop;
    } else if (!webFullscreen_ && sampleIsStart && !startWallpaper()) {
        toolbarCtx.darkMode = false;
    }

    // Match the toolbar's light/dark mode while keeping the sidebar opaque and untinted.
    ElementContext sidebarCtx = ctx;
    sidebarCtx.darkMode = toolbarCtx.darkMode;
    ThemeColors sidebarTc = makeThemeColors(sidebarCtx.darkMode);
    if (!sidebarCtx.darkMode) sidebarTc.sidebarBg = Vec4::hex(0xEDECEB, 1.f);
    sidebarTc.sidebarBg.w = 1.f;
    drawSidebar(sidebarCtx, out, renderer, sidebarTc);

    bar_.sidebarVisible = (currentSidebarProgress() > 0.005f);
    bar_.sidebarInset = currentSidebarVisibleW();
    bar_.layout(vpW_, vpH_);
    bar_.showFullWebsiteAddress = settingsStore_.data().showFullWebsiteAddress;
    {
        const bool selDark = toolbarCtx.darkMode || bar_.privateMode;
        Vec4 selColor = selDark ? Vec4::hex(0x2e587d) : Vec4::hex(0xb4d7ff);
#ifdef __APPLE__
        static float cachedTime[2] = {-10.f, -10.f};
        static Vec4 cachedColor[2] = {Vec4::hex(0xb4d7ff), Vec4::hex(0x2e587d)};
        static bool cachedValid[2] = {false, false};
        const int idx = selDark ? 1 : 0;
        if (!cachedValid[idx] || std::abs(time_ - cachedTime[idx]) >= 0.5f) {
            float sr = 0.f, sg = 0.f, sb = 0.f;
            if (macSystemTextSelectionColor(selDark, sr, sg, sb)) {
                cachedColor[idx] = Vec4::rgba(sr, sg, sb, 1.f);
                cachedValid[idx] = true;
            }
            cachedTime[idx] = time_;
        }
        if (cachedValid[idx]) selColor = cachedColor[idx];
#endif
        bar_.addressSelectionColor = selColor;
    }
    bar_.showTabPreviews = !notifyPanel_.isOpen() && !describeSheet_.isOpen() && !describedEditorSheet_.isOpen() &&
        !extensionManagementAlert_.isOpen() && !customizeSheet_.isOpen() && !privacyPopoverOpen_ && !tabOverviewOpen_ && !settingsSheetOpen_ && !privacySheetOpen_ &&
        !favoriteSheet_.isOpen() && !isFileDialogOpen() && !browserPromptOpen() && !isPermissionDialogOpen() &&
        !clearHistorySheetOpen_ && !startMenu_.isOpen() && !editPopoverOpen_ && !websiteSettingsOpen_;
    if (!bar_.showTabPreviews) bar_.dismissTabPreview();
    layoutAlternateTabs();
    verticalRail_.setPreviewEnabled(bar_.showTabPreviews);
    // The vertical rail and toolbar form one L. Keep their glass passes
    // adjacent so the traffic lights never receive two layers of tint.
    const Rect rail{currentSidebarVisibleW(), 0.f, railWidth_, vpH_};
    const float white = std::min({topColor.x, topColor.y, topColor.z});
    const float lightGlass = sampledTop && sampleIsWeb && refractiveGlass && toolbarCtx.windowActive &&
        toolbarCtx.displayHeadroom > 1.02f && bar_.tabLayout == "compact" && !webFullscreen_
        ? clampf((white - .82f) / .13f, 0.f, 1.f) * (1.f - overviewBlend) : 0.f;
    if (rail.w > 0 && !webFullscreen_ && (sampleIsWeb || overviewBlend > .001f))
        out.backdropRects.push_back(makeRectCmd(ctx, rail, 0.f, topColor));
#ifdef __APPLE__
    const bool useNativeLiveToolbar = nativeLiveToolbarActive_ && !webFullscreen_ &&
        overviewBlend < 0.005f && sampleIsWeb && tabWindowHandle_ != 0 &&
        sampleIdx >= 0 && sampleIdx < int(webTabs_.size());
#else
    const bool useNativeLiveToolbar = false;
#endif
    bar_.nativeToolbarBackdrop = useNativeLiveToolbar;
#ifdef __APPLE__
    if (useNativeLiveToolbar) {
        auto& activeSlot = webTabs_[sampleIdx];
        if (activeSlot.hasFullWidthOpaqueStickyHeader) activeSlot.stickyHeaderSettled = true;
        const Rect cb = contentBounds();
        const float topBarH = toolbarBackdropBottom();
        MacToolbarBackdropParams params;
        params.x = nativeLiveToolbarBounds_.x;
        params.y = 0.f;
        params.w = nativeLiveToolbarBounds_.w;
        params.topBarH = topBarH;
        params.slotId = activeSlot.slotId;
        params.r = topColor.x;
        params.g = topColor.y;
        params.b = topColor.z;
        params.hasFixedHeader = !activeSlot.readerMode && (refractiveGlass
            ? activeSlot.hasDomFixedHeader : activeSlot.hasFullWidthOpaqueStickyHeader);
        params.fixedR = activeSlot.domFixedHeaderColor.x;
        params.fixedG = activeSlot.domFixedHeaderColor.y;
        params.fixedB = activeSlot.domFixedHeaderColor.z;
        params.fixedA = activeSlot.domFixedHeaderColor.w;
        params.darkMode = toolbarCtx.darkMode;
        params.refractive = refractiveGlass;
        params.frost = frost;
        params.disableHDR = toolbarPrefs.disableToolbarGlassHDR;
        params.overlayOpaque = nativeLiveToolbarOverlay_;
        params.reducedMotion = prefersReducedMotion();
        params.atRest = !activeSlot.readerMode && !activeSlot.hasDomFixedHeader &&
            !activeSlot.domFixedOverlay && !activeSlot.viewport.viewportOverlay &&
            activeSlot.hasDomEdgeColor && activeSlot.pageBackground.w > 0.f && activeSlot.viewport.y <= 0.5f;
        syncMacNativeToolbarBackdrop(tabWindowHandle_, params);
        const Vec4 sideTint = refractiveGlass
            ? (toolbarCtx.darkMode ? Vec4::hex(0x1c1c1e, .10f) : Vec4::hex(0xededf0, .06f))
            : DefaultToolbarReflection::tint(topColor, toolbarCtx.darkMode);
        if (nativeLiveToolbarBounds_.x > cb.x + 0.5f) {
            drawToolbarBackdrop(toolbarCtx, out, {cb.x, 0.f, nativeLiveToolbarBounds_.x - cb.x, topBarH},
                                refractiveGlass, frost, sideTint, 1.f, ToolbarReflection::Top);
        }
        if (nativeLiveToolbarBounds_.right() < cb.right() - 0.5f) {
            drawToolbarBackdrop(toolbarCtx, out, {nativeLiveToolbarBounds_.right(), 0.f,
                                cb.right() - nativeLiveToolbarBounds_.right(), topBarH},
                                refractiveGlass, frost, sideTint, 1.f, ToolbarReflection::Top);
        }
        if (rail.w > 0) {
            drawToolbarBackdrop(toolbarCtx, out, rail, refractiveGlass, frost, sideTint, 1.f, ToolbarReflection::Side);
        }
    } else if (tabWindowHandle_ != 0) {
        hideMacNativeToolbarBackdrop(tabWindowHandle_);
    }
#endif
    if (!useNativeLiveToolbar && !webFullscreen_ && overviewBlend < 0.995f) {
        const Rect cb = contentBounds();
        const float topBarH = toolbarBackdropBottom();
        auto drawChrome = [&](Vec4 tint, float opacity) {
            drawToolbarBackdrop(toolbarCtx, out, {cb.x, 0.f, cb.w, topBarH}, refractiveGlass, frost, tint,
                                opacity, ToolbarReflection::Top);
            if (rail.w > 0)
                drawToolbarBackdrop(toolbarCtx, out, rail, refractiveGlass, frost, tint, opacity, ToolbarReflection::Side);
        };
        const float barFade = 1.0f - overviewBlend;
        if (sampleIsWeb) {
            Vec4 tint;
            if (refractiveGlass) {
                tint = toolbarCtx.darkMode ? Vec4::hex(0x1c1c1e, .10f) : Vec4::hex(0xededf0, .06f);
            } else {
                const WebTabSlot* webSlot = (sampleIdx >= 0 && sampleIdx < int(webTabs_.size())) ? &webTabs_[sampleIdx] : nullptr;
                const bool exactOpaqueHeader = webSlot && !webSlot->readerMode && webSlot->hasFullWidthOpaqueStickyHeader;
                const bool canvas = webSlot && !webSlot->readerMode && !webSlot->hasDomFixedHeader &&
                    !webSlot->domFixedOverlay && !webSlot->viewport.viewportOverlay &&
                    webSlot->pageBackground.w > 0.f;
                // A uniform fill would hide the horizontal bands sampled by
                // documentTopColors on a nonuniform page at rest.
                if (exactOpaqueHeader || (canvas && webSlot->hasDomEdgeColor && webSlot->viewport.y <= .5f)) {
                    tint = Vec4::rgba(topColor.x, topColor.y, topColor.z, 1.0f);
                } else if (canvas && webSlot->viewport.y > .5f) {
                    tint = Vec4::rgba(topColor.x, topColor.y, topColor.z, 0.84f);
                } else {
                    tint = toolbarReflection_.active() ? toolbarReflection_.fill()
                        : DefaultToolbarReflection::tint(topColor, toolbarCtx.darkMode);
                }
            }
            drawChrome(tint, barFade);
        } else if (sampleIsStart) {
            // Content can flow under chrome during elastic displacement even
            // when the entire Start Page fits and its bounded offset is zero.
            const float fade = clampf(startPageVisualScrollY() / 24.f, 0.f, 1.f) * barFade;
            // On the plain Start Page the toolbar is slightly lighter than
            // the window material. Hand it off to the existing scroll edge.
            if (out.backdrop.style == uint32_t(BackdropStyle::BehindWindowBlur) && fade < barFade) {
                auto fill = makeRectCmd(toolbarCtx, {cb.x, 0.f, cb.w, topBarH}, 0.f,
                                        Vec4::hex(0xffffff, .29f * (barFade - fade)));
                fill.clipRect = {fill.x, fill.y, fill.w, fill.h};
                out.backdropRects.push_back(fill);
            }
            const bool wallpaper = bool(startWallpaper());
            const float alpha = refractiveGlass ? .08f : (wallpaper ? .24f : .18f);
            Vec4 tint = (wallpaper && ctx.darkMode) ? Vec4::hex(0x1c1c1e, alpha) : Vec4::hex(0xdfdfe1, alpha);
            drawChrome(tint, fade);
        }
    }
    if (!webFullscreen_ && overviewBlend < 0.995f && !findBarOpen_ && !findBarHiding_) {
        const Rect cb = contentBounds();
        const float topBarH = toolbarBackdropBottom();
        const WebTabSlot* webSlot = (sampleIsWeb && sampleIdx >= 0 && sampleIdx < int(webTabs_.size()))
            ? &webTabs_[sampleIdx] : nullptr;
        const bool seamlessWebTop = webSlot && !webSlot->readerMode &&
            (webSlot->hasDomFixedHeader || webSlot->viewport.y <= 0.5f) &&
            !bar_.favoritesBarVisible && stripHeight_ <= 0.5f;
        if (topBarH > 1.f && !seamlessWebTop) {
            const float lineAlpha = (toolbarCtx.darkMode ? 0.08f : 0.10f) * (1.0f - overviewBlend);
            const Vec4 lineCol = toolbarCtx.darkMode ? Vec4::hex(0xffffff, lineAlpha)
                                                     : Vec4::hex(0x000000, lineAlpha);
            out.uiMainRects.push_back(makeRectCmd(toolbarCtx, {cb.x, topBarH - 0.5f, cb.w, 0.5f}, 0.f, lineCol));
        }
    }
    if (stripHeight_) separateStrip_.draw(toolbarCtx,out,renderer,bar_);
    if (bar_.favoritesBarVisible) drawFavoritesBar(toolbarCtx, out, renderer);
    const auto firstControl = out.glassMain.size();
    customizeSheet_.prepareToolbar(bar_, toolbarExtIDs_);
    bar_.draw(toolbarCtx, out, renderer, &sidebarCtx, ctx.darkMode);
    if (lightGlass > 0)
        for (size_t i = firstControl; i < out.glassMain.size(); ++i)
            balanceLightToolbar(out.glassMain[i], lightGlass);
    if (railWidth_) verticalRail_.draw(toolbarCtx,out,renderer,bar_);

    if (welcome_) {
        auto welcomeContext = ctx;
        if (isFileDialogOpen()) {
            welcomeContext.mouse = {-100,-100};
            welcomeContext.windowActive = false;
        }
        welcome_->draw(welcomeContext, out, &renderer);
        drawFileDialogSheet(ctx, out, tc);
        finishMenus();
        updateDisplayIdleState();
        return;
    }

#ifdef __APPLE__
    if (fullscreenExitFrame_ && !prefersReducedMotion()) {
        // Swift restoreHTMLFullscreenChrome uses cubic-bezier(.22, 1, .36, 1).
        // Fade from the cinema backdrop without carrying fullscreen player
        // controls over the returning toolbar and sidebar.
        const float progress = restoreElapsed / chromeRestoreDuration;
        float lo = 0.f, hi = 1.f;
        for (int i = 0; i < 12; ++i) {
            const float t = (lo + hi) * .5f;
            const float u = 1.f - t;
            const float x = 3.f * u * t * (.22f * u + .36f * t) + t * t * t;
            if (x < progress) lo = t;
            else hi = t;
        }
        const float remaining = 1.f - (lo + hi) * .5f;
        DrawList::ScopedOverlayGroup group(out, DrawList::OverlayLayer::Panel);
        const Vec4 backdrop = Vec4::rgba(0, 0, 0, remaining * remaining * remaining);
        const float top = chromeBottom();
        out.uiOverlayRects.push_back(makeRectCmd(ctx, {0, 0, vpW_, top}, 0, backdrop));
        const float left = contentBounds().x;
        if (left > 0.f)
            out.uiOverlayRects.push_back(makeRectCmd(ctx, {0, top, left, vpH_ - top}, 0, backdrop));
    }
#endif

    // Secondary Safarium overlays
    ElementContext toolbarPopoverCtx = popoverCtx;
    toolbarPopoverCtx.darkMode = toolbarCtx.darkMode;
    if (customizeSheet_.isOpen() || customizeSheet_.animatingDrag()) {
        auto customization = toolbarPopoverCtx;
        customization.darkMode = ctx.darkMode || toolbarCtx.darkMode || bar_.privateMode;
        if (customizeSheet_.isOpen()) customizeSheet_.draw(customization, out, renderer, bar_, contentBounds());
        customizeSheet_.drawDrag(customization, out, renderer);
    }
    const auto toolbarPopoverTheme = themeFor(toolbarPopoverCtx);
    if (sampleIsWeb && !tabOverviewOpen_ && !overviewAnimating_ && !webFullscreen_)
        drawLinkStatus(toolbarPopoverCtx, out, renderer);
    drawFindBar(toolbarPopoverCtx, out, renderer, toolbarPopoverTheme);
    if (!tabOverviewOpen_ && !webFullscreen_ && notifyBanner_.height() > 0) {
        notifyBanner_.draw(toolbarCtx, out, renderer, toolbarPopoverTheme, notifyBounds(), glassPress_);
    }
    if (!tabOverviewOpen_ && !overviewAnimating_ && !webFullscreen_) drawDescribedBanner(ctx,out,tc);
    if (privacyPopoverAnim_.value > .02f) drawPrivacyPopover(toolbarPopoverCtx, out, toolbarPopoverTheme);
    drawExtensionPopover(toolbarPopoverCtx, out, toolbarPopoverTheme);
    if (websiteSettingsAnim_.value > .02f)
        drawWebsiteSettingsPopover(toolbarPopoverCtx, out, toolbarPopoverTheme);
    drawStartPageEditPopover(toolbarPopoverCtx, out, renderer, toolbarPopoverTheme);
    drawPrivacyReportSheet(ctx, out, tc);
    notifyPanel_.draw(ctx,out,renderer,tc);
    drawSettingsSheet(ctx, out, tc);
    if (settingsUI_.helpAlert.isRendered()) settingsUI_.helpAlert.draw(ctx, out, renderer);
    websiteData_.draw(ctx,out,renderer,tc);
    drawClearHistorySheet(ctx, out, tc);
    drawJsDialogSheet(ctx, out, tc);
    drawFileDialogSheet(ctx, out, tc);
    drawFavoriteDialog(ctx, out, renderer, tc);
    if (startMenu_.isOpen()) startMenu_.draw(menuCtx, out, &renderer);
    if (favoritesMenu_.isOpen()) favoritesMenu_.draw(menuCtx, out, &renderer);
    if (sidebarMenu_.isOpen()) sidebarMenu_.draw(menuCtx, out, &renderer);
    if (historyMenu_.isOpen()) historyMenu_.draw(menuCtx,out,&renderer);
    drawWebMenu();
    if (addExtensionsMenu_.isOpen()) addExtensionsMenu_.draw(menuCtx,out,&renderer);
    drawDescribePanel(ctx,out,renderer);
    drawDescribedEditor(ctx,out,renderer,tc);
    if (extensionManagementAlert_.isRendered()) extensionManagementAlert_.draw(ctx,out,renderer);
    if (shareMenu_.isOpen()) shareMenu_.draw(menuCtx, out, &renderer);
    if (permissionAlert_.isRendered()) permissionAlert_.draw(ctx, out, renderer);
    if (isDownloadPromptOpen()) drawDownloadPermissionDialog(ctx, out, renderer);
    if (privatePreferenceAlert_.isRendered()) privatePreferenceAlert_.draw(ctx, out, renderer);
    if (httpWarningAlert_.isRendered()) httpWarningAlert_.draw(ctx, out, renderer);
    if (formResubmitAlert_.isRendered()) formResubmitAlert_.draw(ctx, out, renderer);
    if (appLinkAlert_.isRendered()) appLinkAlert_.draw(ctx, out, renderer);
    if (storageAlert_.isRendered()) storageAlert_.draw(ctx, out, renderer);
    if (aiGateAlert_.isRendered()) aiGateAlert_.draw(ctx,out,renderer);
    if (privateLockExit_.value > .001f) drawPrivateLock(ctx,out,renderer);
#if !defined(__APPLE__)
    if (downloadFlight_.active()) {
        const Rect dlRect = bar_.downloadButton();
        const Vec2 targetPt = (dlRect.w > 1.f) ? dlRect.center() : Vec2{std::max(40.f, vpW_ - 120.f), 22.f};
        downloadFlight_.draw(ctx, out, targetPt);
    }
#endif
    singleTabPopupReady_ = (out.popupTarget && out.popupTarget->popupIgnoresMouse &&
        out.popupTarget->popupFrame.w > 0.f) || hoveredDropTarget_ != nullptr;
    finishMenus();

    // Legacy frame histories compare every command byte. Moving across
    // the page cannot affect the lighting of a resting glass control.
    for (auto* layer : {&out.glassMain, &out.glassChrome, &out.glassOverlay, &out.glassTopLens}) {
        for (auto& glass : *layer) {
            if (glass.hoverAmount == 0.f && glass.pressAmount == 0.f)
                glass.pointerX = glass.pointerY = 0.f;
        }
    }
    updateDisplayIdleState();
}

void SafariumApp::wakeDisplay() {
#ifdef __APPLE__
    lg::setMacDisplayLinkIdle(*this, false);
#endif
}

bool SafariumApp::hasActiveCheckboxAnimations() const {
    if (prefersReducedMotion()) return false;
    auto mid = [](float p, bool target) {
        return std::abs(p - (target ? 1.f : 0.f)) > 0.001f;
    };
    if (websiteSettingsOpen_ || websiteSettingsAnim_.value > 0.01f) {
        if (mid(wsCheckAnim_[0], wsContentBlockers_) || mid(wsCheckAnim_[1], wsAdaptiveDark_)) return true;
    }
    if (editPopoverOpen_ || editPopoverAnim_.value > 0.01f) {
        const auto rows = startSections();
        for (int i = 0; i < startSectionCount; ++i)
            if (mid(editCheckAnim_[i], settingsStore_.data().*rows[i].preference)) return true;
    }
    if (fileDialogSheet_.isOpen() && importScan_) {
        for (int i = 0; i < 4; ++i) if (mid(importCheckAnim_[i], importSelection_[i])) return true;
    }
    if (settingsSheet_.isOpen() || auxiliaryWindow_ == AuxiliaryWindow::Settings) {
        if (time_ < settingsToolbarReleaseUntil_) return true;
        for (const auto* btn : {
            &settingsUI_.setDefaultBtn, &settingsUI_.setHomepageBtn,
            &settingsUI_.manageDataBtn, &settingsUI_.clearAllDataBtn,
            &settingsUI_.privacyReportBtn, &settingsUI_.advancedJumpBtn,
            &settingsUI_.websiteRemoveBtn, &settingsUI_.extUninstallBtn,
            &settingsUI_.extClearStorageBtn, &settingsUI_.extEditBtn,
            &settingsUI_.extProfilesBtn, &settingsUI_.extWebsitesBtn, &settingsUI_.extRestoreBtn,
            &settingsUI_.describedDeleteBtn, &settingsUI_.describedCancelBtn,
            &settingsUI_.describedSaveBtn, &settingsUI_.proxiesBtn,
            &settingsUI_.passwordsBtn, &settingsUI_.devInspectBtn,
            &settingsUI_.devRemoteDebugBtn, &settingsUI_.helpBtn, &settingsUI_.doneBtn
        }) {
            if (btn->needsAnimation()) return true;
        }
        for (const auto* cb : {
            &settingsUI_.openSafeFilesCheck, &settingsUI_.samePrivateSearchCheck,
            &settingsUI_.searchSuggestionsCheck, &settingsUI_.showFavoritesInSearchCheck,
            &settingsUI_.preventTrackingCheck, &settingsUI_.stripParamsCheck,
            &settingsUI_.trimReferrerCheck, &settingsUI_.webrtcIPCheck, &settingsUI_.touchIDCheck,
            &settingsUI_.showFullAddrCheck, &settingsUI_.minFontCheck, &settingsUI_.tabHighlightsCheck,
            &settingsUI_.advFingerprintCheck, &settingsUI_.gpcCheck, &settingsUI_.blockCookiesCheck,
            &settingsUI_.showDevCheck, &settingsUI_.alwaysShowTitlesCheck,
            &settingsUI_.activateNewTabsCheck, &settingsUI_.cmdNumberSwitchCheck,
            &settingsUI_.warnFraudulentCheck,
            &settingsUI_.enableJSCheck, &settingsUI_.httpsOnlyCheck, &settingsUI_.warnHTTPCheck,
            &settingsUI_.autofillPasswordsCheck, &settingsUI_.autofillAddressesCheck,
            &settingsUI_.autofillCardsCheck, &settingsUI_.devAllowUnsignedCheck,
            &settingsUI_.devSeparateDevToolsCheck, &settingsUI_.devDisableCacheCheck,
            &settingsUI_.extPrivateCheck
        }) {
            if (cb->isAnimating()) return true;
        }
        for (const auto& ext : extensionStore_.extensions()) {
            auto it = settingsUI_.extCheckAnim.find(ext.id);
            if (it != settingsUI_.extCheckAnim.end() && mid(it->second, ext.enabled)) return true;
        }
        if (settingsTab_ == 10 && aiSettingsPane_.isAnimating()) return true;
        if (settingsTab_ == 11 && profilesSettingsPane_.isAnimating()) return true;
        if (settingsUI_.helpAlert.isAnimating()) return true;
    }
    if (privacySheet_.isRendered() &&
        (settingsUI_.reportSegSpring.moving() || settingsUI_.reportSegLift.moving() ||
         settingsUI_.reportSettingsBtn.needsAnimation() || settingsUI_.reportClearBtn.needsAnimation()))
        return true;
    if ((privacyPopoverOpen_ || privacyPopoverAnim_.value > 0.01f) &&
        (privacyReportButton_.needsAnimation() || privacyWebsiteButton_.needsAnimation()))
        return true;
    if (describedEditorSheet_.isOpen() &&
        (settingsUI_.describedDeleteBtn.needsAnimation() ||
         settingsUI_.describedCancelBtn.needsAnimation() ||
         settingsUI_.describedSaveBtn.needsAnimation()))
        return true;
    if (glassPress_.animating()) return true;
    if (permissionAlert_.isAnimating()) return true;
    if (jsAlert_.isAnimating() || aiGateAlert_.isAnimating() ||
        privatePreferenceAlert_.isAnimating() || httpWarningAlert_.isAnimating() || formResubmitAlert_.isAnimating() || appLinkAlert_.isAnimating() || storageAlert_.isAnimating() ||
        extensionManagementAlert_.isAnimating() || clearHistoryHelpAlert_.isAnimating()) {
        return true;
    }
    return false;
}

void SafariumApp::updateDisplayIdleState() {
#ifdef __APPLE__
    auto tfActive = [](const TimedFloat& t) {
        return t.initialized && t.elapsed < t.duration - 1e-4f;
    };
    auto spActive = [](const lg::Spring1D& s) {
        return std::fabs(s.value - s.target) > 1e-4f || std::fabs(s.velocity) > 1e-4f;
    };

    bool busy = (bar_.selected >= 0 && bar_.selected < int(webTabs_.size()) &&
                 (webTabs_[bar_.selected].reloadHold ||
                  time_ < webTabs_[bar_.selected].nativeRevealUntil)) ||
                closeAfterTabDrop_ || pointerDown_ || singleTabGhosted_ ||
                hoveredDropTarget_ != nullptr || webDragSlot_ != 0 || devToolsDividerDragging_;
    busy = busy || refreshScroll_ || refreshRequest_ || nativeWheel_.active() || (welcome_ && welcome_->animating()) ||
           (menuDismissal_ && menuDismissal_->animating()) || bar_.hasActiveAnimation() ||
           separateStrip_.dragging() || separateStrip_.capturesPointer() || separateStrip_.isSettling() ||
           verticalRail_.dragging() || verticalRail_.capturesPointer() || verticalRail_.isAnimatingRows() ||
           (customizeSheet_.isOpen() && bar_.customizing) || customizeSheet_.animatingDrag() ||
           toolbarReflection_.animating();
    busy = busy || pinch_.active() || pullRefresh_.isActive() ||
           elastic_.isAnimatingRubberBand() || elastic_.isAnimatingKeyboardScroll() || elastic_.isOverscrolling() ||
           swipe_.visuals().has_value() || overshoot_.returning;
    busy = busy || sidebarAnimElapsed_ < 0.35f - 1e-4f ||
           bookmarkTopics_.animating() || bookmarkRecent_.animating() ||
           overviewAnimating_ || interactiveOverview_ ||
           overviewEnterUnderlayHoldFrames_ > 0 || overviewExitCoverFrames_ > 0 ||
           (overviewReflowElapsed_ < overviewReflowDuration_ - 1e-4f) || !overviewClosingGhosts_.empty() ||
           findBarHiding_ || (findBarOpen_ && findBarElapsed_ < 0.17f - 1e-4f);
    busy = busy || !startFavoriteExits_.empty() || !addressFavoriteExits_.empty() ||
           (drewFavorites_ && favoriteJiggle_.active()) || tfActive(darkMix_) || tfActive(startFavoritesExpansion_) ||
           tfActive(addressPopoverExpand_) || tfActive(settingsPaneOpacity_) || tfActive(linkOpacity_) ||
           tfActive(privateLockEntrance_) || tfActive(privateLockExit_);
    if (!busy) {
        for (const auto& m : tileMotion_) if (tfActive(m.x) || tfActive(m.y) || tfActive(m.lift)) { busy = true; break; }
    }
    if (!busy) {
        for (const auto& m : addressTileMotion_) if (tfActive(m.x) || tfActive(m.y) || tfActive(m.lift)) { busy = true; break; }
    }
    if (editPopoverOpen_ || editPopoverAnim_.value > .01f) {
        for (auto id : start_page::defaultOrder)
            busy = busy || tfActive(startRowY_[id]) || tfActive(startRowLift_[id]);
    }
    busy = busy || spActive(editPopoverAnim_) || spActive(privacySheetAnim_) ||
           spActive(websiteSettingsAnim_) || spActive(privacyPopoverAnim_) ||
           spActive(extensionPopoverAnim_) || spActive(overviewSearchFocusAnim_) ||
           spActive(findBarFocusAnim_) ||
           spActive(startRecentDetail_.progress) || spActive(addressRecentDetail_.progress);
    busy = busy || startScroll_.animating() || settingsWebsiteScroll_.animating() ||
           (settingsTab_ == 3 && settingsUI_.websiteSidebar.animating()) ||
           ((settingsTab_ == 3 || settingsTab_ == 4) && settingsUI_.extDetails &&
            (settingsUI_.extDetails->pending || settingsUI_.extDetails->animating())) ||
           extensionSettingsScroll_.animating() || extensionDetailScroll_.animating() ||
           describedEditorScroll_.animating();
    busy = busy || privacySheet_.animating() || settingsSheet_.animating() ||
           clearHistorySheet_.animating() || fileDialogSheet_.animating() ||
           (clearHistorySheet_.isOpen() && historyActions_.animating()) ||
           (fileDialogSheet_.isOpen() && importScan_ && importActions_.animating()) ||
           describeSheet_.animating() || describePanelAnimating() || describedEditorSheet_.animating() ||
           notifyPanel_.isAnimating() ||
           favoriteSheet_.animating();
    busy = busy || dust_.active() || privatePasswordShake_ > 0.f ||
           hasActiveCheckboxAnimations() ||
           (fullscreenExitFrame_ && time_ < fullscreenExitDeadline_);
    busy = busy || importScanning_ || importJob_ != nullptr ||
           profile_->localExtensionInstall != nullptr ||
           describedGeneration_ != nullptr ||
           (describedResult_ && !describedResult_->done) ||
           (describedInstallResult_ && !describedInstallResult_->done) ||
           (describedEditorSaveResult_ && !describedEditorSaveResult_->done) ||
           notifyAIRequest_ != nullptr ||
           (primaryWindow_ && profile_->notifications.isBusy()) ||
           websiteData_.animating() || websiteData_.isLoading() || websiteData_.isRemoving() ||
           !pendingDevToolsActions_.empty();
    if (!busy) {
        std::lock_guard<std::mutex> lk(pendingNewTabMu_);
        if (!pendingNewTabUrls_.empty()) busy = true;
    }
    if (!busy) {
        std::lock_guard<std::mutex> lk(pendingPrivateExtNavMu_);
        if (!pendingPrivateExtNavs_.empty()) busy = true;
    }

    if (busy) {
        idleSleepRequested_ = false;
        lg::setMacDisplayLinkIdle(*this, false);
        return;
    }

    double nextWake = 0.0;
    auto considerWake = [&](double sec) {
        if (sec > 0.0 && (nextWake <= 0.0 || sec < nextWake)) nextWake = sec;
    };
    auto considerCaret = [&](bool focused, const lg::TextEditState& ed) {
        if (focused && ed.canEdit() && !ed.hasSelection()) {
            const float since = std::max(0.f, time_ - ed.lastEditTime);
            const float phase = std::fmod(since, 1.f);
            considerWake(double(phase < .55f ? (.55f - phase) : (1.f - phase)) + .012);
        }
    };

    considerWake(bar_.nextIdleWakeSeconds(time_));
    considerCaret(findBarOpen_ && findBarFocused_, findBarEdit_);
    considerCaret(tabOverviewOpen_ && overviewSearchFocused_, overviewSearchEdit_);
    considerCaret(sidebarOpen_ && bookmarkSearchFocused_, bookmarkSearchEdit_);
    considerCaret(activeTabIsHistoryPage() && historySearchFocused_, historySearchEdit_);
    considerCaret((privacySheet_.isOpen() || auxiliaryWindow_ == AuxiliaryWindow::PrivacyReport) && reportFocused_, reportFilter_);
    considerCaret(fileDialogSheet_.isOpen() && fileDialogInputFocused_, fileDialogEdit_);
    considerCaret(favoriteSheet_.isOpen(), favoriteEdit_);
    considerCaret(describedEditorSheet_.isOpen() && describedNameFocused_, describedName_);
    considerCaret(describedEditorSheet_.isOpen() && describedChange_.state().focused, describedChange_.editor);
    if (describeSheet_.isOpen() || notifyPanel_.isOpen() || websiteData_.isOpen() ||
        settingsSheet_.isOpen() || auxiliaryWindow_ == AuxiliaryWindow::Settings ||
        (privateLocked_ && privatePasswordMode_ && privateLockFocused_)) {
        considerWake(0.50);
    }
    if (privateResignTime_.has_value()) considerWake(0.25);

    const double now = notificationTime();
    if (checkpoint_.retryAt > 0) considerWake(std::max(0.02, checkpoint_.retryAt - now));
    if (retryWindowRestoreAt_ > 0) considerWake(std::max(0.02, retryWindowRestoreAt_ - now));
    for (int i = 0; i < int(webTabs_.size()); ++i) {
        const auto& slot = webTabs_[i];
        if (slot.readerRecheckAt > 0.0) considerWake(std::max(0.02, slot.readerRecheckAt - now));
        if (i == bar_.selected) continue;
        if (slot.bgSnapshotDueAt > 0.0) considerWake(std::max(0.02, slot.bgSnapshotDueAt - now));
        if (slot.bgSnapshotRetryAt > 0.0) considerWake(std::max(0.02, slot.bgSnapshotRetryAt - now));
    }

    idleSleepRequested_ = true;
    lg::setMacDisplayLinkIdle(*this, true, nextWake);
#endif
}

} // namespace safarium
