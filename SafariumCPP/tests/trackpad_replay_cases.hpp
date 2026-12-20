#pragma once

#include "trackpad_replay.hpp"
#include <cmath>
#include <stdexcept>

inline void runTrackpadReplayTests() {
    using namespace safarium;
    using namespace lg;
    auto check = [](bool good, const char* message) { if (!good) throw std::runtime_error(message); };
    auto near = [](double a, double b, double tolerance = 1e-6) { return std::abs(a - b) < tolerance; };
    const Rect target{20, 40, 800, 600};
    auto scroll = trackpadScrollEvents("20 3 8 0.5 0.25 0.75 10", target);
    check(scroll && near(scroll->interval, .010) && scroll->events.size() == 12, "Precise scroll phase count and explicit interval");
    const auto& e = scroll->events;
    check(e[0].type == InputEvent::Scroll && e[0].phase == ScrollPhase::MayBegin && e[0].precise &&
          e[0].x == 220 && e[0].y == 490, "Replay targets top-left window-local coordinates");
    check(e[1].phase == ScrollPhase::Began && e[1].dy == 20 && e[2].phase == ScrollPhase::Changed &&
          e[3].dy == 20 && e[4].phase == ScrollPhase::Ended, "Finger frames include began, change and ended");
    check(e[5].phase == ScrollPhase::MomentumBegan && e[5].dy == 8 && e[6].phase == ScrollPhase::MomentumChanged &&
          e[6].dy == 4 && e[10].dy == 0 && e[11].phase == ScrollPhase::MomentumEnded,
          "Momentum decays through final sub-half-pixel sample");
    auto swipe = trackpadScrollEvents("  swipe -10.6 0 0 .9 .1 .2 ", target);
    check(swipe && swipe->events.size() == 3 && swipe->events[1].type == InputEvent::Scroll &&
          swipe->events[1].dx == -11 && swipe->events[1].dy == 0 && swipe->events[1].x == 100 &&
          swipe->events[1].y == 160, "Horizontal swipe remains a precise phased scroll and rounds the pixel delta");
    auto defaults = trackpadScrollEvents("bad", target);
    check(defaults && near(defaults->interval, 1.0 / 120) && defaults->events[1].dy == 40 &&
          defaults->events[1].x == 420 && defaults->events[1].y == 340, "Invalid omitted tokens use default Swift specification");
    auto compact = trackpadScrollEvents("13 bad 2 0", target);
    check(compact && compact->events.size() == 4 && compact->events[2].dy == 13, "Non-numeric tokens compact away");
    check(!trackpadScrollEvents("20 2 8 1", target) && !trackpadScrollEvents("20 2 8 -2", target) &&
          !trackpadScrollEvents("20 999999 0", target), "Invalid decay and unbounded frame count rejected");

    auto pinch = trackpadPinchEvents("-1.2 0.05 0.025 0.3 0.6", target);
    check(pinch && pinch->events.size() == 11 && near(pinch->interval, 1.0 / 120), "Pinch samples six movement frames and three hold frames");
    const auto& pe = pinch->events;
    check(pe.front().type == InputEvent::Magnify && pe.front().phase == ScrollPhase::Began &&
          near(pe.front().x, 260) && near(pe.front().y, 400) && pe.back().phase == ScrollPhase::Ended,
          "Pinch phases target local viewport");
    check(pe[1].magnification < 0 && near(pe[1].magnification, pe[6].magnification) &&
          std::abs(pe[3].magnification) > std::abs(pe[1].magnification) && pe[7].magnification == 0 &&
          pe[8].magnification == 0 && pe[9].magnification == 0, "Pinch uses source symmetric parabolic envelope followed by hold");
    double sum = 0;
    for (auto& event : pe) sum += event.magnification;
    check(near(sum, -1.2 * (1 + 1.0 / 72), .0001), "Pinch preserves midpoint-sampled Swift magnification integral");
    check(!trackpadPinchEvents("1 1 -4", target) && !trackpadPinchEvents("1 999999", target), "Negative hold and excessive duration rejected");

    TrackpadReplay replay;
    int count = 0;
    replay.onEvent = [&](const InputEvent&) { ++count; };
    check(replay.startScroll("10 1 0 0 .5 .5 10", target), "Replay starts with locally generated event list");
    replay.tick(.009);
    check(count == 0 && replay.active(), "Timer waits until first interval");
    replay.tick(.001);
    check(count == 1 && replay.active(), "First due event dispatched to local callback");
    replay.tick(.02);
    check(count == 3 && !replay.active(), "Replay finishes after all due events");
    replay.startPinch(".5 .02", target);
    replay.cancel();
    replay.tick(10);
    check(count == 3 && !replay.active(), "Cancel suppresses queued events");
    replay.startScroll("10 1 0 0 .5 .5 10", target);
    replay.onEvent = [&](const InputEvent&) { ++count; replay.startPinch("-1 .02", target); };
    replay.tick(.1);
    check(count == 4 && replay.active(), "A replacement replay during dispatch cancels previous scheduled events safely");
    replay.cancel();
}
