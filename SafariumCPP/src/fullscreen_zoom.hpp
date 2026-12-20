#pragma once

#include "platform.hpp"
#include <string>

namespace safarium {

class FullscreenZoom {
public:
    // Empty script and consumed=true suppress stray drift while rubber-banding.
    struct Action { bool consumed = false; std::string script; };
    Action input(const lg::InputEvent& event, float width, float height);
    Action reset();
    float scale() const { return scale_; }
private:
    float raw_ = 1, scale_ = 1, fx_ = .5f, fy_ = .5f;
    bool installed_ = false;
    Action send(const std::string& call, bool ensure = false);
    Action zoom(bool animate, bool ensure = false);
};

} // namespace safarium
