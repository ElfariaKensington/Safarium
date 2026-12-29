#pragma once

#include "pull_refresh.hpp"
#include <stdexcept>

inline void runRefreshInterruptionTests() {
    using namespace safarium;
    using Phase = lg::ScrollPhase;
    PullRefreshMetrics edge;
    edge.atTop = edge.nativeElasticity = edge.reloadable = true;
    edge.scrollY = 0;
    PullRefreshController controller;
    int requests = 0;
    controller.onTriggerRefresh = [&] { ++requests; return true; };
    auto send = [&](Phase phase, float dy, double now) {
        auto event = lg::InputEvent::signal(lg::InputEvent::Scroll);
        event.precise = phase != Phase::Unspecified;
        event.dy = dy; event.phase = phase;
        return controller.input(event, edge, now);
    };
    auto ensureIdle = [&] {
        if (controller.isActive() || controller.overscrollOffset() != 0 ||
            controller.displayState().kind != PullRefreshDisplayState::Kind::hidden)
            throw std::runtime_error("Released input displaced an idle page");
    };
    // A renderer error or a timeout can end the load while the original
    // fingers are still on the trackpad. No subsequent packet can revive it.
    for (bool error : {true, false}) {
        controller.resetImmediately();
        requests = 0;
        send(Phase::Began, 600, 0);
        controller.notifyPageLoadingStateChanged(true, .02);
        if (error) controller.notifyRefreshTerminated();
        controller.step(46);
        controller.step(47);
        ensureIdle();
        send(Phase::Changed, 180, 47.01);
        send(Phase::Ended, 0, 47.02);
        controller.step(48);
        ensureIdle();
        if (requests != 1 || controller.isOwningGesture())
            throw std::runtime_error("A failed load retained ownership of the next gesture");
    }
    controller.resetImmediately();
    requests = 0;
    for (int i = 0; i < 6; ++i) send(Phase::Unspecified, 1, i * .02);
    controller.cancelInteraction(.12);
    controller.step(1);
    ensureIdle();
    if (requests) throw std::runtime_error("Losing focus fired a suspended wheel pull");

    // A late momentum tail after a reversal can move the page, but cannot
    // make an already hidden indicator reappear.
    send(Phase::Began, 52, 2);
    send(Phase::Changed, -36, 2.01);
    send(Phase::Ended, 0, 2.02);
    send(Phase::MomentumBegan, 80, 2.03);
    for (int i = 1; i < 120; ++i) {
        controller.step(2.03 + i / 120.);
        lg::DrawList frame;
        controller.draw({}, frame, {0, 52, 1000, 800}, lg::Vec4::hex(0xffffff));
        if (!frame.images.empty()) throw std::runtime_error("Momentum brought back a hidden spinner");
    }
    send(Phase::MomentumEnded, 0, 3.04);
    ensureIdle();
    if (requests) throw std::runtime_error("A reversed pull reloaded the page");

    send(Phase::Began, 16, 3.1);
    send(Phase::Ended, 0, 3.11);
    send(Phase::MomentumBegan, 90, 3.12);
    controller.step(3.17);
    if (controller.overscrollOffset() <= 40) throw std::runtime_error("Missing outward rebound");
    const float preview = controller.displayState().progress;
    send(Phase::MayBegin, 0, 3.18);
    send(Phase::Began, 5, 3.19);
    if (controller.displayState().progress > preview + .001f)
        throw std::runtime_error("Catching inertia flashed the hidden preview");
    send(Phase::Cancelled, 0, 3.20);
    controller.step(3.99);
    ensureIdle();

    // Handle a stream that goes straight from contact to momentum without
    // receiving a separate finger-up packet.
    send(Phase::Began, 45, 4);
    send(Phase::MomentumBegan, 40, 4.04);
    send(Phase::MomentumEnded, 0, 4.4);
    controller.step(5.5);
    ensureIdle();
    if (requests || controller.isOwningGesture())
        throw std::runtime_error("Momentum retained a contact with no explicit end");

    // An input stream passed through to the document during dismissal
    // remains its property even if the drag outlives the animation.
    send(Phase::Began, 600, 6);
    send(Phase::Ended, 0, 6.01);
    controller.notifyPageLoadingStateChanged(true, 6.02);
    controller.notifyPageLoadingStateChanged(false, 6.03);
    send(Phase::Began, -12, 6.04);
    controller.step(7.5);
    send(Phase::Changed, 550, 7.6);
    send(Phase::Ended, 0, 7.61);
    ensureIdle();
    if (requests != 1) throw std::runtime_error("Handoff rearmed a second reload");

    // Taking back part of a large pull, or a few opposite samples in its
    // momentum tail, must not be interpreted as a new document scroll.
    using Kind = PullRefreshResult::Kind;
    controller.resetImmediately();
    requests = 0;
    send(Phase::Began, 600, 8);
    const auto dark = lg::Vec4::hex(0x2e2e30), light = lg::Vec4::hex(0xffffff);
    if (controller.canvasColor(dark) != dark) throw std::runtime_error("Wrong initial canvas");
    controller.notifyPageLoadingStateChanged(true, 8.01);
    const auto peak = controller.overscrollOffset();
    if (send(Phase::Changed, -2, 8.02).kind != Kind::consume ||
        controller.overscrollOffset() != peak - 2 || controller.isScrollingDuringRefresh())
        throw std::runtime_error("Reversal inside the pull released the outgoing page");
    send(Phase::Ended, 0, 8.03);
    if (send(Phase::MomentumBegan, 22, 8.04).kind != Kind::consume ||
        send(Phase::MomentumChanged, -1, 8.05).kind != Kind::consume)
        throw std::runtime_error("Pull momentum leaked to the incoming document");
    send(Phase::MomentumEnded, 0, 8.06);
    if (send(Phase::Began, -2, 8.07).kind != Kind::passThrough || requests != 1)
        throw std::runtime_error("A new scroll could not interrupt the reload");
    if (controller.canvasColor(light) != dark)
        throw std::runtime_error("Released document cover changed the gap color");
    send(Phase::Ended, 0, 8.08);
    controller.step(9);
    ensureIdle();
    if (controller.canvasColor(light) != light)
        throw std::runtime_error("Previous pull tinted the incoming document");

    for (float extra : {0.f, 15.f}) {
        controller.resetImmediately();
        requests = 0;
        send(Phase::Began, 680, 10);
        const auto result = send(Phase::Changed, -controller.overscrollOffset() - extra, 10.01);
        if (result.kind != (extra ? Kind::forwardResidual : Kind::consume) ||
            result.deltaY != -extra || requests != 1)
            throw std::runtime_error("Reversal did not preserve the scroll beyond the gap");
        send(Phase::Ended, 0, 10.02);
        controller.step(10.03);
        ensureIdle();
    }

    // Grabbing a still-visible gap from the top can't scroll the document
    // any higher. It must remain attached without requesting a second load.
    for (bool completed : {false, true}) {
        controller.resetImmediately();
        requests = 0;
        send(Phase::Began, 600, 11);
        send(Phase::Ended, 0, 11.01);
        controller.notifyPageLoadingStateChanged(true, 11.03);
        if (completed) controller.notifyPageLoadingStateChanged(false, 11.04);
        controller.step(11.13);
        const auto gap = controller.overscrollOffset();
        send(Phase::MayBegin, 0, 11.13);
        send(Phase::Began, 40, 11.13);
        send(Phase::Changed, 150, 11.14);
        if (controller.isScrollingDuringRefresh() || controller.overscrollOffset() <= gap)
            throw std::runtime_error("Catching a spinner released the outgoing page");
        send(Phase::Ended, 0, 11.15);
        if (!completed) controller.notifyPageLoadingStateChanged(false, 11.18);
        controller.step(12.4);
        ensureIdle();
        if (requests != 1) throw std::runtime_error("Catching a spinner reloaded twice");
    }
}
