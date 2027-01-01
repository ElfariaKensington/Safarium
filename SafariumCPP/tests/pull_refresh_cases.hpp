#pragma once

#include "pull_refresh.hpp"
#include <cmath>
#include <stdexcept>
#include <string>

inline void runPullRefreshTests() {
    using safarium::PullRefreshController;
    using safarium::PullRefreshMetrics;
    using Kind = safarium::PullRefreshResult::Kind;
    using Display = safarium::PullRefreshDisplayState::Kind;
    using lg::InputEvent;
    using Phase = lg::ScrollPhase;
    auto check = [](bool condition, const char* message) {
        if (!condition) throw std::runtime_error(message);
    };
    auto near = [](float a, float b, float tolerance = .002f) { return std::abs(a - b) <= tolerance; };

    check(PullRefreshController::spokeCount == 8 && near(PullRefreshController::spinnerSize, 23.2f) &&
          near(PullRefreshController::centerOffsetBelowToolbar, 31.5f), "Measured spinner geometry");

    float offset = 0;
    for (int i = 0; i < 32; ++i) offset = PullRefreshController::applyPullDelta(offset, 2, 848).offset;
    check(near(offset, 64), "One-to-one pull through hold offset");
    float coarse = PullRefreshController::applyPullDelta(offset, 200, 848).offset;
    for (int i = 0; i < 100; ++i) offset = PullRefreshController::applyPullDelta(offset, 2, 848).offset;
    check(near(offset, coarse) && near(offset, float(64 + .14 * 200 * 848 / (848 + .14 * 200))),
          "Hyperbolic tension is independent of event grouping");
    auto reverse = PullRefreshController::applyPullDelta(80, -10, 848);
    check(near(reverse.offset, 70) && reverse.residualDownScrollDY == 0, "Reverse pull is undamped");
    auto cross = PullRefreshController::applyPullDelta(10, -25, 848);
    check(cross.offset == 0 && cross.residualDownScrollDY == -15, "Reverse pull carries residual");
    check(near(PullRefreshController::popScale(0), 1) &&
          near(PullRefreshController::popScale(.068), 1.22f) &&
          near(PullRefreshController::popScale(.20), 1) &&
          near(PullRefreshController::spinAngleRadians(0), 0, .001f) &&
          PullRefreshController::spinAngleRadians(0.92) > 1.75f &&
          PullRefreshController::spinAngleRadians(0.92) < 2.05f &&
          near(PullRefreshController::spinAngleRadians(2.0), 2.94f, .05f) &&
          near(PullRefreshController::spinAngleRadians(10.0), float(PullRefreshController::spinTargetRadians), .001f),
          "Pop animation and critically-damped 180-degree spring spinner twist");

    PullRefreshController pull;
    int reloads = 0;
    bool acceptReload = true;
    pull.onTriggerRefresh = [&] { ++reloads; return acceptReload; };
    PullRefreshMetrics top{true, 0, false, true, 848};
    auto send = [&](float dy, Phase phase, double time, const PullRefreshMetrics& metrics, float dx = 0,
                    bool precise = true) {
        auto event = InputEvent::signal(InputEvent::Scroll);
        event.dy = dy;
        event.dx = dx;
        event.phase = phase;
        event.precise = precise;
        return pull.input(event, metrics, time);
    };
    auto reset = [&] { pull.resetImmediately(); reloads = 0; };

    check(send(30, Phase::Began, 0, top, 0, false).kind == Kind::passThrough && !pull.isActive(),
          "Discrete wheel does not pull");
    check(send(-30, Phase::Began, .1, top).kind == Kind::passThrough, "Scroll down into page passes through");
    auto inner = top;
    inner.canInnerScrollUp = true;
    check(send(30, Phase::Began, .2, inner).kind == Kind::passThrough, "Inner scroller retains upward gesture");
    reset();
    auto drawsSpinner = [&] {
        lg::DrawList frame;
        lg::ElementContext context{};
        context.vpW = 810;
        context.vpH = 540;
        pull.draw(context, frame, {0, 44, 810, 496}, lg::Vec4::hex(0xffffff));
        return frame.images.size() == 1;
    };
    // A smoothed wheel can emit a new Began while the previous impact
    // is still recoiling. Only fresh input at the top can arm a refresh.
    auto smoothTop = top;
    smoothTop.smoothedWheel = true;
    auto belowTop = smoothTop;
    belowTop.atTop = false;
    belowTop.scrollY = 40;
    send(10, Phase::Began, 1, belowTop);
    send(480, Phase::Changed, 1.02, smoothTop);
    send(0, Phase::Ended, 1.04, smoothTop);
    pull.step(1.05);
    check(pull.overscrollOffset() > 104 && !drawsSpinner() && !reloads,
          "Wheel overshoot remains hidden");
    send(36, Phase::Began, 1.06, smoothTop);
    check(near(pull.overscrollOffset(), 36) && drawsSpinner() && !reloads,
          "A fresh smoothed wheel pull starts without inheriting the previous impact");
    send(0, Phase::Ended, 1.09, smoothTop);
    send(100, Phase::MomentumBegan, 1.10, smoothTop);
    pull.step(1.16);
    check(pull.displayState().progress > .35f && !reloads,
          "Smoothed wheel reveals the spinner during recoil without momentum reloading");
    send(12, Phase::Began, 1.17, smoothTop);
    check(pull.overscrollOffset() <= 48 && pull.displayState().kind == Display::pulling && !reloads,
          "Repeated wheel pulls rearm without counting inertial travel");
    send(400, Phase::Changed, 1.20, smoothTop);
    send(0, Phase::Ended, 1.21, smoothTop);
    check(reloads == 1, "Deliberate smoothed wheel pull refreshes once");
    reset();
    send(5, Phase::Began, 2, smoothTop);
    send(0, Phase::Ended, 2.02, smoothTop);
    send(100, Phase::MomentumBegan, 2.03, smoothTop);
    pull.step(2.09);
    check(drawsSpinner() && !reloads, "A notch delivered mostly as momentum still reveals the spinner");
    reset();
    // Arrival and inertia alone cannot refresh. A subsequent physical
    // notch at the root edge is a deliberate pull, even in the same burst.
    for (bool precise : {false, true}) {
        const float tick = precise ? 96.f : 12.f;
        auto wheel = [&](float dy, double time, const PullRefreshMetrics& metrics) {
            return send(dy, Phase::Unspecified, time, metrics, 0, precise);
        };
        auto below = top;
        below.atTop = false;
        below.scrollY = 30;
        wheel(tick, 1, below);
        pull.notifyScrollY(0);
        pull.step(1.02);
        check(!pull.isActive() && !reloads, "Arrival at the top cannot refresh");
        if (precise) {
            for (int i = 1; i <= 6; ++i)
                check(wheel(tick, 1 + i * .03, top).kind == Kind::passThrough && !pull.isActive(),
                      "Smooth wheel inertia cannot turn into a pull");
        } else {
            check(wheel(1, 1.03, top).kind == Kind::consume && pull.isWheelPull() &&
                  pull.overscrollOffset() == 0, "A detent starts the pull without a position jump");
            for (int frame = 1; frame <= 3; ++frame) {
                const float previous = pull.overscrollOffset();
                pull.step(1.03 + frame * .01);
                const float gap = pull.overscrollOffset();
                check(gap > previous && gap - previous < 16 &&
                      near(gap, pull.displayState().progress * PullRefreshController::triggerOffsetY),
                      "The spinner and gap must advance together between detents");
            }
            check(drawsSpinner(), "First physical detent past the top must show the spinner");
            const float before = pull.overscrollOffset();
            wheel(1, 1.06, top);
            check(near(before, pull.overscrollOffset()), "Retargeting a pull must preserve its position");
            pull.step(1.07);
            check(pull.overscrollOffset() > before + 5, "Repeated detents must carry forward velocity");
            wheel(1, 1.09, top);
            check(!reloads, "Wheel must wait for release");
            pull.step(1.25);
            check(reloads == 1, "Normalized mouse detents must refresh once");
            reset();
        }
        check(wheel(tick, 1.4, top).kind == Kind::consume, "Fresh wheel pull must consume the tick");
        pull.step(1.43);
        check(pull.overscrollOffset() > 20 &&
              pull.displayState().kind == Display::pulling && !reloads,
              "Fresh mouse wheel at the top must reveal the pull spinner");
        check(drawsSpinner(), "Mouse pull draws a spinner before release");
        for (int i = 1; i <= 5; ++i) wheel(tick, 1.4 + i * .03, top);
        pull.step(1.75);
        check(reloads == 1 && pull.displayState().kind == Display::spinning && !pull.isOwningGesture(),
              "Wheel release triggers one refresh without a touch end event");
        wheel(tick, 1.8, top);
        pull.step(2);
        check(reloads == 1, "Wheel during a reload cannot retrigger");
        reset();
        // An explicit reload or a new document can arrive before the
        // wheel's idle deadline. Its pending pull belongs to the old page.
        for (int i = 0; i < 4; ++i) wheel(tick, 2.01 + i * .02, top);
        pull.step(2.10);
        const float interrupted = pull.overscrollOffset();
        pull.notifyPageLoadingStateChanged(true, 2.10);
        check(interrupted > 0 && near(pull.overscrollOffset(), interrupted) && !pull.isOwningGesture(),
              "An unrelated load must release the wheel without snapping the visible page");
        pull.notifyPageLoadingStateChanged(false, 2.11);
        pull.step(2.15);
        check(pull.overscrollOffset() > 0 && pull.overscrollOffset() < interrupted,
              "An interrupted wheel must return from its current height");
        pull.step(3.1);
        check(!reloads && !pull.isActive(), "Pending wheel reloaded the new document");
        reset();
        wheel(tick, 3, top);
        pull.step(3.2);
        check(!reloads && !pull.isOwningGesture(), "A short wheel pull releases without refreshing");
        pull.step(4);
        check(!pull.isActive(), "Wheel pull recoil settled");
        wheel(tick, 5, inner);
        wheel(tick, 5.04, top);
        check(!pull.isActive(), "A wheel exiting a nested scroller stays with the document");
        wheel(tick, 6, top);
        auto reverse = wheel(-tick, 6.02, top);
        check(!pull.isOwningGesture() && !reloads && reverse.kind == Kind::forwardResidual &&
              reverse.deltaY < 0 && reverse.deltaY > -tick, "Wheel reversal returns remaining travel in wheel units");
        if (!precise) {
            const float released = pull.overscrollOffset();
            pull.step(6.06);
            check(pull.overscrollOffset() > 0 && pull.overscrollOffset() < released,
                  "Handing off a reversed wheel must ease the remaining gap closed");
        }
        pull.step(6.9);
        check(!pull.isActive() && !reloads, "A reversed pull fully settles without a reload");
        reset();
        for (int i = 0; i < 5; ++i) wheel(tick, 7 + i * .03, top);
        pull.notifyScrollY(50);
        pull.step(7.3);
        check(!reloads && !pull.isOwningGesture(), "Leaving the top before wheel release cancels refresh");
        reset();
        wheel(tick, 8, top);
        send(30, Phase::Began, 8.02, top);
        check(near(pull.overscrollOffset(), 30), "Trackpad starts independently of a pending wheel pull");
        send(500, Phase::Changed, 8.04, top);
        check(reloads == 1, "Trackpad still triggers immediately at the threshold");
        reset();
    }
    auto sampleWheel = [&](int hz) {
        reset();
        send(1, Phase::Unspecified, 9, top, 0, false);
        for (int i = 1; i <= hz / 10; ++i) pull.step(9 + double(i) / hz);
        return pull.overscrollOffset();
    };
    const float at60 = sampleWheel(60);
    check(near(at60, sampleWheel(120)), "Wheel smoothing must be independent of frame cadence");
    pull.cancelInteraction(9.11);
    pull.step(9.25);
    check(!pull.isActive() && !reloads, "Cancelled wheel animation cannot resume");
    auto reduced = top;
    reduced.reducedMotion = true;
    send(1, Phase::Unspecified, 10, reduced, 0, false);
    check(near(pull.overscrollOffset(), PullRefreshController::applyPullDelta(0, 128, 848).offset),
          "Reduced motion keeps direct wheel feedback");
    reset();
    send(22, Phase::Began, .21, top);
    auto handoff = send(18, Phase::Changed, .22, inner);
    check(handoff.kind == Kind::forwardResidual && near(handoff.deltaY, 18) && !pull.isActive(),
          "A late hit test must release the pull and forward the current delta");
    check(send(500, Phase::Changed, .23, top).kind == Kind::passThrough && !reloads,
          "Reaching the inner edge during the same drag must not arm refresh");
    reset();
    check(send(20, Phase::Began, .3, top, 60).kind == Kind::passThrough, "Horizontal swipe not hijacked at top");
    reset();

    check(send(0, Phase::MayBegin, 0, top).kind == Kind::passThrough &&
          send(32, Phase::Began, .01, top).kind == Kind::cancelChromiumGesture &&
          pull.isOwningGesture() && near(pull.overscrollOffset(), 32), "Owned pull cancels earlier Chromium start");
    lg::DrawList frame;
    lg::ElementContext ctx;
    auto checkBounce = [&] {
        for (bool fillGap : {false, true}) {
            frame.clear();
            pull.draw(ctx, frame, {52, 80, 800, 600}, lg::Vec4::hex(0xFFFFFF), fillGap);
            check(pull.displayState().kind == Display::hidden && frame.images.empty() &&
                  frame.backdropRects.size() == size_t(fillGap && pull.overscrollOffset() > .05f),
                  "Overscroll must expose the gap without drawing a refresh spinner");
        }
    };
    auto checkPull = [&](float progress) {
        const auto& state = pull.displayState();
        check(state.kind == Display::pulling && near(state.progress, progress) &&
              near(state.opacity, progress) && state.rotationRadians == 0 && !reloads,
              "Direct pull reveals a stationary spinner before refresh");
        frame.clear();
        pull.draw(ctx, frame, {52, 80, 800, 600}, lg::Vec4::hex(0xFFFFFF), false);
        check(frame.images.size() == 1 && near(frame.images[0].frame.center().y, 111.5f),
              "Pull preview stays aligned with the refresh spinner");
        const auto& image = frame.images.front().image;
        const auto pixels = image.pixels();
        const int w = image.width();
        for (int i = 0; i < PullRefreshController::spokeCount; ++i) {
            const float angle = i * .7853981634f;
            const int x = int(w * (.5f + std::sin(angle) / 3));
            const int y = int(w * (.5f - std::cos(angle) / 3));
            const float alpha = pixels[(y * w + x) * 4 + 3] / 255.f;
            const float expected = .55f * progress * std::max(0.f, 1.f - i * (1.f - progress));
            check(near(alpha, expected), "Pull spokes brighten clockwise with drag distance");
        }
    };
    checkPull(32.f / 104);
    const auto previousSpinner = frame.images.front().image;
    const auto previousRevision = previousSpinner.revision();
    send(20, Phase::Changed, .02, top);
    checkPull(.5f);
    check(previousSpinner.revision() == previousRevision,
          "A later spinner update must not change an already submitted frame");
    frame.clear();
    pull.draw(ctx, frame, {52, 80, 800, 12}, lg::Vec4::hex(0xffffff));
    check(frame.images.empty() && frame.backdropRects.size() == 1 && near(frame.backdropRects[0].h, 12),
          "A closing page clips the spinner and its backing to the visible gap");
    send(12, Phase::Changed, .03, top);
    checkPull(64.f / 104);
    send(-32, Phase::Changed, .04, top);
    checkPull(32.f / 104);
    send(0, Phase::Ended, .10, top);
    pull.step(.15);
    check(pull.overscrollOffset() > 24 && pull.overscrollOffset() < 32 && reloads == 0,
          "Subthreshold release eases into recoil over the first 50 ms");
    checkPull(pull.overscrollOffset() / 104);
    check(send(0, Phase::MayBegin, .16, top).kind == Kind::consume, "Touch catches live recoil");
    const float caught = pull.overscrollOffset();
    checkPull(caught / 104);
    send(0, Phase::Began, .162, top);
    checkPull(caught / 104);
    send(-5, Phase::Changed, .165, top);
    checkPull((caught - 5) / 104);
    auto residual = send(-caught + 5 - 20, Phase::Changed, .17, top);
    check(residual.kind == Kind::forwardResidual && near(residual.deltaY, -20) && residual.synthesizeBegan &&
          !pull.isOwningGesture() && pull.overscrollOffset() == 0, "Crossing zero returns unconsumed delta");
    reset();

    // Catching a visible preview must neither erase it nor arm a new pull.
    send(60, Phase::Began, .01, top);
    send(0, Phase::Ended, .03, top);
    pull.step(.06);
    const auto preview = pull.displayState().progress;
    send(500, Phase::Began, .07, top);
    check(pull.overscrollOffset() > PullRefreshController::triggerOffsetY, "Catch stretches beyond the threshold");
    checkPull(preview);
    send(0, Phase::Ended, .08, top);
    pull.step(.09);
    checkPull(preview);
    pull.step(1.1);
    check(!pull.isActive() && !reloads, "Caught preview settles without triggering refresh");
    reset();

    send(64, Phase::Began, 0, top);
    pull.notifyPageLoadingStateChanged(true, .01);
    send(420, Phase::Changed, .02, top);
    send(0, Phase::Ended, .03, top);
    pull.step(1);
    check(!reloads && !pull.isActive(), "A held pull refreshed a replacement page");
    send(64, Phase::Began, 1.1, top);
    send(420, Phase::Changed, 1.2, top);
    check(reloads == 1, "A separate pull after navigation must still refresh");
    reset();
    send(64, Phase::Began, 0, top);
    send(280, Phase::Changed, .20, top);
    check(pull.overscrollOffset() > 100 && pull.overscrollOffset() < 104 && reloads == 0, "Below trigger does not reload");
    checkPull(pull.overscrollOffset() / 104);
    send(40, Phase::Changed, .45, top);
    check(pull.overscrollOffset() >= 104 && reloads == 1 && pull.displayState().kind == Display::spinning,
          "Threshold triggers immediately while fingers remain down");
    pull.step(.49);
    frame.clear();
    pull.draw(ctx, frame, {52, 80, 800, 600}, lg::Vec4::hex(0xFFFFFF));
    check(frame.images.size() == 1 && frame.images[0].style.layer == lg::ImageLayer::Backdrop &&
          near(frame.images[0].frame.center().y, 111.5f), "Accepted refresh draws one centered spinner");
    frame.clear();
    send(400, Phase::Changed, .50, top);
    check(pull.overscrollOffset() > 140 && reloads == 1, "Further pull cannot trigger twice");
    pull.notifyPageLoadingStateChanged(true, .50);
    pull.notifyPageLoadingStateChanged(false, .60);
    check(std::string(pull.phaseNameForTesting()) == "dismissing", "Fast load dismisses when loading finishes");
    const float heldPeak = pull.overscrollOffset();
    pull.step(.61);
    check(pull.displayState().kind == Display::spinning && pull.displayState().opacity == 1 &&
          pull.overscrollOffset() > .95f * heldPeak && pull.overscrollOffset() < heldPeak,
          "Fast reload keeps the spinner visible as the page starts to return");
    send(20, Phase::Changed, 1.5, top);
    pull.step(1.5);
    check(pull.overscrollOffset() == 0 && reloads == 1, "Held fingers cannot repull after completed refresh");
    reset();

    send(64, Phase::Began, 0, top);
    send(320, Phase::Changed, .40, top);
    send(600, Phase::Changed, .50, top);
    // A reload can start asynchronously, well after the old fallback.
    send(0, Phase::Ended, .60, top);
    float previous = pull.overscrollOffset();
    float earlyAngle = pull.displayState().rotationRadians;
    for (int i = 1; i <= 40; ++i) {
        pull.step(.60 + i * .016);
        check(pull.overscrollOffset() <= previous + .001f && pull.overscrollOffset() >= 64,
              "Refresh hold recoils monotonically toward 64");
        previous = pull.overscrollOffset();
    }
    check(pull.displayState().rotationRadians > earlyAngle + .5f,
          "Spinner rotates smoothly during refresh hold");
    check(near(pull.overscrollOffset(), 64, .25f), "Refresh holds at 64 points");
    pull.step(3.25);
    check(std::string(pull.phaseNameForTesting()) == "refreshing" &&
          near(pull.overscrollOffset(), 64, .25f) && pull.displayState().kind == Display::spinning,
          "Waiting for delayed load keeps spinner and gap");
    const float midElapsed = pull.displayState().spinElapsed;
    pull.notifyPageLoadingStateChanged(true, 3.30);
    pull.step(8.125);
    check(std::string(pull.phaseNameForTesting()) == "refreshing" &&
          near(pull.overscrollOffset(), 64, .25f) &&
          pull.displayState().spinElapsed > midElapsed + 4.f,
          "Slow reload holds refreshing gap with continuous spinner pulse");
    frame.clear();
    pull.draw(ctx, frame, {52, 80, 800, 600}, lg::Vec4::hex(0xFFFFFF));
    check(frame.images.size() == 1 && frame.backdropRects.size() == 1 &&
          near(frame.images[0].style.clipRect.w, 64, .25f), "Refresh still draws its full gap after a long load");
    send(0, Phase::MayBegin, 8.4, top);
    check(send(0, Phase::Changed, 8.5, top).kind == Kind::consume &&
          near(pull.overscrollOffset(), 64), "Resting fingers do not cancel the spinner");
    send(0, Phase::Cancelled, 8.6, top);
    pull.cancelInteraction(8.7);
    pull.step(9.0);
    check(std::string(pull.phaseNameForTesting()) == "refreshing" &&
          near(pull.overscrollOffset(), 64), "Gesture cancellation does not stop loading");
    pull.notifyPageLoadingStateChanged(false, 9.1);
    pull.step(9.11);
    check(pull.displayState().kind == Display::spinning && pull.overscrollOffset() > 60 &&
          pull.overscrollOffset() < 64, "Completed slow refresh starts returning gently");
    pull.step(9.21);
    const auto fading = pull.displayState();
    check(fading.kind == Display::spinning && fading.opacity > .4f && fading.opacity < .6f &&
          fading.shiftUp > 0 && fading.rotationRadians >= earlyAngle,
          "Spinner fades and follows the closing gap instead of vanishing");
    frame.clear();
    pull.draw(ctx, frame, {52, 80, 800, 600}, lg::Vec4::hex(0xFFFFFF));
    check(frame.images.size() == 1 &&
          near(frame.images[0].frame.center().y, 80 + pull.overscrollOffset() * .5f, .5f),
          "Fading spinner stays centered in the remaining reveal");
    pull.step(9.29);
    frame.clear();
    pull.draw(ctx, frame, {52, 80, 800, 600}, lg::Vec4::hex(0xFFFFFF));
    check(frame.images.size() == 1 && frame.images[0].frame.y >= 79.999f &&
          frame.images[0].frame.bottom() <= 80 + pull.overscrollOffset() &&
          pull.displayState().opacity < fading.opacity, "Closing gap does not clip the fading spokes");
    pull.step(10.0);
    check(!pull.isActive() && pull.overscrollOffset() == 0 && pull.displayState().kind == Display::hidden &&
          reloads == 1, "Completed refresh returns to idle");
    reset();

    for (bool precise : {true, false}) {
        send(64, Phase::Began, 0, top);
        send(320, Phase::Changed, .1, top);
        send(0, Phase::Ended, .2, top);
        pull.notifyPageLoadingStateChanged(true, .3);
        pull.step(.8);
        if (precise) send(0, Phase::MayBegin, .9, top);
        check(send(-2, precise ? Phase::Began : Phase::Unspecified, 1, top, 0, precise).kind == Kind::passThrough &&
              !pull.isOwningGesture(), "The first scroll reaches the page during a slow reload");
        if (precise) {
            check(send(-8, Phase::Changed, 1.01, top).kind == Kind::passThrough, "Continuous scroll during dismissal");
            send(0, Phase::Ended, 1.02, top);
            check(send(-6, Phase::MomentumBegan, 1.03, top).kind == Kind::passThrough, "Scroll momentum reaches the page");
        }
        check(near(pull.overscrollOffset(), 64, .25f), "Scroll handoff keeps the current gap");
        auto petals = [&](double time) {
            pull.step(time);
            frame.clear();
            pull.draw(ctx, frame, {52, 80, 800, 600}, lg::Vec4::hex(0xFFFFFF));
            check(frame.images.size() == 1 && frame.backdropRects.size() == 1 &&
                  pull.displayState().kind == Display::spinning && pull.isScrollingDuringRefresh(),
                  "Spinner stays visible as the gap recedes");
            const auto& call = frame.images.front();
            check(near(call.frame.center().y, 80 + pull.overscrollOffset() * .5f, .51f),
                  "Receding petals stay centered");
            const auto pixels = call.image.pixels();
            const int w = call.image.width();
            int visible = 0;
            for (int i = 0; i < PullRefreshController::spokeCount; ++i) {
                const float angle = pull.displayState().rotationRadians + i * .7853981634f;
                const int x = int(w * (.5f + std::sin(angle) / 3));
                const int y = int(w * (.5f - std::cos(angle) / 3));
                if (pixels[(y * w + x) * 4 + 3]) ++visible;
            }
            return visible;
        };
        const int full = petals(1.04), middle = petals(1.15), last = petals(1.25);
        check(full == 8 && middle < full && last > 0 && last < middle,
              "Spinning petals recede one by one as the gap closes");
        pull.step(2);
        check(!pull.isActive() && !pull.isScrollingDuringRefresh() && pull.overscrollOffset() == 0 &&
              pull.displayState().kind == Display::hidden && reloads == 1,
              "Scrolling closes the gap without waiting for the network");
        pull.notifyPageLoadingStateChanged(false, 2.1);
        pull.step(3);
        check(!pull.isActive(), "Late load completion cannot reopen the gap");
        reset();
    }

    acceptReload = false;
    send(64, Phase::Began, 0, top);
    send(600, Phase::Changed, .4, top);
    check(std::string(pull.phaseNameForTesting()) == "dismissing", "Rejected reload does not hold the spinner");
    pull.step(.41);
    checkBounce();
    pull.step(1.2);
    check(!pull.isActive(), "Rejected reload restores normal scroll");
    acceptReload = true;
    reset();

    PullRefreshMetrics scrolled{false, 50, false, true, 800};
    {
        auto nativePage = scrolled, nativeTop = top;
        nativePage.nativeElasticity = nativeTop.nativeElasticity = true;
        send(20, Phase::Began, 0, nativePage);
        check(send(80, Phase::Changed, .01, nativeTop).kind == Kind::passThrough &&
              send(0, Phase::Ended, .02, nativeTop).kind == Kind::passThrough &&
              send(60, Phase::MomentumBegan, .03, nativeTop).kind == Kind::passThrough &&
              send(40, Phase::MomentumChanged, .04, nativeTop).kind == Kind::passThrough &&
              send(0, Phase::MomentumEnded, .05, nativeTop).kind == Kind::passThrough &&
              !pull.isActive() && !drawsSpinner(), "Native rebound keeps one owner through momentum");
        send(0, Phase::MayBegin, .06, nativeTop);
        send(32, Phase::Began, .07, nativeTop);
        check(pull.isOwningGesture() && drawsSpinner(), "A fresh pull at the native top still previews refresh");
        send(0, Phase::Cancelled, .08, nativeTop);
        pull.step(1);
        check(!pull.isActive() && !reloads, "Cancelling the next pull restores the native edge");
        reset();
    }
    check(send(30, Phase::Began, 0, scrolled).kind == Kind::passThrough, "Mid-page pull begins in engine");
    scrolled.scrollY = 20;
    check(send(50, Phase::Changed, .02, scrolled).kind == Kind::passThrough,
          "Renderer must reach actual top before handoff");
    check(send(30, Phase::Changed, .03, top).kind == Kind::cancelChromiumGestureAtTop &&
          near(pull.overscrollOffset(), 30), "Mid-scroll drag hands off at the top edge");
    checkBounce();
    send(500, Phase::Changed, .05, top);
    check(pull.overscrollOffset() > 104 && reloads == 0, "Mid-scroll gesture never reloads");
    checkBounce();
    send(0, Phase::Ended, .06, top);
    pull.step(.07);
    checkBounce();
    send(0, Phase::MayBegin, .071, top);
    send(1, Phase::Began, .072, top);
    checkBounce();
    check(reloads == 0, "Catching a large bounce must not turn it into a reload");
    send(0, Phase::Cancelled, .08, top);
    for (int i = 1; i <= 120; ++i) {
        pull.step(.08 + i / 120.);
        checkBounce();
    }
    check(!pull.isActive(), "Caught bounce returns to idle");
    reset();

    // An inferred wheel tail that reaches the top is an edge impact, not a
    // fresh pull. Keep the refresh controller out of the elastic spring.
    {
        auto inferred = InputEvent::signal(InputEvent::Scroll);
        inferred.precise = inferred.inferredWheelPhase = true;
        inferred.phase = Phase::Began;
        auto midPage = top;
        midPage.atTop = false;
        midPage.scrollY = 20;
        check(pull.input(inferred, midPage, 0).kind == Kind::passThrough, "Wheel begins inside the document");
        inferred.phase = Phase::Changed;
        inferred.dy = 25;
        check(pull.input(inferred, midPage, .01).kind == Kind::passThrough, "Wheel moves toward the top");
        check(pull.input(inferred, top, .02).kind == Kind::passThrough && !pull.isActive(),
              "Wheel tail reaching the top bypasses pull-to-refresh");
        reset();
    }

    // Phase-less Windows wheel input starts with the same resistance at
    // both edges and stays under direct control through a slow reversal.
    {
        auto inferred = InputEvent::signal(InputEvent::Scroll);
        inferred.precise = inferred.inferredWheelPhase = true;
        inferred.phase = Phase::Began;
        pull.input(inferred, top, 1.0);
        inferred.phase = Phase::Changed;
        inferred.dy = 10;
        for (int i = 1; i <= 10; ++i) pull.input(inferred, top, 1.0 + i*.015);
        check(pull.overscrollOffset() > 40 && pull.overscrollOffset() < 48,
              "Short inferred top pull has ordinary elastic resistance");
        inferred.dy = 1;
        for (int i = 1; i <= 120; ++i) {
            const float previous = pull.overscrollOffset();
            const double now = 1.15 + i*.012;
            pull.input(inferred, top, now);
            pull.step(now);
            check(pull.isOwningGesture() && pull.overscrollOffset() > previous && reloads == 0,
                  "A long slow top pull follows every delta");
        }
        inferred.dy = 1200;
        pull.input(inferred, top, 2.6);
        checkPull(1.f);
        check(pull.overscrollOffset() >= 104 && !reloads, "Crossing the threshold keeps the pull attached");
        inferred.dy = -35;
        pull.input(inferred, top, 2.62);
        checkPull(pull.overscrollOffset() / 104);
        inferred.phase = Phase::Ended; inferred.dy = 0;
        pull.input(inferred, top, 2.68);
        pull.step(3.55);
        check(!pull.isActive() && !reloads, "Reversing below the threshold cancels the pending refresh");
        reset();
        inferred.phase = Phase::Began;
        pull.input(inferred, top, 3.0);
        inferred.phase = Phase::Changed; inferred.dy = 1200;
        pull.input(inferred, top, 3.01);
        inferred.phase = Phase::Ended; inferred.dy = 0;
        pull.input(inferred, top, 3.02);
        check(reloads == 1 && pull.overscrollOffset() < 124,
              "A deliberate strong inferred pull still triggers refresh within its progressive range");
        const float triggerOffset = pull.overscrollOffset();
        for (int i = 1; i <= 30; ++i) {
            const double now = 3.01 + i*.012;
            pull.step(now);
        }
        check(reloads == 1 && pull.overscrollOffset() < triggerOffset,
              "Triggered refresh recoils toward its hold position after release");
        reset();
        inferred.phase = Phase::Began; inferred.dy = 40;
        pull.input(inferred, top, 4.0);
        inferred.phase = Phase::Ended; inferred.dy = 0;
        pull.input(inferred, top, 4.02);
        pull.step(4.05);
        const float liveOffset = pull.overscrollOffset();
        inferred.phase = Phase::Began;
        pull.input(inferred, top, 4.06);
        inferred.phase = Phase::Changed; inferred.dy = 10;
        pull.input(inferred, top, 4.07);
        check(pull.overscrollOffset() > liveOffset && pull.overscrollOffset() < liveOffset + 8,
              "An inferred pull grabbing a live spring maintains the same resistance");
        reset();
        inferred.phase = Phase::Began; inferred.dy = 0;
        pull.input(inferred, top, 5.0);
        inferred.phase = Phase::Changed;
        for (int i = 1; i <= 14; ++i) {
            inferred.dy = i % 2 ? 4 : 11;
            pull.input(inferred, top, 5.0 + i * .025);
        }
        const float extendedPull = pull.overscrollOffset();
        pull.step(5.37);
        check(std::abs(pull.overscrollOffset() - extendedPull) < .001f, "Variable top pull stays attached past 160 ms");
        for (int i = 1; i <= 4; ++i) {
            inferred.dy = 5 - i;
            pull.input(inferred, top, 5.35 + i * .025);
        }
        pull.step(5.48);
        const float returning = pull.overscrollOffset();
        check(pull.isOwningGesture() && returning > extendedPull, "Slowing down keeps top contact");
        inferred.dy = 1;
        pull.input(inferred, top, 5.49);
        check(pull.overscrollOffset() > returning, "A small top delta continues the pull");
        reset();
    }

    send(20, Phase::Began, 0, top);
    send(0, Phase::Ended, .05, top);
    check(send(40, Phase::MomentumBegan, .055, top).kind == Kind::consume, "Direct pull momentum consumed");
    pull.step(.085);
    check(pull.displayState().progress < 20.f / 104 && !reloads,
          "Outward momentum cannot advance a released pull preview");
    check(pull.overscrollOffset() > PullRefreshController::recoilOffset(20, 0, 0, .035),
          "Outward momentum increases recoil distance");
    pull.step(.88); // At .8 the maximum-velocity recoil still exceeds the .20 point tolerance.
    check(pull.overscrollOffset() == 0 && reloads == 0, "Momentum settles without triggering");
    check(send(20, Phase::MomentumChanged, .9, top).kind == Kind::consume &&
          !pull.isActive(), "Long momentum tail cannot launch a second hop");
    send(0, Phase::MayBegin, .91, top);
    check(send(18, Phase::MomentumChanged, .92, top).kind == Kind::consume && !pull.isActive(),
          "Resting fingers do not re-arm stale momentum");
    send(0, Phase::MomentumEnded, .93, top);
    reset();

    scrolled.scrollY = 50;
    check(send(25, Phase::MomentumBegan, 0, scrolled).kind == Kind::passThrough,
          "Mid-scroll momentum remains with page before actual top");
    check(send(40, Phase::MomentumChanged, .01, top).kind == Kind::endChromiumMomentumAtTop &&
          pull.overscrollOffset() > 0, "Mid-scroll momentum crossing actual top starts one native bounce");
    checkBounce();
    for (int i = 1; i < 110; ++i) {
        pull.step(.01 + i / 120.);
        checkBounce();
    }
    pull.step(1.0);
    check(pull.overscrollOffset() == 0 && reloads == 0, "Mid-scroll bounce cannot refresh");
    reset();

    // Disabling pull-to-refresh (reloadable=false) passes both trackpad and
    // discrete wheel pulls straight through without arming or reloading.
    auto disabled = top;
    disabled.reloadable = false;
    check(send(180, Phase::Began, 0, disabled).kind == Kind::passThrough,
          "Disabled pull-to-refresh passes trackpad begin through");
    check(send(180, Phase::Changed, .02, disabled).kind == Kind::passThrough &&
          !pull.isActive() && pull.overscrollOffset() == 0 && reloads == 0,
          "Disabled pull-to-refresh does not arm or offset on trackpad drag");
    check(send(0, Phase::Ended, .04, disabled).kind == Kind::passThrough && reloads == 0,
          "Disabled pull-to-refresh does not reload on trackpad release");
    lg::InputEvent wheel{};
    wheel.type = lg::InputEvent::Scroll;
    wheel.phase = Phase::Unspecified;
    wheel.precise = false;
    wheel.dy = 3;
    check(pull.input(wheel, disabled, .20).kind == Kind::passThrough &&
          !pull.isActive() && reloads == 0,
          "Disabled pull-to-refresh passes discrete mouse wheel through");
    reset();
}
