#pragma once

#include "platform.hpp"
#include <string>

namespace safarium {

class FullscreenZoom {
public:
    // Empty script and consumed=true suppress stray drift while rubber-banding.
    struct Action { bool consumed = false; std::string script; };
    Action input(const lg::InputEvent& event, float width, float height);
    Action endPhysicalGestureIfNeeded();
    Action reset(bool animated = false);
    float scale() const { return scale_; }
    float rawScale() const { return raw_; }
    bool isRubberBanding() const { return scale_ < .999f || raw_ < .999f || pendingRubberBandRelease_; }
private:
    float raw_ = 1.f, scale_ = 1.f, fx_ = .5f, fy_ = .5f;
    bool installed_ = false;
    bool hasLiveTouchEvents_ = false;
    int touchingFingerCount_ = 0;
    bool pendingRubberBandRelease_ = false;

    void resetScaleState();
    Action send(const std::string& call, bool ensure = false);
    Action zoom(bool animate, bool ensure = false);
};

} // namespace safarium
