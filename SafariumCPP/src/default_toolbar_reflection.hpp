#pragma once

#include "renderer.hpp"
#include <algorithm>
#include <cmath>
#include <optional>

namespace safarium {

// Default's tint covers the whole toolbar, while its Gaussian samples local
// page colors. Ease both on the display clock, independently of CEF paints.
// Only the temporary reflection is filtered. Document pixels stay exact.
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
    bool stripDirty_ = false;
    bool colorAnimating_ = false;
    Sample top_, tint_;
    std::vector<Sample> samples_;
    std::vector<uint8_t> pixels_;
    lg::Image overlay_;

public:
    static Color tint(Color top, bool dark) {
        auto result = dark ? lg::lerp4(top, Color::hex(0x141416), .30f)
                           : lg::lerp4(top, Color::hex(0xfafafc), .12f);
        result.w = dark ? .84f : .81f;
        return result;
    }

    // Rebuilding the scroll strip during zoom must not discard the tint.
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

    void reset() { lastTime_ = -1.f; colorAnimating_ = stripDirty_ = false; }
    void stripChanged() { stripDirty_ = true; }
    bool animating() const { return stripDirty_ || colorAnimating_; }

    void update(float now, Color& top, const lg::Image& strip,
                lg::Rect bounds, lg::DrawList& out, std::optional<bool> fixedAppearance = {}) {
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

        // The 18 pt Gaussian needs only a coarse color field for the
        // transition. At rest the original full-resolution strip draws alone.
        if (!strip) {
            // A partial scroll strip is not drawn. Reseed from the next
            // complete one instead of waiting on an invisible animation.
            stripDirty_ = false;
            samples_.clear();
            return;
        }
        const int w = strip.width(), h = strip.height();
        const int cols = (w + 15) / 16, rows = (h + 15) / 16;
        const bool seed = snap || samples_.size() != size_t(cols * rows);
        if (!seed && !stripDirty_) return;
        samples_.resize(cols * rows);
        pixels_.resize(cols * rows * 4);
        const auto src = strip.pixels();
        bool moving = false;
        for (int y = 0; y < rows; ++y) {
            for (int x = 0; x < cols; ++x) {
                const int i = y * cols + x;
                Color target{};
                for (int j = 0; j < 4; ++j) {
                    const int sy = ((8*y + 2*j + 1) * h) / (8*rows);
                    for (int k = 0; k < 4; ++k) {
                        const int sx = ((8*x + 2*k + 1) * w) / (8*cols);
                        const auto* p = src.data() + (sy*w + sx)*4;
                        const float a = p[3] / 255.f;
                        const float inv = 1.f - a;
                        target.x += (p[0] + top.x * 255.f * inv) / 16.f;
                        target.y += (p[1] + top.y * 255.f * inv) / 16.f;
                        target.z += (p[2] + top.z * 255.f * inv) / 16.f;
                    }
                }
                auto& s = samples_[i];
                if (seed) {
                    s = {target};
                    continue;
                }
                s.step(target, deltaTime, decay);
                const auto& c = s.value;
                if (std::max({std::abs(c.x-target.x), std::abs(c.y-target.y),
                              std::abs(c.z-target.z)}) <= 1.f)
                    s = {target};
                else
                    moving = true;
                pixels_[4*i] = uint8_t(c.x + .5f);
                pixels_[4*i+1] = uint8_t(c.y + .5f);
                pixels_[4*i+2] = uint8_t(c.z + .5f);
                pixels_[4*i+3] = 255;
            }
        }
        stripDirty_ = moving;
        if (!moving) return;
        constexpr auto format = lg::PixelFormat::PremultipliedRGBA8;
        if (overlay_.width() != cols || overlay_.height() != rows)
            overlay_ = lg::Image::fromPixels(cols, rows, pixels_, format);
        else overlay_.update(pixels_, format);
        lg::ImageStyle style;
        style.layer = lg::ImageLayer::Backdrop;
        style.scale = lg::ImageScale::Stretch;
        out.drawImage(overlay_, bounds, style);
    }
};

} // namespace safarium
