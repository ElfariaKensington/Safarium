#pragma once

#include "math_types.hpp"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace safarium {

// Coordinates use the desktop's top-left orientation and the same units as margin.
inline lg::Rect tabDropWindowFrame(lg::Vec2 pointer, lg::Vec2 size, lg::Rect workArea,
                                   float margin, float titlebarOffset) {
    const auto limits = workArea.inset(margin);
    const float width = std::min(size.x, limits.w);
    const float height = std::min(size.y, limits.h);
    return {
        std::clamp(pointer.x - width / 2, limits.x, limits.right() - width),
        std::clamp(pointer.y - titlebarOffset, limits.y, limits.bottom() - height),
        width,
        height
    };
}

// Reference Safari drop-into-space zoom duration and easing curve (cubic Bezier 0.16, 0.20, 0.45, 1.0).
inline constexpr float kTabDropZoomDuration = 0.265f;
inline constexpr float kTabDropZoomAlphaRampDuration = 0.055f;
inline constexpr float kTabDropZoomStartAlpha = 0.85f;
inline constexpr float kTabDropDefaultPreviewW = 112.f;
inline constexpr float kTabDropDefaultPreviewH = 86.f;

inline float tabDropZoomEase(float t) {
    if (t <= 0.f) return 0.f;
    if (t >= 1.f) return 1.f;
    constexpr float p1x = 0.16f, p1y = 0.20f, p2x = 0.45f, p2y = 1.0f;
    auto bezier = [](float u, float p1, float p2) {
        const float inv = 1.f - u;
        return 3.f * inv * inv * u * p1 + 3.f * inv * u * u * p2 + u * u * u;
    };
    auto bezierSlope = [](float u, float p1, float p2) {
        const float inv = 1.f - u;
        return 3.f * inv * inv * p1 + 6.f * inv * u * (p2 - p1) + 3.f * u * u * (1.f - p2);
    };
    float u = t;
    for (int i = 0; i < 6; ++i) {
        const float err = bezier(u, p1x, p2x) - t;
        if (std::fabs(err) < 1e-5f) break;
        const float slope = bezierSlope(u, p1x, p2x);
        if (std::fabs(slope) < 1e-6f) break;
        u = std::clamp(u - err / slope, 0.f, 1.f);
    }
    // Fallback bisection only if Newton did not converge closely.
    if (std::fabs(bezier(u, p1x, p2x) - t) > 1e-4f) {
        float lo = 0.f, hi = 1.f;
        for (int i = 0; i < 14; ++i) {
            const float mid = 0.5f * (lo + hi);
            if (bezier(mid, p1x, p2x) < t) lo = mid;
            else hi = mid;
        }
        u = 0.5f * (lo + hi);
    }
    return std::clamp(bezier(u, p1y, p2y), 0.f, 1.f);
}

inline lg::Rect tabDropZoomRect(lg::Rect previewScreenRect, lg::Rect targetScreenRect, float progress) {
    if (targetScreenRect.w <= 0.f || targetScreenRect.h <= 0.f) return targetScreenRect;
    const float pw = previewScreenRect.w > 0.f ? previewScreenRect.w : kTabDropDefaultPreviewW;
    const float ph = previewScreenRect.h > 0.f ? previewScreenRect.h : kTabDropDefaultPreviewH;
    const float s0 = std::clamp(std::max(pw / targetScreenRect.w, ph / targetScreenRect.h), 0.12f, 0.45f);
    const float startW = targetScreenRect.w * s0;
    const float startH = targetScreenRect.h * s0;
    const lg::Vec2 pCenter = (previewScreenRect.w > 0.f && previewScreenRect.h > 0.f)
        ? previewScreenRect.center()
        : lg::Vec2{previewScreenRect.x, previewScreenRect.y};
    const lg::Rect startRect{pCenter.x - startW * 0.5f, pCenter.y - startH * 0.5f, startW, startH};
    const float u = tabDropZoomEase(progress);
    return {
        startRect.x + (targetScreenRect.x - startRect.x) * u,
        startRect.y + (targetScreenRect.y - startRect.y) * u,
        startRect.w + (targetScreenRect.w - startRect.w) * u,
        startRect.h + (targetScreenRect.h - startRect.h) * u
    };
}

using TabWindowHandle = uintptr_t;
#ifdef __APPLE__
struct MacWindowPlacement;
std::shared_ptr<MacWindowPlacement> trackMacWindowPlacement(TabWindowHandle window,
    const std::string& frame, std::function<void(std::string)> changed);
struct MacWindowOcclusion;
std::shared_ptr<MacWindowOcclusion> trackMacWindowOcclusion(TabWindowHandle window,
    std::function<void(bool occluded)> changed);
#endif
#if defined(_WIN32) || defined(__linux__)
std::optional<bool> desktopAltHeld();
#endif
TabWindowHandle focusedTabWindow();
TabWindowHandle findTabWindowByTitle(const std::string& title);
// Return zero if the display is temporarily unavailable during a mode switch.
int tabWindowRefreshRate(TabWindowHandle window);
std::vector<TabWindowHandle> orderedTabWindows();
std::optional<lg::Vec2> tabDropPointInWindow(TabWindowHandle window);
void moveWindowToTabDrop(TabWindowHandle window);
bool setTabWindowOpacity(TabWindowHandle window, float alpha);
bool animateWindowFromTabDrop(TabWindowHandle window, lg::Rect previewRelativeToCursor);
void cancelWindowTabDropAnimation(TabWindowHandle window);

} // namespace safarium
