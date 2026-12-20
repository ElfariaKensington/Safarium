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

FullscreenZoom::Action FullscreenZoom::reset() {
    bool changed = raw_ != 1 || scale_ != 1;
    raw_ = scale_ = 1;
    fx_ = fy_ = .5f;
    auto action = changed ? zoom(false) : Action{};
    installed_ = false;
    return action;
}

FullscreenZoom::Action FullscreenZoom::input(const lg::InputEvent& event, float width, float height) {
    using E = lg::InputEvent;
    using P = lg::ScrollPhase;
    if (width <= 0 || height <= 0) return {};
    if (event.type == E::Cancel || event.type == E::FocusLost) {
        if (raw_ < 1) {
            raw_ = scale_ = 1;
            auto action = zoom(true);
            action.consumed = false;
            return action;
        }
        return {};
    }
    if (event.type == E::Scroll) {
        if (scale_ < .999f) return {true, {}};
        if (!event.precise || scale_ <= 1.001f) return {};
        return send("pan(" + number(event.dx / width) + "," + number(event.dy / height) + ")");
    }
    if (event.type != E::Magnify || !std::isfinite(event.magnification)) return {};
    fx_ = std::clamp(event.x / width, 0.f, 1.f);
    fy_ = std::clamp(event.y / height, 0.f, 1.f);
    const bool began = event.phase == P::Began || event.phase == P::MayBegin;
    const bool ended = event.phase == P::Ended || event.phase == P::Cancelled;
    if (began) raw_ = scale_;
    if (!ended || std::abs(event.magnification) > .0001f) {
        raw_ = std::clamp(raw_ * (1 + event.magnification), .5f, 5.f);
        scale_ = raw_;
        if (raw_ < 1) {
            const float band = (1 - 1 / ((1 - raw_) * .55f / .22f + 1)) * .22f;
            scale_ = std::max(.82f, 1 - band);
        }
    }
    if (ended && raw_ < 1) {
        raw_ = scale_ = 1;
        return zoom(true);
    }
    if (ended && std::abs(event.magnification) <= .0001f) return {true, {}};
    return zoom(false, began);
}
} // namespace safarium
