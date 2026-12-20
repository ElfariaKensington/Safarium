#include "touch_artwork.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>

namespace safarium {
namespace {

// Normalize the pixel grid in the same way as the reference's canonical bitmaps.
// Interpolate premultiplied channels together to avoid fringes at transparent edges.
template<int Dim>
std::array<uint8_t, Dim * Dim * 4> resampleRGBA(const std::vector<uint8_t>& rgba, int width, int height) {
    std::array<uint8_t, Dim * Dim * 4> result{};
    for (int y = 0; y < Dim; ++y) {
        const double sy = std::clamp((y + 0.5) * height / Dim - 0.5, 0.0, double(height - 1));
        const int y0 = int(sy), y1 = std::min(y0 + 1, height - 1);
        const double fy = sy - y0;
        for (int x = 0; x < Dim; ++x) {
            const double sx = std::clamp((x + 0.5) * width / Dim - 0.5, 0.0, double(width - 1));
            const int x0 = int(sx), x1 = std::min(x0 + 1, width - 1);
            const double fx = sx - x0;
            const auto i00 = (size_t(y0) * width + x0) * 4;
            const auto i10 = (size_t(y0) * width + x1) * 4;
            const auto i01 = (size_t(y1) * width + x0) * 4;
            const auto i11 = (size_t(y1) * width + x1) * 4;
            const auto target = (y * Dim + x) * 4;
            for (int channel = 0; channel < 4; ++channel) {
                const double top = std::lerp(double(rgba[i00+channel]), double(rgba[i10+channel]), fx);
                const double bottom = std::lerp(double(rgba[i01+channel]), double(rgba[i11+channel]), fx);
                result[target+channel] = uint8_t(std::lround(std::lerp(top, bottom, fy)));
            }
        }
    }
    return result;
}

using EdgePixels = std::array<uint8_t, 32 * 32 * 4>;
using AccentPixels = std::array<uint8_t, 24 * 24 * 4>;

bool opaqueCorners(const EdgePixels& pixels) {
    for (int y : {1, 30}) {
        for (int x : {1, 30}) {
            if (pixels[(y * 32 + x) * 4 + 3] < 235) return false;
        }
    }
    return true;
}

bool tightOpaqueEdges(const EdgePixels& pixels) {
    int minX = 32, minY = 32, maxX = -1, maxY = -1, filled = 0;
    for (int y = 0; y < 32; ++y) {
        for (int x = 0; x < 32; ++x) {
            const int idx = (y * 32 + x) * 4;
            auto r = pixels[idx], g = pixels[idx+1], b = pixels[idx+2], a = pixels[idx+3];
            if (a <= 30 || (r > 246 && g > 246 && b > 246 && a > 240)) continue;
            ++filled;
            minX = std::min(minX, x);
            maxX = std::max(maxX, x);
            minY = std::min(minY, y);
            maxY = std::max(maxY, y);
        }
    }
    if (!filled || double(filled) / (32 * 32) >= 0.65) return false;
    return std::min({minX, 31 - maxX, minY, 31 - maxY}) <= 2;
}

struct RGB {
    double r, g, b;
    double luma() const { return 0.299 * r + 0.587 * g + 0.114 * b; }
    double saturation() const {
        const auto maxChannel = std::max({r, g, b});
        return maxChannel > 0.001 ? (maxChannel - std::min({r, g, b})) / maxChannel : 0.0;
    }
    uint32_t packed() const {
        const auto byte = [](double channel) { return uint32_t(std::lround(255 * std::clamp(channel, 0.0, 1.0))); };
        return (byte(r) << 16) | (byte(g) << 8) | byte(b);
    }
};

std::optional<uint32_t> dominantVibrantColor(const AccentPixels& pixels) {
    struct Bucket { double weight = 0, r = 0, g = 0, b = 0; };
    std::array<Bucket, 18> buckets{};
    for (size_t i = 0; i < pixels.size(); i += 4) {
        const double a = double(pixels[i+3]) / 255.0;
        if (a < 0.45) continue;
        const RGB color{std::min(1.0, double(pixels[i]) / pixels[i+3]),
                        std::min(1.0, double(pixels[i+1]) / pixels[i+3]),
                        std::min(1.0, double(pixels[i+2]) / pixels[i+3])};
        const double maxChannel = std::max({color.r, color.g, color.b});
        const double delta = maxChannel - std::min({color.r, color.g, color.b});
        const double sat = color.saturation();
        if (sat < 0.24 || maxChannel < 0.30 || color.luma() > 0.86) continue;
        double hue = 0;
        if (delta > 0.0001) {
            if (maxChannel == color.r) hue = std::fmod((color.g - color.b) / delta, 6.0);
            else if (maxChannel == color.g) hue = (color.b - color.r) / delta + 2.0;
            else hue = (color.r - color.g) / delta + 4.0;
            hue /= 6.0;
            if (hue < 0) hue += 1.0;
        }
        auto& bucket = buckets[std::clamp(int(hue * 18.0), 0, 17)];
        const double weight = sat * a;
        bucket.weight += weight;
        bucket.r += color.r * weight;
        bucket.g += color.g * weight;
        bucket.b += color.b * weight;
    }
    const auto best = std::max_element(buckets.begin(), buckets.end(), [](const auto& a, const auto& b) {
        return a.weight < b.weight;
    });
    if (best->weight < 4.0) return std::nullopt;
    RGB color{best->r / best->weight, best->g / best->weight, best->b / best->weight};
    const double luma = color.luma();
    if (luma > 0.68) {
        const double scale = 0.64 / luma;
        color.r *= scale;
        color.g *= scale;
        color.b *= scale;
    }
    return color.packed();
}

} // namespace

bool isRoughlySquareArtwork(int width, int height, bool strictSquare) {
    if (width <= 0 || height <= 0) return false;
    const double ratio = double(width) / height;
    return strictSquare ? (ratio >= 0.88 && ratio <= 1.14) : (ratio >= 0.78 && ratio <= 1.28);
}

bool isFaviconArtworkSize(int width, int height, bool strictSquare) {
    return std::min(width, height) >= 16 && isRoughlySquareArtwork(width, height, strictSquare);
}

bool isTouchArtworkSize(int width, int height, bool strictSquare) {
    return std::min(width, height) >= 72 && isRoughlySquareArtwork(width, height, strictSquare);
}

TouchArtwork analyzeTouchArtwork(const std::vector<uint8_t>& premultipliedRGBA, int width, int height) {
    if (width <= 0 || height <= 0 || size_t(width) > std::numeric_limits<size_t>::max() / size_t(height) / 4 ||
        premultipliedRGBA.size() != size_t(width) * size_t(height) * 4) return {};
    const auto edges = resampleRGBA<32>(premultipliedRGBA, width, height);
    const bool opaque = width >= 8 && height >= 8 && opaqueCorners(edges);
    const bool tight = !opaque && tightOpaqueEdges(edges);
    return {opaque, tight, dominantVibrantColor(resampleRGBA<24>(premultipliedRGBA, width, height))};
}

std::optional<uint32_t> touchThemeColor(const std::string& hex) {
    const auto first = hex.find_first_not_of(" \t\n\r\f\v");
    if (first == std::string::npos) return std::nullopt;
    const auto last = hex.find_last_not_of(" \t\n\r\f\v");
    const auto start = first + (hex[first] == '#');
    if (last + 1 - start != 6) return std::nullopt;
    uint32_t rgb = 0;
    for (size_t i = start; i <= last; ++i) {
        const char ch = hex[i];
        int digit;
        if (ch >= '0' && ch <= '9') digit = ch - '0';
        else if (ch >= 'a' && ch <= 'f') digit = ch - 'a' + 10;
        else if (ch >= 'A' && ch <= 'F') digit = ch - 'A' + 10;
        else return std::nullopt;
        rgb = (rgb << 4) | uint32_t(digit);
    }
    const RGB color{double((rgb >> 16) & 255) / 255.0, double((rgb >> 8) & 255) / 255.0, double(rgb & 255) / 255.0};
    const double luma = color.luma();
    return color.saturation() >= 0.20 && luma >= 0.15 && luma <= 0.78 ? std::optional<uint32_t>(rgb) : std::nullopt;
}

} // namespace safarium
