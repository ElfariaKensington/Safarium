#pragma once

#include "animation.hpp"
#include "elements.hpp"
#include <cmath>

namespace safarium {

// Both Swift grids use the same keyframes on a host centered over the icon.
// The title stays in its original layout coordinates.
struct FavoritePose {
    float angle = 0;
    lg::Vec2 offset{};
    float opacity = 0;

    lg::Rect badge(lg::Rect icon) const {
        const auto center = icon.center() + offset;
        const float d = 6.f - icon.w * .5f;
        const float co = std::cos(angle), si = std::sin(angle);
        return {center.x + d * (co - si) - 10, center.y + d * (co + si) - 10, 20, 20};
    }
};

class FavoriteJiggle {
    lg::Animated<float> opacity_{0.f};
    double elapsed_ = 0;
    bool held_ = false, reduced_ = false;

public:
    void set(bool held, bool reduced) {
        if (held_ == held && reduced_ == reduced) return;
        held_ = held;
        reduced_ = reduced;
        if (opacity_.value() == 0) elapsed_ = 0;
        opacity_.animateTo(held ? 1.f : 0.f, held
            ? lg::Playback{.14f, lg::Animation::easeOut()}
            : lg::Playback{.12f, lg::Animation::easeIn()}, reduced);
    }

    void tick(float dt) {
        opacity_.tick(dt);
        if (held_ && !reduced_) elapsed_ += dt;
    }

    bool active() const { return opacity_.running() || (held_ && !reduced_); }
    FavoritePose pose(int index) const {
        const float alpha = opacity_.value();
        if (reduced_ || !alpha) return {0, {}, alpha};
        const double period = .25 + (index % 5) * .014;
        const float phase = float(std::fmod(elapsed_ + (index % 7) * .037, period) / period);
        static const auto ease = lg::Animation::easeInOut();
        // Keep the last pose on release and settle with the badge. A reversal
        // resumes the same clock and opacity, including mid-fade.
        const float wave = (1.f - 4.f * std::abs(ease(phase) - .5f)) * alpha;
        const float signedWave = index % 2 ? -wave : wave;
        return {.038f * signedWave, {.5f * signedWave, -.4f * wave}, alpha};
    }

    bool hit(int index, lg::Rect icon, lg::Vec2 point) const {
        return held_ && opacity_.value() > .1f && pose(index).badge(icon).inset(-5).contains(point);
    }
};

bool drawTiltedFavorite(lg::DrawList&, const lg::Image&, lg::Rect icon, lg::Rect artwork, float radius,
                        float angle, lg::Vec4 background, lg::ImageStyle);
void drawFavoriteBadge(const lg::ElementContext&, lg::DrawList&, FavoritePose,
                       lg::Rect icon, bool dark, bool popover, lg::Vec4 clip, float opacity);
} // namespace safarium
