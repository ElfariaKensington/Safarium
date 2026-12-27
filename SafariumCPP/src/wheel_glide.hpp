#pragma once

#include "platform.hpp"
#include <algorithm>
#include <cmath>
#include <utility>

namespace safarium {

// A wheel turn drives one continuous velocity. Filter the input over a few
// frames, then let the velocity decay more slowly for a fast flick.
class WheelGlide {
    static constexpr float response = .020f;
    static constexpr float slowDecay = .064f;
    static constexpr float fastDecay = .160f;
    float decay_ = slowDecay;
    double lastTick_ = 0, time_ = 0;
    lg::Vec2 input_{}, velocity_{}, pending_{};

    lg::Vec2 remaining() const { return input_ + velocity_ * decay_; }

    void advance(double now) {
        if (now <= time_) return;
        const float dt = float(now - time_);
        time_ = now;
        // Exact integration of two exponential filters. The change in
        // remaining distance includes all movement between display frames.
        const auto before = remaining();
        const float a = std::exp(-dt / response), b = std::exp(-dt / decay_);
        velocity_ = velocity_ * b + input_ * ((b - a) / (decay_ - response));
        input_ = input_ * a;
        if (remaining().lenSq() < .25f * .25f) input_ = velocity_ = {};
        pending_ = pending_ + (before - remaining());
    }

public:
    bool active() const { return input_.lenSq() || velocity_.lenSq() || pending_.lenSq(); }
    bool coasting(double now) const { return now - lastTick_ >= .100; }

    void push(float dx, float dy, double now) {
        if (!dx && !dy) return;
        const auto direction = remaining();
        if (direction.x * dx + direction.y * dy < 0) *this = {};
        if (active()) advance(now);
        const float cadence = std::clamp(float((.16 - (now - lastTick_)) / .11), 0.f, 1.f);
        const float speed = remaining().lenSq() ? cadence : 0.f;
        // Changing the coast duration must not create extra distance.
        const auto outstanding = remaining();
        decay_ = slowDecay + (fastDecay - slowDecay) * speed;
        velocity_ = (outstanding - input_) * (1.f / decay_);
        input_ = input_ + lg::Vec2{dx, dy};
        lastTick_ = time_ = now;
    }

    lg::Vec2 step(double now) {
        advance(now);
        return std::exchange(pending_, {});
    }
};

} // namespace safarium
