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

// Chromium updates the live inset independently. A solid header also
// needs no per-scroll redraw once its backing has settled.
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
