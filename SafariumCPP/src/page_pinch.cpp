#include "page_pinch.hpp"
#include <algorithm>
#include <cmath>

namespace safarium {
using namespace lg;

namespace {
constexpr float kExitHysteresis = .008f;
constexpr double kTelemetryLatency = .050;
float minCardRatio(Rect page, Rect card) { return std::clamp(card.w / std::max(1.f, page.w), .12f, .9f); }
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
float PagePinchCoordinator::opticalRatio(float accum, bool opening, Rect page, Rect card) {
    const float minimum = minCardRatio(page, card);
    float r = (opening ? 1.f : minimum) * std::exp(accum * 2.25f);
    if (r < minimum) r = minimum - rubberBand(minimum - r, minimum * .16f);
    else if (r > 1) r = 1 + rubberBand(r - 1, .065f);
    return std::max(.08f, r);
}
Rect PagePinchCoordinator::pinchFrame(float ratio, float posT, Rect page, Rect card) {
    const float w = page.w * ratio;
    const float h = lerpf(page.h * ratio, card.h * (w / std::max(1.f, card.w)), posT);
    const float cx = lerpf(page.center().x, card.center().x, posT);
    return {cx - w * .5f, lerpf(page.y, card.y, posT), w, h};
}

void PagePinchCoordinator::overshootTick(float mag, double time, PagePinchResult& result) {
    overshootAccum_ += mag;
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
    const float t = std::clamp((1.f - ratio_) / std::max(.001f, 1.f - minimum), 0.f, 1.f);
    return {stage, opening, true, cardIndex_, pinchFrame(ratio_, t, page_, card_), t, 0};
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
    const bool keepOpen = opening ? commit : !commit;
    const Rect target = keepOpen ? card_ : page_;
    const float cap = opening && !commit ? 10.f : 12.f;
    const float v = unitVelocity(page_.w * velocity_, lastOverviewFrame_, target, cap);
    return {OverviewPinchUpdate::Stage::Finish, opening, keepOpen, cardIndex_, target, keepOpen ? 1.f : 0.f, v};
}

PagePinchResult PagePinchCoordinator::handle(const InputEvent& event, const PagePinchContext& ctx, double time) {
    PagePinchResult result;
    if (event.contactSource == GestureContactSource::PhysicalIndirect && event.contactCount >= 0) {
        hasPhysicalContacts_ = true;
        physicalContacts_ = event.contactCount;
    }
    if (event.type == InputEvent::GestureContacts) {
        if (hasPhysicalContacts_ && physicalContacts_ < 2 && pendingPhysicalEnd_ && mode_ == PagePinchMode::PageOvershoot) {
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
    const float mag = event.magnification;
    const Vec2 point{event.x, event.y};
    if (began) {
        result.handled = true;
        if (mode_ == PagePinchMode::PageOvershoot && pendingPhysicalEnd_ && physicalContacts_ >= 2) {
            pendingPhysicalEnd_ = false;
            beganPassed_ = false;
            overshootTime_ = time;
            overshootVelocity_ = 0;
            if (event.phase == ScrollPhase::Began && std::abs(mag) > .0001f) {
                if (overshootAccum_ + mag > kExitHysteresis) {
                    const float excess = overshootAccum_ + mag - kExitHysteresis;
                    overshootAccum_ = overshootVelocity_ = 0;
                    overshootCurrent_ = 1;
                    result.overshootScale = 1;
                    result.overshootAnchor = overshootAnchor_;
                    resetScaleOnEnd_ = false;
                    tracker_.resume(excess,time);
                    mode_ = PagePinchMode::ChromiumZoom;
                    beganPassed_ = true;
                    forward(result,ctx.nativePinchRouting ? mag : excess);
                } else overshootTick(mag,time,result);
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
            if (event.phase == ScrollPhase::Began && std::abs(mag) > .0001f) overshootTick(mag, time, result);
            beganPassed_ = mag <= .0001f;
            if (beganPassed_) forward(result, 0);
            return result;
        }
        mode_ = PagePinchMode::Undecided;
        const float scale = scaleFor(ctx);
        startedAtBase_ = scale <= 1.001f;
        tracker_.begin(scale);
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
        if (beganPassed_) forward(result, mag);
        return result;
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
        if (ctx.overviewPresented && ctx.overviewOpenTarget) {
            if (accum_ > 0) {
                mode_ = PagePinchMode::ClosingOverview;
                beginOverview = true;
            } else mode_ = PagePinchMode::Swallow;
        } else if (accum_ < 0 && startedAtBase_ && !pageHandles &&
                   (!ctx.overviewPresented || ctx.overviewTransitioning)) {
            mode_ = PagePinchMode::OpeningOverview;
            beginOverview = true;
        } else {
            mode_ = PagePinchMode::ChromiumZoom;
            tracker_.begin(scaleFor(ctx));
            tracker_.cumulativeMag = accum_;
            forward(result, mag);
            return result;
        }
        if (beginOverview) {
            page_ = ctx.fullPage;
            card_ = ctx.card;
            cardIndex_ = ctx.cardIndex;
            const bool opening = mode_ == PagePinchMode::OpeningOverview;
            const Rect current = ctx.overviewTransitioning && ctx.currentZoomRect.w > 0
                ? ctx.currentZoomRect : opening ? page_ : card_;
            const float pageW = std::max(1.f, page_.w);
            if (opening) {
                ratio_ = std::clamp(current.w / pageW, .1f, 1.05f);
                accum_ = std::log(std::max(.1f, ratio_)) / 2.25f;
            } else {
                ratio_ = std::max(.1f, current.w / pageW);
                const float cardRatio = std::max(.1f, card_.w / pageW);
                accum_ = std::log(std::max(.1f, ratio_ / cardRatio)) / 2.25f;
            }
            lastOverviewFrame_ = current;
        }
    }

    switch (mode_) {
    case PagePinchMode::ChromiumZoom: {
        if (ended) {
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
        const bool crossing = tracker_.inwardCrossing(mag, reported, time);
        if (!crossing || (ctx.nativePinchRouting && reported > 1.001f) || ctx.nativeInternalPage || ctx.pageConsumesPinchZoom) {
            forward(result, mag);
            return result;
        }
        // Swift routes the exact floor-crossing event once to the native
        // widget before starting its sub-1x elastic transform.
        if (ctx.nativePinchRouting) forward(result, mag);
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
        const float next = overshootAccum_ + mag;
        if (next > kExitHysteresis) {
            const float excess = next - kExitHysteresis;
            overshootAccum_ = overshootVelocity_ = 0;
            overshootCurrent_ = 1;
            result.overshootScale = 1;
            result.overshootAnchor = overshootAnchor_;
            resetScaleOnEnd_ = false;
            tracker_.resume(excess, time);
            mode_ = PagePinchMode::ChromiumZoom;
            // A native host receives the original gesture event. A synthetic
            // page-scale host only needs the portion past the hysteresis band.
            forward(result, ctx.nativePinchRouting ? mag : excess);
            return result;
        }
        if (next >= 0) {
            overshootAccum_ = next;
            if (overshootCurrent_ < .9999f) {
                overshootCurrent_ = 1;
                overshootVelocity_ = 0;
                overshootTime_ = time;
                result.overshootScale = 1;
                result.overshootAnchor = overshootAnchor_;
            }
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
        const float next = opticalRatio(accum_, opening, page_, card_);
        const double dt = std::max(.004, time - lastTime_);
        if (ended && dt > .05 && std::abs(mag) < .0001f) velocity_ = 0;
        else velocity_ = velocity_ * .45f + float((next - ratio_) / dt) * .55f;
        lastTime_ = time;
        ratio_ = next;
        if (ended) {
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
