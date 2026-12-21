#pragma once

#include "platform.hpp"
#include <functional>
#include <optional>
#include <vector>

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
    float pageStepDistance(bool isStartPage) const;
    const PageScrollMetrics& metrics() const { return metrics_; }
    float estimatedScrollY() const { return estimated_; }
    float overscrollY() const { return -stretch_; }
    bool isOverscrolling() const;
    bool isAnimatingRubberBand() const { return animation_.has_value(); }
    bool isAnimatingKeyboardScroll() const { return keyboard_.has_value(); }
    bool isElasticInteractionActive() const;

    static constexpr float kHyperbolicCoefficient = .48f;
    static float hyperbolicElasticDelta(float force, float viewport, float coefficient = kHyperbolicCoefficient);
    static float hyperbolicReboundDelta(float stretch, float viewport, float coefficient = kHyperbolicCoefficient);
    static float elasticDelta(float initialPosition, float initialVelocity, double elapsedTime);

private:
    struct Animation {
        double startTime = 0;
        float initialStretch = 0, velocity = 0;
        std::optional<double> edgeDeadline;
        double edgeMaxDeadline = 0;
        int edgeReportedTicks = 0;
    };
    struct Keyboard {
        double lastTime = 0;
        float sign = 0, remaining = 0, velocity = 0, peak = 0;
        bool startPage = false, emittedBegan = false, liveTelemetry = false;
        std::optional<float> speedCap;
    };
    struct Sample { double time; float delta; };
    PageScrollMetrics metrics_;
    float estimated_ = 0, stretch_ = 0, force_ = 0;
    bool direct_ = false, momentum_ = false, directOwnsStretch_ = false;
    bool gestureForwarded_ = false, mayBeginForwarded_ = false, momentumForwarded_ = false;
    bool innerUp_ = false, innerDown_ = false;
    float activeSign_ = 0, ignoredSign_ = 0, stalledSign_ = 0, sameDirectionAccum_ = 0;
    float lastTelemetryY_ = 0, axisX_ = 0, axisY_ = 0;
    double lastTelemetryProgress_ = 0, axisTime_ = 0;
    std::vector<Sample> samples_;
    std::optional<Animation> animation_;
    std::optional<Keyboard> keyboard_;
    float spaceChain_ = 0, lastSpaceSign_ = 0, spaceLatchedSign_ = 0;
    double lastSpaceTime_ = 0;

    float viewportLength() const;
    float clampScroll(float value) const;
    float clampStretch(float value) const;
    float edgeTolerance() const;
    bool canStretch(float scrollDY) const;
    bool rendererAtEdge(float sign) const;
    bool attachedToEdge() const;
    void noteDirection(float sign, double now);
    void setStretch(float value);
    void startBounce(float velocity, float initial, double now, bool awaitRenderer = false);
    void recoil(double now);
    void advanceRubberBand(double now);
    void recordVelocity(float delta, double now);
    float velocity(float fallback) const;
    bool predominantVertical(float dx, float dy, double now);
    void markDirectForward(lg::ScrollPhase phase, ElasticScrollResult&);
    void markMomentumForward(lg::ScrollPhase phase, ElasticScrollResult&);
    bool directEvent(lg::ScrollPhase, float dx, float dy, double now, ElasticScrollResult&);
    bool momentumEvent(lg::ScrollPhase, float dx, float dy, double now, ElasticScrollResult&);
    bool applyDirect(float dy, double now, ElasticScrollResult&);
    bool applyBoundedDelta(float dy, double now, ElasticScrollResult&);
    void cancelKeyboard(bool emitEnded);
    void keyboardStep(double now);
};

} // namespace safarium
