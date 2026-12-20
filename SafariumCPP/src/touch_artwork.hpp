#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace safarium {

struct TouchArtwork {
    bool opaque = false;
    bool tight = false;
    std::optional<uint32_t> accent; // sRGB 0xRRGGBB
};

bool isRoughlySquareArtwork(int width, int height, bool strictSquare = false);
bool isFaviconArtworkSize(int width, int height, bool strictSquare = false);
bool isTouchArtworkSize(int width, int height, bool strictSquare = false);
TouchArtwork analyzeTouchArtwork(const std::vector<uint8_t>& premultipliedRGBA, int width, int height);
std::optional<uint32_t> touchThemeColor(const std::string& hex);

} // namespace safarium
