#pragma once

#include "swipe_navigation.hpp"
#include "scroll_units.hpp"
#include <cmath>
#include <stdexcept>
#include <vector>

inline void runSwipeNavigationTests() {
    using safarium::SwipeNavigationController;
    using Direction = SwipeNavigationController::Direction;
    using Phase = lg::ScrollPhase;
    using lg::InputEvent;
    auto check = [](bool condition, const char* message) {
        if (!condition) throw std::runtime_error(message);
    };
    auto near = [](float a, float b) { return std::abs(a - b) < .01f; };

    SwipeNavigationController swipe;
    swipe.setStageWidth(800);
    swipe.canGoBack = [] { return true; };
    swipe.canGoForward = [] { return true; };
    std::vector<Direction> commits;
    std::vector<Direction> starts;
    swipe.onBeginSwipe = [&](Direction dir) { starts.push_back(dir); };
    swipe.onCommitNavigation = [&](Direction dir) {
        auto frame = swipe.visuals();
        check(frame && frame->committed && frame->destinationAboveCurrent &&
              frame->currentX == 0 && frame->destinationX == 0,
              "Committed snapshot must be promoted before history changes");
        commits.push_back(dir);
    };
    auto scroll = [&](float dx, float dy, double time, Phase phase, bool precise = true) {
        auto event = InputEvent::signal(InputEvent::Scroll);
        event.dx = dx;
        event.dy = dy;
        event.phase = phase;
        event.precise = precise;
        return swipe.input(event, time);
    };
    auto reset = [&] {
        swipe.cancelImmediately();
        swipe.useCompositorOverscrollStart = false;
        swipe.canScrollHorizontally = {};
        swipe.canGoBack = [] { return true; };
        swipe.canGoForward = [] { return true; };
        starts.clear();
        commits.clear();
    };

    check(!swipe.isTrackingOrAnimating() && !swipe.visuals(), "Idle swipe state");
    check(!scroll(30, 0, 1, Phase::Began, false), "Discrete wheel stays with page");
    check(!scroll(6, 0, 1, Phase::Began), "Jitter below horizontal start");
    check(!scroll(14, 13, 1, Phase::Began) && !scroll(80, 0, 1.01, Phase::Changed),
          "Sustained diagonal motion stays with the page");
    for (int sign : {1, -1}) {
        reset();
        check(!scroll(1 * sign, 3, 1, Phase::Began) &&
              !scroll(4 * sign, -2, 1.01, Phase::Changed) &&
              scroll(3 * sign, 2, 1.02, Phase::Changed),
              "Small vertical wobble can settle into a horizontal swipe");
        check(starts == std::vector<Direction>{sign > 0 ? Direction::back : Direction::forward} &&
              near(swipe.visuals()->progress, 8.f / 800), "Swipe includes the opening motion");
        reset();
        check(scroll(14 * sign, 9, 1, Phase::Began), "A slanted horizontal swipe starts on the first sample");
        reset();
        check(scroll(36 * sign, -17, 1, Phase::Began), "Fast horizontal start tolerates vertical travel");
        reset();
        check(!scroll(2 * sign, -3, 1, Phase::Began) &&
              !scroll(2 * sign, -4, 1.01, Phase::Changed) &&
              !scroll(85 * sign, 2, 1.02, Phase::Changed), "Vertical scrolling cannot turn into history navigation");
    }
    reset();
    check(!scroll(0, 12, 1, Phase::Began) &&
          !scroll(40, 0, 1.02, Phase::Changed), "Vertical lockout persists throughout touch");
    check(!scroll(30, 0, 1.03, Phase::MomentumChanged), "Momentum alone cannot start swipe");
    swipe.canGoBack = [] { return false; };
    check(!scroll(30, 0, 2, Phase::Began), "Back unavailable");
    swipe.canGoForward = [] { return false; };
    check(!scroll(-30, 0, 3, Phase::Began), "Forward unavailable");
    reset();
    swipe.canScrollHorizontally = [](Direction d) { return d == Direction::back; };
    check(!scroll(20, 0, 1, Phase::Began) && !scroll(-25, 0, 1.1, Phase::Changed),
          "Horizontal scroller blocks history for current touch");
    reset();

    swipe.useCompositorOverscrollStart = true;
    for (int i = 0; i < 8; ++i)
        check(!scroll(.6f, 1.5f, 1 + i * .008, i ? Phase::Changed : Phase::Began), "Steady vertical scroll");
    swipe.handleCompositorHorizontalOverscroll(12, 2, 1.1);
    check(!swipe.isTrackingOrAnimating(), "Vertical intent blocks compositor swipe");
    check(!scroll(5, 0, 2, Phase::Began), "Compositor owns horizontal admission");
    swipe.handleCompositorHorizontalOverscroll(5, 5, 2);
    check(!swipe.isTrackingOrAnimating(), "Small compositor overscroll rejected");
    check(!scroll(7, 1, 2.01, Phase::Changed), "Horizontal delta reaches compositor");
    swipe.handleCompositorHorizontalOverscroll(-12, -7, 2.01);
    check(!swipe.isTrackingOrAnimating(), "Compositor direction must match touch");
    swipe.handleCompositorHorizontalOverscroll(12, 7, 2.01);
    check(swipe.isTrackingOrAnimating() && starts == std::vector<Direction>{Direction::back},
          "Confirmed unconsumed root overscroll starts swipe");
    reset();
    swipe.useCompositorOverscrollStart = true;
    check(!scroll(-35, 16, 1, Phase::Began), "Slanted swipe waits for compositor confirmation");
    swipe.handleCompositorHorizontalOverscroll(-24, -12, 1.01);
    check(starts == std::vector<Direction>{Direction::forward}, "Compositor uses the same horizontal intent");
    reset();

    check(scroll(10, 0, 1, Phase::Began) && scroll(300, 0, 1.1, Phase::Changed),
          "Deliberate horizontal Back gesture starts and tracks");
    auto back = swipe.visuals();
    check(back && near(back->progress, .3875f) && near(back->currentX, 310) &&
          near(back->destinationX, -107.8f) && near(back->shadowX, 310) &&
          !back->destinationAboveCurrent && near(back->veilOpacity, .08575f),
          "Back visual layer motion and parallax");
    check(scroll(0, 0, 1.2, Phase::Ended) && swipe.isTrackingOrAnimating() && commits.empty(),
          "Commit waits for animation completion");
    swipe.tick(.05f);
    check(swipe.visuals() && swipe.visuals()->currentX > 310 && commits.empty(),
          "Back animates toward destination");
    check(scroll(20, 0, 1.25, Phase::MomentumChanged), "Residual momentum swallowed while settling");
    swipe.tick(.15f);
    check(commits == std::vector<Direction>{Direction::back} &&
          !swipe.isTrackingOrAnimating() && swipe.isHoldingCommittedSnapshot(),
          "Commit exactly once and hold snapshot for destination paint");
    check(scroll(20, 0, 1.3, Phase::MomentumChanged), "Residual momentum stays owned after commit");
    swipe.waitForPageUpdate();
    swipe.tick(1.1f);
    check(swipe.isHoldingCommittedSnapshot() && swipe.visuals()->opacity == 1,
          "Delayed same-document updates keep the preview opaque");
    swipe.revealCommittedSnapshot();
    check(!swipe.visuals() && !swipe.isHoldingCommittedSnapshot(),
          "Destination paint replaces the snapshot in the same frame");
    reset();

    check(scroll(-10, 0, 1, Phase::Began) && scroll(-300, 0, 1.1, Phase::Changed),
          "Forward gesture starts and tracks");
    auto forward = swipe.visuals();
    check(forward && forward->destinationAboveCurrent && near(forward->currentX, -68.2f) &&
          near(forward->destinationX, 490) && near(forward->shadowX, 490) &&
          near(forward->veilOpacity, .05425f), "Forward visual layer motion and dimming");
    scroll(0, 0, 1.2, Phase::Ended);
    swipe.tick(.12f);
    check(commits == std::vector<Direction>{Direction::forward}, "Forward navigation commits once");
    swipe.tick(.90f);
    check(!swipe.isHoldingCommittedSnapshot() && swipe.visuals() && swipe.visuals()->opacity < 1,
          "Unpainted destination times out and fades");
    swipe.tick(.08f);
    check(!swipe.visuals(), "Timed-out snapshot removed");
    reset();

    scroll(10, 0, 1, Phase::Began);
    scroll(60, 0, 1.1, Phase::Changed);
    scroll(0, 0, 1.2, Phase::Ended);
    swipe.tick(.05f);
    check(swipe.visuals() && swipe.visuals()->currentX < 70, "Short swipe reverses smoothly");
    swipe.tick(.2f);
    check(commits.empty() && !swipe.visuals(), "Slow short swipe cancels");
    reset();

    scroll(10, 0, 1, Phase::Began);
    scroll(75, 0, 1.01, Phase::Changed);
    scroll(0, 0, 1.02, Phase::Ended);
    swipe.tick(.3f);
    check(commits == std::vector<Direction>{Direction::back}, "Fast flick above ten percent commits");
    reset();

    scroll(10, 0, 1, Phase::Began);
    scroll(50, 0, 1.01, Phase::Changed);
    scroll(0, 0, 1.02, Phase::Ended);
    swipe.tick(.3f);
    check(commits.empty() && !swipe.visuals(), "Fast flick below ten percent cancels");
    reset();

    scroll(20, 0, 1, Phase::Began);
    check(scroll(0, 0, 1.05, Phase::MomentumBegan), "Finger lift to momentum ends tracking");
    swipe.tick(.3f);
    check(!swipe.isTrackingOrAnimating(), "Momentum-finalized short swipe settles");
    reset();

    scroll(10, 0, 1, Phase::Began);
    scroll(300, 0, 1.1, Phase::Changed);
    scroll(0, 0, 1.2, Phase::Ended);
    check(scroll(30, 0, 1.22, Phase::Began) && commits.empty() &&
          swipe.isTrackingOrAnimating(), "New touch does not interrupt the settling animation");
    swipe.tick(.3f);
    check(commits == std::vector<Direction>{Direction::back}, "Settling navigation commits once");
    check(scroll(40, 0, 1.5, Phase::Changed) && commits.size() == 1,
          "An interrupted touch cannot start another navigation while the snapshot is held");
    reset();

    scroll(10, 0, 1, Phase::Began);
    scroll(400, 0, 1.1, Phase::Changed);
    scroll(0, 0, 1.2, Phase::Cancelled);
    swipe.tick(.3f);
    check(commits.empty() && !swipe.visuals(), "Cancelled native swipe always returns to the current page");
    reset();

    auto shifted = [&](float dx, float dy, double time, bool inferred = false) {
        auto event = InputEvent::signal(InputEvent::Scroll);
        event.dx = dx; event.dy = dy; event.shift = true;
        if (inferred) {
            event.phase = Phase::Changed;
            event.precise = event.inferredWheelPhase = true;
        }
        safarium::orientShiftWheel(event);
        check(event.dx == (dx ? dx : dy) && !event.dy, "Shift wheel axis converted twice");
        return swipe.input(event, time);
    };
    for (float sign : {1.f, -1.f}) {
        const auto direction = sign > 0 ? Direction::back : Direction::forward;
        for (float detent : {-20.f, 20.f}) {
            reset();
            shifted(80 * sign, 0, 1);
            swipe.tick(.195f);
            const auto returning = swipe.visuals();
            check(returning && returning->shadowOpacity > 0 && returning->shadowOpacity < .5f,
                  "Expected a partially faded wheel preview");
            check(shifted(detent * sign, 0, 1.195), "Interrupted return lost the wheel");
            const auto resumed = swipe.visuals();
            check(resumed && near(returning->shadowX, resumed->shadowX) &&
                  near(returning->shadowOpacity, resumed->shadowOpacity),
                  "Resuming a wheel preview flashed the page shadow");
            swipe.tick(1.f / 120);
            const auto next = swipe.visuals();
            check(next && (next->progress - returning->progress) * detent > 0 &&
                  (next->shadowOpacity - returning->shadowOpacity) * detent > 0,
                  "Wheel reversal moved the page or shadow in the opposite direction");
            swipe.tick(.5f);
            check(starts.size() == 1 && (detent > 0 ? commits.size() == 1 : commits.empty() && !swipe.visuals()),
                  "Interrupting a wheel return lost its history owner");
        }
        reset();
        shifted(80 * sign, 0, 1);
        swipe.tick(.08f);
        scroll(0, 0, 1.08, Phase::Began);
        swipe.tick(.2f);
        scroll(90 * sign, 0, 1.28, Phase::Changed);
        check(starts.size() == 1 && commits.empty() && !swipe.visuals(),
              "A touch that interrupted a wheel gesture started a swipe halfway through the contact");
        scroll(0, 0, 1.29, Phase::Ended);
        check(scroll(90 * sign, 0, 1.30, Phase::Began) && starts.size() == 2,
              "A new touch could not start a swipe after interrupting wheel tracking");
        for (float delta : {40.f, 1200.f}) {
            reset();
            check(shifted(0, delta * sign, 1), "Shift wheel starts tracking history");
            swipe.tick(.025f);
            const float opening = swipe.visuals()->progress;
            swipe.tick(.10f);
            const auto held = swipe.visuals();
            check(held && opening > 0 && opening < held->progress && held->progress <= .201f &&
                  held->direction == direction && commits.empty(), "One wheel step only previews part of the page");
            swipe.tick(.04f);
            check(swipe.visuals() && swipe.visuals()->progress < held->progress, "Short wheel gesture eases home");
            swipe.tick(.2f);
            check(!swipe.visuals() && commits.empty(), "One accelerated step cannot change history");
        }

        reset();
        for (int i = 0; i < 5; ++i) {
            check(shifted(40 * sign, 0, 2 + i * .10, i == 1), "Shift wheel lost a subsequent step");
            swipe.tick(.10f);
            const auto frame = swipe.visuals();
            check(frame && near(frame->progress, .1f * (i+1)) && starts.size() == 1 && commits.empty(),
                  "Wheel distance drives a single continuous preview beyond the commit threshold");
        }
        check(shifted(-40 * sign, 0, 2.5), "Reverse tick escaped the swipe");
        swipe.tick(.10f);
        check(near(swipe.visuals()->progress, .4f), "Turning back retraces the preview");
        shifted(-40 * sign, 0, 2.6);
        swipe.tick(.1f);
        shifted(-40 * sign, 0, 2.7);
        swipe.tick(.45f);
        check(!swipe.visuals() && commits.empty(), "Reversing below threshold cancels navigation");

        reset();
        for (int i = 0; i < 3; ++i) {
            shifted(0, 40 * sign, 3 + i * .1);
            swipe.tick(.10f);
        }
        swipe.tick(.01f);
        check(near(swipe.visuals()->progress, .3f) && commits.empty(), "Wheel did not wait for release");
        swipe.tick(.06f);
        check(swipe.visuals()->progress > .3f && commits.empty(), "Release must finish from tracked position");
        swipe.tick(.3f);
        check(commits == std::vector<Direction>{direction}, "Wheel commits once after the pause");
        swipe.revealCommittedSnapshot();
        check(!swipe.visuals(), "Revealing the destination retires wheel visuals");
        reset();
        shifted(80 * sign, 0, 4);
        shifted(80 * sign, 0, 4.01);
        swipe.tick(.08f);
        swipe.cancelImmediately();
        swipe.tick(.6f);
        check(commits.empty() && !swipe.visuals(), "Interrupted wheel cannot commit later");
    }

    // A mouse driver can deliver a phase and inertial tail for each
    // detent, without a Shift flag. Preserve the net distance across them.
    for (float sign : {1.f, -1.f}) {
        auto smooth = [&](float dx, Phase phase, double time) {
            auto event = InputEvent::signal(InputEvent::Scroll);
            event.dx = dx * sign;
            event.precise = true;
            event.phase = phase;
            return swipe.input(event, time, true);
        };
        auto turn = [&](double time, float direction) {
            for (int frame = 0; frame < 10; ++frame) {
                check(smooth(direction * 20.f, frame ? Phase::Changed : Phase::Began, time + frame / 120.),
                      "Smoothed wheel lost an active sample");
                swipe.tick(1.f / 120);
            }
            check(smooth(0, Phase::Ended, time + .085) &&
                  smooth(70, Phase::MomentumBegan, time + .09), "Driver momentum escaped to the page");
            swipe.tick(.05f);
        };
        reset();
        turn(1, 1);
        const auto first = swipe.visuals();
        check(first && first->progress > .1f && first->progress < .2f, "Smoothed preview lost direct movement");
        smooth(240, Phase::MomentumChanged, 1.15);
        swipe.tick(.40f);
        check(!swipe.visuals() && commits.empty(), "Synthetic momentum or flick committed a single wheel turn");

        reset();
        turn(2, 1);
        turn(2.14, 1);
        turn(2.28, -1);
        check(starts.size() == 1 && swipe.visuals()->progress < .25f, "Driver phases broke the reverse gesture");
        swipe.tick(.45f);
        check(!swipe.visuals() && commits.empty(), "Reversing the smoothed wheel did not cancel");

        reset();
        turn(3, 1);
        check(smooth(20, Phase::Began, 3.14) && smooth(10, Phase::Changed, 3.16), "Short second turn lost");
        smooth(0, Phase::Ended, 3.17);
        swipe.tick(.049f);
        const auto held = swipe.visuals();
        check(held && held->progress > .22f && held->progress < .27f && commits.empty(),
              "Quarter-width mouse gesture should wait for release");
        swipe.tick(.002f);
        const auto release = swipe.visuals();
        check(release && release->progress > held->progress && release->progress - held->progress < .004f,
              "Mouse release must continue without snapping to its target");
        swipe.tick(.04f);
        check(swipe.visuals()->progress > .32f && commits.empty(), "Mouse preview stalled after release");
        swipe.tick(.15f);
        check(commits == std::vector<Direction>{sign > 0 ? Direction::back : Direction::forward},
              "Quarter-width smoothed wheel gesture did not finish on release");

        reset();
        turn(3.5, 1);
        swipe.tick(.04f);
        const float returning = swipe.visuals()->progress;
        check(smooth(20, Phase::Began, 3.675) && starts.size() == 1 && near(swipe.visuals()->progress, returning),
              "Another detent must pick up the returning preview in place");
        swipe.tick(.02f);
        check(swipe.visuals()->progress > returning, "Detent lost during return");

        reset();
        swipe.canScrollHorizontally = [](Direction) { return true; };
        check(!smooth(10, Phase::Began, 4) && !smooth(8, Phase::MomentumChanged, 4.1),
              "A horizontal scroller lost its smoothed mouse sequence");
    }
    reset();
    shifted(80, 0, 1);
    shifted(80, 0, 1.02);
    swipe.tick(.09f);
    auto cancelled = InputEvent::signal(InputEvent::Scroll);
    cancelled.phase = Phase::Cancelled;
    cancelled.precise = cancelled.shift = cancelled.inferredWheelPhase = true;
    check(swipe.input(cancelled, 1.11), "Inferred wheel cancellation lost its owner");
    swipe.tick(.4f);
    check(commits.empty() && !swipe.visuals(), "Cancelled wheel cannot commit past the threshold");
    reset();
    swipe.canScrollHorizontally = [](Direction) { return true; };
    check(!shifted(0, -42, 2), "Horizontal content lost the Shift wheel");
    swipe.canScrollHorizontally = {};
    check(!shifted(0, -42, 2.08) && starts.empty(), "Carousel edge triggered history during a burst");
    swipe.canGoForward = [] { return false; };
    check(!shifted(0, -42, 2.4) && starts.empty(), "Unavailable direction started a preview");
    reset();

    auto native = InputEvent::signal(InputEvent::Swipe);
    native.precise = true;
    native.dx = -1;
    native.phase = Phase::Unspecified;
    check(swipe.input(native, 1) && commits.empty() && swipe.isTrackingOrAnimating(),
          "Recognized native swipe uses the same animation");
    swipe.tick(.3f);
    check(commits == std::vector<Direction>{Direction::forward}, "Native swipe commits once");
    reset();
    native.phase = Phase::Began;
    native.dx = 15;
    check(swipe.input(native, 1), "Phased native swipe starts tracking");
    native.phase = Phase::Changed;
    native.dx = 360;
    check(swipe.input(native, 1.1) && commits.empty(), "Native swipe updates without navigating early");
    native.phase = Phase::Ended;
    native.dx = 0;
    check(swipe.input(native, 1.2) && commits.empty(), "Native swipe releases into animation");
    swipe.tick(.3f);
    check(commits == std::vector<Direction>{Direction::back}, "Phased native swipe commits once");
    swipe.cancelImmediately();
    check(!swipe.isTrackingOrAnimating() && !swipe.visuals(), "Cancellation clears all overlays");
    swipe.setStageWidth(0);
    check(!scroll(30, 0, 1, Phase::Began), "Unattached stage refuses swipe");
}
