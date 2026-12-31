#pragma once

#include "renderer.hpp"
#include <algorithm>
#include <cmath>
#include <optional>

namespace safarium {

// Ease the solid tint on surfaces without a native browser backdrop.
class DefaultToolbarReflection {
    using Color = lg::Vec4;
    static constexpr float tau = .032f; // 90% of a step in 125 ms.
    struct Sample {
        Color value{}, velocity{};
        bool settled(Color target) const {
            return std::abs(value.x - target.x) < 1e-4f && std::abs(value.y - target.y) < 1e-4f &&
                   std::abs(value.z - target.z) < 1e-4f && std::abs(value.w - target.w) < 1e-4f &&
                   std::abs(velocity.x) < 1e-3f && std::abs(velocity.y) < 1e-3f &&
                   std::abs(velocity.z) < 1e-3f && std::abs(velocity.w) < 1e-3f;
        }
        void step(Color target, float dt, float decay) {
            // Exact critically damped response at any display refresh rate.
            // Retarget from the current velocity even on a scroll reversal.
            auto channel = [&](float& v, float& speed, float goal) {
                const float delta = v - goal;
                const float c = speed + delta / tau;
                v = goal + (delta + c * dt) * decay;
                speed = (speed - c * dt / tau) * decay;
                if (std::abs(v - goal) < 1e-4f && std::abs(speed) < 1e-3f) {
                    v = goal;
                    speed = 0.f;
                }
            };
            channel(value.x, velocity.x, target.x);
            channel(value.y, velocity.y, target.y);
            channel(value.z, velocity.z, target.z);
            channel(value.w, velocity.w, target.w);
        }
    };
    uint64_t document_ = 0;
    float lastTime_ = -1.f;
    bool dark_ = false;
    bool colorAnimating_ = false;
    Sample top_, tint_;

public:
    static Color tint(Color top, bool dark) {
        auto result = dark ? lg::lerp4(top, Color::hex(0x141416), .30f)
                           : lg::lerp4(top, Color::hex(0xfafafc), .12f);
        result.w = dark ? .84f : .81f;
        return result;
    }

    // A new tab or navigation must never inherit the previous page's color.
    void beginDocument(uint64_t key) {
        if (document_ != key) {
            reset();
            document_ = key;
        }
    }
    bool active() const { return lastTime_ >= 0; }
    Color fill() const { return tint_.value; }
    bool dark() const { return dark_; }

    void reset() { lastTime_ = -1.f; colorAnimating_ = false; }
    bool animating() const { return colorAnimating_; }

    void update(float now, Color& top, std::optional<bool> fixedAppearance = {}) {
        const float dt = now - lastTime_;
        const bool snap = lastTime_ < 0 || dt < 0;
        // Time asleep before a new sample arrived is not animation time.
        const float deltaTime = std::clamp(dt, 0.f, 1.f / 30.f);
        const float decay = snap ? 0.f : std::exp(-deltaTime / tau);
        // Video and text crossing the top edge often straddle the ink
        // threshold. Require a small change past it before switching back.
        auto linear = [](float v) {
            return v <= .04045f ? v / 12.92f : std::pow((v + .055f) / 1.055f, 2.4f);
        };
        auto useDarkAppearance = [&](Color value) {
            if (fixedAppearance) return *fixedAppearance;
            const float luma = .2126f * linear(value.x) + .7152f * linear(value.y) + .0722f * linear(value.z);
            return luma < (snap ? .18f : dark_ ? .22f : .145f);
        };
        const Color fill = tint(top, useDarkAppearance(top));

        lastTime_ = now;
        if (snap) {
            top_ = {top};
            tint_ = {fill};
            colorAnimating_ = false;
        } else {
            const Color topGoal = top, fillGoal = fill;
            top_.step(topGoal, deltaTime, decay);
            tint_.step(fillGoal, deltaTime, decay);
            colorAnimating_ = !top_.settled(topGoal) || !tint_.settled(fillGoal);
            top = top_.value;
        }

        dark_ = useDarkAppearance(top);
    }
};

} // namespace safarium
