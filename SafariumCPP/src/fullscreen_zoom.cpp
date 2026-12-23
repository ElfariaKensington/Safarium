#include "fullscreen_zoom.hpp"
#include "video_script.hpp"
#include <algorithm>
#include <charconv>
#include <cmath>

namespace safarium {
namespace {
std::string number(float value) {
    char buffer[48];
    auto result = std::to_chars(buffer, buffer + sizeof(buffer), value);
    return {buffer, result.ptr};
}
} // namespace

void FullscreenZoom::resetScaleState() {
    raw_ = 1.f;
    scale_ = 1.f;
}

FullscreenZoom::Action FullscreenZoom::send(const std::string& call, bool ensure) {
    if (ensure || !installed_) {
        installed_ = true;
        return {true, std::string("(function(){var Z=(window.__sxVZ&&window.__sxVZ.v3)?window.__sxVZ:(") +
            fullscreenScript + ");if(document.fullscreenElement)Z." + call + ";})();"};
    }
    return {true, "if(window.__sxVZ&&document.fullscreenElement)window.__sxVZ." + call + ";"};
}

FullscreenZoom::Action FullscreenZoom::zoom(bool animate, bool ensure) {
    return send("z(" + number(scale_) + "," + number(fx_) + "," + number(fy_) + (animate ? ",1)" : ",0)"), ensure);
}

FullscreenZoom::Action FullscreenZoom::endPhysicalGestureIfNeeded() {
    touchingFingerCount_ = 0;
    pendingRubberBandRelease_ = false;
    if (scale_ >= .999f && raw_ >= .999f) return {};
    resetScaleState();
    auto action = zoom(true, false);
    action.consumed = false;
    return action;
}

FullscreenZoom::Action FullscreenZoom::reset(bool animated) {
    touchingFingerCount_ = 0;
    pendingRubberBandRelease_ = false;
    const bool changed = std::abs(scale_ - 1.f) > .001f || std::abs(raw_ - 1.f) > .001f;
    resetScaleState();
    fx_ = fy_ = .5f;
    Action action = changed ? send(animated ? "z(1,0.5,0.5,1)" : "z(1,0.5,0.5,0)", false) : Action{};
    action.consumed = false;
    installed_ = false;
    return action;
}

FullscreenZoom::Action FullscreenZoom::input(const lg::InputEvent& event, float width, float height) {
    using E = lg::InputEvent;
    using P = lg::ScrollPhase;

    if (event.type == E::Cancel || event.type == E::FocusLost) {
        return endPhysicalGestureIfNeeded();
    }

    if (event.type == E::GestureContacts) {
        if (event.contactSource == lg::GestureContactSource::PhysicalIndirect) {
            if (event.phase == P::Cancelled) {
                return endPhysicalGestureIfNeeded();
            }
            hasLiveTouchEvents_ = true;
            touchingFingerCount_ = std::max(0, event.contactCount);
            if (touchingFingerCount_ < 2 && pendingRubberBandRelease_) {
                pendingRubberBandRelease_ = false;
                if (scale_ < .999f || raw_ < .999f) {
                    resetScaleState();
                    auto action = zoom(true, false);
                    action.consumed = false;
                    return action;
                }
            }
        }
        return {};
    }

    if (width <= 0 || height <= 0) return {};

    if (event.type == E::SmartMagnify) {
        fx_ = std::clamp(event.x / width, 0.f, 1.f);
        fy_ = std::clamp(event.y / height, 0.f, 1.f);
        pendingRubberBandRelease_ = false;
        scale_ = (scale_ > 1.001f) ? 1.f : 2.5f;
        raw_ = scale_;
        return zoom(true, true);
    }

    if (event.type == E::Scroll) {
        if (scale_ < .999f || pendingRubberBandRelease_) return {true, {}};
        if (!event.precise || scale_ <= 1.001f) return {};
        return send("pan(" + number(event.dx / width) + "," + number(event.dy / height) + ")");
    }

    if (event.type != E::Magnify || !std::isfinite(event.magnification)) return {};

    if (event.contactSource == lg::GestureContactSource::PhysicalIndirect && event.contactCount >= 0) {
        hasLiveTouchEvents_ = true;
        touchingFingerCount_ = event.contactCount;
    }

    fx_ = std::clamp(event.x / width, 0.f, 1.f);
    fy_ = std::clamp(event.y / height, 0.f, 1.f);
    const bool began = event.phase == P::Began || event.phase == P::MayBegin;
    const bool ended = event.phase == P::Ended || event.phase == P::Cancelled;
    const bool twoFingersHeld = hasLiveTouchEvents_ && touchingFingerCount_ >= 2;

    if (began) {
        if (pendingRubberBandRelease_ && twoFingersHeld && raw_ < 1.f) {
            pendingRubberBandRelease_ = false;
        } else {
            pendingRubberBandRelease_ = false;
            raw_ = scale_;
        }
    }

    if (!ended || std::abs(event.magnification) > .0001f) {
        raw_ = std::clamp(raw_ * (1.f + event.magnification), .5f, 5.f);
        if (raw_ < 1.f) {
            const float excess = 1.f - raw_;
            const float maxPull = .22f;
            const float band = (1.f - (1.f / ((excess * .55f / maxPull) + 1.f))) * maxPull;
            scale_ = std::max(.82f, 1.f - band);
        } else {
            scale_ = raw_;
        }
    }

    if (ended) {
        if (raw_ < 1.f) {
            if (twoFingersHeld) {
                pendingRubberBandRelease_ = true;
                return {true, {}};
            }
            pendingRubberBandRelease_ = false;
            resetScaleState();
            return zoom(true, false);
        }
        if (std::abs(event.magnification) > .0001f) {
            return zoom(false, false);
        }
        return {true, {}};
    }

    return zoom(false, began || !installed_);
}

} // namespace safarium
