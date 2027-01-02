#pragma once

#include "elastic_scroll.hpp"
#include "wheel_glide.hpp"
#include "scroll_units.hpp"
#include "system_wheel.hpp"
#include <cmath>
#include <stdexcept>

inline void runElasticScrollTests() {
    using namespace safarium;
    using namespace lg;
    auto check = [](bool good, const char* message) { if (!good) throw std::runtime_error(message); };
    auto approx = [](float a, float b, float tolerance = .01f) { return std::abs(a - b) < tolerance; };
    {
        auto event = InputEvent::signal(InputEvent::Scroll);
        event.precise = event.inferredWheelPhase = true;
        event.phase = ScrollPhase::Began;
        check(continuesDiscreteWheel(event), "Inferred begin broke an active wheel burst");
        event.phase = ScrollPhase::Changed;
        event.dy = -40;
        check(continuesDiscreteWheel(event), "Rapid Win32 detents lost momentum");
        event.dy = -6;
        check(!continuesDiscreteWheel(event), "Fractional wheel delta was smoothed twice");
        event.dy = -40;
        event.inferredWheelPhase = false;
        check(!continuesDiscreteWheel(event), "Real touchpad gesture retained wheel velocity");
    }
    check(wheelLineDistance(0, 40, 700) == 0 && wheelLineDistance(1, 40, 700) == 40 &&
          wheelLineDistance(5, 40, 700) == 200 && wheelLineDistance(100, 40, 700) == 700,
          "Disabled, custom and page-sized wheel settings must keep their distances");
    // Deliver the same timestamped flick on different displays, including
    // a second notch between presentation times.
    const float singleNotch = -40.f * WheelGlide::baseSpeed;
    float reference = 0;
    for (int hz : {60, 120, 144}) {
        WheelGlide glide;
        Vec2 travel{};
        glide.push(5, -40, 0);
        bool second = false;
        float previousSpeed = 1e6f;
        for (int frame = 1; frame <= 3 * hz; ++frame) {
            const double now = double(frame) / hz;
            if (!second && now >= .043) {
                glide.push(5, -40, .043);
                second = true;
            }
            const auto delta = glide.step(now);
            check(delta.y <= 0 && delta.y > -24, "Wheel velocity jumped or reversed");
            travel = travel + delta;
            if (now > .20 && now < .6) {
                check(glide.coasting(now) && delta.y < 0 && -delta.y < previousSpeed,
                      "Flick must coast and gradually slow down");
                previousSpeed = -delta.y;
            }
        }
        if (!reference) reference = travel.y;
        check(!glide.active() && travel.y < singleNotch * 2.15f &&
              approx(travel.y, reference) && approx(travel.x * 8, -travel.y * WheelGlide::horizontalScale),
              "Wheel momentum changed with display cadence or axis");
    }
    {
        WheelGlide glide;
        glide.push(0, -40, 0);
        const float early = glide.step(.025).y;
        check(early < 0 && early > singleNotch && approx(early + glide.step(.8).y, singleNotch),
              "One slow notch must land precisely at base speed");
        // Sustained rapid spin accelerates significantly beyond 5 single notches.
        Vec2 spin{};
        for (int i = 0; i < 5; ++i) {
            glide.push(0, -40, 1.0 + i * 0.035);
            spin = spin + glide.step(1.0 + i * 0.035 + 0.016);
        }
        spin = spin + glide.step(3.0);
        check(!glide.active() && spin.y < -300.f, "Rapid spin did not accelerate enough");
        // Strictly proportional to system scroll speed (linear in input deltas).
        auto runBurst = [](float scale) {
            WheelGlide g;
            Vec2 sum{};
            for (int i = 0; i < 4; ++i) {
                const double t = i * 0.04;
                g.push(10.f * scale, -40.f * scale, t);
                sum = sum + g.step(t + 0.016);
            }
            return sum + g.step(2.0);
        };
        const Vec2 baseBurst = runBurst(1.0f);
        const Vec2 scaledBurst = runBurst(2.5f);
        check(approx(scaledBurst.x, baseBurst.x * 2.5f, .05f) &&
              approx(scaledBurst.y, baseBurst.y * 2.5f, .05f),
              "Wheel scroll must stay proportional to system delta scale");
        glide.push(0, -40, 4.0);
        glide.push(0, -40, 4.001);
        check(glide.step(4.2).y < 0 && glide.coasting(4.2), "Missing wheel momentum");
        glide.push(0, 40, 4.21);
        const float reversed = glide.step(4.23).y;
        check(reversed > 0 && !glide.coasting(4.23) && approx(reversed + glide.step(5.2).y, -singleNotch) &&
              !glide.active(), "Reversal kept old momentum or lost travel after a stalled frame");
    }
    auto wheel = [](ElasticScrollEngine& engine, ScrollPhase phase, float dy, double now, float dx = 0) {
        auto event = InputEvent::signal(InputEvent::Scroll);
        event.dx = dx; event.dy = dy; event.phase = phase; event.precise = true;
        return engine.handle(event, now);
    };
    auto metrics = [](float y, bool up = false, bool down = false) {
        return PageScrollMetrics{y, 2400, 800, up, down, true, false, 1, 1};
    };
    {
        // A display stall can deliver a drag in a single packet. The same
        // distance must lead to the same gap and the same timed return.
        auto travel = [&](int packets, int frames, float sign) {
            ElasticScrollEngine surface;
            surface.updateMetrics(metrics(sign > 0 ? 0 : 1600), true, 0);
            auto input = InputEvent::signal(InputEvent::Scroll);
            input.precise = input.inferredWheelPhase = true;
            input.phase = ScrollPhase::Began;
            surface.handle(input, 0);
            input.phase = ScrollPhase::Changed;
            input.dy = sign * 1536.f / packets;
            for (int i = 1; i <= packets; ++i)
                surface.handle(input, double(i) / packets);
            const float held = sign * surface.overscrollY();
            surface.stepAnimation(1.05);
            check(held > 0 && sign * surface.overscrollY() == held, "No drift while a pull is held");
            input.phase = ScrollPhase::Ended;
            input.dy = 0;
            surface.handle(input, 1.06);
            for (int i = 1; i <= frames; ++i)
                surface.stepAnimation(1.06 + .085 * i / frames);
            return sign * surface.overscrollY();
        };
        const float reference = travel(1, 1, 1);
        check(reference > 0 && approx(travel(128, 19, -1), reference) &&
              approx(travel(256, 7, 1), reference), "Packet splits and frame pacing preserve travel");
    }
    for (bool inferred : {true, false}) {
        ElasticScrollEngine surface;
        surface.updateMetrics(metrics(1600), true, 0);
        auto input = InputEvent::signal(InputEvent::Scroll);
        input.precise = true;
        input.inferredWheelPhase = inferred;
        input.phase = ScrollPhase::Began;
        surface.handle(input, 0);
        input.phase = ScrollPhase::Changed;
        input.dy = -40;
        surface.handle(input, .01);
        const float held = surface.overscrollY();
        surface.stepAnimation(.09);
        check(held < 0 && surface.overscrollY() == held, "A short delivery gap must not release the edge");
        surface.stepAnimation(1);
        check(inferred ? !surface.isElasticInteractionActive() : surface.overscrollY() == held,
              "Missing wheel end recovers without interrupting a stationary native finger");
    }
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
        check(approx(atRelease, beforeRelease) && monotonic.overscrollY() <= atRelease,
              "Recoil keeps the release point and never grows on the next display frame");
    }

    // Virtualized touchpads can emit a whole detent without contact phases.
    // The wheel still springs at both edges, including the Start Page.
    {
        ElasticScrollEngine discrete;
        auto impulse = [&](float delta, double now) {
            auto event = InputEvent::signal(InputEvent::Scroll);
            event.dy = delta;
            return discrete.handle(event, now);
        };
        discrete.updateMetrics(metrics(0), true, 1);
        check(impulse(40, 1.01).consumed && discrete.overscrollY() > 10 && discrete.isAnimatingRubberBand(),
              "A discrete outward wheel impulse springs at the top");
        discrete.stepAnimation(1.8);
        check(!discrete.isOverscrolling(), "A discrete wheel impulse settles without contact phases");
        auto page = metrics(1600);
        page.synchronousPosition = true;
        discrete.updateMetrics(page, true, 2);
        check(impulse(-40, 2.01).consumed && discrete.overscrollY() < -10,
              "A discrete wheel impulse springs at the synchronous bottom edge");
        check(!impulse(40, 2.02).consumed, "Reversing a discrete wheel still scrolls the page");
        discrete.resetImmediately();
        for (float distance : {40.f, 42.f}) {
            discrete.updateMetrics(metrics(1600), true, 2.1);
            auto tick = InputEvent::signal(InputEvent::Scroll);
            tick.phase = ScrollPhase::Changed;
            tick.dy = -distance;
            check(discrete.handle(tick, 2.11).consumed && discrete.overscrollY() < -10,
                  "A mouse wheel without a begin phase stretches the page");
            discrete.stepAnimation(2.95);
            check(!discrete.isElasticInteractionActive(), "A missing mouse wheel end cannot leave a held gap");
        }
        discrete.updateMetrics(metrics(400), true, 3);
        check(!impulse(40, 3.01).consumed && approx(discrete.estimatedScrollY(), 360),
              "Discrete wheel movement inside a page stays ordinary bounded scroll");
    }

    // The Windows host supplies an idle Ended. A steady or slowing stream
    // must stay attached until that event, including when a return is caught.
    {
        ElasticScrollEngine virtualWheel;
        virtualWheel.updateMetrics(metrics(1600), true, 1.0);
        auto send = [&](ScrollPhase phase, float delta, double time) {
            auto event = InputEvent::signal(InputEvent::Scroll);
            event.dy = delta;
            event.phase = phase;
            event.precise = event.inferredWheelPhase = true;
            return virtualWheel.handle(event, time);
        };
        send(ScrollPhase::Began, 0, 1.0);
        // A normal short pull still has exactly the original resistance.
        for (int frame = 1; frame <= 10; ++frame)
            send(ScrollPhase::Changed, -10, 1.0 + frame * .015);
        check(approx(std::abs(virtualWheel.overscrollY()), ElasticScrollEngine::hyperbolicElasticDelta(100, 800)),
              "An inferred short wheel pull keeps the original stretch amplitude");
        send(ScrollPhase::Ended, 0, 1.21);
        virtualWheel.stepAnimation(2.0);
        send(ScrollPhase::Began, 0, 2.1);
        float previous = 0;
        for (int frame = 1; frame <= 144; ++frame) {
            const double now = 2.1 + frame / 120.0;
            check(send(ScrollPhase::Changed, -1, now).consumed, "Slow pull stays at the edge");
            virtualWheel.stepAnimation(now);
            const float current = std::abs(virtualWheel.overscrollY());
            check(current > previous && !virtualWheel.isAnimatingRubberBand(),
                  "Constant wheel input stays attached past the old cutoff");
            previous = current;
        }
        send(ScrollPhase::Ended, 0, 3.31);
        virtualWheel.stepAnimation(3.33);
        const float live = std::abs(virtualWheel.overscrollY());
        send(ScrollPhase::Began, 0, 3.331);
        send(ScrollPhase::Changed, -.5f, 3.34);
        const float caught = std::abs(virtualWheel.overscrollY());
        check(caught > live && caught <= live + .5f && !virtualWheel.isAnimatingRubberBand(),
              "A fractional delta regrabs the visible spring without a jump");
        send(ScrollPhase::Changed, 5, 3.36);
        check(approx(std::abs(virtualWheel.overscrollY()), caught - 5),
              "Reversal retracts the visible stretch immediately");
        check(!send(ScrollPhase::Changed, 100, 3.40).consumed,
              "Reversal past the edge resumes document scrolling");
        send(ScrollPhase::Ended, 0, 3.41);
        virtualWheel.updateMetrics(metrics(1600), true, 4.0);
        send(ScrollPhase::Began, 0, 4.1);
        send(ScrollPhase::Changed, -200, 4.11);
        const float firstPull = std::abs(virtualWheel.overscrollY());
        for (int frame = 1; frame <= 20; ++frame)
            send(ScrollPhase::Changed, frame % 2 ? -10 : -25, 4.11 + frame * .02);
        send(ScrollPhase::Changed, -3000, 4.52);
        const float strongerPull = std::abs(virtualWheel.overscrollY());
        check(firstPull > 46 && strongerPull > firstPull && strongerPull < 80 &&
              !virtualWheel.isAnimatingRubberBand(),
              "A large packet alone cannot release a pull");
        send(ScrollPhase::Ended, 0, 4.53);
        virtualWheel.stepAnimation(4.56);
        check(virtualWheel.isAnimatingRubberBand() && std::abs(virtualWheel.overscrollY()) < strongerPull,
              "Releasing the stronger pull smoothly starts the spring");
        virtualWheel.stepAnimation(5.3);
        send(ScrollPhase::Began, 0, 5.4);
        for (int i = 1; i <= 12; ++i)
            send(ScrollPhase::Changed, i % 2 ? -18 : -30, 5.4 + i * .025);
        check(!virtualWheel.isAnimatingRubberBand(), "Varying direct pull follows the wheel past 160 ms");
        for (int i = 1; i <= 4; ++i)
            send(ScrollPhase::Changed, -float(8 - i), 5.7 + i * .025);
        const float slowed = std::abs(virtualWheel.overscrollY());
        virtualWheel.stepAnimation(5.83);
        check(!virtualWheel.isAnimatingRubberBand() && approx(std::abs(virtualWheel.overscrollY()), slowed),
              "Slowing down keeps the current stretch until release");
        send(ScrollPhase::Changed, -1, 5.84);
        check(std::abs(virtualWheel.overscrollY()) > slowed, "Small continued movements remain responsive");
        send(ScrollPhase::Cancelled, 0, 5.85);
        virtualWheel.stepAnimation(6.65);
        check(!virtualWheel.isElasticInteractionActive(), "Cancelled wheel gesture settles");

        // Pull all the way down, including crossing into the bottom edge.
        // A full detent arriving every 12 ms used to start a return while
        // the user was still pulling and lose most of the visible distance.
        for (int mode = 0; mode < 3; ++mode) {
            virtualWheel.resetImmediately();
            virtualWheel.updateMetrics(metrics(mode == 0 ? 1200 : 1600), true, 7);
            send(ScrollPhase::Began, 0, 7);
            float last = 0, halfway = 0;
            for (int i = 0; i < 105; ++i) {
                const double t = 7 + (i / 3) * .036;
                const float dy = mode == 0 ? 30.f : mode == 1 ? 40.f : std::min(48.f, 3.f + i);
                send(ScrollPhase::Changed, -dy, t);
                virtualWheel.stepAnimation(t);
                const float extent = -virtualWheel.overscrollY();
                check(extent >= last && !virtualWheel.isAnimatingRubberBand(),
                      "Continued downward input never retracts the bottom edge");
                last = extent;
                if (i == 50) halfway = extent;
            }
            check(last > halfway + 1.f && last < 80, "The final half of the pull remains visible");
            send(ScrollPhase::Changed, 12, 8.27);
            check(approx(-virtualWheel.overscrollY(), last - 12), "Reversing a full pull responds immediately");
            send(ScrollPhase::Changed, -1, 8.28);
            check(-virtualWheel.overscrollY() > last - 12 && -virtualWheel.overscrollY() < last - 11,
                  "Regrab retains the visible displacement of a full pull");
            send(ScrollPhase::Ended, 0, 8.29);
            virtualWheel.stepAnimation(9.2);
            check(!virtualWheel.isElasticInteractionActive(), "A released full pull returns to rest");
        }

        // A fast flick followed by a long OS-generated tail must not pin
        // the page against the limit, even with no Ended for a full second.
        for (int hz : {60, 120, 240, 360}) {
            virtualWheel.resetImmediately();
            virtualWheel.updateMetrics(metrics(1600), true, 7.0);
            send(ScrollPhase::Began, 0, 7.0);
            for (int i = 1; i <= 10; ++i)
                send(ScrollPhase::Changed, -40, 7.0 + i * .01);
            const float peak = std::abs(virtualWheel.overscrollY());
            check(peak > 50 && peak < 80, "Flick retains a visible resisted peak");
            for (int i = 1; i <= hz; ++i) {
                const double t = double(i) / hz;
                const float tail = float(3200 * std::exp(-5 * t) / hz);
                check(send(ScrollPhase::Changed, -tail, 7.1 + t).consumed, "Coast stays on the edge");
                virtualWheel.stepAnimation(7.1 + t);
                if (i == hz/5) check(std::abs(virtualWheel.overscrollY()) < peak * .75f,
                                      "The page is already returning during the tail");
            }
            const float remaining = std::abs(virtualWheel.overscrollY());
            check(remaining < 2, "A long inertial tail cannot hold the page stretched");
            send(ScrollPhase::Changed, -50, 8.11);
            virtualWheel.stepAnimation(8.14);
            check(std::abs(virtualWheel.overscrollY()) > remaining, "New pressure still drives the spring");
            auto reverse = send(ScrollPhase::Changed, 40, 8.15);
            check(!reverse.consumed && reverse.residualDeltaY && *reverse.residualDeltaY < 40 &&
                  *reverse.residualDeltaY > 0, "Reversal unwraps the live spring and scrolls the remainder");
            send(ScrollPhase::Ended, 0, 8.16);
        }
    }

    // ElasticScrollEngineTests: forward and inverse hyperbolic elasticity.
    for (float force : {-900.f, -300.f, -25.f, 25.f, 300.f, 900.f}) {
        const float stretch = ElasticScrollEngine::hyperbolicElasticDelta(force, 800);
        check(approx(ElasticScrollEngine::hyperbolicReboundDelta(stretch, 800), force, .02f), "Hyperbolic elasticity round-trips signed force");
    }
    check(approx(ElasticScrollEngine::hyperbolicElasticDelta(100, 100, .55f), 35.48387f), "WebKit hyperbolic coefficient");
    check(approx(ElasticScrollEngine::hyperbolicElasticDelta(100, 100), 32.43243f), "Reduced browser edge stretch");
    const float peak = ElasticScrollEngine::elasticDelta(0, 1600, .08);
    check(peak < -10 && std::abs(ElasticScrollEngine::elasticDelta(0, 1600, .8)) < .1f,
          "Time-domain bounce is signed and fades to zero");
    check(metrics(0).isAtTopEdge() && !metrics(0, true).isAtTopEdge() && metrics(1600).isAtBottomEdge(), "Page and inner-scroller edge detection");

    ElasticScrollEngine engine;
    engine.updateMetrics(metrics(300), true, 1);
    wheel(engine, ScrollPhase::Began, 0, 1.01);
    check(!wheel(engine, ScrollPhase::Changed, -100, 1.02).consumed && approx(engine.estimatedScrollY(), 400), "Predictive estimate uses original wheel sign");
    engine.updateMetrics(metrics(300), false, 1.025);
    check(approx(engine.estimatedScrollY(), 400), "Stale pre-event telemetry never resets estimate");
    engine.updateMetrics(metrics(396), true, 1.03);
    check(approx(engine.estimatedScrollY(), 396), "Small fresh direct-touch correction resyncs estimate");
    engine.resetImmediately();

    engine.updateMetrics(metrics(0), true, 2);
    wheel(engine, ScrollPhase::Began, 0, 2.01);
    check(wheel(engine, ScrollPhase::Changed, 200, 2.018).consumed && engine.overscrollY() > 10, "Direct top pull is consumed as visual stretch");
    const float pull = engine.overscrollY();
    check(wheel(engine, ScrollPhase::Changed, -6, 2.026).consumed && approx(engine.overscrollY(), pull - 6), "Same-gesture reversal unwinds the visual stretch one-to-one");
    const auto residual = wheel(engine, ScrollPhase::Changed, -200, 2.034);
    check(!residual.consumed && residual.residualDeltaY && approx(*residual.residualDeltaY, -(200 - (pull - 6))) && approx(engine.overscrollY(), 0),
          "Crossing stretch zero forwards only the residual wheel delta");
    engine.resetImmediately();
    engine.updateMetrics(metrics(1600), true, 3);
    wheel(engine, ScrollPhase::Began, 0, 3.01);
    check(wheel(engine, ScrollPhase::Changed, -200, 3.018).consumed && approx(engine.overscrollY(), -pull), "Bottom stretch mirrors the top");
    wheel(engine, ScrollPhase::Ended, 0, 3.026);
    check(engine.isAnimatingRubberBand(), "Finger release launches spring recoil");
    engine.stepAnimation(4);
    check(!engine.isOverscrolling() && !engine.isAnimatingRubberBand(), "Released stretch settles at zero");

    engine.resetImmediately();
    engine.updateMetrics(metrics(25), true, 5);
    wheel(engine, ScrollPhase::Began, 0, 5.01);
    auto crossing = wheel(engine, ScrollPhase::Changed, 60, 5.018);
    check(!crossing.consumed && crossing.residualDeltaY && approx(*crossing.residualDeltaY, 25) && engine.overscrollY() > 0,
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
              approx(*crossing.residualDeltaY, top ? 20.f : -20.f) &&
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
            check(!flip.consumed && flip.residualDeltaY && approx(*flip.residualDeltaY, -sign * 96),
                  "Start Page must forward only the distance between edges");
            page.scrollY = sign > 0 ? 96.f : 0.f;
            engine.updateMetrics(page, true, 8.50);
            engine.stepAnimation(8.50);
            check(approx(engine.overscrollY(), -sign * ElasticScrollEngine::hyperbolicElasticDelta(40, 800)),
                  "Opposite edge must stretch in the same frame and survive the old recoil");
        }
        engine.resetImmediately();
        PageScrollMetrics page{sign > 0 ? 0.f : 96.f, 896, 800};
        page.synchronousPosition = true;
        engine.updateMetrics(page, true, 8.6);
        wheel(engine, ScrollPhase::MomentumBegan, sign * 36.f, 8.61);
        engine.stepAnimation(8.63);
        auto back = wheel(engine, ScrollPhase::MomentumChanged, -sign * 130.f, 8.64);
        check(back.residualDeltaY && approx(*back.residualDeltaY, -sign * 96.f) &&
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
        check(!back.consumed && back.residualDeltaY && approx(*back.residualDeltaY, -sign * 73.f) &&
              approx(engine.overscrollY(), -sign * ElasticScrollEngine::hyperbolicElasticDelta(10, 800)),
              "Re-touch must preserve the visual position and cancel the detached spring");
    }

    engine.resetImmediately();
    auto scaled = metrics(100);
    scaled.pageZoomFactor = 1.25f; scaled.pageScale = 2;
    engine.updateMetrics(scaled, true, 9);
    check(approx(engine.metrics().viewportHeight, 1000) && approx(engine.estimatedScrollY(), 250) && approx(engine.metrics().maxScrollY(), 5000),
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
    check(approx(total, -760, .1f) && began == 1 && ended == 1 && !engine.isAnimatingKeyboardScroll(), "Space glide reaches one WebKit page step with balanced gesture phases");
    for (bool line : {false, true}) {
        engine.resetImmediately();
        engine.updateMetrics(metrics(300), true, 10.5);
        engine.triggerSpaceScroll(-1, false, false, line, 10.5);
        const double at = line ? 10.56 : 10.62;
        engine.stepAnimation(at - .001);
        const auto before = engine.estimatedScrollY();
        engine.triggerSpaceScroll(-1, true, false, line, at);
        const auto middle = engine.estimatedScrollY();
        engine.stepAnimation(at + .001);
        const auto after = engine.estimatedScrollY();
        check(middle > before && approx((after - middle) / (middle - before), 1, .06f),
              "Key repeat must keep the in-flight velocity");
        engine.interruptKeyboardScroll();
        engine.stepAnimation(10.98);
        check(approx(engine.estimatedScrollY(), after), "Interrupted keyboard motion must stay stopped");
    }
    for (int sign : {-1, 1}) {
        const float edge = sign > 0 ? 0.f : 1600.f;
        for (bool line : {false, true}) {
            const float room = line ? 20.f : 180.f;
            engine.resetImmediately();
            engine.updateMetrics(metrics(edge + sign * room), true, 11);
            total = 0;
            began = ended = 0;
            engine.triggerSpaceScroll(sign, false, false, line, 11);
            engine.stepAnimation(11.04);
            check(sign * total > (line ? 9.f : 50.f), "Keyboard scroll brakes before reaching the edge");
            engine.stepAnimation(11.10);
            check(approx(total, sign * room) && began == 1 && ended == 1 && !engine.isOverscrolling(),
                  "Edge crossing sends only the remaining distance and waits for the page");
            engine.updateMetrics(metrics(edge), true, 11.12);
            engine.stepAnimation(11.12);
            engine.stepAnimation(11.17);
            check(sign * engine.overscrollY() > 3, "Keyboard impact must carry speed into the rebound");
            engine.triggerSpaceScroll(sign, true, false, line, 11.18);
            engine.stepAnimation(11.9);
            check(!engine.isElasticInteractionActive() && ended == 1, "Holding a key must not restart an edge bounce");
            engine.triggerSpaceScroll(sign, true, false, line, 12);
            check(!engine.isAnimatingRubberBand(), "Key repeat rearmed at the same edge");
            engine.triggerSpaceScroll(sign, false, false, line, 12.1);
            // Key dispatch and the next animation tick can share a run-loop turn.
            engine.stepAnimation(12.100010);
            check(engine.isAnimatingRubberBand(), "The first tick mistook a launching keyboard bounce for rest");
            engine.stepAnimation(12.15);
            check(sign * engine.overscrollY() > 5 && ended == 1, "A fresh key tap at the edge must bounce without a wheel event");
            engine.triggerSpaceScroll(-sign, false, false, line, 12.16);
            engine.stepAnimation(12.5);
            check(!engine.isOverscrolling() && approx(total, sign * (room - (line ? 40.f : 760.f))) &&
                  began == 2 && ended == 2, "The opposite key must immediately scroll away from the edge");
        }
    }
    engine.resetImmediately();
    engine.updateMetrics(metrics(1600, false, true), true, 13);
    total = 0;
    engine.triggerSpaceScroll(-1, false, false, true, 13);
    engine.stepAnimation(13.14);
    check(approx(total, -40) && !engine.isAnimatingRubberBand(), "An inner scroller owns the arrow key at the document edge");
    engine.updateMetrics(metrics(20), true, 13.2);
    engine.triggerSpaceScroll(1, false, false, true, 13.2);
    engine.stepAnimation(13.3);
    engine.stepAnimation(13.6);
    check(!engine.isElasticInteractionActive(), "A blocked keyboard scroll cannot bounce the page");
    engine.reducedMotion = true;
    engine.updateMetrics(metrics(0), true, 14);
    engine.triggerSpaceScroll(1, false, false, true, 14);
    check(!engine.isAnimatingRubberBand(), "Reduced Motion bypasses keyboard rebound");
    check(!wheel(engine, ScrollPhase::Began, 30, 14.01).consumed && !engine.isOverscrolling(), "Reduced Motion bypasses elastic overscroll");
}
