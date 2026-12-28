#pragma once

#include "distraction_dust.hpp"
#include <cmath>
#include <limits>
#include <stdexcept>

inline void runDistractionDustTests() {
    using safarium::DistractionDustOverlay;
    using lg::Rect;
    auto check = [](bool condition, const char* message) {
        if (!condition) throw std::runtime_error(message);
    };
    auto inside = [](Rect frame, Rect clip) {
        return frame.x >= clip.x && frame.y >= clip.y &&
            frame.right() <= clip.right() + .001f && frame.bottom() <= clip.bottom() + .001f;
    };
    auto approx = [](float a, float b) { return std::abs(a - b) <= .001f; };

    DistractionDustOverlay overlay;
    const Rect clip{0, 0, 1000, 1000};
    check(!overlay.active() && !overlay.renderFrame(clip, 0), "Idle distraction overlay is transparent");
    check(!overlay.spawnBurst({0, 0, 3, 10}, 0, 1) &&
          !overlay.spawnBurst({0, 0, 10, std::numeric_limits<float>::infinity()}, 0, 1),
          "Tiny and non-finite distraction rectangles are ignored");

    const Rect tile{300, 400, 80, 60};
    check(overlay.spawnBurst(tile, 1, 8721) && overlay.burstCount() == 1 &&
          overlay.particleCount() == 7300, "Source minimum body and edge densities");
    check(!overlay.renderFrame(clip, 1), "Initial zero-alpha frame does not cover page");
    auto early = overlay.renderFrame(clip, 1.03);
    check(early && early.visibleParticles == 7300 && inside(early.frame, clip) &&
          early.extendedRangeGain > 1.f &&
          early.frame.x < tile.x && early.frame.y < tile.y &&
          early.frame.right() > tile.right() && early.frame.bottom() > tile.bottom(),
          "Early dense sand sheet includes ragged perimeter");

    DistractionDustOverlay seededCopy;
    seededCopy.spawnBurst(tile, 1, 8721);
    auto deterministic = seededCopy.renderFrame(clip, 1.03);
    check(deterministic && approx(early.frame.x, deterministic.frame.x) &&
          approx(early.frame.y, deterministic.frame.y) && approx(early.frame.w, deterministic.frame.w) &&
          deterministic.visibleParticles == early.visibleParticles,
          "Seeded particle calculations are deterministic");

    auto moving = overlay.renderFrame(clip, 1.45);
    check(moving && moving.frame.center().x > early.frame.center().x &&
          moving.frame.center().y < early.frame.center().y,
          "Wind-swept cloud moves diagonally up and right");
    const Rect smallClip{moving.frame.center().x - moving.frame.w / 4,
                         moving.frame.center().y - moving.frame.h / 4,
                         moving.frame.w / 2, moving.frame.h / 2};
    auto cropped = overlay.renderFrame(smallClip, 1.45);
    check(cropped && inside(cropped.frame, smallClip) && cropped.visibleParticles < moving.visibleParticles,
          "Dust image crops to host viewport");
    auto fading = overlay.renderFrame(clip, 2.3);
    check(!fading || fading.visibleParticles < early.visibleParticles, "Particle lives expire progressively");
    overlay.tick(2.45);
    check(!overlay.active() && !overlay.renderFrame(clip, 2.45), "Burst retires after source duration");

    overlay.spawnBurst({10, 10, 1000, 1000}, 3, 9);
    check(overlay.particleCount() == 78000, "Large element caps particles at source maximum");
    overlay.clearAll();
    overlay.spawnBurst(tile, 3, 1);
    overlay.spawnBurst({420, 420, 60, 50}, 3.40, 2);
    overlay.tick(4.45);
    check(overlay.burstCount() == 1 && overlay.particleCount() == 7300, "Overlapping bursts retire independently");
    lg::ElementContext ctx;
    lg::DrawList list;
    overlay.draw(ctx, list, clip, 4.50, 2);
    check(list.images.size() == 1 && list.images[0].image.width() > 0 &&
          list.images[0].style.layer == lg::ImageLayer::Main &&
          list.images[0].style.tint.x > 1.f && list.images[0].style.tint.w == 1.f &&
          approx(list.images[0].style.clipRect.z, clip.w), "Dust image draws above webpage on main layer, clipped before toolbar");
    overlay.clearAll();
    check(!overlay.active() && overlay.particleCount() == 0, "Explicit clear removes all bursts");
}
