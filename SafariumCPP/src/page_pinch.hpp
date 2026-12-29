#pragma once

#include "platform.hpp"
#include <optional>
#include <vector>

namespace safarium {

// BrowserCore's cursor-anchored critically damped overshoot return.
struct PageOvershootSpring {
    float value = 1;
    float displacement = 0, velocity = 0, elapsed = 0;
    bool returning = false;
    void snap(float scale);
    void observeViewport(float scale, bool pinching);
    void release(float speed);
    void step(float dt);
};

enum class PagePinchMode { Idle, Undecided, ChromiumZoom, PageOvershoot, Swallow, OpeningOverview, ClosingOverview };

struct PagePinchContext {
    lg::Rect mainPane, fullPage, card, currentZoomRect;
    int cardIndex = -1;
    float pageScale = 1;
    float currentOvershootScale = 1;
    bool nativeInternalPage = false;
    bool pageConsumesPinchZoom = false;
    bool overviewPresented = false;
    bool overviewOpenTarget = false;
    bool overviewTransitioning = false;
    bool nativePinchRouting = false;
};

struct OverviewPinchUpdate {
    enum class Stage { Begin, Update, Finish };
    Stage stage = Stage::Update;
    bool opening = false;
    bool keepOpen = false;
    int cardIndex = -1;
    lg::Rect frame;
    float backdrop = 0;
    float velocity = 0;
};

struct PagePinchResult {
    bool handled = false;
    bool forwardToPage = false;
    float forwardMagnification = 0;
    bool refreshPageScale = false;
    lg::Vec2 overshootAnchor{};
    std::optional<float> overshootScale;
    std::optional<float> overshootReleaseVelocity;
    bool resetPageScaleOnRelease = false;
    std::optional<OverviewPinchUpdate> overview;
};

// Portable gesture classification and optical geometry from PinchGestureCoordinator.swift.
// The host supplies compositor telemetry and paints the returned interactive frames.
class PagePinchCoordinator {
public:
    static constexpr float kOvershootDimension = 0.22f;
    static constexpr float kRubberBandConstant = 0.55f;
    static constexpr float kMinOvershootScale = 0.72f;

    PagePinchMode mode() const { return mode_; }
    bool active() const { return mode_ != PagePinchMode::Idle; }
    void reset();
    std::optional<OverviewPinchUpdate> resizeOverview(lg::Rect page, lg::Rect card);
    PagePinchResult handle(const lg::InputEvent&, const PagePinchContext&, double nowSeconds);

    static float rubberBand(float overflow, float dimension);
    static float inverseRubberBand(float offset, float dimension);
    static float overshootScale(float accum);
    static float unitVelocity(float widthVelocity, lg::Rect from, lg::Rect to, float cap);
    static lg::Rect pinchFrame(float ratio, float posT, lg::Rect page, lg::Rect card);

private:
    struct ScaleTracker {
        struct Sample { double time; float factor; };
        float start = 1, reported = 1, estimated = 1, cumulativeMag = 0;
        bool unlocked = false;
        int direction = 0;
        std::vector<Sample> recent;
        void begin(float scale);
        void resume(float positiveMag, double time);
        bool inwardCrossing(float mag, float reportedScale, double time);
    };

    PagePinchMode mode_ = PagePinchMode::Idle;
    ScaleTracker tracker_;
    double lastNativeZoomEnd_ = -1;
    bool beganPassed_ = false, startedAtBase_ = true, resetScaleOnEnd_ = false;
    bool hasPhysicalContacts_ = false, pendingPhysicalEnd_ = false;
    int physicalContacts_ = 0;
    float accum_ = 0, ratio_ = 1, velocity_ = 0;
    double lastTime_ = 0, lastRefresh_ = 0;
    lg::Rect page_, card_, lastOverviewFrame_;
    int cardIndex_ = -1;
    float overshootAccum_ = 0, overshootCurrent_ = 1, overshootVelocity_ = 0;
    double overshootTime_ = 0;
    lg::Vec2 overshootAnchor_{};

    void overshootTick(float mag, double time, PagePinchResult&);
    void finishOvershoot(const PagePinchContext&, float velocity, PagePinchResult&);
    OverviewPinchUpdate overviewUpdate(bool opening, OverviewPinchUpdate::Stage stage) const;
    OverviewPinchUpdate finishOverview(bool opening) const;
};

} // namespace safarium
