#include "safarium_app.hpp"
#include "tab_thumbnail_cache.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

namespace safarium {
namespace {
// A toolbar over an empty white document can already count as a useful tab
// thumbnail. Compare the body alone to distinguish that paint from a page.
WebTabSlot::RefreshCover::Body sampleBody(const lg::Image& frame) {
    auto thumb = downscaleThumbnail(frame, 96);
    const int width = thumb.width(), height = thumb.height();
    if (width < 2 || height < 3) return {};
    const auto pixels = thumb.pixels();
    if (pixels.size() < size_t(width) * height * 4) return {};
    const int first = std::max(1, height / 7);
    int edges = 0;
    double sum[3]{}, squares = 0;
    for (int y = first; y < height; ++y) {
        for (int x = 1; x < width; ++x) {
            const auto* p = pixels.data() + (y * width + x) * 4;
            int contrast = 0;
            for (int c = 0; c < 3; ++c) {
                contrast += std::abs(int(p[c]) - p[c - 4]) + std::abs(int(p[c]) - p[c - width * 4]);
                sum[c] += p[c];
                squares += p[c] * p[c];
            }
            edges += contrast >= 42;
        }
    }
    // A fading document can have all its edges even at low opacity. Its
    // per-channel deviation falls with opacity, independent of canvas tint.
    const double count = (height - first) * (width - 1);
    for (double s : sum) squares -= s * s / count;
    return {float(edges / count), float(std::sqrt(std::max(0., squares / (3 * count))))};
}
} // namespace

bool SafariumApp::requestPageRefresh(double now) {
    const int i = bar_.selected;
    if (refreshRequest_ || webFullscreen_ || i < 0 || i >= int(webTabs_.size()) ||
        activeTabIsStartPage() || activeTabIsHistoryPage()) return false;
    auto& slot = webTabs_[i];
    if (!slot.tab) return false;
    if (slot.failure.error()) return reloadWebTab(slot);
    if (slot.tab->hasPostData()) {
        confirmFormResubmission([this, id = slot.slotId, rev = slot.navigationRevision] {
            const int index = findTabIndexBySlotId(id);
            if (index < 0 || index != bar_.selected) return;
            auto& current = webTabs_[index];
            if (current.tab && current.navigationRevision == rev) reloadWebTab(current);
        });
        return false;
    }
    auto job = std::make_shared<RefreshRequest>();
    job->slot = slot.slotId;
    job->document = slot.navigationRevision;
    job->deadline = now + .18;
    refreshRequest_ = job;
    if (slot.refreshCover && slot.reloadHoldFrame) {
        // A second pull must start from the page actually being displayed.
        job->image = slot.reloadHoldFrame;
        job->complete = true;
    } else if (slot.tab->hasNativeChildView()) {
        // The last cached thumbnail might be scrolled far away from the top.
        // Never retain the tab or its window in a renderer callback.
        slot.tab->captureLiveFrameFast([pending = std::weak_ptr(job)](auto surface, int w, int h) {
            if (auto request = pending.lock()) {
                if (surface && w > 0 && h > 0)
                    request->image = lg::Image::fromNativeSurface(w, h, std::move(surface));
                request->complete = true;
            }
        });
    } else {
        job->complete = true;
    }
    wakeDisplay();
    return true;
}

void SafariumApp::dispatchPageRefresh(double now) {
    if (!refreshRequest_->complete && now < refreshRequest_->deadline) return;
    auto request = std::exchange(refreshRequest_, {});
    const int i = findTabIndexBySlotId(request->slot);
    if (i < 0 || i != bar_.selected || webFullscreen_ || swipe_.visuals() ||
        activeTabIsStartPage() || activeTabIsHistoryPage()) {
        pullRefresh_.notifyRefreshTerminated();
        return;
    }
    auto& slot = webTabs_[i];
    if (!slot.tab || slot.navigationRevision != request->document || slot.tab->hasPostData() ||
        slot.failure.error()) {
        pullRefresh_.notifyRefreshTerminated();
        return;
    }
    slot.navigationPrivacy = {};
    if (!reloadWebTab(slot, false, &request->image)) {
        clearReloadHold(slot);
        pullRefresh_.notifyRefreshTerminated();
        return;
    }
    if (slot.refreshCover && pullRefresh_.isScrollingDuringRefresh())
        releaseNavigationCoverForInput(slot);
    if (slot.refreshCover) slot.refreshCover->previous = sampleBody(slot.reloadHoldFrame);
}

void SafariumApp::deliverRefreshScroll(double now) {
    const int i = findTabIndexBySlotId(refreshScroll_->slot);
    if (i < 0 || i != bar_.selected || webFullscreen_ || swipe_.visuals()) {
        refreshScroll_.reset();
        return;
    }
    auto& slot = webTabs_[i];
    if (!slot.tab || slot.navigationRevision != refreshScroll_->document || slot.failure.error()) {
        refreshScroll_.reset();
        return;
    }
    if (!slot.navigationReady && now < refreshScroll_->deadline && refreshScroll_->packets.size() < 64)
        return;
    auto pending = std::exchange(refreshScroll_, {});
    for (const auto& packet : pending->packets)
        slot.tab->sendTrackpadScroll(packet.x, packet.y, packet.dx, packet.dy, packet.phase);
}

bool SafariumApp::replacementPainted(WebTabSlot& slot) const {
    if (!slot.refreshCover) return true;
    auto& preview = *slot.refreshCover;
    const float age = time_ - slot.reloadHoldStartedAt;
    // The first contentful paint may be only a header, an empty player
    // or a loading grid. Require consecutive complete captures, with a
    // bounded wait if the new page really is substantially simpler.
    const bool waitingForDocument = !slot.navigationReady && (slot.isLoading || age < .32f);
    const bool waitingForVideo = age < 2.f && preview.video && !slot.hasPlayableVideo &&
                                 !slot.tab->hasPlayableVideo();
    auto incomplete = [&] {
        const auto& before = preview.previous;
        const auto body = sampleBody(slot.frame);
        return (before.detail > .025f && body.detail < std::min(.06f, before.detail * .25f)) ||
               (before.contrast > 6.f && body.contrast < before.contrast * .80f);
    };
    if (waitingForDocument || waitingForVideo || (age < 2.f && incomplete())) {
        preview.firstValidPaint.reset();
        return false;
    }
    // Multiple capture callbacks can describe one compositor frame. Keep
    // the outgoing surface through the recoil and confirm a later paint.
    if (!preview.firstValidPaint) preview.firstValidPaint = time_;
    const float stable = time_ - *preview.firstValidPaint;
    if (pullRefresh_.overscrollOffset() >= .25f) {
        // A slow subresource can leave the indicator running for seconds.
        // Let genuinely stable content become interactive during that wait.
        return slot.isLoading && stable >= .30f;
    }
    return stable >= .10f;
}
} // namespace safarium
