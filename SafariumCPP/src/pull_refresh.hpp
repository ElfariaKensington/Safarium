#pragma once

#include "elements.hpp"
#include <functional>
#include <optional>
#include <string_view>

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
        passThrough, consume, forwardResidual, cancelChromiumGesture,
        cancelChromiumGestureAtTop, endChromiumMomentumAtTop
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
    float progress = 0;
    float opacity = 0;
    float shiftUp = 0;
    float popScale = 1;
    float rotationRadians = 0;
    float spinElapsed = 0;
};

struct PullRefreshDelta {
    float offset;
    float residualDownScrollDY;
};

// One input sequence has one owner. Only a deliberate outward drag that
// starts on the top edge may authorize a reload. The visual transition can
// outlive the gesture, but never changes which document owns the input.
class PullRefreshController {
public:
    using ScrollResult = PullRefreshResult;
    using DisplayState = PullRefreshDisplayState;
    static constexpr float holdOffsetY = 64;
    static constexpr float triggerOffsetY = 104;
    static constexpr float centerOffsetBelowToolbar = 31.5f;
    static constexpr float spinnerSize = 23.2f;
    static constexpr int spokeCount = 8;
    static constexpr float spinTargetRadians = 3.14159265f;

    std::function<bool()> onTriggerRefresh;
    ScrollResult input(const lg::InputEvent&, const PullRefreshMetrics&, double seconds);
    void notifyScrollY(float y);
    void notifyPageLoadingStateChanged(bool loading, double seconds);
    void notifyRefreshTerminated();
    void cancelPendingPull(double seconds);
    void cancelInteraction(double seconds);
    void resetImmediately();
    void step(double seconds);
    lg::Vec4 canvasColor(lg::Vec4 background);
    void draw(const lg::ElementContext&, lg::DrawList&, lg::Rect gap, lg::Vec4 color, bool fillGap = true) const;

    bool isActive() const;
    bool isOwningGesture() const;
    bool isWheelPull() const;
    bool isScrollingDuringRefresh() const;
    float overscrollOffset() const { return height_; }
    DisplayState displayState() const;
    std::string_view phaseNameForTesting() const;

    static PullRefreshDelta applyPullDelta(float height, float dy, float viewport);
    static float recoilOffset(float from, float to, float velocity, double elapsed);
    static float popScale(double elapsed);
    static float spinAngleRadians(double elapsed);

private:
    enum class Target { undecided, document, nested, refresh, unwind };
    enum class Motion { idle, following, returning, working, closing };
    enum class Load { none, requested, started, completed };
    struct Stroke {
        Target target = Target::undecided;
        bool offered = false;
        bool mayReload = false;
        bool discrete = false;
        bool assisted = false;
        bool inferred = false;
        bool sentBegin = false;
        double expires = 0;
        float requested = 0;
    } stroke_;
    struct Transition {
        double start = 0;
        float from = 0;
        float velocity = 0;
    } travel_;
    Motion motion_ = Motion::idle;
    Load load_ = Load::none;
    lg::Vec4 canvas_{};
    float height_ = 0;
    float viewport_ = 800;
    float lastY_ = 0;
    bool reduce_ = false;
    bool scrollThrough_ = false;
    bool skipMomentum_ = false;
    bool showIndicator_ = false;
    bool assistedReturn_ = false;
    float wheelSpeed_ = 0;
    float previewHeight_ = 0;
    double previewStart_ = 0;
    double clock_ = 0;
    double lastInput_ = -1;
    double workBegan_ = 0;
    void beginLoad(double now);
    void finish(double now, bool cancelled);
    void transition(Motion motion, double now, float velocity = 0);
    void advance(double now);
    ScrollResult drag(float dy, double now);
    ScrollResult inertial(lg::ScrollPhase, float dy, const PullRefreshMetrics&, double now);
    ScrollResult detent(const lg::InputEvent&, const PullRefreshMetrics&, double now);
};

} // namespace safarium
