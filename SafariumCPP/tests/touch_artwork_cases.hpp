#pragma once

#include "touch_artwork.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <functional>

inline void testTouchArtwork(std::function<void(bool, const char*)> check) {
    using namespace safarium;
    using Pixel = std::array<uint8_t, 4>;
    const Pixel red{255, 0, 0, 255}, green{0, 255, 0, 255}, blue{0, 0, 255, 255};
    const Pixel clear{0, 0, 0, 0};
    auto blank = [](int width, int height) { return std::vector<uint8_t>(size_t(width) * height * 4); };
    auto fill = [](std::vector<uint8_t>& pixels, int width, int x, int y, int w, int h, Pixel color) {
        for (int row = y; row < y+h; ++row) {
            for (int col = x; col < x+w; ++col) {
                std::copy(color.begin(), color.end(), pixels.begin() + (size_t(row)*width+col)*4);
            }
        }
    };
    auto solid = [&](int size, Pixel color) {
        auto pixels = blank(size, size);
        fill(pixels, size, 0, 0, size, size, color);
        return analyzeTouchArtwork(pixels, size, size);
    };
    auto mark = [&](int size, int x, int y, int width, int height, Pixel color) {
        auto pixels = blank(size, size);
        fill(pixels, size, x, y, width, height, color);
        return analyzeTouchArtwork(pixels, size, size);
    };

    // FaviconCache.pixelSize, isRoughlySquare and high-resolution touch eligibility.
    check(isRoughlySquareArtwork(78, 100) && isRoughlySquareArtwork(128, 100) &&
          !isRoughlySquareArtwork(77, 100) && !isRoughlySquareArtwork(129, 100) &&
          !isRoughlySquareArtwork(0, 100) && !isRoughlySquareArtwork(100, 0),
          "Artwork aspect ratio uses inclusive reference bounds");
    check(isRoughlySquareArtwork(88, 100, true) && isRoughlySquareArtwork(114, 100, true) &&
          !isRoughlySquareArtwork(87, 100, true) && !isRoughlySquareArtwork(115, 100, true),
          "Strict square bounds for metadata artwork");
    check(isFaviconArtworkSize(16, 16) && !isFaviconArtworkSize(15, 16) &&
          isTouchArtworkSize(72, 72) && isTouchArtworkSize(80, 72) && !isTouchArtworkSize(71, 72) &&
          !isTouchArtworkSize(180, 72), "Touch and small favicon minimum pixel sizes");

    // FaviconPixelAnalysisTests.hasOpaqueCorners and tight opaque edges.
    check(solid(32, red).opaque && solid(72, red).opaque && !solid(32, red).tight &&
          !solid(32, clear).opaque && !solid(7, red).opaque && solid(8, red).opaque,
          "Opaque corners require at least eight pixels and filled alpha");
    check(!solid(32, Pixel{234, 0, 0, 234}).opaque && solid(32, Pixel{235, 0, 0, 235}).opaque,
          "Opaque corner alpha cutoff is 235 inclusive");
    check(!mark(32, 4, 4, 24, 24, red).opaque && !mark(32, 4, 4, 24, 24, red).tight &&
          mark(32, 0, 12, 8, 8, red).tight && !mark(32, 13, 13, 6, 6, red).tight,
          "Transparent floating logo classification distinguishes edge and centered marks");
    check(mark(32, 2, 14, 28, 4, red).tight && !mark(32, 3, 14, 26, 4, red).tight,
          "Tight edge margin is two pixels");
    check(!mark(32, 0, 0, 32, 24, red).tight && !mark(32, 0, 12, 8, 8, Pixel{255,255,255,255}).tight &&
          !mark(32, 0, 12, 8, 8, Pixel{26,0,0,26}).tight && !solid(32, clear).tight,
          "High-fill badges, near-white, faint ink and blank images avoid inset");

    // FaviconPixelAnalysisTests.extractDominantVibrantColor and monogram suitability.
    check(solid(24, red).accent == 0xFF0000 && solid(24, green).accent == 0x00FF00 &&
          solid(24, blue).accent == 0x0000FF, "Vibrant accent extracts saturated RGB primaries");
    check(!solid(24, Pixel{128,128,128,255}).accent && !solid(24, Pixel{255,255,255,255}).accent &&
          !solid(24, Pixel{0,0,0,255}).accent && !solid(24, clear).accent,
          "Near-neutral and transparent colors are excluded from accent extraction");
    check(!solid(24, Pixel{102,0,0,102}).accent && solid(24, Pixel{128,0,0,128}).accent == 0xFF0000,
          "Premultiplied RGBA unpremultiplies accepted alpha and excludes faint pixels");
    auto twoColors = blank(24, 24);
    fill(twoColors, 24, 0, 0, 16, 24, red);
    fill(twoColors, 24, 16, 0, 8, 24, green);
    check(analyzeTouchArtwork(twoColors, 24, 24).accent == 0xFF0000 &&
          mark(24, 0, 0, 2, 2, red).accent == 0xFF0000 && !mark(24, 0, 0, 2, 1, red).accent,
          "Dominant hue uses saturation-weighted buckets with a minimum weight of four");
    auto pale = solid(24, Pixel{255,178,153,255}).accent;
    double luma = pale ? (0.299 * ((*pale >> 16) & 255) + 0.587 * ((*pale >> 8) & 255) + 0.114 * (*pale & 255)) / 255.0 : 0;
    check(pale && std::abs(luma - 0.64) < 0.01 && solid(24, Pixel{204,128,128,255}).accent == 0xCC8080,
          "Excessively bright dominant colors darken to 64 percent luma; moderate colors stay unchanged");
    check(touchThemeColor(" #fF0000\n") == 0xFF0000 && touchThemeColor("334DE6") == 0x334DE6 &&
          !touchThemeColor("#808080") && !touchThemeColor("#0000FF") && !touchThemeColor("#FFE5E5") &&
          !touchThemeColor("#fff") && !touchThemeColor("#ff0000ff") && !touchThemeColor("#GG0000"),
          "Theme colors require six hex digits and suitable luma and saturation");
    auto malformed = analyzeTouchArtwork({1, 2, 3}, 1, 1);
    auto empty = analyzeTouchArtwork({}, -1, 1);
    check(!malformed.opaque && !malformed.tight && !malformed.accent && !empty.opaque && !empty.tight && !empty.accent,
          "Malformed pixel buffers and invalid dimensions produce empty analysis");
}
