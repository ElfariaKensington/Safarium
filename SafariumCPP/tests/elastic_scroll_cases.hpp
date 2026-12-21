#pragma once

#include "elastic_scroll.hpp"
#include <cmath>
#include <stdexcept>

inline void runElasticScrollTests() {
    using namespace safarium;
    using namespace lg;
    auto check = [](bool good, const char* message) { if (!good) throw std::runtime_error(message); };
    auto near = [](float a, float b, float tolerance = .01f) { return std::abs(a - b) < tolerance; };
    auto wheel = [](ElasticScrollEngine& engine, ScrollPhase phase, float dy, double now, float dx = 0) {
        auto event = InputEvent::signal(InputEvent::Scroll);
        event.dx = dx; event.dy = dy; event.phase = phase; event.precise = true;
        return engine.handle(event, now);
    };
    auto metrics = [](float y, bool up = false, bool down = false) {
        return PageScrollMetrics{y, 2400, 800, up, down, true, false, 1, 1};
    };
    // An animation launched between two display frames must never move
    // backwards just because the next frame arrives in less than 1/120 s.
    {
        ElasticScrollEngine monotonic;
        monotonic.updateMetrics(metrics(0), true, 1.0);
        wheel(monotonic, ScrollPhase::Began, 0, 1.01);
        wheel(monotonic, ScrollPhase::Changed, 200, 1.02);
        const float beforeRelease = monotonic.overscrollY();
        wheel(monotonic, ScrollPhase::Ended, 0, 1.03);
        const float atRelease = monotonic.overscrollY();
        monotonic.stepAnimation(1.031);
        check(near(atRelease, beforeRelease) && monotonic.overscrollY() <= atRelease,
              "Recoil keeps the release point and never grows on the next display frame");
    }

    // ElasticScrollEngineTests: forward and inverse hyperbolic elasticity.
    for (float force : {-900.f, -300.f, -25.f, 25.f, 300.f, 900.f}) {
        const float stretch = ElasticScrollEngine::hyperbolicElasticDelta(force, 800);
        check(near(ElasticScrollEngine::hyperbolicReboundDelta(stretch, 800), force, .02f), "Hyperbolic elasticity round-trips signed force");
    }
    check(near(ElasticScrollEngine::hyperbolicElasticDelta(100, 100, .55f), 35.48387f), "WebKit hyperbolic coefficient");
    check(near(ElasticScrollEngine::hyperbolicElasticDelta(100, 100), 32.43243f), "Reduced browser edge stretch");
    const float peak = ElasticScrollEngine::elasticDelta(0, 1600, .08);
    check(peak < -10 && std::abs(ElasticScrollEngine::elasticDelta(0, 1600, .8)) < .1f,
          "Time-domain bounce is signed and fades to zero");
    check(metrics(0).isAtTopEdge() && !metrics(0, true).isAtTopEdge() && metrics(1600).isAtBottomEdge(), "Page and inner-scroller edge detection");

    ElasticScrollEngine engine;
    engine.updateMetrics(metrics(300), true, 1);
    wheel(engine, ScrollPhase::Began, 0, 1.01);
    check(!wheel(engine, ScrollPhase::Changed, -100, 1.02).consumed && near(engine.estimatedScrollY(), 400), "Predictive estimate uses original wheel sign");
    engine.updateMetrics(metrics(300), false, 1.025);
    check(near(engine.estimatedScrollY(), 400), "Stale pre-event telemetry never resets estimate");
    engine.updateMetrics(metrics(396), true, 1.03);
    check(near(engine.estimatedScrollY(), 396), "Small fresh direct-touch correction resyncs estimate");
    engine.resetImmediately();

    engine.updateMetrics(metrics(0), true, 2);
    wheel(engine, ScrollPhase::Began, 0, 2.01);
    check(wheel(engine, ScrollPhase::Changed, 200, 2.018).consumed && engine.overscrollY() > 10, "Direct top pull is consumed as visual stretch");
    const float pull = engine.overscrollY();
    check(wheel(engine, ScrollPhase::Changed, -6, 2.026).consumed && near(engine.overscrollY(), pull - 6), "Same-gesture reversal unwinds the visual stretch one-to-one");
    const auto residual = wheel(engine, ScrollPhase::Changed, -200, 2.034);
    check(!residual.consumed && residual.residualDeltaY && near(*residual.residualDeltaY, -(200 - (pull - 6))) && near(engine.overscrollY(), 0),
          "Crossing stretch zero forwards only the residual wheel delta");
    engine.resetImmediately();
    engine.updateMetrics(metrics(1600), true, 3);
    wheel(engine, ScrollPhase::Began, 0, 3.01);
    check(wheel(engine, ScrollPhase::Changed, -200, 3.018).consumed && near(engine.overscrollY(), -pull), "Bottom stretch mirrors the top");
    wheel(engine, ScrollPhase::Ended, 0, 3.026);
    check(engine.isAnimatingRubberBand(), "Finger release launches spring recoil");
    engine.stepAnimation(4);
    check(!engine.isOverscrolling() && !engine.isAnimatingRubberBand(), "Released stretch settles at zero");

    engine.resetImmediately();
    engine.updateMetrics(metrics(25), true, 5);
    wheel(engine, ScrollPhase::Began, 0, 5.01);
    auto crossing = wheel(engine, ScrollPhase::Changed, 60, 5.018);
    check(!crossing.consumed && crossing.residualDeltaY && near(*crossing.residualDeltaY, 25) && engine.overscrollY() > 0,
          "Direct crossing of root edge forwards only distance to edge");
    engine.resetImmediately();
    engine.updateMetrics(metrics(0, true), true, 6);
    wheel(engine, ScrollPhase::Began, 0, 6.01);
    engine.updateMetrics(metrics(0), true, 6.012);
    check(!wheel(engine, ScrollPhase::Changed, 90, 6.018).consumed && !engine.isOverscrolling(), "Inner-scroller latch protects the outer page throughout the gesture");
    engine.resetImmediately();
    engine.updateMetrics(metrics(0), true, 6.5);
    wheel(engine, ScrollPhase::Began, 0, 6.51);
    check(!wheel(engine, ScrollPhase::Changed, 20, 6.518, 100).consumed && !engine.isOverscrolling(), "Predominantly horizontal input is forwarded");

    engine.resetImmediately();
    engine.updateMetrics(metrics(20), true, 7);
    crossing = wheel(engine, ScrollPhase::MomentumBegan, 50, 7.01);
    check(!crossing.consumed && !crossing.residualDeltaY && engine.isAnimatingRubberBand() && !engine.isOverscrolling(),
          "Momentum edge prediction waits for renderer, forwarding full delta when telemetry is behind");
    engine.updateMetrics(metrics(0), true, 7.03);
    engine.stepAnimation(7.035);
    check(!engine.isOverscrolling(), "First reported edge tick is held until renderer presentation");
    engine.stepAnimation(7.043);
    check(engine.overscrollY() > 0 && wheel(engine, ScrollPhase::MomentumChanged, 2, 7.05).consumed, "Edge arrival launches exactly one bounce and consumes momentum tail");
    check(!wheel(engine, ScrollPhase::MomentumChanged, -30, 7.06).consumed, "Opposing momentum scrolls away during recoil");
    engine.resetImmediately();
    engine.updateMetrics(metrics(20), true, 8);
    wheel(engine, ScrollPhase::MomentumBegan, 50, 8.01);
    engine.stepAnimation(8.11);
    check(!engine.isAnimatingRubberBand() && !engine.isOverscrolling(), "Silent edge hold expires without a ghost bounce");
    wheel(engine, ScrollPhase::MomentumChanged, 25, 8.12);
    check(!engine.isAnimatingRubberBand(), "Trailing same-stream momentum cannot re-arm expired edge hold");

    // A native Start Page is already at the edge after applying the
    // residual. Momentum must bounce in this event, not two frames later.
    for (bool top : {true, false}) {
        engine.resetImmediately();
        auto native = metrics(top ? 20.f : 1580.f);
        native.synchronousPosition = true;
        engine.updateMetrics(native, true, 8.2);
        const float delta = top ? 50.f : -50.f;
        crossing = wheel(engine, ScrollPhase::MomentumBegan, delta, 8.21);
        check(!crossing.consumed && crossing.residualDeltaY &&
              near(*crossing.residualDeltaY, top ? 20.f : -20.f) &&
              (top ? engine.overscrollY() > 0.f : engine.overscrollY() < 0.f),
              "Synchronous edge crossing forwards the bounded part and starts the bounce immediately");
        native.scrollY = top ? 0.f : native.maxScrollY();
        engine.updateMetrics(native, true, 8.22);
        check(!wheel(engine, ScrollPhase::MomentumChanged, -delta, 8.23).consumed,
              "Opposite momentum immediately leaves the native edge");
    }

    // A short Start Page can traverse both edges before the first spring settles.
    for (float sign : {-1.f, 1.f}) {
        for (bool release : {false, true}) {
            engine.resetImmediately();
            PageScrollMetrics page{sign > 0 ? 0.f : 96.f, 896, 800};
            page.synchronousPosition = true;
            engine.updateMetrics(page, true, 8.4);
            wheel(engine, ScrollPhase::Began, sign * 120, 8.41);
            if (release) {
                wheel(engine, ScrollPhase::Ended, 0, 8.42);
                wheel(engine, ScrollPhase::MomentumBegan, sign * 40, 8.43);
                engine.stepAnimation(8.46);
                wheel(engine, ScrollPhase::MomentumEnded, 0, 8.47);
                wheel(engine, ScrollPhase::Began, 0, 8.48);
            }
            const float stretch = std::abs(engine.overscrollY());
            const auto flip = wheel(engine, ScrollPhase::Changed, -sign * (stretch + 96 + 40), 8.49);
            check(!flip.consumed && flip.residualDeltaY && near(*flip.residualDeltaY, -sign * 96),
                  "Start Page must forward only the distance between edges");
            page.scrollY = sign > 0 ? 96.f : 0.f;
            engine.updateMetrics(page, true, 8.50);
            engine.stepAnimation(8.50);
            check(near(engine.overscrollY(), -sign * ElasticScrollEngine::hyperbolicElasticDelta(40, 800)),
                  "Opposite edge must stretch in the same frame and survive the old recoil");
        }
        engine.resetImmediately();
        PageScrollMetrics page{sign > 0 ? 0.f : 96.f, 896, 800};
        page.synchronousPosition = true;
        engine.updateMetrics(page, true, 8.6);
        wheel(engine, ScrollPhase::MomentumBegan, sign * 36.f, 8.61);
        engine.stepAnimation(8.63);
        auto back = wheel(engine, ScrollPhase::MomentumChanged, -sign * 130.f, 8.64);
        check(back.residualDeltaY && near(*back.residualDeltaY, -sign * 96.f) &&
              sign * engine.overscrollY() < 0.f,
              "Reversed momentum crossing a short viewport must launch the opposite spring immediately");

        // Re-touch partway through a reversal, with both the scroll offset
        // and the previous spring contributing to the displayed position.
        engine.resetImmediately();
        engine.updateMetrics(page, true, 8.7);
        wheel(engine, ScrollPhase::Began, sign * 120.f, 8.71);
        wheel(engine, ScrollPhase::Ended, 0, 8.72);
        wheel(engine, ScrollPhase::MomentumBegan, -sign * 23.f, 8.73);
        page.scrollY += sign * 23.f;
        engine.updateMetrics(page, true, 8.74);
        wheel(engine, ScrollPhase::MomentumEnded, 0, 8.74);
        engine.stepAnimation(8.75);
        wheel(engine, ScrollPhase::Began, 0, 8.76);
        const float remaining = 73.f + sign * engine.overscrollY();
        back = wheel(engine, ScrollPhase::Changed, -sign * (remaining + 10.f), 8.77);
        engine.stepAnimation(8.78);
        check(!back.consumed && back.residualDeltaY && near(*back.residualDeltaY, -sign * 73.f) &&
              near(engine.overscrollY(), -sign * ElasticScrollEngine::hyperbolicElasticDelta(10, 800)),
              "Re-touch must preserve the visual position and cancel the detached spring");
    }

    engine.resetImmediately();
    auto scaled = metrics(100);
    scaled.pageZoomFactor = 1.25f; scaled.pageScale = 2;
    engine.updateMetrics(scaled, true, 9);
    check(near(engine.metrics().viewportHeight, 1000) && near(engine.estimatedScrollY(), 250) && near(engine.metrics().maxScrollY(), 5000),
          "CSS scroll telemetry maps to physical points at browser and pinch zoom");
    engine.resetImmediately();
    engine.updateMetrics(metrics(300), true, 10);
    float total = 0;
    int began = 0, ended = 0;
    engine.onSyntheticScroll = [&](float value, ScrollPhase phase) {
        total += value;
        began += phase == ScrollPhase::Began;
        ended += phase == ScrollPhase::Ended;
    };
    engine.triggerSpaceScroll(-1, false, false, false, 10);
    for (int frame = 1; frame < 360 && engine.isAnimatingKeyboardScroll(); ++frame) engine.stepAnimation(10 + frame / 120.);
    check(near(total, -760, .1f) && began == 1 && ended == 1 && !engine.isAnimatingKeyboardScroll(), "Space glide reaches one WebKit page step with balanced gesture phases");
    engine.reducedMotion = true;
    engine.updateMetrics(metrics(0), true, 14);
    check(!wheel(engine, ScrollPhase::Began, 30, 14.01).consumed && !engine.isOverscrolling(), "Reduced Motion bypasses elastic overscroll");
}
