#pragma once

#include "platform.hpp"
#include <algorithm>
#include <cmath>
#include <utility>

namespace safarium {

// A wheel turn drives one continuous velocity. Filter the input over a few
// frames, then let the velocity decay more slowly for a fast flick.
class WheelGlide {
public:
    // Tuned to match an Ease In Out smoothed mouse wheel curve: crisp ramp-up,
    // stronger base travel, smooth acceleration on rapid spins, and fuller coasting.
    static constexpr float baseSpeed = 1.15f;
    static constexpr float horizontalScale = .65f;

private:
    static constexpr float response = .017f;
    static constexpr float slowDecay = .068f;
    static constexpr float fastDecay = .185f;
    static constexpr float maxAccel = 1.65f;
    static constexpr double accelWindow = .200;
    static constexpr float streakDecayTau = .220f;
    float decay_ = slowDecay;
    float streak_ = 0.f;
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
        const bool hadMotion = active();
        if (hadMotion) advance(now);
        float cadence = 0.f;
        float accel = 1.f;
        if (hadMotion && now >= lastTick_) {
            const float dt = float(now - lastTick_);
            cadence = std::clamp(float((accelWindow - dt) / (accelWindow - .030)), 0.f, 1.f);
            streak_ = std::clamp(streak_ * std::exp(-dt / streakDecayTau) + cadence * .42f, 0.f, 1.f);
            const float accelBlend = cadence * (.40f + .60f * streak_);
            accel = 1.f + (maxAccel - 1.f) * accelBlend;
        } else {
            streak_ = 0.f;
        }
        const float speedBlend = hadMotion ? std::max(cadence, streak_ * .65f) : 0.f;
        // Changing the coast duration must not create extra distance.
        const auto outstanding = remaining();
        decay_ = slowDecay + (fastDecay - slowDecay) * speedBlend;
        velocity_ = (outstanding - input_) * (1.f / decay_);
        const float gain = baseSpeed * accel;
        input_ = input_ + lg::Vec2{dx * gain * horizontalScale, dy * gain};
        lastTick_ = time_ = now;
    }

    lg::Vec2 step(double now) {
        advance(now);
        return std::exchange(pending_, {});
    }
};

} // namespace safarium
