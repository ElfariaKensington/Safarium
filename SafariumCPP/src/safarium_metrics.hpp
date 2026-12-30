#pragma once
#include <algorithm>
#include <cmath>

namespace safarium {

// Exact 1:1 port of SafariShell/Sources/Safarium/SafariMetrics.swift + UI view metrics.
namespace Metrics {

// Window
inline constexpr float kWindowDefaultW      = 1200.0f;
inline constexpr float kWindowDefaultH      = 800.0f;
inline constexpr float kWindowMinW          = 834.0f;
inline constexpr float kWindowMinH          = 460.0f;
inline constexpr float kWindowCornerRadius  = 26.0f;

// Unified Toolbar (52pt tall, controls centered at y=8..44)
inline constexpr float kToolbarHeight       = 52.0f;
inline constexpr float kFavoritesBarHeight = 28.0f;
inline constexpr float kControlHeight       = 36.0f;
inline constexpr float kControlTopY         = 8.0f;
inline constexpr float kControlRadius       = 18.0f;

// Traffic Lights (SafariMetrics.swift:18 — 16x16pt at x=18, 41, 64; y=18; 23pt pitch)
inline constexpr float kTrafficLightX0      = 18.0f;
inline constexpr float kTrafficLightY       = 18.0f;
inline constexpr float kTrafficLightDiam    = 16.0f;
inline constexpr float kTrafficLightPitch   = 23.0f;

// Left Toolbar Capsules
inline constexpr float kLeftSidebarX        = 95.0f;
inline constexpr float kLeftSidebarW        = 64.0f;   // [sidebar.left | chevron.down]
inline constexpr float kToolbarGroupGap     = 7.5f;
inline constexpr float kBackOnlyW           = 36.0f;
inline constexpr float kBackForwardW        = 72.0f;
inline constexpr float kExtensionsW         = 104.0f;  // ExtensionsToolbarView.swift: 4*2 + 3*32

// Right Toolbar Capsule ([Downloads | Share | New Tab | Tab Overview])
inline constexpr float kRightMargin         = 8.0f;
inline constexpr float kRightGroupW         = 148.0f;

// Compact Tab + Address Bar
inline constexpr float kActivePillInset     = 3.0f;
inline constexpr float kActivePillHeight    = 30.0f;
inline constexpr float kActivePillRadius    = 15.0f;
inline constexpr float kCrossWindowTabDropDuration = .38f;
inline constexpr float kTabReflowDuration = .27f;

// Local releases follow SafariMetrics.tabReflowTimingFunction. The longer
// cross-window insertion has its own ease-in/out to meet the incoming card.
inline float tabReflowProgress(float elapsed, float duration) {
    const float x = std::clamp(elapsed / duration, 0.f, 1.f);
    if (duration == kCrossWindowTabDropDuration) return x * x * (3.f - 2.f * x);
    if (x == 0.f || x == 1.f) return x;
    float low = 0, high = 1;
    for (int i = 0; i < 16; ++i) {
        const float t = (low + high) * .5f, q = 1.f - t;
        const float curve = 3*q*q*t*.16f + 3*q*t*t*.30f + t*t*t;
        if (curve < x) low = t; else high = t;
    }
    const float q = 1.f - (low + high) * .5f;
    return 1.f - q*q*q;
}

// Exact critically damped step. Preserve velocity as a drag reverses and
// the displaced tab changes destination again before reaching its slot.
inline void stepTabPosition(float& position, float& velocity, float target, float dt, bool reduced) {
    constexpr float omega = 28.5f;
    const float delta = position - target;
    const float slope = velocity + omega * delta;
    const float decay = std::exp(-omega * dt);
    velocity = (velocity - omega * slope * dt) * decay;
    position = target + (delta + slope * dt) * decay;
    if (reduced || (std::abs(position - target) < .05f && std::abs(velocity) < 1.f)) {
        position = target;
        velocity = 0.f;
    }
}

inline constexpr float kTabInterGap         = 1.0f;
inline constexpr float kTabPinnedGroupGap   = 4.0f;
inline constexpr float kProgressBarH        = 2.5f;

inline float compactNaturalTabWidth(float contentW) {
    return std::max(280.0f, std::round(contentW * (290.0f / 1200.0f)));
}

inline float compactActiveMinWidth(float slotW) {
    if (slotW <= 0.0f) return 0.0f;
    return std::min(280.0f, std::floor(slotW / 3.0f));
}

// Sidebar
inline constexpr float kSidebarWidth        = 240.0f;
inline constexpr float kSidebarHeaderCapW   = 72.0f;
inline constexpr float kSidebarHeaderPadR   = 4.5f;
inline constexpr float kSidebarRowH         = 32.0f;

inline constexpr int kPageZoomLevels[] = {50, 75, 85, 100, 115, 125, 150, 175, 200, 250, 300};

// Start Page
inline constexpr float kStartColumnW        = 738.0f;
inline constexpr float kStartTopPadding     = 42.0f;
inline constexpr int   kFavCols             = 8;
inline constexpr float kFavIconSize         = 72.0f;
inline constexpr float kFavIconRadius       = kFavIconSize * 0.33f;
inline constexpr float kFavCellW            = 80.0f;
inline constexpr float kFavCellH            = 108.0f;
inline constexpr float kFavColGap           = 14.0f;
inline constexpr float kFavRowGap           = 16.0f;

inline constexpr float kRecentCardW         = 236.0f;
inline constexpr float kRecentCardH         = 156.0f;
inline constexpr float kRecentCardRadius    = 22.0f;
inline constexpr float kRecentCardGap       = 15.0f;
inline constexpr float kRecentIconSize      = 33.0f;

inline constexpr float kPrivacyCardH        = 198.0f;
inline constexpr float kPrivacyCardRadius   = 22.0f;
inline constexpr float kPrivacyRightColX    = 308.0f;
inline constexpr float kPrivacyStatH        = 86.0f;

inline constexpr float kEditBtnW            = 54.0f;
inline constexpr float kEditBtnH            = 26.0f;
inline constexpr float kEditBtnRightPad     = 18.0f;
inline constexpr float kEditBtnBottomPad    = 16.0f;

// Page Menu Popover
inline constexpr float kPageMenuW           = 244.0f;
inline constexpr float kPageMenuRowH        = 30.0f;

// Tab Overview
inline constexpr float kOverviewSearchW     = 182.0f;
inline constexpr float kOverviewSearchH     = 26.0f;
inline constexpr float kOverviewCardRadius  = 11.0f;
inline constexpr float kOverviewCardHeaderH = 25.0f;

// Find-on-Page Banner (SafariMetrics.swift:110)
inline constexpr float kFindBarH            = 43.0f;

// Downloads Popover (DownloadAnimationController.swift DLMetrics)
inline constexpr float kDownloadsMinW       = 280.0f;
inline constexpr float kDownloadsHeaderH    = 46.0f;
inline constexpr float kDownloadsRowH       = 52.0f;
inline constexpr float kDownloadsBottomPad  = 12.0f;
inline constexpr int   kDownloadsMaxRows    = 8;

inline float activeTabLinearExposure(float rawHeadroom) {
    float headroom = std::max(1.0f, rawHeadroom);
    if (headroom <= 1.02f) return 1.0f;
    return std::min(1.07f, 1.0f + .042f * std::min(headroom - 1.0f, 1.6f));
}

inline float accentLinearExposure(float rawHeadroom) {
    float headroom = std::max(1.0f, rawHeadroom);
    if (headroom <= 1.02f) return 1.0f;
    return std::min(1.10f, 1.0f + .06f * std::min(headroom - 1.0f, 1.5f));
}

inline float popoverTextLinearExposure(float rawHeadroom) {
    float headroom = std::max(1.0f, rawHeadroom);
    if (headroom <= 1.02f) return 1.0f;
    return std::min(1.45f, 1.0f + .27f * std::min(headroom - 1.0f, 1.67f));
}

} // namespace Metrics
} // namespace safarium
