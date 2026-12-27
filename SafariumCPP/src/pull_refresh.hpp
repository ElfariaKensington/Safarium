#pragma once

#include "platform.hpp"
#include "elements.hpp"
#include <functional>
#include <optional>

namespace safarium {

struct PullRefreshMetrics {
    bool atTop = false;
    std::optional<float> scrollY;
    bool canInnerScrollUp = false;
    bool reloadable = false;
    float viewportHeight = 800;
    bool smoothedWheel = false;
    bool nativeElasticity = false;
    bool reducedMotion = false;
};

struct PullRefreshResult {
    enum class Kind {
        passThrough, consume, cancelChromiumGesture, cancelChromiumGestureAtTop,
        endChromiumMomentumAtTop, forwardResidual
    };
    Kind kind = Kind::passThrough;
    float deltaY = 0;
    bool synthesizeBegan = false;
    bool snapToTop = false;
    bool operator==(const PullRefreshResult&) const = default;
};

struct PullRefreshDisplayState {
    enum class Kind { hidden, pulling, spinning };
    Kind kind = Kind::hidden;
    float progress = 0, opacity = 0, popScale = 1, shiftUp = 0, rotationRadians = 0;
    float spinElapsed = 0;
    bool operator==(const PullRefreshDisplayState&) const = default;
};

struct PullRefreshDelta {
    float offset = 0;
    float residualDownScrollDY = 0;
};

class PullRefreshController {
public:
    using ScrollResult = PullRefreshResult;
    using DisplayState = PullRefreshDisplayState;

    static constexpr float holdOffsetY = 64;
    static constexpr float triggerOffsetY = 104;
    static constexpr float trackpadHyperbolicCoeff = .14f;
    static constexpr float minViewportLength = 320;
    static constexpr float maxExcessFraction = .45f;
    static constexpr double recoilDecayRate = 12.5;
    static constexpr float settleEpsilon = .20f;
    static constexpr double popPeakTime = .068;
    static constexpr double popDuration = .200;
    static constexpr float popPeakScale = 1.22f;
    static constexpr double spinTargetRadians = 3.14159265358979323846;
    static constexpr double spinSpringOmega = 2.22;
    static constexpr double spinPulseStepSeconds = 0.100;
    static constexpr double spinTailRampSeconds = 1.40;
    static constexpr float spinTailMinRelative = 0.48f;
    static constexpr float maxMomentumVelocity = 3600;
    static constexpr float maxMidScrollMomentumVelocity = 11000;
    static constexpr double defaultEventInterval = 1.0 / 120;
    static constexpr double minEventInterval = 1.0 / 144;
    static constexpr double maxEventInterval = 1.0 / 30;

    static constexpr int spokeCount = 8;
    static constexpr float outerRadius = 11.6f;
    static constexpr float innerRadius = 4;
    static constexpr float spokeLength = outerRadius - innerRadius;
    static constexpr float spokeWidth = 2.65f;
    static constexpr float spinnerSize = outerRadius * 2;
    static constexpr float centerOffsetBelowToolbar = 31.5f;

    std::function<bool()> onTriggerRefresh;
    std::function<void(float)> onOverscrollChanged;
    std::function<void(bool)> onInteractionChanged;

    ScrollResult input(const lg::InputEvent&, const PullRefreshMetrics&, double now);
    void notifyScrollY(float scrollY);
    void notifyPageLoadingStateChanged(bool isLoading, double now);
    void notifyRefreshTerminated();
    void cancelInteraction(double now);
    void step(double now);
    void resetImmediately();

    bool isActive() const;
    bool isOwningGesture() const { return owning_; }
    bool isWheelPull() const { return owning_ && wheelDeadline_ != 0; }
    bool isScrollingDuringRefresh() const { return scrollingDuringRefresh_; }
    float overscrollOffset() const { return offset_; }
    const DisplayState& displayState() const { return display_; }
    const char* phaseNameForTesting() const;
    void draw(const lg::ElementContext&, lg::DrawList&, lg::Rect contentViewport,
              lg::Vec4 pageBackground, bool fillGap = true);

    static PullRefreshDelta applyPullDelta(float current, float deltaY, float viewportHeight);
    static float recoilOffset(float start, float target, float velocity, double elapsed);
    static float popScale(double elapsed);
    static float spinAngleRadians(double elapsed);

private:
    enum class Phase { idle, pulling, recoiling, refreshing, dismissing };
    Phase phase_ = Phase::idle;
    float offset_ = 0, viewportHeight_ = 800, lastReportedScrollY_ = 0;
    bool fingersDown_ = false, owning_ = false, awaitingDirection_ = false;
    bool delegated_ = false, innerScroller_ = false, chromiumSawStart_ = false;
    bool momentumBounceConsumed_ = false, sawMomentumBegan_ = false;
    bool triggeredThisGesture_ = false, dismissedThisGesture_ = false;
    bool observedLoad_ = false, recoilToHold_ = false, dismissStarted_ = false, lastReportedActive_ = false;
    bool scrollingDuringRefresh_ = false;
    bool inferredPull_ = false;
    bool smoothedWheelPull_ = false;
    float recoilStart_ = 0, recoilVelocity_ = 0;
    double recoilTime_ = 0, triggeredAt_ = 0, lastTouchTime_ = 0, lastMomentumTime_ = 0;
    double wheelDeadline_ = 0;
    bool wheelApproachingTop_ = false;
    struct WheelPull {
        float target, velocity;
        double time;
    };
    std::optional<WheelPull> wheelPull_;
    double touchInterval_ = defaultEventInterval, momentumInterval_ = defaultEventInterval;
    DisplayState display_, cachedDisplay_;
    bool cachedLightInk_ = false;
    lg::Image spinner_;

    void syncInteractionState();
    void setVisual(float offset, DisplayState);
    static DisplayState pullingState(float offset);
    static DisplayState spinningState(double elapsed);
    void beginOwnedPull(float deltaY, bool allowTrigger, double now, bool inferred = false);
    void catchLiveOffsetOnTouch();
    ScrollResult consumeActiveDelta(float deltaY, double now);
    void triggerRefresh(double now);
    void endTouchGesture(double now);
    void advanceWheelPull(double now);
    void finishWheel(double now, bool allowRefresh);
    ScrollResult handleMomentum(float deltaY, lg::ScrollPhase, bool atTop, float liveScrollY,
                                bool innerUp, bool reloadable, double now);
    void beginDismiss();
    void updateSpinnerImage(bool lightInk);
};

} // namespace safarium
