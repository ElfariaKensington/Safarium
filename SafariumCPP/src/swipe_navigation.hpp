#pragma once

#include "platform.hpp"
#include <functional>
#include <optional>

namespace safarium {

enum class SwipeDirection { back, forward };

struct SwipeVisuals {
    SwipeDirection direction = SwipeDirection::back;
    float progress = 0;
    float currentX = 0;
    float destinationX = 0;
    float veilOpacity = 0;
    float shadowX = 0;
    float shadowOpacity = 0;
    bool destinationAboveCurrent = false;
    bool committed = false;
    float opacity = 1;
};

class SwipeNavigationController {
public:
    using Direction = SwipeDirection;

    static constexpr float horizontalStartThreshold = 8;
    static constexpr float horizontalDominanceRatio = 1.3f;
    static constexpr float verticalLockDistance = 6;
    static constexpr float diagonalLockDistance = 10;
    static constexpr float commitProgressThreshold = .35f;
    static constexpr float flickCommitVelocity = 680;
    static constexpr float flickCommitMinProgress = .10f;
    static constexpr float parallaxFraction = .22f;
    static constexpr float maximumVeilOpacity = .14f;
    static constexpr float edgeShadowWidth = 24;

    std::function<bool()> canGoBack;
    std::function<bool()> canGoForward;
    std::function<bool(Direction)> canScrollHorizontally;
    std::function<void(Direction)> onBeginSwipe;
    std::function<void(Direction)> onCommitNavigation;
    bool useCompositorOverscrollStart = false;

    void setStageWidth(float width);
    bool input(const lg::InputEvent&, double timestamp, bool smoothedWheel = false);
    bool awaitingDirection() const;
    void handleCompositorHorizontalOverscroll(float accumulatedX, float deltaX, double timestamp);
    void tick(float dt);
    bool isTrackingOrAnimating() const;
    bool isHoldingCommittedSnapshot() const;
    std::optional<SwipeVisuals> visuals() const;
    void cancelImmediately();
    void finishTransitionRevealIfNeeded();
    void revealCommittedSnapshot();
    void waitForPageUpdate();

private:
    enum class State { idle, tracking, wheelTracking, animating, wheelSettling };
    State state_ = State::idle;
    Direction direction_ = Direction::back;
    float width_ = 0;
    float rawOffsetX_ = 0, velocityX_ = 0;
    double lastEventTime_ = 0;
    bool gestureBlocked_ = false, directTouchActive_ = false;
    bool swipeOwnsMomentum_ = false;
    double shiftWheelUntil_ = 0;
    bool shiftWheelNavigating_ = false;
    float wheelTarget_ = 0, wheelRemaining_ = 0;
    float shadowRamp_ = 0;
    float accumulatedX_ = 0, accumulatedY_ = 0, travel_ = 0;
    bool committing_ = false;
    float animationElapsed_ = 0, animationDuration_ = 0, animationStart_ = 0, animationSlope_ = 0;
    std::optional<Direction> committedDirection_;
    float holdRemaining_ = 0, fadeRemaining_ = 0;

    bool settling() const { return state_ == State::animating || state_ == State::wheelSettling; }
    bool shiftWheel(float dx, double timestamp, bool smoothed = false);
    bool canNavigate(Direction direction) const;
    bool horizontalIntent() const;
    bool beginSwipe(Direction direction, float initialDelta, double timestamp);
    void endSwipe(bool cancelled = false, bool recognized = false);
    void finalizeCommit();
    void clearTouch();
    float directedProgress() const;
};

} // namespace safarium
