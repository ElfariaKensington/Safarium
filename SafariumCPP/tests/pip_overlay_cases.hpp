#pragma once

#include "pip_overlay.hpp"
#include <cmath>
#include <limits>
#include <stdexcept>

inline void runPipOverlayTests() {
    using namespace safarium;
    using namespace lg;
    auto check = [](bool ok, const char* msg) {
        if (!ok) throw std::runtime_error(msg);
    };
    auto near = [](double a, double b, double eps = 0.01) {
        return std::abs(a - b) <= eps;
    };

    // 1. Apple macOS PiP time format (elapsed M:SS, remaining −M:SS including >60min)
    check(formatPipElapsedTime(0.0) == "0:00", "Elapsed 0:00");
    check(formatPipElapsedTime(2.4) == "0:02", "Elapsed 0:02");
    check(formatPipElapsedTime(65.0) == "1:05", "Elapsed 1:05");
    check(formatPipElapsedTime(-3.0) == "0:00", "Negative elapsed clamps to 0:00");
    check(formatPipElapsedTime(std::numeric_limits<double>::quiet_NaN()) == "0:00", "NaN elapsed");
    check(formatPipRemainingTime(2.0, 116 * 60 + 11) == "\xE2\x88\x92""116:09",
          "Remaining time uses Unicode minus and total minutes:seconds");
    check(formatPipRemainingTime(120.0, 100.0) == "\xE2\x88\x92""0:00", "Remaining clamps at zero");

    // 2. Concentric metrology layout at reference 514x289 size
    const Rect refBounds{0, 0, 514, 289};
    const auto l = PipHudLayout::compute(refBounds, false);
    check(near(l.cornerRadius, 26.f), "Window corner radius matches 26pt");
    check(near(l.pad, 8.f), "Outer inset pad matches 8pt");
    check(near(l.closeButton.w, 34.f) && near(l.closeButton.x, 8.f) && near(l.closeButton.y, 8.f),
          "Top-left Close circle is 34pt concentric");
    check(near(l.returnButton.w, 34.f) && near(l.returnButton.right(), 506.f) && near(l.returnButton.y, 8.f),
          "Top-right Return circle is 34pt concentric");
    check(near(l.play.w, 64.f) && near(l.play.center().x, 257.f) && near(l.play.center().y, 144.f, 1.f),
          "Center Play lens is 64pt centered");
    check(l.showSkipButtons && near(l.back10.w, 48.f) && near(l.forward10.w, 48.f),
          "Skip -10s / +10s circles are 48pt");
    check(near(l.play.x - l.back10.right(), 20.f) && near(l.forward10.x - l.play.right(), 20.f),
          "Transport row gap matches 20pt");
    check(l.showScrubber && l.showTimes && near(l.pill.h, 34.f) && near(l.pill.x, 8.f) &&
          near(l.pill.right(), 506.f) && near(l.pill.bottom(), 281.f),
          "Bottom scrubber capsule is 34pt tall and concentric with 8pt insets");
    check(near(l.scrubTrack.h, 8.f) && l.scrubTrack.w > 300.f,
          "Scrubber track is 8pt tall inside pill");

    // Live stream hides scrubber pill
    const auto liveL = PipHudLayout::compute(refBounds, true);
    check(!liveL.showScrubber, "Live stream hides scrubber pill");

    // 3. Glass Prism optical preset produces real refraction, dispersion, and rim highlight
    ElementContext ctx{};
    ctx.vpW = 514;
    ctx.vpH = 289;
    ctx.darkMode = false;
    ctx.windowActive = false; // Non-activating floating panel must retain full prism glass!
    const auto playPrism = PipGlassPrismConfig::preset(PipGlassPrismConfig::Surface::PlayLens);
    const auto cmd = playPrism.makeCmd(ctx, l.play, l.play.w * 0.5f, 1.0f, 0.5f, 0.0f, 1.0f);
    check(cmd.refractionAmount >= 20.f && cmd.refractionHeight >= 10.f && cmd.dispersion >= 1.5f &&
          cmd.blurMix > 0.02f && cmd.blurMix < 0.35f &&
          cmd.rimHighlightAmount >= 0.10f && cmd.rimHighlightAmount <= 0.25f &&
          cmd.hdrHoverShine > 0.02f && cmd.hdrPressShine > 0.04f && cmd.hdrRestingRimStrength == 0.f &&
          cmd.darkMode == 1u && cmd.transparency < 0.01f,
          "Glass Prism preset configures refraction, subtle rim, and default HDR shine even when panel is inactive");

    // Verify translation and rim tracking on a fixed-size PiP lens.
    {
        PipOverlay dragOv;
        dragOv.reducedMotion = false;
        dragOv.setBounds(refBounds);
        dragOv.revealControls(0.0);
        dragOv.tick(0.25f);
        auto mkEv = [](InputEvent::Type t, Vec2 p) {
            InputEvent e = InputEvent::signal(t);
            e.x = p.x; e.y = p.y;
            return e;
        };
        dragOv.input(mkEv(InputEvent::MouseDown, l.play.center()));
        dragOv.input(mkEv(InputEvent::MouseMove, {l.play.center().x + 28.f, l.play.center().y}));
        for (int i = 0; i < 8; ++i) dragOv.tick(0.016f);
        DrawList dl{};
        dragOv.draw(ctx, dl);
        bool sawMovement = false;
        for (const auto& g : dl.glassOverlay) {
            const auto& s = g.shapes[0];
            check(s.stretchX == 1 && s.stretchY == 1 && s.scale == 1, "PiP drag resized a control");
            if (near(s.hx, l.play.w * .5f) && g.pressAmount > 0 && s.cx > l.play.center().x)
                sawMovement = true;
        }
        check(sawMovement, "Pressed PiP button follows the pointer");
        dragOv.input(mkEv(InputEvent::MouseMove, {l.play.center().x + 100.f, l.play.center().y}));
        for (int i = 0; i < 8; ++i) dragOv.tick(0.016f);
        dl.clear();
        dragOv.draw(ctx, dl);
        bool shineOnRim = false;
        for (const auto& g : dl.glassOverlay) {
            const auto& s = g.shapes[0];
            if (near(s.hx, l.play.w * .5f) && s.stretchX == 1 && s.stretchY == 1 && g.pressAmount > 0)
                shineOnRim = near(g.pointerX, s.cx + s.hx * s.scale * s.stretchX) && near(g.pointerY, s.cy);
        }
        check(shineOnRim, "PiP play button shine reaches the circular rim on drag-out");
    }

    // 4. Interactive overlay controls, scrub, keyboard, auto-hide, and draw commands
    PipOverlay overlay;
    overlay.reducedMotion = true;
    overlay.setBounds(refBounds);
    PipPlaybackState st;
    st.currentTime = 2.0;
    st.duration = 116 * 60 + 11;
    st.paused = true;
    overlay.setPlaybackState(st);
    overlay.revealControls(2.0);
    check(overlay.controlsVisible(), "Reveal makes HUD visible");

    int closed = 0, returned = 0, toggled = 0, untucked = 0;
    double relDelta = 0.0, absTarget = -1.0;
    overlay.onClose = [&] { ++closed; };
    overlay.onReturnToTab = [&] { ++returned; };
    overlay.onTogglePlay = [&] { ++toggled; };
    overlay.onSeekRelative = [&](double d) { relDelta = d; };
    overlay.onSeekAbsolute = [&](double t) { absTarget = t; };
    overlay.onUntuck = [&] { ++untucked; };

    auto sendMouse = [&](InputEvent::Type type, Vec2 pt) {
        InputEvent e = InputEvent::signal(type);
        e.x = pt.x;
        e.y = pt.y;
        return overlay.input(e);
    };

    // Click play
    check(sendMouse(InputEvent::MouseDown, l.play.center()), "Play button captures mouse down");
    check(sendMouse(InputEvent::MouseUp, l.play.center()), "Play button consumes mouse up");
    check(toggled == 1 && !overlay.playbackState().paused, "Play click toggles playback");

    // Click -10 / +10
    sendMouse(InputEvent::MouseDown, l.back10.center());
    sendMouse(InputEvent::MouseUp, l.back10.center());
    check(near(relDelta, -10.0), "Back10 seeks -10s");
    sendMouse(InputEvent::MouseDown, l.forward10.center());
    sendMouse(InputEvent::MouseUp, l.forward10.center());
    check(near(relDelta, 10.0), "Forward10 seeks +10s");

    // Scrub to midpoint of track
    const Vec2 scrubMid{l.scrubTrack.x + l.scrubTrack.w * 0.5f, l.scrubTrack.center().y};
    check(sendMouse(InputEvent::MouseDown, scrubMid), "Scrub track captures mouse down");
    check(overlay.isScrubbing(), "Overlay enters scrubbing state");
    sendMouse(InputEvent::MouseUp, scrubMid);
    check(!overlay.isScrubbing() && near(absTarget, st.duration * 0.5, 2.0), "Scrub midpoint seeks to half duration");

    // Click on bare video corner outside controls must NOT be consumed (allows window drag!)
    check(!sendMouse(InputEvent::MouseDown, {80.f, 40.f}), "Bare video area passes through for window drag");

    // Close and return buttons
    sendMouse(InputEvent::MouseDown, l.returnButton.center());
    sendMouse(InputEvent::MouseUp, l.returnButton.center());
    check(returned == 1, "Return button fires onReturnToTab");
    sendMouse(InputEvent::MouseDown, l.closeButton.center());
    sendMouse(InputEvent::MouseUp, l.closeButton.center());
    check(closed == 1, "Close button fires onClose");

    // Draw list emits all 6 prism glass surfaces (close, return, back10, play, fwd10, scrubber pill)
    DrawList list;
    overlay.draw(ctx, list);
    check(list.glassOverlay.size() == 6, "Full PiP HUD emits 6 prism glass surfaces");
    for (const auto& g : list.glassOverlay) {
        check(g.dispersion > 1.0f && g.refractionAmount > 12.f, "Every PiP HUD surface carries active prism dispersion and refraction");
    }

    // Auto-hide fades out after delay when pointer is not hovering controls
    sendMouse(InputEvent::MouseMove, {80.f, 40.f});
    overlay.tick(3.0f);
    check(!overlay.controlsVisible(), "HUD auto-hides after inactivity");

    // 5. Edge tuck tab mode renders 1 prism handle + chevron and fires onUntuck on click
    overlay.setBounds({0, 0, 28, 124});
    overlay.setTuckSide(PipTuckSide::Right);
    DrawList tuckList;
    overlay.draw(ctx, tuckList);
    check(tuckList.glassOverlay.size() == 1 && tuckList.texts.size() == 1,
          "Tucked tab draws 1 prism glass handle and 1 chevron glyph");
    check(sendMouse(InputEvent::MouseDown, {14.f, 62.f}) && sendMouse(InputEvent::MouseUp, {14.f, 62.f}),
          "Tuck tab click consumed");
    check(untucked == 1, "Clicking tuck tab fires onUntuck");
}
