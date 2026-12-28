#pragma once

namespace safarium {

struct StickyHeaderScrollState {
    bool hasNativeChildView = false;
    bool hasFullWidthOpaqueStickyHeader = false;
    bool stickyHeaderSettled = false;
    bool webFullscreen = false;
    bool swipeVisuals = false;
    bool isLoading = false;
    bool tabOverviewOpen = false;
    bool pinching = false;
    bool pinchActive = false;
    bool elasticActive = false;
    bool pullRefreshActive = false;
    bool overshootActive = false;
    bool scaleUnchanged = true;
    bool heightUnchanged = true;
    bool xUnchanged = true;
};

// When a macOS native child view is scrolling underneath a settled, opaque,
// full-width sticky/fixed header docked at the top edge, nothing behind the
// toolbar changes visually during pure vertical scrolling. Skipping per-frame
// background snapshots and UI redraw wakeups matches native Safari's behavior
// while preserving immediate updates on stick/unstick transitions and gestures.
inline bool shouldSkipStickyHeaderScrollRedraw(const StickyHeaderScrollState& s) {
    return s.hasNativeChildView &&
           s.hasFullWidthOpaqueStickyHeader &&
           s.stickyHeaderSettled &&
           !s.webFullscreen &&
           !s.swipeVisuals &&
           !s.isLoading &&
           !s.tabOverviewOpen &&
           !s.pinching &&
           !s.pinchActive &&
           !s.elasticActive &&
           !s.pullRefreshActive &&
           !s.overshootActive &&
           s.scaleUnchanged &&
           s.heightUnchanged &&
           s.xUnchanged;
}

} // namespace safarium
