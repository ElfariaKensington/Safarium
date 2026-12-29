#include "swipe_navigation.hpp"
#include "scroll_units.hpp"

#include <algorithm>
#include <cmath>

namespace safarium {
namespace {
using Phase = lg::ScrollPhase;
constexpr float snapshotTimeout = .90f;
constexpr float timeoutFade = .08f;
constexpr float wheelReleaseDelay = .12f;
constexpr float smoothedReleaseDelay = .05f;
constexpr float wheelResponse = .035f;
constexpr float wheelCommitProgress = .25f;

bool momentum(Phase phase) {
    return phase == Phase::MomentumBegan || phase == Phase::MomentumChanged || phase == Phase::MomentumEnded;
}

float cubicBezier(float t, float a, float b) {
    const float u = 1 - t;
    return 3 * u * u * t * a + 3 * u * t * t * b + t * t * t;
}

float timingEase(float progress, float x1, float y1, float x2, float y2) {
    if (progress <= 0 || progress >= 1) return std::clamp(progress, 0.f, 1.f);
    float low = 0, high = 1;
    for (int i = 0; i < 15; ++i) {
        const float midpoint = (low + high) * .5f;
        if (cubicBezier(midpoint, x1, x2) < progress) low = midpoint;
        else high = midpoint;
    }
    return cubicBezier((low + high) * .5f, y1, y2);
}
} // namespace

void SwipeNavigationController::setStageWidth(float width) {
    width_ = std::max(0.f, width);
    if (width_ == 0) cancelImmediately();
}

bool SwipeNavigationController::isTrackingOrAnimating() const {
    return state_ != State::idle;
}

bool SwipeNavigationController::isHoldingCommittedSnapshot() const {
    return committedDirection_.has_value() && holdRemaining_ > 0;
}

void SwipeNavigationController::clearTouch() {
    directTouchActive_ = false;
    gestureBlocked_ = false;
    accumulatedX_ = accumulatedY_ = travel_ = 0;
}

void SwipeNavigationController::cancelImmediately() {
    state_ = State::idle;
    committing_ = false;
    rawOffsetX_ = velocityX_ = 0;
    animationElapsed_ = animationDuration_ = animationStart_ = animationSlope_ = 0;
    committedDirection_.reset();
    holdRemaining_ = fadeRemaining_ = 0;
    swipeOwnsMomentum_ = false;
    shiftWheelUntil_ = 0;
    shiftWheelNavigating_ = false;
    wheelTarget_ = wheelRemaining_ = 0;
    clearTouch();
}

void SwipeNavigationController::finishTransitionRevealIfNeeded() {
    committedDirection_.reset();
    holdRemaining_ = fadeRemaining_ = 0;
}

void SwipeNavigationController::waitForPageUpdate() {
    // A same-document history change can precede an asynchronous view update.
    // Set this once at commit so continuing paints cannot extend it forever.
    if (isHoldingCommittedSnapshot()) holdRemaining_ = 2.5f;
}

void SwipeNavigationController::revealCommittedSnapshot() {
    // Like Swift, swap on the destination paint. Only a timeout fades
    // the overlay, so the cached and live documents never ghost together.
    finishTransitionRevealIfNeeded();
}

bool SwipeNavigationController::canNavigate(Direction direction) const {
    const auto& available = direction == Direction::back ? canGoBack : canGoForward;
    return available && available();
}

bool SwipeNavigationController::horizontalIntent() const {
    const float x = std::abs(accumulatedX_);
    return x >= horizontalStartThreshold && x >= std::abs(accumulatedY_) * horizontalDominanceRatio;
}

bool SwipeNavigationController::awaitingDirection() const {
    return directTouchActive_ && !gestureBlocked_ && state_ == State::idle && !committedDirection_ &&
           !useCompositorOverscrollStart && (canNavigate(Direction::back) || canNavigate(Direction::forward));
}

bool SwipeNavigationController::beginSwipe(Direction direction, float initialDelta, double timestamp) {
    if (width_ <= 0) return false;
    finishTransitionRevealIfNeeded();
    state_ = State::tracking;
    swipeOwnsMomentum_ = true;
    direction_ = direction;
    rawOffsetX_ = initialDelta;
    shadowRamp_ = .03f;
    velocityX_ = 0;
    committing_ = false;
    lastEventTime_ = timestamp;
    if (onBeginSwipe) onBeginSwipe(direction);
    return true;
}

bool SwipeNavigationController::shiftWheel(float dx, double timestamp, bool smoothed) {
    // A mouse has no contact phase. Keep the initial owner (including a
    // horizontal scroller) until the wheel pauses, and track every detent.
    const bool continuing = timestamp < shiftWheelUntil_;
    if (!dx) return state_ == State::wheelTracking || (continuing && shiftWheelNavigating_);
    // Some drivers insert a short inertial tail between turns. Resume
    // the same swipe from the displayed position, even during its return.
    if (state_ == State::wheelSettling) {
        const float progress = visuals()->progress;
        rawOffsetX_ = (direction_ == Direction::back ? width_ : -width_) * progress;
        // A reversal should retract from the visible edge. The old detent
        // target can be much farther out by the time a short swipe returns.
        const bool reversing = direction_ == Direction::back ? dx < 0 : dx > 0;
        if (reversing) wheelTarget_ = progress;
        else if (committing_) wheelTarget_ = std::max(wheelTarget_, progress);
        state_ = State::wheelTracking;
        committing_ = false;
        velocityX_ = 0;
    }
    const bool tracking = state_ == State::wheelTracking;
    shiftWheelUntil_ = timestamp + wheelReleaseDelay;
    if (!tracking) {
        if (continuing) return shiftWheelNavigating_;
        if (state_ != State::idle || committedDirection_) {
            shiftWheelNavigating_ = true;
            return true;
        }
        const auto direction = dx > 0 ? Direction::back : Direction::forward;
        shiftWheelNavigating_ = false;
        if (directTouchActive_ || (canScrollHorizontally && canScrollHorizontally(direction)) ||
            !canNavigate(direction) || !beginSwipe(direction, 0, timestamp)) return false;
        state_ = State::wheelTracking;
        shiftWheelNavigating_ = true;
        wheelTarget_ = 0;
    }

    // Normalize travel across window sizes. Even an accelerated system
    // line or page-sized step must not commit the navigation on its own.
    const float directed = direction_ == Direction::back ? dx : -dx;
    // A smoothed detent arrives as many accelerated samples. Bound its
    // speed in pages per second, independently of device refresh rate.
    const float interval = tracking ? std::clamp(float(timestamp - lastEventTime_), 0.f, .025f) : 1.f / 120.f;
    const float limit = smoothed ? interval * 2.25f : .20f;
    const float step = std::clamp(directed / 400.f, -limit, limit);
    lastEventTime_ = timestamp;
    wheelTarget_ = std::clamp(wheelTarget_ + step, 0.f, 1.f);
    wheelRemaining_ = wheelReleaseDelay;
    return true;
}

bool SwipeNavigationController::input(const lg::InputEvent& event, double timestamp, bool smoothedWheel) {
    if (state_ == State::wheelTracking && event.type == lg::InputEvent::Scroll && event.phase == Phase::Cancelled) {
        endSwipe(true);
        return true;
    }
    if (smoothedWheel && event.type == lg::InputEvent::Scroll && !event.cmd && !event.ctrl && !event.alt) {
        // A driver can end contact and synthesize momentum between every
        // two detents. Only physical input changes the history distance.
        if (momentum(event.phase) || event.phase == Phase::Ended) {
            if (state_ == State::wheelTracking)
                wheelRemaining_ = std::min(wheelRemaining_, smoothedReleaseDelay);
            return shiftWheelNavigating_;
        }
        if (std::abs(event.dx) > std::abs(event.dy) * horizontalDominanceRatio)
            return shiftWheel(event.dx, timestamp, true);
        if (event.phase == Phase::Began && state_ == State::idle) {
            shiftWheelNavigating_ = false;
            shiftWheelUntil_ = 0;
        }
        return false;
    }
    if (isShiftWheel(event)) return shiftWheel(event.dx, timestamp);
    const bool recognizedSwipe = event.type == lg::InputEvent::Swipe;
    if ((!recognizedSwipe && event.type != lg::InputEvent::Scroll) || !event.precise) return false;
    const auto phase = event.phase;
    const bool isMomentum = momentum(phase);
    const bool touchStarted = phase == Phase::Began || phase == Phase::MayBegin;
    const bool touchEnded = phase == Phase::Ended || phase == Phase::Cancelled;
    if (touchStarted) {
        clearTouch();
        directTouchActive_ = true;
        swipeOwnsMomentum_ = false;
    }
    if (state_ == State::wheelTracking) {
        if (touchStarted && !event.inferredWheelPhase) {
            gestureBlocked_ = true;
            endSwipe(true);
        }
        if (touchEnded) clearTouch();
        return true;
    }
    if (settling()) {
        if (touchStarted) gestureBlocked_ = true;
        if (touchEnded) clearTouch();
        return true;
    }
    if (committedDirection_) {
        if (touchStarted) gestureBlocked_ = true;
        const bool consumed = recognizedSwipe || swipeOwnsMomentum_ ||
            std::abs(event.dx) > std::abs(event.dy);
        if (phase == Phase::MomentumEnded) swipeOwnsMomentum_ = false;
        if (touchEnded) clearTouch();
        return consumed;
    }

    if (state_ == State::tracking) {
        if (isMomentum || touchEnded) {
            if (timestamp - lastEventTime_ > .08) velocityX_ = 0;
            endSwipe(phase == Phase::Cancelled);
            clearTouch();
            return true;
        }
        const float dt = static_cast<float>(std::max(.004, timestamp - lastEventTime_));
        velocityX_ = velocityX_ * .55f + event.dx / dt * .45f;
        lastEventTime_ = timestamp;
        rawOffsetX_ += event.dx;
        return true;
    }

    // Platforms may deliver an already-recognized native swipe as a single
    // event. Route it through the same visual transition as a tracked swipe.
    if (recognizedSwipe && !directTouchActive_ &&
        (phase == Phase::Unspecified || phase == Phase::Ended)) {
        if (std::abs(event.dx) <= .5f || std::abs(event.dy) > std::abs(event.dx)) return false;
        const auto direction = event.dx > 0 ? Direction::back : Direction::forward;
        if (!canNavigate(direction) || !beginSwipe(direction, 0, timestamp)) return false;
        endSwipe(false, true);
        return true;
    }

    if (isMomentum || touchEnded) {
        const bool consumed = isMomentum && swipeOwnsMomentum_;
        if (phase == Phase::MomentumEnded) swipeOwnsMomentum_ = false;
        clearTouch();
        return consumed;
    }

    if (gestureBlocked_ || (phase != Phase::Began && phase != Phase::Changed)) return false;
    // Decide from net movement. Small corrections cancel out and a fast,
    // slanted swipe can cross both distance thresholds in one event.
    accumulatedX_ += event.dx;
    accumulatedY_ += event.dy;
    travel_ += std::abs(event.dx) + std::abs(event.dy);
    if (!horizontalIntent()) {
        const float y = std::abs(accumulatedY_);
        // Give an undecided diagonal a little more room than a vertical
        // scroll. Bound the wait even when the fingers keep reversing.
        if ((y >= verticalLockDistance && y >= std::abs(accumulatedX_)) ||
            y >= diagonalLockDistance || travel_ >= 24.f) gestureBlocked_ = true;
        return false;
    }
    if (useCompositorOverscrollStart && !recognizedSwipe) return false;

    const auto direction = accumulatedX_ > 0 ? Direction::back : Direction::forward;
    if ((canScrollHorizontally && canScrollHorizontally(direction)) || !canNavigate(direction)) {
        gestureBlocked_ = true;
        return false;
    }
    return beginSwipe(direction, accumulatedX_, timestamp);
}

void SwipeNavigationController::handleCompositorHorizontalOverscroll(float accumulatedX, float deltaX, double timestamp) {
    if (!useCompositorOverscrollStart || !directTouchActive_ || gestureBlocked_ || state_ != State::idle) return;
    const float signal = std::abs(accumulatedX) >= std::abs(deltaX) ? accumulatedX : deltaX;
    if (std::abs(signal) < horizontalStartThreshold || !horizontalIntent() || signal * accumulatedX_ <= 0) return;
    const auto direction = signal > 0 ? Direction::back : Direction::forward;
    if (!canNavigate(direction)) {
        gestureBlocked_ = true;
        return;
    }
    beginSwipe(direction, signal, timestamp);
}

float SwipeNavigationController::directedProgress() const {
    if (width_ <= 0) return 0;
    return std::max(0.f, direction_ == Direction::back ? rawOffsetX_ : -rawOffsetX_) / width_;
}

void SwipeNavigationController::endSwipe(bool cancelled, bool recognized) {
    const float progress = directedProgress();
    const float directedVelocity = direction_ == Direction::back ? velocityX_ : -velocityX_;
    // Use the exact wheel distance to decide, and the visible position
    // and velocity to animate. A short, fast detent is never a flick.
    const bool wheel = state_ == State::wheelTracking;
    const bool flick = directedVelocity >= flickCommitVelocity && progress >= flickCommitMinProgress;
    const bool reached = wheel ? wheelTarget_ >= wheelCommitProgress : progress >= commitProgressThreshold || flick;
    committing_ = !cancelled && (recognized || reached);
    state_ = wheel && !cancelled ? State::wheelSettling : State::animating;
    animationStart_ = std::clamp(progress, 0.f, 1.f);
    // Fade along the distance home. Keep that same ramp if another wheel
    // event picks up the return so the edge shadow cannot flash back on.
    if (!committing_) shadowRamp_ = std::max(shadowRamp_, animationStart_);
    animationElapsed_ = 0;
    animationDuration_ = recognized ? .24f : committing_
        ? std::clamp((1 - progress) * .18f, wheel ? .016f : .09f, .16f)
        : std::clamp(progress * .20f, .10f, .18f);
    const float distance = (committing_ ? 1.f : 0.f) - animationStart_;
    animationSlope_ = std::abs(distance) > .001f
        ? std::clamp((directedVelocity / width_) * animationDuration_ / distance, 0.f, 3.f)
        : 0.f;
}

void SwipeNavigationController::finalizeCommit() {
    state_ = State::idle;
    committing_ = false;
    rawOffsetX_ = velocityX_ = 0;
    committedDirection_ = direction_;
    holdRemaining_ = snapshotTimeout;
    fadeRemaining_ = timeoutFade;
    if (onCommitNavigation) onCommitNavigation(direction_);
}

void SwipeNavigationController::tick(float dt) {
    dt = std::max(0.f, dt);
    if (state_ == State::wheelTracking) {
        const float consumed = std::min(dt, wheelRemaining_);
        const float target = (direction_ == Direction::back ? 1.f : -1.f) * width_ * wheelTarget_;
        rawOffsetX_ += (target - rawOffsetX_) * (1.f - std::exp(-consumed / wheelResponse));
        wheelRemaining_ -= consumed;
        if (wheelRemaining_ > 0) return;
        velocityX_ = (target - rawOffsetX_) / wheelResponse;
        dt -= consumed;
        endSwipe();
    }
    if (settling()) {
        float remaining = std::max(0.f, animationDuration_ - animationElapsed_);
        const float consumed = std::min(dt, remaining);
        animationElapsed_ += consumed;
        dt -= consumed;
        if (consumed < remaining) return;
        if (committing_) finalizeCommit();
        else {
            state_ = State::idle;
            rawOffsetX_ = velocityX_ = 0;
        }
    }
    if (committedDirection_) {
        const float duringHold = std::min(holdRemaining_, dt);
        holdRemaining_ -= duringHold;
        fadeRemaining_ -= dt - duringHold;
        if (fadeRemaining_ <= 0) finishTransitionRevealIfNeeded();
    }
}

std::optional<SwipeVisuals> SwipeNavigationController::visuals() const {
    if (state_ == State::idle) {
        if (!committedDirection_) return std::nullopt;
        SwipeVisuals result;
        result.direction = *committedDirection_;
        result.progress = 1;
        result.destinationAboveCurrent = true;
        result.committed = true;
        if (holdRemaining_ <= 0) result.opacity = 1 - timingEase(1 - fadeRemaining_ / timeoutFade, 0, 0, .58f, 1);
        return result;
    }

    SwipeVisuals result;
    result.direction = direction_;
    float progress = std::clamp(directedProgress(), 0.f, 1.f);
    if (settling()) {
        const float u = std::clamp(animationElapsed_ / animationDuration_, 0.f, 1.f);
        const float t = u * u * (3.f - 2.f * u) + animationSlope_ * u * (1.f - u) * (1.f - u);
        const float target = committing_ ? 1.f : 0.f;
        progress = animationStart_ + (target - animationStart_) * t;
    }
    result.progress = progress;
    result.shadowOpacity = std::clamp(progress / shadowRamp_, 0.f, 1.f);
    if (direction_ == Direction::back) {
        result.currentX = width_ * progress;
        result.destinationX = -width_ * parallaxFraction * (1 - progress);
        result.veilOpacity = maximumVeilOpacity * (1 - progress);
        result.shadowX = result.currentX;
    } else {
        result.destinationAboveCurrent = true;
        result.currentX = -width_ * parallaxFraction * progress;
        result.destinationX = width_ * (1 - progress);
        result.veilOpacity = maximumVeilOpacity * progress;
        result.shadowX = result.destinationX;
    }
    return result;
}

} // namespace safarium
