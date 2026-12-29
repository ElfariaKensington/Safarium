#include "page_pinch.hpp"
#include <algorithm>
#include <cmath>

namespace safarium {
using namespace lg;

namespace {
constexpr float kExitHysteresis = .008f;
constexpr double kTelemetryLatency = .050;
float minCardRatio(Rect page, Rect card) { return std::clamp(card.w / std::max(1.f, page.w), .001f, .999f); }

// Keep the same log-scale coordinate in both directions. Beyond either
// endpoint, taper the motion without changing the slope at the crossing.
constexpr float kPinchGain = 2.25f;
constexpr float kCardStretch = .035f;
constexpr float kPageStretch = .50f;
float overviewRatio(float& accum, float minimum) {
    const float floor = std::log(minimum);
    // Bound the excess finger travel so a long squeeze doesn't trap the grid.
    const float zoom = std::clamp(accum * kPinchGain, floor - 3*kCardStretch, 3*kPageStretch);
    accum = zoom / kPinchGain;
    if (zoom < floor) return minimum * (1 + kCardStretch * std::tanh((zoom - floor) / kCardStretch));
    if (zoom > 0) return 1 + kPageStretch * std::tanh(zoom / kPageStretch);
    return std::exp(zoom);
}

float overviewMagnification(float ratio, float minimum) {
    // Catch a returning page at its displayed size, including either stretch.
    auto inverse = [](float excess, float limit) {
        return limit * std::atanh(std::clamp(excess / limit, -.999f, .999f));
    };
    if (ratio < minimum) return (std::log(minimum) + inverse(ratio / minimum - 1, kCardStretch)) / kPinchGain;
    if (ratio > 1) return inverse(ratio - 1, kPageStretch) / kPinchGain;
    return std::log(ratio) / kPinchGain;
}
float scaleFor(const PagePinchContext& ctx) { return ctx.nativeInternalPage ? 1.f : std::max(1.f, ctx.pageScale); }
void forward(PagePinchResult& result, float mag) {
    result.forwardToPage = true;
    result.forwardMagnification = mag;
}
}

void PageOvershootSpring::snap(float scale) {
    value=scale;
    returning=false;
}
void PageOvershootSpring::observeViewport(float scale, bool pinching) {
    // A whole zoom in and out can be queued before the first paint. An
    // intermediate frame from that sequence cannot cancel its own return.
    // A settled external zoom, on the other hand, owns the page scale.
    if (returning && !pinching && scale > 1.001f) snap(1.f);
}
void PageOvershootSpring::release(float speed) {
    displacement=value-1;
    if(displacement>=-.0005f){snap(1);return;}
    elapsed=0;
    velocity=std::isfinite(speed)?std::clamp(speed,-.85f,-18*displacement*.85f):0;
    returning=true;
}
void PageOvershootSpring::step(float dt) {
    if(!returning)return;
    elapsed+=dt;
    const float x=(displacement+(velocity+18*displacement)*elapsed)*std::exp(-18*elapsed);
    if(x>=-.0005f || elapsed>=.55f)snap(1);
    else value=1+std::max(-.30f,x);
}

void PagePinchCoordinator::ScaleTracker::begin(float scale) {
    start = reported = estimated = std::max(1.f, scale);
    cumulativeMag = 0;
    unlocked = false;
    direction = 0;
    recent.clear();
}

void PagePinchCoordinator::ScaleTracker::resume(float positiveMag, double time) {
    float mag = std::max(0.f, positiveMag);
    const float factor = std::clamp(1.f + mag, 1.f, 2.f);
    begin(1);
    unlocked = true;
    cumulativeMag = mag;
    direction = mag > 0 ? 1 : 0;
    estimated = std::min(5.f, factor);
    if (mag > 0) recent.push_back({time, factor});
}

bool PagePinchCoordinator::ScaleTracker::inwardCrossing(float mag, float reportedScale, double time) {
    const float nowReported = std::max(1.f, reportedScale);
    const float factor = std::clamp(1.f + mag, .5f, 2.f);
    const float previous = estimated;
    cumulativeMag += mag;
    const int dir = mag < -.0001f ? -1 : mag > .0001f ? 1 : 0;
    if (dir && dir != direction) {
        recent.clear();
        direction = dir;
    }
    std::erase_if(recent, [&](const auto& sample) { return sample.time < time - kTelemetryLatency; });
    if (std::abs(nowReported - reported) > .0005f) {
        const bool firstUnlock = !unlocked;
        reported = nowReported;
        unlocked = true;
        if (firstUnlock) {
            estimated = nowReported;
            recent.clear();
            recent.push_back({time, factor});
        } else {
            recent.push_back({time, factor});
            float recentFactor = 1;
            for (const auto& sample : recent) recentFactor *= sample.factor;
            const float advanced = std::clamp(estimated * factor, 1.f, 5.f);
            if (mag < 0) {
                const float lower = std::max(1.f, nowReported * std::min(1.f, recentFactor));
                estimated = std::max(lower, std::min(nowReported, advanced));
            } else if (mag > 0) {
                const float upper = std::min(5.f, nowReported * std::max(1.f, recentFactor));
                estimated = std::min(upper, std::max(nowReported, advanced));
            } else {
                estimated = nowReported;
            }
        }
    } else if (unlocked) {
        recent.push_back({time, factor});
        estimated = std::clamp(estimated * factor, 1.f, 5.f);
    } else {
        estimated = nowReported;
    }
    if (mag >= 0) return false;
    if (nowReported <= 1.005f && estimated <= 1.002f) return true;
    if (unlocked && previous <= 1.001f && estimated <= 1.001f && nowReported <= 1.35f) return true;
    return !unlocked && start <= 1.04f && nowReported <= 1.04f && cumulativeMag <= -.08f;
}

void PagePinchCoordinator::reset() {
    mode_ = PagePinchMode::Idle;
    beganPassed_ = false;
    startedAtBase_ = true;
    resetScaleOnEnd_ = false;
    hasPhysicalContacts_ = pendingPhysicalEnd_ = false;
    physicalContacts_ = 0;
    tracker_.begin(1);
    lastNativeZoomEnd_ = -1;
    accum_ = 0;
    ratio_ = 1;
    velocity_ = 0;
    lastTime_ = lastRefresh_ = 0;
    page_ = card_ = lastOverviewFrame_ = {};
    cardIndex_ = -1;
    overshootAccum_ = overshootVelocity_ = 0;
    overshootCurrent_ = 1;
    overshootTime_ = 0;
    overshootAnchor_ = {};
}

float PagePinchCoordinator::rubberBand(float overflow, float dimension) {
    if (overflow <= 0 || dimension <= 0) return 0;
    return (1.f - 1.f / (overflow * kRubberBandConstant / dimension + 1.f)) * dimension;
}
float PagePinchCoordinator::inverseRubberBand(float offset, float dimension) {
    if (offset <= 0 || dimension <= 0) return 0;
    const float clamped = std::min(offset, dimension * .995f);
    return (dimension / kRubberBandConstant) * (clamped / (dimension - clamped));
}
float PagePinchCoordinator::overshootScale(float accum) {
    return accum < 0 ? std::max(kMinOvershootScale, 1.f - rubberBand(-accum, kOvershootDimension)) : 1.f;
}
float PagePinchCoordinator::unitVelocity(float widthVelocity, Rect from, Rect to, float cap) {
    const float distance = to.w - from.w;
    if (std::abs(distance) <= 2) return 0;
    return std::min(cap, std::max(-6.f, widthVelocity / distance));
}
Rect PagePinchCoordinator::pinchFrame(float ratio, float posT, Rect page, Rect card) {
    const float w = page.w * ratio;
    const float h = lerpf(page.h * ratio, card.h * (w / std::max(1.f, card.w)), std::clamp(posT, 0.f, 1.f));
    const float cx = lerpf(page.center().x, card.center().x, posT);
    return {cx - w * .5f, lerpf(page.y, card.y, posT), w, h};
}

void PagePinchCoordinator::overshootTick(float mag, double time, PagePinchResult& result) {
    // Began can carry the entire regrab. Spend its travel exactly as a
    // Changed sample, including any part that crosses back into page zoom.
    const float total = overshootAccum_ + mag;
    if (total > kExitHysteresis) {
        const float excess = total - kExitHysteresis;
        overshootAccum_ = overshootVelocity_ = 0;
        overshootCurrent_ = 1;
        result.overshootScale = 1;
        result.overshootAnchor = overshootAnchor_;
        resetScaleOnEnd_ = false;
        tracker_.resume(excess, time);
        mode_ = PagePinchMode::ChromiumZoom;
        // The rest of the update already went into unwinding the spring.
        beganPassed_ = true;
        forward(result, excess);
        return;
    }
    if (total >= 0) {
        overshootAccum_ = total;
        if (overshootCurrent_ < .9999f) {
            overshootCurrent_ = 1;
            overshootVelocity_ = 0;
            overshootTime_ = time;
            result.overshootScale = 1;
            result.overshootAnchor = overshootAnchor_;
        }
        return;
    }
    overshootAccum_ = total;
    const float next = overshootScale(overshootAccum_);
    const double dt = time - overshootTime_;
    if (dt >= .002) {
        const float instant = float((next - overshootCurrent_) / dt);
        overshootVelocity_ = ((instant > 0 && overshootVelocity_ < 0) || (instant < 0 && overshootVelocity_ > 0))
            ? instant : overshootVelocity_ * .45f + instant * .55f;
    }
    overshootTime_ = time;
    overshootCurrent_ = next;
    result.overshootScale = next;
    result.overshootAnchor = overshootAnchor_;
}

void PagePinchCoordinator::finishOvershoot(const PagePinchContext& ctx, float velocity, PagePinchResult& result) {
    result.overshootReleaseVelocity = velocity;
    result.overshootAnchor = overshootAnchor_;
    result.resetPageScaleOnRelease = resetScaleOnEnd_ && ctx.pageScale > 1.001f;
    resetScaleOnEnd_ = false;
    overshootCurrent_ = 1;
    overshootVelocity_ = 0;
}

OverviewPinchUpdate PagePinchCoordinator::overviewUpdate(bool opening, OverviewPinchUpdate::Stage stage) const {
    const float minimum = minCardRatio(page_, card_);
    // The entire grid scales about one fixed point, even past full size.
    // Only the backdrop opacity stops at the endpoints.
    const float t = (1.f - ratio_) / std::max(.001f, 1.f - minimum);
    return {stage, opening, true, cardIndex_, pinchFrame(ratio_, t, page_, card_), std::clamp(t, 0.f, 1.f), 0};
}

std::optional<OverviewPinchUpdate> PagePinchCoordinator::resizeOverview(Rect page, Rect card) {
    const bool opening = mode_ == PagePinchMode::OpeningOverview;
    if (!opening && mode_ != PagePinchMode::ClosingOverview) return {};
    const float oldMin = minCardRatio(page_, card_);
    const float newMin = minCardRatio(page, card);
    // Preserve travel between the two endpoints. Beyond an endpoint the
    // elastic stretch is relative to the card or full page itself.
    if (ratio_ < oldMin) {
        ratio_ *= newMin / oldMin;
    } else if (ratio_ <= 1.f) {
        const float span = (1.f - newMin) / (1.f - oldMin);
        ratio_ = 1.f - (1.f - ratio_) * span;
        velocity_ *= span;
    }
    page_ = page;
    card_ = card;
    accum_ = overviewMagnification(ratio_, newMin);
    auto update = overviewUpdate(opening, OverviewPinchUpdate::Stage::Update);
    lastOverviewFrame_ = update.frame;
    return update;
}

OverviewPinchUpdate PagePinchCoordinator::finishOverview(bool opening) const {
    const float span = std::max(.001f, 1.f - minCardRatio(page_, card_));
    const float t = (1.f - ratio_) / span;
    const float projected = (1.f - (ratio_ + velocity_ * .16f)) / span;
    bool commit;
    if (opening) {
        if (velocity_ > .10f) commit = t > .72f && projected > .55f;
        else if (velocity_ < -.10f) commit = projected > .42f;
        else commit = t > .50f;
    } else {
        if (velocity_ < -.10f) commit = t < .28f && projected < .45f;
        else if (velocity_ > .10f) commit = projected < .58f;
        else commit = t < .50f;
    }
    const bool keepOpen = t >= 1 || (t > 0 && (opening ? commit : !commit));
    const Rect target = keepOpen ? card_ : page_;
    const float cap = opening && !commit ? 10.f : 12.f;
    const float v = unitVelocity(page_.w * velocity_, lastOverviewFrame_, target, cap);
    return {OverviewPinchUpdate::Stage::Finish, opening, keepOpen, cardIndex_, target, keepOpen ? 1.f : 0.f, v};
}

PagePinchResult PagePinchCoordinator::handle(const InputEvent& event, const PagePinchContext& ctx, double time) {
    PagePinchResult result;
    const bool trackingOverview = mode_ == PagePinchMode::OpeningOverview || mode_ == PagePinchMode::ClosingOverview;
    if (event.type == InputEvent::GestureContacts && event.phase == ScrollPhase::Cancelled) {
        hasPhysicalContacts_ = false;
        physicalContacts_ = 0;
    }
    if (event.contactSource == GestureContactSource::PhysicalIndirect && event.contactCount >= 0) {
        hasPhysicalContacts_ = true;
        physicalContacts_ = event.contactCount;
    }
    if (event.type == InputEvent::GestureContacts) {
        if (trackingOverview && physicalContacts_ < 2 && (pendingPhysicalEnd_ || event.phase == ScrollPhase::Cancelled)) {
            if (time - lastTime_ > .05) velocity_ = 0;
            result.handled = true;
            result.overview = finishOverview(mode_ == PagePinchMode::OpeningOverview);
            pendingPhysicalEnd_ = false;
            mode_ = PagePinchMode::Idle;
        } else if (physicalContacts_ < 2 && pendingPhysicalEnd_ && mode_ == PagePinchMode::PageOvershoot) {
            pendingPhysicalEnd_ = false;
            mode_ = PagePinchMode::Idle;
            result.handled = true;
            finishOvershoot(ctx,0,result);
        }
        return result;
    }
    if (event.type != InputEvent::Magnify || (!active() && !ctx.mainPane.contains({event.x, event.y}))) return result;
    const bool began = event.phase == ScrollPhase::Began || event.phase == ScrollPhase::MayBegin;
    const bool ended = event.phase == ScrollPhase::Ended || event.phase == ScrollPhase::Cancelled;
    float mag = event.magnification;
    const Vec2 point{event.x, event.y};
    // AppKit may split one held pinch into several magnify sequences.
    // Keep the original card and scale through pauses and reversals.
    if (trackingOverview && !ended) {
        pendingPhysicalEnd_ = false;
        if (began) velocity_ = 0;
    } else if (began) {
        result.handled = true;
        if (mode_ == PagePinchMode::PageOvershoot && pendingPhysicalEnd_ && physicalContacts_ >= 2) {
            pendingPhysicalEnd_ = false;
            beganPassed_ = false;
            overshootTime_ = time;
            overshootVelocity_ = 0;
            if (event.phase == ScrollPhase::Began && std::abs(mag) > .0001f) {
                overshootTick(mag, time, result);
            }
            return result;
        }
        pendingPhysicalEnd_ = false;
        if (mode_ == PagePinchMode::PageOvershoot) finishOvershoot(ctx, 0, result);
        const float liveOvershoot = ctx.nativeInternalPage ? 1.f : ctx.currentOvershootScale;
        if (liveOvershoot < .999f && !ctx.overviewPresented && !ctx.nativeInternalPage && !ctx.pageConsumesPinchZoom) {
            // Catch an in-flight spring at its current scale and preserve its origin.
            mode_ = PagePinchMode::PageOvershoot;
            startedAtBase_ = false;
            tracker_.begin(1);
            overshootAccum_ = -inverseRubberBand(1.f - liveOvershoot, kOvershootDimension);
            overshootCurrent_ = liveOvershoot;
            overshootVelocity_ = 0;
            overshootTime_ = time;
            overshootAnchor_ = point;
            resetScaleOnEnd_ = false;
            result.overshootReleaseVelocity.reset();
            result.overshootScale = liveOvershoot;
            result.overshootAnchor = point;
            beganPassed_ = mag <= .0001f;
            if (beganPassed_) forward(result, 0);
            if (event.phase == ScrollPhase::Began && std::abs(mag) > .0001f) overshootTick(mag, time, result);
            return result;
        }
        mode_ = PagePinchMode::Undecided;
        // A new pinch can start before the last compositor frame is
        // reported. Keep the factors already sent across that boundary.
        const bool continuing = ctx.nativePinchRouting && !ctx.nativeInternalPage &&
            !ctx.overviewPresented && time - lastNativeZoomEnd_ <= kTelemetryLatency;
        const float scale = continuing ? tracker_.estimated : scaleFor(ctx);
        if (event.phase == ScrollPhase::Began) lastNativeZoomEnd_ = -1;
        startedAtBase_ = scale <= 1.001f;
        tracker_.begin(scale);
        tracker_.reported = scaleFor(ctx);
        accum_ = event.phase == ScrollPhase::Began && std::abs(mag) > .0001f ? mag : 0.f;
        ratio_ = 1;
        velocity_ = 0;
        lastTime_ = time;
        overshootAccum_ = overshootVelocity_ = 0;
        overshootCurrent_ = 1;
        overshootTime_ = time;
        overshootAnchor_ = point;
        resetScaleOnEnd_ = false;
        beganPassed_ = !ctx.overviewPresented;
        // Began can carry the entire zoom. Run that sample through the
        // same tracker as Changed so a reversal uses the actual sent scale.
        if (beganPassed_ && !ctx.nativeInternalPage && ctx.nativePinchRouting &&
            event.phase == ScrollPhase::Began && (mag > 0 || (!startedAtBase_ && mag < 0))) {
            mode_ = PagePinchMode::ChromiumZoom;
            accum_ = 0;
        } else {
            if (beganPassed_) forward(result, ctx.pageConsumesPinchZoom ? mag : 0.f);
            return result;
        }
    }
    if (!active()) return result;
    result.handled = true;
    accum_ += mag;
    bool beginOverview = false;
    if (mode_ == PagePinchMode::Undecided) {
        if (ended) {
            mode_ = PagePinchMode::Idle;
            if (beganPassed_) forward(result, mag);
            return result;
        }
        if (std::abs(accum_) < .004f) return result;
        const bool pageHandles = !ctx.nativeInternalPage && ctx.pageConsumesPinchZoom;
        if (ctx.overviewTransitioning) {
            // Until the card lands, the visible surface owns both directions.
            // The previous tab may still be selected and must not receive zoom.
            mode_ = accum_ < 0 ? PagePinchMode::OpeningOverview : PagePinchMode::ClosingOverview;
            beginOverview = true;
        } else if (ctx.overviewPresented && ctx.overviewOpenTarget) {
            if (accum_ > 0) {
                mode_ = PagePinchMode::ClosingOverview;
                beginOverview = true;
            } else mode_ = PagePinchMode::Swallow;
        } else if (accum_ < 0 && startedAtBase_ && !pageHandles && !ctx.overviewPresented) {
            mode_ = PagePinchMode::OpeningOverview;
            beginOverview = true;
        } else {
            mode_ = PagePinchMode::ChromiumZoom;
            if (!ctx.nativePinchRouting) tracker_.begin(scaleFor(ctx));
            tracker_.cumulativeMag = accum_;
            if (!ctx.nativePinchRouting) {
                forward(result, mag);
                return result;
            }
        }
        if (beginOverview) {
            page_ = ctx.fullPage;
            card_ = ctx.card;
            cardIndex_ = ctx.cardIndex;
            const bool opening = mode_ == PagePinchMode::OpeningOverview;
            const Rect current = ctx.overviewTransitioning && ctx.currentZoomRect.w > 0
                ? ctx.currentZoomRect : opening ? page_ : card_;
            ratio_ = current.w / std::max(1.f, page_.w);
            accum_ = overviewMagnification(ratio_, minCardRatio(page_, card_));
            lastOverviewFrame_ = current;
        }
    }

    switch (mode_) {
    case PagePinchMode::ChromiumZoom: {
        if (ended) {
            if (ctx.nativePinchRouting && !ctx.nativeInternalPage &&
                event.phase == ScrollPhase::Ended && tracker_.estimated > 1.001f &&
                std::abs(tracker_.estimated - scaleFor(ctx)) > .001f)
                lastNativeZoomEnd_ = time;
            mode_ = PagePinchMode::Idle;
            result.refreshPageScale = true;
            forward(result, mag);
            return result;
        }
        if (time - lastRefresh_ >= .032) {
            lastRefresh_ = time;
            result.refreshPageScale = true;
        }
        const float reported = scaleFor(ctx);
        if (ctx.nativePinchRouting) {
            // The compositor multiplies the factors we send. Its asynchronous
            // viewport report can be several gestures behind on a busy page.
            // Count each update once, including the first one after Begin.
            if (reported == 1.f && tracker_.reported > 1.f && mag < 0)
                tracker_.estimated = 1.f;
            tracker_.reported = reported;
            const float next = tracker_.estimated * std::clamp(1.f + mag, .5f, 2.f);
            tracker_.estimated = std::clamp(next, 1.f, 5.f);
            forward(result, mag);
            if (next >= 1.f || ctx.nativeInternalPage || ctx.pageConsumesPinchZoom) return result;
            // Apply only the part below 1x to the elastic surface. Waiting for
            // another event here loses motion during a fast reversal.
            mag = next - 1.f;
        } else {
            if (!tracker_.inwardCrossing(mag, reported, time) || ctx.nativeInternalPage || ctx.pageConsumesPinchZoom) {
                forward(result, mag);
                return result;
            }
        }
        resetScaleOnEnd_ = reported > 1.001f;
        mode_ = PagePinchMode::PageOvershoot;
        overshootAccum_ = overshootVelocity_ = 0;
        overshootCurrent_ = 1;
        overshootTime_ = time;
        overshootAnchor_ = point;
        [[fallthrough]];
    }
    case PagePinchMode::PageOvershoot: {
        if (ended) {
            if (hasPhysicalContacts_ && physicalContacts_ >= 2) {
                pendingPhysicalEnd_ = true;
                overshootVelocity_ = 0;
                return result;
            }
            pendingPhysicalEnd_ = false;
            mode_ = PagePinchMode::Idle;
            const float release = time - overshootTime_ > .05 && std::abs(mag) < .0001f ? 0.f : overshootVelocity_;
            finishOvershoot(ctx, release, result);
            if (beganPassed_) forward(result, mag);
            return result;
        }
        overshootTick(mag, time, result);
        return result;
    }
    case PagePinchMode::Swallow:
        if (ended) {
            mode_ = PagePinchMode::Idle;
            if (beganPassed_) forward(result, mag);
        }
        return result;
    case PagePinchMode::OpeningOverview:
    case PagePinchMode::ClosingOverview: {
        const bool opening = mode_ == PagePinchMode::OpeningOverview;
        const float next = overviewRatio(accum_, minCardRatio(page_, card_));
        const double dt = std::max(.004, time - lastTime_);
        if (ended && dt > .05 && std::abs(mag) < .0001f) velocity_ = 0;
        else velocity_ = velocity_ * .45f + float((next - ratio_) / dt) * .55f;
        lastTime_ = time;
        ratio_ = next;
        // AppKit can cancel a magnify sequence and begin another without a
        // lift. An explicit contact cancellation still ends the whole gesture.
        if (ended && hasPhysicalContacts_ && physicalContacts_ >= 2) {
            pendingPhysicalEnd_ = true;
        } else if (ended) {
            pendingPhysicalEnd_ = false;
            mode_ = PagePinchMode::Idle;
            result.overview = finishOverview(opening);
            if (beganPassed_) forward(result, 0);
        } else {
            result.overview = overviewUpdate(opening, beginOverview ? OverviewPinchUpdate::Stage::Begin : OverviewPinchUpdate::Stage::Update);
            lastOverviewFrame_ = result.overview->frame;
        }
        return result;
    }
    default: return result;
    }
}

} // namespace safarium
