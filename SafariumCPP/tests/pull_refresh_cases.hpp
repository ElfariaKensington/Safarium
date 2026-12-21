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
    check(near(PullRefreshController::spokeEffectiveAlpha(0, .5f), .5f) &&
          near(PullRefreshController::spokeEffectiveAlpha(1, .5f), .25f) &&
          near(PullRefreshController::spokeEffectiveAlpha(2, .5f), 0) &&
          near(PullRefreshController::spokeEffectiveAlpha(7, 1.f), 1), "Source spoke opacity law");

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
          near(PullRefreshController::spinAngleRadians(1.0) * 180 / 3.14159265f, 117.07f, .5f) &&
          near(PullRefreshController::spinAngleRadians(2.55) * 180 / 3.14159265f, 175.84f, .5f),
          "Pop animation and Safari critically damped spinner rotation");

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
    check(send(20, Phase::Began, .3, top, 60).kind == Kind::passThrough, "Horizontal swipe not hijacked at top");
    reset();

    check(send(0, Phase::MayBegin, 0, top).kind == Kind::passThrough &&
          send(32, Phase::Began, .01, top).kind == Kind::cancelChromiumGesture &&
          pull.isOwningGesture() && near(pull.overscrollOffset(), 32), "Owned pull cancels earlier Chromium start");
    check(pull.displayState().kind == Display::pulling && near(pull.displayState().progress, 32.f / 104),
          "Pull spinner matches progress");
    lg::DrawList frame;
    lg::ElementContext ctx;
    pull.draw(ctx, frame, {52, 80, 800, 600}, lg::Vec4::hex(0xFFFFFF));
    check(frame.images.size() == 1 && frame.backdropRects.size() == 1 && frame.uiMainRects.empty() &&
          frame.images[0].style.layer == lg::ImageLayer::Backdrop &&
          near(frame.images[0].frame.w, 23.2f) && near(frame.images[0].frame.center().y, 111.5f) &&
          near(frame.images[0].style.clipRect.w, 32), "Pull reveal and spinner remain in the glass backdrop");
    send(0, Phase::Ended, .10, top);
    pull.step(.15);
    check(pull.overscrollOffset() > 24 && pull.overscrollOffset() < 32 && reloads == 0,
          "Subthreshold release eases into recoil over the first 50 ms");
    check(send(0, Phase::MayBegin, .16, top).kind == Kind::consume, "Touch catches live recoil");
    const float caught = pull.overscrollOffset();
    auto residual = send(-caught - 20, Phase::Changed, .17, top);
    check(residual.kind == Kind::forwardResidual && near(residual.deltaY, -20) && residual.synthesizeBegan &&
          !pull.isOwningGesture() && pull.overscrollOffset() == 0, "Crossing zero returns unconsumed delta");
    reset();

    send(64, Phase::Began, 0, top);
    send(280, Phase::Changed, .20, top);
    check(pull.overscrollOffset() > 100 && pull.overscrollOffset() < 104 && reloads == 0, "Below trigger does not reload");
    send(40, Phase::Changed, .45, top);
    check(pull.overscrollOffset() >= 104 && reloads == 1 && pull.displayState().kind == Display::spinning,
          "Threshold triggers immediately while fingers remain down");
    send(400, Phase::Changed, .46, top);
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
    check(pull.displayState().rotationRadians > earlyAngle + .5f &&
          pull.displayState().rotationRadians < 3.14159265f,
          "Spinner rotates smoothly with Safari critically damped spring");
    check(near(pull.overscrollOffset(), 64, .25f), "Refresh holds at 64 points");
    pull.step(3.25);
    check(std::string(pull.phaseNameForTesting()) == "refreshing" &&
          near(pull.overscrollOffset(), 64, .25f) && pull.displayState().kind == Display::spinning,
          "Waiting for delayed load keeps spinner and gap");
    pull.notifyPageLoadingStateChanged(true, 3.30);
    pull.step(8.125);
    check(std::string(pull.phaseNameForTesting()) == "refreshing" &&
          near(pull.overscrollOffset(), 64, .25f) &&
          near(pull.displayState().rotationRadians, 3.14159265f, .05f),
          "Slow reload holds refreshing gap with spring settled at pi");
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
        pull.step(1.04);
        pull.step(2);
        check(!pull.isActive() && reloads == 1, "Dismissal does not wait for or repeat a reload");
        reset();
    }

    acceptReload = false;
    send(64, Phase::Began, 0, top);
    send(600, Phase::Changed, .4, top);
    check(std::string(pull.phaseNameForTesting()) == "dismissing", "Rejected reload does not hold the spinner");
    pull.step(.41);
    pull.step(1.2);
    check(!pull.isActive(), "Rejected reload restores normal scroll");
    acceptReload = true;
    reset();

    PullRefreshMetrics scrolled{false, 50, false, true, 800};
    check(send(30, Phase::Began, 0, scrolled).kind == Kind::passThrough, "Mid-page pull begins in engine");
    scrolled.scrollY = 20;
    check(send(50, Phase::Changed, .02, scrolled).kind == Kind::passThrough,
          "Renderer must reach actual top before handoff");
    check(send(30, Phase::Changed, .03, top).kind == Kind::cancelChromiumGestureAtTop &&
          near(pull.overscrollOffset(), 30), "Mid-scroll drag handoff owns synchronized spinner");
    send(500, Phase::Changed, .05, top);
    check(pull.overscrollOffset() > 104 && reloads == 0, "Mid-scroll gesture never reloads");
    reset();

    send(20, Phase::Began, 0, top);
    send(0, Phase::Ended, .05, top);
    check(send(40, Phase::MomentumBegan, .055, top).kind == Kind::consume, "Direct pull momentum consumed");
    pull.step(.085);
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
    pull.step(1.0);
    check(pull.overscrollOffset() == 0 && reloads == 0, "Mid-scroll bounce cannot refresh");
    reset();
}
