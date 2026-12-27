#include "pull_refresh.hpp"
#include "elastic_scroll.hpp"
#include "inferred_wheel_pull.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>

namespace safarium {
using namespace lg;
namespace {
using Kind = PullRefreshResult::Kind;
using Scroll = ScrollPhase;

bool momentum(Scroll phase) {
    return phase == Scroll::MomentumBegan || phase == Scroll::MomentumChanged || phase == Scroll::MomentumEnded;
}

constexpr float momentumScale = .55f;
// Absorb part of the impact before the velocity clamp, so fast flicks
// no longer all produce the same maximum bounce.
constexpr float edgeImpactTransfer = .70f;
constexpr double wheelIdleSeconds = .12;
constexpr double pi = std::numbers::pi_v<double>;

PullRefreshDelta inferredPullDelta(float current, float deltaY, float viewportHeight) {
    if (deltaY <= 0) return PullRefreshController::applyPullDelta(current, deltaY, viewportHeight);
    const InferredWheelPull curve(124.f);
    const float viewport = std::max(PullRefreshController::minViewportLength, viewportHeight);
    const float force = ElasticScrollEngine::hyperbolicReboundDelta(curve.expand(current), viewport) + deltaY;
    return {curve.compress(ElasticScrollEngine::hyperbolicElasticDelta(force, viewport)), 0};
}
}

PullRefreshDelta PullRefreshController::applyPullDelta(float current, float deltaY, float viewportHeight) {
    const float cur = std::max(0.f, current);
    if (!std::isfinite(deltaY) || std::abs(deltaY) <= .0001f) return {cur, 0};
    if (deltaY < 0) {
        const float candidate = cur + deltaY;
        return {std::max(0.f, candidate), std::min(0.f, candidate)};
    }
    double next = cur, remaining = deltaY;
    if (next < holdOffsetY) {
        const double freeRoom = holdOffsetY - next;
        if (remaining <= freeRoom) return {float(next + remaining), 0};
        next = holdOffsetY;
        remaining -= freeRoom;
    }
    const double H = std::max(minViewportLength, viewportHeight);
    const double c = trackpadHyperbolicCoeff;
    const double maxExcess = H * maxExcessFraction;
    const double excess = std::clamp(next - holdOffsetY, 0.0, maxExcess);
    if (excess >= maxExcess) return {float(holdOffsetY + maxExcess), 0};
    const double force = excess * H / (c * std::max(1.0, H - excess)) + remaining;
    const double damped = c * force * H / (H + c * force);
    return {float(holdOffsetY + std::clamp(damped, excess, maxExcess)), 0};
}

float PullRefreshController::recoilOffset(float start, float target, float velocity, double elapsed) {
    const double t = std::max(0.0, elapsed);
    // A release from rest should ease into the return. Keep the existing
    // momentum curve for flings so their peak displacement stays unchanged.
    if (velocity == 0) {
        constexpr double returnOmega = 15.0;
        const double u = returnOmega * t;
        return float(target + (start - target) * (1 + u) * std::exp(-u));
    }
    return float(target + (start - target + velocity * t) * std::exp(-recoilDecayRate * t));
}

float PullRefreshController::popScale(double elapsed) {
    if (elapsed <= 0 || elapsed >= popDuration) return 1;
    if (elapsed < popPeakTime)
        return float(1 + (popPeakScale - 1) * std::sin(elapsed / popPeakTime * pi / 2));
    const double t = (elapsed - popPeakTime) / (popDuration - popPeakTime);
    return float(1 + (popPeakScale - 1) * .5 * (1 + std::cos(t * pi)));
}

float PullRefreshController::spinAngleRadians(double elapsed) {
    const double t = std::max(0.0, elapsed);
    // Critically damped spring twist to 180° (pi) matching macOS/iOS Safari's
    // pull-to-refresh release twist; the 8-spoke clockwise opacity wave keeps
    // pulsing continuously after the twist settles.
    const double u = spinSpringOmega * t;
    return float(spinTargetRadians * (1.0 - (1.0 + u) * std::exp(-u)));
}

bool PullRefreshController::isActive() const {
    return owning_ || offset_ > .05f || phase_ != Phase::idle;
}

const char* PullRefreshController::phaseNameForTesting() const {
    switch (phase_) {
    case Phase::idle: return "idle";
    case Phase::pulling: return "pulling";
    case Phase::recoiling: return "recoiling";
    case Phase::refreshing: return "refreshing";
    case Phase::dismissing: return "dismissing";
    }
    return "idle";
}

void PullRefreshController::notifyScrollY(float scrollY) {
    if (std::isfinite(scrollY)) lastReportedScrollY_ = std::max(0.f, scrollY);
}

void PullRefreshController::syncInteractionState() {
    const bool active = isActive();
    if (active != lastReportedActive_) {
        lastReportedActive_ = active;
        if (onInteractionChanged) onInteractionChanged(active);
    }
}

void PullRefreshController::setVisual(float offset, DisplayState display) {
    offset_ = std::max(0.f, offset);
    display_ = display;
    if (onOverscrollChanged) onOverscrollChanged(offset_);
    syncInteractionState();
}

PullRefreshController::DisplayState PullRefreshController::pullingState(float offset) {
    const float progress = clampf(offset / triggerOffsetY, 0.f, 1.f);
    return {DisplayState::Kind::pulling, progress, progress};
}

PullRefreshController::DisplayState PullRefreshController::spinningState(double elapsed) {
    const double t = std::max(0.0, elapsed);
    return {DisplayState::Kind::spinning, 1, 1, popScale(t), 0, spinAngleRadians(t), float(t)};
}

PullRefreshController::ScrollResult PullRefreshController::input(const InputEvent& event,
                                                                  const PullRefreshMetrics& metrics, double now) {
    if (event.type != InputEvent::Scroll) return {};
    if (metrics.viewportHeight > 1) viewportHeight_ = metrics.viewportHeight;
    const float liveY = std::max(0.f, metrics.scrollY.value_or(metrics.atTop ? 0.f : 1000.f));
    const bool innerUp = metrics.canInnerScrollUp || (!metrics.atTop && !metrics.scrollY);
    const bool atTop = metrics.atTop && liveY <= 1 && !innerUp;
    notifyScrollY(liveY);

    const bool wheel = event.phase == Scroll::Unspecified;
    if (wheelDeadline_ && !wheel && owning_) resetImmediately();
    advanceWheelPull(now);
    if (wheelDeadline_ && (!wheel || now >= wheelDeadline_))
        finishWheel(now, atTop && metrics.reloadable);

    // Hand the entire scroll to the page. The gap closes independently of
    // the network load and keeps its current height on the handoff frame.
    if (phase_ == Phase::refreshing || phase_ == Phase::dismissing) {
        const bool vertical = std::abs(event.dy) >= std::abs(event.dx);
        const bool scrollDown = vertical && event.dy < -.01f;
        const bool scrollContent = scrollDown || std::abs(event.dx) > std::max(.01f, std::abs(event.dy)) ||
                                   (!atTop && std::abs(event.dy) > .01f);
        if (scrollDown) {
            scrollingDuringRefresh_ = true;
            if (phase_ == Phase::refreshing) beginDismiss();
        }
        if (phase_ == Phase::refreshing && scrollContent) {
            // Horizontal movement releases the pull without hiding the spinner.
            endTouchGesture(now);
            return {};
        }
        if (phase_ == Phase::dismissing && (scrollingDuringRefresh_ || delegated_ || scrollContent)) {
            owning_ = awaitingDirection_ = dismissedThisGesture_ = recoilToHold_ = false;
            const bool ended = event.phase == Scroll::Ended || event.phase == Scroll::Cancelled ||
                               event.phase == Scroll::MomentumEnded;
            fingersDown_ = !wheel && event.precise && !ended && !momentum(event.phase);
            chromiumSawStart_ = delegated_ = fingersDown_;
            momentumBounceConsumed_ = true;
            syncInteractionState();
            return {};
        }
    }
    if (wheel) {
        // Only physical detents reach this branch during a mouse glide.
        // Its animation frames and momentum never count toward a reload.
        if (phase_ == Phase::refreshing || phase_ == Phase::dismissing)
            return atTop && event.dy > 0 ? ScrollResult{Kind::consume} : ScrollResult{};
        if (fingersDown_ && !wheelDeadline_) return {};
        const bool first = !wheelDeadline_;
        wheelDeadline_ = now + wheelIdleSeconds;
        const bool vertical = std::abs(event.dy) >= std::abs(event.dx);
        const bool approaching = !event.precise && vertical && event.dy > 0 &&
                                 metrics.reloadable && !innerUp;
        if (first) wheelApproachingTop_ = approaching && liveY > 1;
        if (!approaching) wheelApproachingTop_ = false;
        if (!atTop || !metrics.reloadable || !vertical) {
            if (owning_) endTouchGesture(now);
            return {};
        }
        // A normalized detent is one step. Bound outward force per packet
        // so acceleration cannot reload on a single notch. Reverse travel
        // still uses the page's units for the residual.
        const float scale = event.precise ? 1.f : 40.f;
        const float dy = !event.precise && event.dy > 0
            ? std::min(event.dy, 1.f) * (2 * holdOffsetY) : event.dy * scale;
        if (first || wheelApproachingTop_) {
            wheelApproachingTop_ = false;
            if (dy <= .01f) return {};
            smoothedWheelPull_ = false;
            fingersDown_ = true;
            chromiumSawStart_ = triggeredThisGesture_ = dismissedThisGesture_ = false;
            if (display_.kind == DisplayState::Kind::hidden) offset_ = 0;
            if (!event.precise && !metrics.reducedMotion) wheelPull_ = WheelPull{offset_, 0, now};
            beginOwnedPull(dy, true, now);
            return {Kind::consume};
        }
        if (!owning_) return {};
        auto result = consumeActiveDelta(dy, now);
        result.deltaY /= scale;
        return result;
    }
    if (!event.precise) return {};
    const auto evPhase = event.phase;
    if (momentum(evPhase)) {
        // Keep feeding momentum to any pull we already own. A fling arriving
        // from the document already stretches inside the native compositor.
        const bool bounceAtTop = atTop && !metrics.nativeElasticity;
        return handleMomentum(event.dy, evPhase, bounceAtTop, liveY, innerUp, metrics.reloadable, now);
    }

    if (!metrics.reloadable) {
        if (owning_ || offset_ > .05f) resetImmediately();
        return {};
    }
    const float dy = event.dy, dx = event.dx;

    if (evPhase == Scroll::MayBegin) {
        smoothedWheelPull_ = false;
        fingersDown_ = true;
        innerScroller_ = innerUp;
        triggeredThisGesture_ = dismissedThisGesture_ = delegated_ = false;
        lastTouchTime_ = now;
        touchInterval_ = momentumInterval_ = defaultEventInterval;
        lastMomentumTime_ = 0;
        if (offset_ > .05f) {
            owning_ = true;
            awaitingDirection_ = chromiumSawStart_ = false;
            inferredPull_ = event.inferredWheelPhase;
            catchLiveOffsetOnTouch();
            syncInteractionState();
            return {Kind::consume};
        }
        owning_ = false;
        awaitingDirection_ = atTop;
        chromiumSawStart_ = true;
        return {};
    }

    if (evPhase == Scroll::Began) {
        // A smoothing utility starts a new gesture for fresh wheel input
        // even while its previous momentum is still stretching the page.
        // Retain only the unassisted part of a prior visible wheel pull.
        const bool freshWheel = metrics.smoothedWheel && atTop && dy > .01f &&
                                std::abs(dy) >= std::abs(dx);
        if (freshWheel && phase_ == Phase::recoiling) {
            offset_ = smoothedWheelPull_ && display_.kind == DisplayState::Kind::pulling
                ? recoilOffset(recoilStart_, 0, 0, now - recoilTime_) : 0.f;
        }
        smoothedWheelPull_ = freshWheel;
        fingersDown_ = true;
        if (innerUp) innerScroller_ = true;
        if (!owning_) {
            momentumBounceConsumed_ = sawMomentumBegan_ = triggeredThisGesture_ = false;
            dismissedThisGesture_ = delegated_ = false;
            innerScroller_ = innerUp;
            touchInterval_ = momentumInterval_ = defaultEventInterval;
            lastMomentumTime_ = 0;
        }
        lastTouchTime_ = now;
        if (offset_ > .05f && !(freshWheel && phase_ == Phase::recoiling)) {
            owning_ = true;
            awaitingDirection_ = false;
            inferredPull_ = event.inferredWheelPhase;
            catchLiveOffsetOnTouch();
            auto result = consumeActiveDelta(dy, now);
            if (result.kind == Kind::consume && chromiumSawStart_) {
                chromiumSawStart_ = false;
                return {Kind::cancelChromiumGesture};
            }
            return result;
        }
        if (atTop && dy > .01f && std::abs(dy) >= std::abs(dx)) {
            const bool needCancel = chromiumSawStart_;
            chromiumSawStart_ = false;
            beginOwnedPull(dy, true, now, event.inferredWheelPhase);
            return {needCancel ? Kind::cancelChromiumGesture : Kind::consume};
        }
        if (std::abs(dy) > .01f || std::abs(dx) > .01f) {
            awaitingDirection_ = false;
            delegated_ = chromiumSawStart_ = true;
            return {};
        }
        awaitingDirection_ = atTop;
        chromiumSawStart_ = true;
        return {};
    }

    if (evPhase == Scroll::Changed) {
        // The renderer's hit test may arrive after Began. Release a mistaken
        // pull immediately so Chromium can latch the actual scroll container.
        if (owning_ && phase_ == Phase::pulling && (innerUp || liveY > 1)) {
            resetImmediately();
            fingersDown_ = delegated_ = chromiumSawStart_ = true;
            innerScroller_ = innerUp;
            return {Kind::forwardResidual, dy, true};
        }
        if (dismissedThisGesture_) {
            if (dy < -.5f && offset_ <= .05f) {
                dismissedThisGesture_ = owning_ = false;
                delegated_ = true;
                const bool needBegan = !chromiumSawStart_;
                chromiumSawStart_ = true;
                syncInteractionState();
                return {Kind::forwardResidual, dy, needBegan};
            }
            return {Kind::consume};
        }
        if (owning_) return consumeActiveDelta(dy, now);

        if (delegated_) {
            if (innerUp) {
                innerScroller_ = true;
                return {};
            }
            if (!innerScroller_ && dy > .01f && std::abs(dy) >= std::abs(dx) && liveY <= 1) {
                // scrollY can report zero after Chromium has already stretched.
                // Only a fresh gesture at the top may take over a native view.
                if (metrics.nativeElasticity || event.inferredWheelPhase) return {};
                chromiumSawStart_ = false;
                beginOwnedPull(std::max(dy, .5f), false, now);
                return {Kind::cancelChromiumGestureAtTop};
            }
            return {};
        }

        if (awaitingDirection_ && (std::abs(dy) > .01f || std::abs(dx) > .01f)) {
            if (atTop && dy > .01f && std::abs(dy) >= std::abs(dx)) {
                const bool needCancel = chromiumSawStart_;
                chromiumSawStart_ = false;
                beginOwnedPull(dy, true, now, event.inferredWheelPhase);
                return {needCancel ? Kind::cancelChromiumGesture : Kind::consume};
            }
            awaitingDirection_ = false;
            delegated_ = true;
        }
        return {};
    }

    if (evPhase == Scroll::Ended || evPhase == Scroll::Cancelled) {
        const bool wasOwned = owning_ || dismissedThisGesture_;
        // An inferred wheel stream can cross the threshold and reverse
        // before release. Keep the page attached until the final delta.
        if (evPhase == Scroll::Ended && owning_ && inferredPull_ && phase_ == Phase::pulling &&
            offset_ >= triggerOffsetY && !triggeredThisGesture_) triggerRefresh(now);
        endTouchGesture(now);
        const bool needCancel = chromiumSawStart_;
        chromiumSawStart_ = false;
        if (wasOwned) return {needCancel ? Kind::cancelChromiumGesture : Kind::consume};
    }
    return {};
}

void PullRefreshController::beginOwnedPull(float dy, bool allowTrigger, double now, bool inferred) {
    owning_ = true;
    awaitingDirection_ = delegated_ = false;
    momentumBounceConsumed_ = true;
    sawMomentumBegan_ = false;
    inferredPull_ = inferred;
    if (!allowTrigger) triggeredThisGesture_ = true;
    phase_ = Phase::pulling;
    consumeActiveDelta(dy, now);
    syncInteractionState();
}

void PullRefreshController::catchLiveOffsetOnTouch() {
    if (phase_ == Phase::refreshing) recoilToHold_ = false;
    else {
        // A new contact can catch a bounce already beyond the reload threshold.
        // Require a fresh pull from rest before another reload can be armed.
        triggeredThisGesture_ = true;
        dismissedThisGesture_ = false;
        display_ = {};
        phase_ = Phase::pulling;
    }
}

PullRefreshController::ScrollResult PullRefreshController::consumeActiveDelta(float dy, double now) {
    const double dt = now - lastTouchTime_;
    if (dt >= minEventInterval && dt <= maxEventInterval) touchInterval_ = touchInterval_ * .6 + dt * .4;
    lastTouchTime_ = now;
    // Count real detents independently of frame rate. On reversal discard
    // unseen outward travel so the page responds to the very next tick.
    float current = wheelPull_ ? wheelPull_->target : offset_;
    if (wheelPull_ && dy < 0) current = std::min(current, offset_);
    auto delta = inferredPull_ ? inferredPullDelta(current, dy, viewportHeight_)
                              : applyPullDelta(current, dy, viewportHeight_);
    if (phase_ == Phase::refreshing) {
        // Continued outward pull stretches the gap without a second reload.
        setVisual(std::max(holdOffsetY, delta.offset), spinningState(now - triggeredAt_));
        return {Kind::consume};
    }
    if (wheelPull_) {
        if (delta.residualDownScrollDY < -.001f) {
            endTouchGesture(now);
            return {Kind::forwardResidual, delta.residualDownScrollDY, true};
        }
        wheelPull_->target = delta.offset;
        if ((delta.offset - offset_) * wheelPull_->velocity <= 0) wheelPull_->velocity = 0;
        return {Kind::consume};
    }
    offset_ = delta.offset;
    if (delta.residualDownScrollDY < -.001f) {
        owning_ = awaitingDirection_ = false;
        delegated_ = true;
        const bool needBegan = !chromiumSawStart_;
        chromiumSawStart_ = true;
        recoilToHold_ = false;
        if (phase_ != Phase::refreshing) phase_ = Phase::idle;
        setVisual(0, {});
        return {Kind::forwardResidual, delta.residualDownScrollDY, needBegan};
    }
    if (phase_ == Phase::pulling) {
        if (!wheelDeadline_ && !inferredPull_ && offset_ >= triggerOffsetY && !triggeredThisGesture_) {
            triggerRefresh(now);
            return {Kind::consume};
        }
        // Only a fresh drag from the top can advance the refresh indicator.
        setVisual(offset_, triggeredThisGesture_ ? DisplayState{} : pullingState(offset_));
    }
    return {Kind::consume};
}

void PullRefreshController::triggerRefresh(double now) {
    triggeredThisGesture_ = true;
    observedLoad_ = recoilToHold_ = false;
    phase_ = Phase::refreshing;
    triggeredAt_ = now;
    if (!onTriggerRefresh || !onTriggerRefresh()) {
        display_ = {};
        beginDismiss();
        return;
    }
    if (phase_ == Phase::refreshing) setVisual(offset_, spinningState(0));
}

void PullRefreshController::endTouchGesture(double now) {
    wheelPull_.reset();
    inferredPull_ = false;
    fingersDown_ = owning_ = awaitingDirection_ = delegated_ = dismissedThisGesture_ = false;
    if (phase_ == Phase::pulling) {
        if (offset_ <= settleEpsilon) {
            phase_ = Phase::idle;
            setVisual(0, {});
        } else {
            phase_ = Phase::recoiling;
            recoilStart_ = offset_;
            recoilVelocity_ = 0;
            recoilTime_ = now;
        }
    } else if (phase_ == Phase::refreshing) {
        // Releasing or cancelling the gesture is independent of the reload.
        recoilToHold_ = true;
        recoilStart_ = std::max(holdOffsetY, offset_);
        recoilTime_ = now;
    }
    syncInteractionState();
}

PullRefreshController::ScrollResult PullRefreshController::handleMomentum(float dy, Scroll phase, bool atTop,
                                                                          float liveY, bool innerUp, bool reloadable,
                                                                          double now) {
    const bool ended = phase == Scroll::MomentumEnded;
    if (phase == Scroll::MomentumBegan) {
        lastMomentumTime_ = now;
        momentumInterval_ = touchInterval_;
        if (!momentumBounceConsumed_) sawMomentumBegan_ = true;
    } else if (phase == Scroll::MomentumChanged) {
        const double dt = now - lastMomentumTime_;
        if (lastMomentumTime_ > 0 && dt >= minEventInterval && dt <= maxEventInterval)
            momentumInterval_ = momentumInterval_ * .6 + dt * .4;
        lastMomentumTime_ = now;
    }
    if (innerUp) innerScroller_ = true;

    auto clearMomentum = [&] {
        momentumBounceConsumed_ = false;
        sawMomentumBegan_ = false;
    };
    if (phase_ == Phase::recoiling) {
        momentumBounceConsumed_ = true;
        sawMomentumBegan_ = false;
        if (!ended && dy > .5f && recoilVelocity_ == 0) {
            const float current = std::max(0.f, recoilOffset(recoilStart_, 0, 0, now - recoilTime_));
            const auto step = applyPullDelta(current, dy, viewportHeight_);
            const double dt = std::clamp(touchInterval_, minEventInterval, maxEventInterval);
            recoilVelocity_ = std::min(maxMomentumVelocity, float(std::max(0.f, step.offset - current) / dt));
            recoilStart_ = current;
            recoilTime_ = now;
            setVisual(current, display_.kind == DisplayState::Kind::pulling ? pullingState(current) : DisplayState{});
        }
        if (ended) clearMomentum();
        return {dy >= -.01f ? Kind::consume : Kind::passThrough};
    }
    if (phase_ == Phase::refreshing || phase_ == Phase::dismissing) {
        momentumBounceConsumed_ = true;
        sawMomentumBegan_ = false;
        if (ended) clearMomentum();
        return {(offset_ > .05f || (phase_ == Phase::refreshing && recoilToHold_)) ? Kind::consume : Kind::passThrough};
    }
    if (phase_ != Phase::idle) return {};
    if (momentumBounceConsumed_) {
        if (ended) clearMomentum();
        return {dy >= -.01f ? Kind::consume : Kind::passThrough};
    }
    if (!reloadable || innerScroller_ || innerUp) {
        if (ended) {
            innerScroller_ = false;
            sawMomentumBegan_ = false;
        }
        return {};
    }

    if (sawMomentumBegan_ && !ended && dy > .5f && atTop && liveY <= 1) {
        const double dt = std::clamp(momentumInterval_, minEventInterval, maxEventInterval);
        const float velocity = momentumScale * std::min(maxMidScrollMomentumVelocity, edgeImpactTransfer * float(dy / dt));
        momentumBounceConsumed_ = true;
        sawMomentumBegan_ = false;
        const float maxOffset = holdOffsetY + std::max(minViewportLength, viewportHeight_) * maxExcessFraction;
        const float first = clampf(recoilOffset(0, 0, velocity, defaultEventInterval), 0, maxOffset);
        phase_ = Phase::recoiling;
        recoilStart_ = 0;
        recoilVelocity_ = velocity;
        recoilTime_ = now - defaultEventInterval;
        setVisual(first, {});
        return {Kind::endChromiumMomentumAtTop};
    }
    if (ended) {
        innerScroller_ = false;
        clearMomentum();
    }
    return {};
}

void PullRefreshController::notifyPageLoadingStateChanged(bool isLoading, double) {
    if (phase_ != Phase::refreshing) return;
    if (isLoading) {
        observedLoad_ = true;
    } else if (observedLoad_) {
        beginDismiss();
    }
}

void PullRefreshController::notifyRefreshTerminated() {
    if (phase_ == Phase::refreshing) beginDismiss();
}

void PullRefreshController::cancelInteraction(double now) {
    if (phase_ != Phase::refreshing) {
        resetImmediately();
        return;
    }
    endTouchGesture(now);
    chromiumSawStart_ = innerScroller_ = sawMomentumBegan_ = false;
}

void PullRefreshController::beginDismiss() {
    if (fingersDown_) {
        dismissedThisGesture_ = true;
        owning_ = false;
    }
    if (offset_ <= settleEpsilon) {
        phase_ = Phase::idle;
        setVisual(0, {});
        return;
    }
    phase_ = Phase::dismissing;
    recoilStart_ = offset_;
    dismissStarted_ = false;
    syncInteractionState();
}

void PullRefreshController::advanceWheelPull(double now) {
    if (!wheelPull_ || now <= wheelPull_->time) return;
    // Exact critically damped response. Retain velocity between detents,
    // and drive the native page gap and spinner from the same sample.
    auto& pull = *wheelPull_;
    constexpr double omega = 48;
    const double dt = now - pull.time;
    const double decay = std::exp(-omega * dt);
    const double distance = offset_ - pull.target;
    const double slope = pull.velocity + omega * distance;
    const float next = float(pull.target + (distance + slope * dt) * decay);
    pull.velocity = float((pull.velocity - omega * slope * dt) * decay);
    pull.time = now;
    setVisual(next, pullingState(next));
}

void PullRefreshController::finishWheel(double now, bool allowRefresh) {
    wheelDeadline_ = 0;
    wheelApproachingTop_ = false;
    if (!fingersDown_) return;
    const float travel = wheelPull_ ? wheelPull_->target : offset_;
    if (allowRefresh && owning_ && travel >= triggerOffsetY && !triggeredThisGesture_)
        triggerRefresh(now);
    endTouchGesture(now);
}

void PullRefreshController::step(double now) {
    advanceWheelPull(now);
    if (wheelDeadline_ && now >= wheelDeadline_) finishWheel(now, lastReportedScrollY_ <= 1);
    switch (phase_) {
    case Phase::pulling: {
        if (!inferredPull_ && lastTouchTime_ > 0 && now - lastTouchTime_ > 1.5 && offset_ > settleEpsilon) {
            endTouchGesture(now);
        }
        break;
    }
    case Phase::recoiling: {
        const double elapsed = std::max(0.0, now - recoilTime_);
        const float maxOffset = holdOffsetY + std::max(minViewportLength, viewportHeight_) * maxExcessFraction;
        const float next = clampf(recoilOffset(recoilStart_, 0, recoilVelocity_, elapsed), 0, maxOffset);
        if ((next <= settleEpsilon && (recoilVelocity_ <= .01f || elapsed > .08)) || elapsed > 2.5) {
            phase_ = Phase::idle;
            setVisual(0, {});
        } else if (display_.kind == DisplayState::Kind::pulling) {
            // A smoothed wheel delivers part of each notch as momentum.
            // Reveal that travel visually, without counting it toward reload.
            const float reveal = recoilVelocity_ > 0 && !smoothedWheelPull_
                ? recoilOffset(recoilStart_, 0, 0, elapsed) : next;
            setVisual(next, pullingState(reveal));
        } else setVisual(next, {});
        break;
    }
    case Phase::refreshing: {
        const double elapsed = std::max(0.0, now - triggeredAt_);
        if (recoilToHold_) {
            const float next = recoilOffset(recoilStart_, holdOffsetY, 0, now - recoilTime_);
            if (std::abs(next - holdOffsetY) <= settleEpsilon) {
                offset_ = holdOffsetY;
                recoilToHold_ = false;
            } else offset_ = std::max(holdOffsetY, next);
        }
        setVisual(std::max(holdOffsetY, offset_), spinningState(elapsed));
        break;
    }
    case Phase::dismissing: {
        if (!dismissStarted_) {
            recoilTime_ = now - defaultEventInterval;
            dismissStarted_ = true;
        }
        const float next = std::max(0.f, recoilOffset(recoilStart_, 0, 0, now - recoilTime_));
        if (next <= settleEpsilon) {
            phase_ = Phase::idle;
            scrollingDuringRefresh_ = false;
            setVisual(0, {});
        } else {
            // A rejected refresh closes the gap without creating a spinner.
            if (display_.kind == DisplayState::Kind::hidden) {
                setVisual(next, {});
                break;
            }
            // Follow the shrinking gap and fit the last visible spokes
            // between the toolbar and the returning page.
            auto state = spinningState(now - triggeredAt_);
            state.opacity = std::min(1.f, next / holdOffsetY);
            if (scrollingDuringRefresh_) state.progress = state.opacity;
            state.shiftUp = centerOffsetBelowToolbar * (1.f - state.opacity);
            state.popScale = std::min(state.popScale, 2 * (centerOffsetBelowToolbar - state.shiftUp) / spinnerSize);
            setVisual(next, state);
        }
        break;
    }
    default:
        break;
    }
}

void PullRefreshController::resetImmediately() {
    phase_ = Phase::idle;
    fingersDown_ = owning_ = awaitingDirection_ = delegated_ = innerScroller_ = chromiumSawStart_ = false;
    momentumBounceConsumed_ = sawMomentumBegan_ = triggeredThisGesture_ = dismissedThisGesture_ = false;
    observedLoad_ = recoilToHold_ = dismissStarted_ = false;
    scrollingDuringRefresh_ = false;
    inferredPull_ = smoothedWheelPull_ = false;
    wheelPull_.reset();
    recoilStart_ = recoilVelocity_ = 0;
    recoilTime_ = triggeredAt_ = lastTouchTime_ = lastMomentumTime_ = 0;
    wheelDeadline_ = 0;
    wheelApproachingTop_ = false;
    touchInterval_ = momentumInterval_ = defaultEventInterval;
    setVisual(0, {});
}

void PullRefreshController::updateSpinnerImage(bool lightInk) {
    if (spinner_ && display_ == cachedDisplay_ && lightInk == cachedLightInk_) return;
    constexpr int pixels = 96;
    constexpr float sampling = pixels / spinnerSize;
    std::array<uint8_t, pixels * pixels * 4> image{};
    constexpr float peak = .55f;
    const int head = int(std::floor(std::max(0.f, display_.spinElapsed) / float(spinPulseStepSeconds))) % spokeCount;
    const float tailDepth = clampf(display_.spinElapsed / float(spinTailRampSeconds), 0.f, 1.f);
    const float tailMin = lerpf(1.0f, spinTailMinRelative, tailDepth);
    for (int s = 0; s < spokeCount; ++s) {
        const float angle = float(2 * pi * s / spokeCount) + display_.rotationRadians;
        const float ux = std::sin(angle), uy = -std::cos(angle);
        const int stepsAhead = (s - head + spokeCount) % spokeCount;
        const float wave = lerpf(1.0f, tailMin, float(stepsAhead) / float(std::max(1, spokeCount - 1)));
        // Match SafariShell's clockwise reveal. At full pull every spoke
        // has the same opacity as the first frame of the spinning animation.
        const float relative = display_.kind == DisplayState::Kind::pulling
            ? std::max(0.f, 1.f - s * (1.f - display_.progress))
            : clampf(display_.progress * spokeCount - s, 0.f, 1.f) * wave;
        const float opacity = relative * display_.opacity * peak;
        if (opacity <= 0) continue;

        // Rasterize only the capsule around this spoke, including the
        // antialiased fringe. The rest of the spinner stays transparent.
        constexpr float start = innerRadius + spokeWidth / 2;
        constexpr float end = outerRadius - spokeWidth / 2;
        constexpr float padding = spokeWidth / 2 + .5f / sampling;
        auto bounds = [&](float axis) {
            const float lo = std::min(start * axis, end * axis) - padding;
            const float hi = std::max(start * axis, end * axis) + padding;
            return std::pair{std::max(0, int((lo + outerRadius) * sampling)),
                             std::min(pixels, int((hi + outerRadius) * sampling) + 1)};
        };
        const auto [x0, x1] = bounds(ux);
        const auto [y0, y1] = bounds(uy);
        for (int y = y0; y < y1; ++y) {
            const float py = (y + .5f) / sampling - outerRadius;
            for (int x = x0; x < x1; ++x) {
                const float px = (x + .5f) / sampling - outerRadius;
                const float radial = clampf(px * ux + py * uy, start, end);
                const float dx = px - radial * ux, dy = py - radial * uy;
                const float distance = std::sqrt(dx * dx + dy * dy);
                const float coverage = clampf((spokeWidth / 2 - distance) * sampling + .5f, 0, 1);
                const size_t offset = (size_t(y) * pixels + x) * 4;
                const auto a = uint8_t(std::lround(coverage * opacity * 255));
                if (a <= image[offset + 3]) continue;
                if (lightInk) image[offset] = image[offset + 1] = image[offset + 2] = a;
                image[offset + 3] = a;
            }
        }
    }
    // Draw lists retain their image handles. A previous frame can still
    // need its original spokes, opacity and ink while this one is built.
    spinner_ = Image::fromPixels(pixels, pixels, image, PixelFormat::PremultipliedRGBA8);
    cachedDisplay_ = display_;
    cachedLightInk_ = lightInk;
}

void PullRefreshController::draw(const ElementContext& c, DrawList& out, Rect viewport, Vec4 background, bool fillGap) {
    if (offset_ <= .05f || viewport.w <= 0 || viewport.h <= 0) return;
    Rect gap{viewport.x, viewport.y, viewport.w, std::min(viewport.h, offset_)};
    if (fillGap) {
        background.w = 1;
        // The revealed page area belongs to the glass's optical backdrop.
        // Painting it after the glass would erase the reflection and shadow
        // at the chrome boundary for every frame of the pull and recoil.
        out.backdropRects.push_back(makeRectCmd(c, gap, 0, background));
    }
    if (display_.kind == DisplayState::Kind::hidden || display_.opacity <= .005f) return;
    if (display_.kind == DisplayState::Kind::pulling) {
        // A fling can extend the gap past the portion exposed by the drag.
        gap.h = std::min(gap.h, display_.progress * triggerOffsetY);
        if (gap.h <= centerOffsetBelowToolbar - outerRadius) return;
    }
    const bool lightInk = .2126f * background.x + .7152f * background.y + .0722f * background.z < .5f;
    updateSpinnerImage(lightInk);
    const float size = spinnerSize * std::max(.01f, display_.popScale);
    const Vec2 center{viewport.center().x, viewport.y + centerOffsetBelowToolbar - std::max(0.f, display_.shiftUp)};
    ImageStyle style;
    style.layer = ImageLayer::Backdrop;
    style.clipRect = {gap.x, gap.y, gap.w, gap.h};
    out.drawImage(spinner_, {center.x - size / 2, center.y - size / 2, size, size}, style);
}

} // namespace safarium
