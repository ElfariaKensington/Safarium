#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace safarium {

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
