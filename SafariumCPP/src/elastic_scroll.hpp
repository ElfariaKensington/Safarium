#pragma once

#include "platform.hpp"
#include <functional>
#include <optional>

namespace safarium {

// Input metrics from Chromium are CSS pixels. Stored metrics are converted to
// screen points so their displacement matches precise platform wheel events.
struct PageScrollMetrics {
    float scrollY = 0, contentHeight = 0, viewportHeight = 0;
    bool canInnerScrollUp = false, canInnerScrollDown = false;
    bool isReloadableWebPage = false, isPageLoading = false;
    float pageScale = 1, pageZoomFactor = 1;
    bool synchronousPosition = false; // Native pages apply scroll deltas in the same event.
    float maxScrollY() const;
    bool isVerticallyScrollable() const;
    bool isAtTopEdge(float tolerance = .5f) const;
    bool isAtBottomEdge(float tolerance = .5f) const;
};

struct ElasticScrollResult {
    bool handled = false;
    bool consumed = false;
    // In original wheel-event sign/units, when an event partially reaches or
    // leaves an edge. Forward only this vertical component to the renderer.
    std::optional<float> residualDeltaY;
    bool synthesizeBegan = false, synthesizeMomentumBegan = false, closeOrphanedMayBegin = false;
};

class ElasticScrollEngine {
public:
    bool reducedMotion = false;
    float obscuredTopInset = 0;
    std::function<void(float deltaY, lg::ScrollPhase phase)> onSyntheticScroll;
    void updateMetrics(PageScrollMetrics metrics, bool resyncEstimate, double nowSeconds);
    ElasticScrollResult handle(const lg::InputEvent&, double nowSeconds);
    void stepAnimation(double nowSeconds);
    void resetImmediately();
    void triggerSpaceScroll(int direction, bool isRepeat, bool isStartPage, bool isLine, double nowSeconds);
    void interruptKeyboardScroll();
    float pageStepDistance(bool isStartPage) const;
    const PageScrollMetrics& metrics() const { return metrics_; }
    float estimatedScrollY() const { return estimated_; }
    float overscrollY() const { return offset_; }
    bool isOverscrolling() const;
    bool isAnimatingRubberBand() const { return release_ || arrival_ || idleAt_ > 0; }
    bool isAnimatingKeyboardScroll() const { return keyboard_.has_value(); }
    bool isElasticInteractionActive() const;

    static constexpr float kHyperbolicCoefficient = .48f;
    static float hyperbolicElasticDelta(float force, float viewport, float coefficient = kHyperbolicCoefficient);
    static float hyperbolicReboundDelta(float stretch, float viewport, float coefficient = kHyperbolicCoefficient);
    static float elasticDelta(float initialPosition, float initialVelocity, double elapsedTime);
private:
    // All distances use screen points. Positive input moves the paper down.
    PageScrollMetrics metrics_{};
    float estimated_ = 0;
    float offset_ = 0;
    bool tracking_ = false, pending_ = false;
    bool innerUp_ = false, innerDown_ = false;
    bool sentDirect_ = false, sentMomentum_ = false;
    double idleAt_ = 0;
    double inputTime_ = -1;
    float speed_ = 0;
    struct Return {
        double start;
        float origin, speed;
    };
    std::optional<Return> release_;
    struct Arrival {
        double deadline;
        float excess;
        bool presented = false;
        float keyVelocity = 0;
    };
    std::optional<Arrival> arrival_;
    struct Glide {
        double start, duration;
        float from, to, applied;
        bool inner;
        float initialSlope = 0, velocity = 0;
    };
    std::optional<Glide> keyboard_;

    // A wheel stream has no contact or momentum flags. Only a sustained
    // drop in the packet envelope can turn a continuous pull into a coast.
    struct Envelope {
        float previous = 0, onset = 0, minimum = 0;
        double fallingSince = -1;
        bool coasting = false;
        bool sample(float magnitude, double time);
    } wheel_;
    float coastSign_ = 0;
    void letGo(double now, float speed = 0);
    void movePaper(float delta, bool wheel, double now);
    void finishGlide();
    void advanceGlide(double now);
    void keyboardImpact(float velocity, double now);
};
} // namespace safarium
