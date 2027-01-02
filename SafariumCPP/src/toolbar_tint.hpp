#pragma once

#include "renderer.hpp"
#include <algorithm>
#include <cmath>
#include <optional>

namespace safarium {

// Safari / WBSColor perceived sRGB brightness (127.5/255 = 0.50 threshold).
// Matches live macOS 27 Safari across grays (#787878 -> white ink, #828282 -> black)
// and chromatic bars (#0066cc, #0077f0, #00a854, #e02424 -> white; #3399ff, #ff6600 -> black).
inline float toolbarPerceivedLuma(lg::Vec4 color) {
    const float r = std::clamp(color.x, 0.f, 1.f);
    const float g = std::clamp(color.y, 0.f, 1.f);
    const float b = std::clamp(color.z, 0.f, 1.f);
    return 0.299f * r + 0.587f * g + 0.114f * b;
}

inline bool toolbarUsesDarkAppearance(lg::Vec4 color, float threshold = 0.50f) {
    return toolbarPerceivedLuma(color) <= threshold;
}

// Keep a cached toolbar appearance only when it does not contradict an
// unmistakably dark or unmistakably light painted toolbar backdrop.
inline bool resolveToolbarDarkAppearance(lg::Vec4 backdropColor, std::optional<bool> fixedAppearance) {
    const float luma = toolbarPerceivedLuma(backdropColor);
    if (fixedAppearance) {
        if (luma <= 0.30f) return true;
        if (luma >= 0.70f) return false;
        return *fixedAppearance;
    }
    return luma <= 0.50f;
}

struct ToolbarHSB {
    float h = 0.f; // [0, 360)
    float s = 0.f; // [0, 1]
    float v = 0.f; // [0, 1]
};

inline ToolbarHSB toolbarRgbToHsb(lg::Vec4 color) {
    const float r = std::clamp(color.x, 0.f, 1.f);
    const float g = std::clamp(color.y, 0.f, 1.f);
    const float b = std::clamp(color.z, 0.f, 1.f);
    const float mx = std::max({r, g, b});
    const float mn = std::min({r, g, b});
    const float d = mx - mn;
    ToolbarHSB out{};
    out.v = mx;
    out.s = mx > 1e-5f ? (d / mx) : 0.f;
    if (d > 1e-5f) {
        float h = 0.f;
        if (mx == r) h = std::fmod((g - b) / d, 6.f);
        else if (mx == g) h = (b - r) / d + 2.f;
        else h = (r - g) / d + 4.f;
        h *= 60.f;
        if (h < 0.f) h += 360.f;
        out.h = h;
    }
    return out;
}

// Safari suppresses toolbar tinting when the candidate color collides with the
// macOS system accent color (e.g. #007aff / #0088ff / ipsw.me #0077f0 / #1a73e8),
// preserving contrast for toolbar focus rings, progress bars, and accent badges.
inline bool toolbarTintCollidesWithAccent(lg::Vec4 candidate,
                                          lg::Vec4 accent = lg::Vec4::hex(0x007aff)) {
    const auto acc = toolbarRgbToHsb(accent);
    if (acc.s < 0.30f) return false; // Graphite / achromatic system accent.
    const auto c = toolbarRgbToHsb(candidate);
    if (c.s < 0.70f || c.v < 0.84f) return false;
    float dh = std::fabs(c.h - acc.h);
    if (dh > 180.f) dh = 360.f - dh;
    return dh <= 18.f;
}

struct ToolbarTintInput {
    bool showColorInTabBar = true;
    bool systemDarkMode = false;
    bool hasPageBackground = false;
    lg::Vec4 pageBackground{1.f, 1.f, 1.f, 1.f};
    bool hasFixedHeader = false;
    lg::Vec4 fixedHeaderColor{};
    lg::Vec4 systemAccent = lg::Vec4::hex(0x007aff);
};

struct ToolbarTintDecision {
    lg::Vec4 color{1.f, 1.f, 1.f, 1.f};
    bool usesFixedHeader = false;
    bool darkAppearance = false;
};

inline ToolbarTintDecision resolveSafariToolbarTint(const ToolbarTintInput& in) {
    const lg::Vec4 neutral = in.systemDarkMode
        ? lg::Vec4::hex(0x1c1c1e, 1.f)
        : lg::Vec4::hex(0xffffff, 1.f);
    if (!in.showColorInTabBar) {
        return {neutral, false, in.systemDarkMode};
    }
    const lg::Vec4 pageBg = in.hasPageBackground
        ? lg::Vec4::rgba(in.pageBackground.x, in.pageBackground.y, in.pageBackground.z, 1.f)
        : neutral;
    const bool pageBgCollides = in.hasPageBackground && toolbarTintCollidesWithAccent(pageBg, in.systemAccent);
    const lg::Vec4 safePageBg = pageBgCollides ? neutral : pageBg;

    if (in.hasFixedHeader) {
        const float a = std::clamp(in.fixedHeaderColor.w, 0.f, 1.f);
        const lg::Vec4 blended = lg::Vec4::rgba(
            in.fixedHeaderColor.x * a + pageBg.x * (1.f - a),
            in.fixedHeaderColor.y * a + pageBg.y * (1.f - a),
            in.fixedHeaderColor.z * a + pageBg.z * (1.f - a),
            1.f);
        if (!toolbarTintCollidesWithAccent(blended, in.systemAccent)) {
            return {blended, true, toolbarUsesDarkAppearance(blended)};
        }
        return {safePageBg, false, toolbarUsesDarkAppearance(safePageBg)};
    }
    return {safePageBg, false, toolbarUsesDarkAppearance(safePageBg)};
}

} // namespace safarium
