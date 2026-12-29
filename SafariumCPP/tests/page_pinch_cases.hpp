#pragma once

#include "page_pinch.hpp"
#include <cmath>
#include <stdexcept>

inline void runPagePinchTests() {
    using namespace safarium;
    using namespace lg;
    using Stage = OverviewPinchUpdate::Stage;
    auto check = [](bool good, const char* message) {
        if (!good) throw std::runtime_error(message);
    };
    auto near = [](float a, float b) { return std::abs(a - b) < .001f; };
    auto matching = [&](Rect a, Rect b) { return near(a.x, b.x) && near(a.y, b.y) && near(a.w, b.w) && near(a.h, b.h); };
    PagePinchCoordinator pinch;
    PagePinchContext ctx;
    ctx.mainPane = {0, 0, 1200, 800};
    ctx.fullPage = {0, 52, 1200, 748};
    ctx.card = {150, 128, 300, 235};
    ctx.cardIndex = 2;
    double now = 1;
    auto step = [&](ScrollPhase phase, float mag, double dt = .008) {
        InputEvent event = InputEvent::signal(InputEvent::Magnify);
        event.phase = phase;
        event.magnification = mag;
        event.x = 420; event.y = 300;
        now += dt;
        return pinch.handle(event, ctx, now);
    };

    // WindowLayoutInvariantTests and StabilityRegressionTests: boundary, inverse and optical shape.
    check(PagePinchCoordinator::rubberBand(0, 100) == 0 &&
          near(PagePinchCoordinator::rubberBand(100, 100), 35.48387f), "Rubber-band resistance matches Swift");
    for (float value : {.01f, .05f, .15f, .4f, 1.f, 2.5f}) {
        const float offset = PagePinchCoordinator::rubberBand(value, PagePinchCoordinator::kOvershootDimension);
        check(near(PagePinchCoordinator::inverseRubberBand(offset, PagePinchCoordinator::kOvershootDimension), value),
              "Inverse rubber-band returns original displacement");
        check(near(PagePinchCoordinator::overshootScale(-value), 1.f - offset), "Overshoot scale follows the resistance curve");
    }
    const float minimum = ctx.card.w / ctx.fullPage.w;
    check(matching(PagePinchCoordinator::pinchFrame(1, 0, ctx.fullPage, ctx.card), ctx.fullPage) &&
          matching(PagePinchCoordinator::pinchFrame(minimum, 1, ctx.fullPage, ctx.card), ctx.card),
          "Pinch geometry lands exactly on page/card endpoints");
    float lastTop = ctx.fullPage.y;
    for (int i = 1; i <= 40; ++i) {
        float t = i / 40.f;
        auto frame = PagePinchCoordinator::pinchFrame(1.f - t * (1.f - minimum), t, ctx.fullPage, ctx.card);
        check(frame.y >= lastTop && frame.y <= ctx.card.y + .001f, "Pinching keeps top edge between page and card");
        lastTop = frame.y;
    }
    check(near(PagePinchCoordinator::unitVelocity(50, {0,0,100,100}, {0,0,200,100}, 4), .5f) &&
          PagePinchCoordinator::unitVelocity(-1000, {0,0,100,100}, {0,0,200,100}, 4) == -6,
          "Spring handoff normalizes width velocity and clamps reverse speed");

    auto result = step(ScrollPhase::Began, 0);
    check(result.forwardToPage && pinch.mode() == PagePinchMode::Undecided, "Fresh pinch primes Chromium until direction is known");
    result = step(ScrollPhase::Changed, -.002f);
    check(!result.forwardToPage && !result.overview && pinch.mode() == PagePinchMode::Undecided, "Sub-threshold magnification is swallowed");
    result = step(ScrollPhase::Changed, -.05f);
    check(result.overview && result.overview->stage == Stage::Begin && result.overview->opening &&
          matching(result.overview->frame, ctx.fullPage), "Base-scale inward pinch begins Overview at exact page frame");
    result = step(ScrollPhase::Changed, -.5f);
    check(result.overview && result.overview->stage == Stage::Update && result.overview->backdrop > .5f &&
          result.overview->frame.w < ctx.fullPage.w, "Overview follows continuous optical pinch");
    result = step(ScrollPhase::Ended, 0, .080);
    check(result.overview && result.overview->stage == Stage::Finish && result.overview->keepOpen &&
          matching(result.overview->frame, ctx.card) && !pinch.active(), "Past-midpoint paused inward pinch commits to card");

    step(ScrollPhase::Began, 0);
    step(ScrollPhase::Changed, -.05f);
    step(ScrollPhase::Changed, -.02f);
    result = step(ScrollPhase::Ended, 0, .080);
    check(result.overview && !result.overview->keepOpen && matching(result.overview->frame, ctx.fullPage),
          "Short paused inward pinch cancels back to page");

    ctx.overviewPresented = ctx.overviewOpenTarget = true;
    result = step(ScrollPhase::Began, 0);
    check(!result.forwardToPage, "Overview owns the gesture begin");
    result = step(ScrollPhase::Changed, -.04f);
    check(pinch.mode() == PagePinchMode::Swallow && !result.overview, "Inward pinch in Overview is swallowed");
    step(ScrollPhase::Ended, 0);
    step(ScrollPhase::Began, 0);
    result = step(ScrollPhase::Changed, .04f);
    check(result.overview && !result.overview->opening && result.overview->cardIndex == 2 &&
          matching(result.overview->frame, ctx.card), "Outward overview pinch begins from the selected card");
    step(ScrollPhase::Changed, .6f);
    result = step(ScrollPhase::Ended, 0, .080);
    check(result.overview && !result.overview->keepOpen && result.overview->cardIndex == 2,
          "Outward Overview pinch commits the targeted tab");

    // Follow one physical gesture through page size, a pause, and a reversal.
    auto contacts=[&](int count) {
        auto event=InputEvent::signal(InputEvent::GestureContacts);
        event.contactSource=GestureContactSource::PhysicalIndirect;event.contactCount=count;
        return pinch.handle(event,ctx,now+=.008);
    };
    contacts(2);
    step(ScrollPhase::Began, 0);
    step(ScrollPhase::Changed, .01f);
    result = step(ScrollPhase::Changed, .45f);
    const Rect halfway = result.overview.value().frame;
    result = step(ScrollPhase::Changed, .50f);
    const Rect stretched = result.overview.value().frame;
    check(stretched.w > 1.4f * ctx.fullPage.w && stretched.w < 1.5f * ctx.fullPage.w &&
          result.overview->backdrop == 0 && !result.forwardToPage,
          "Spreading beyond the page elastically enlarges the same overview surface");
    const float travel = (ctx.fullPage.w - stretched.w) / (ctx.fullPage.w - ctx.card.w);
    check(near(stretched.x, ctx.card.x * travel) &&
          near(stretched.y, ctx.fullPage.y + (ctx.card.y - ctx.fullPage.y) * travel),
          "The enlarged page keeps the grid's fixed point instead of recentering");
    result = step(ScrollPhase::Ended, 0, .12);
    check(pinch.active() && !result.overview, "A pause with two contacts holds the stretched page");
    result = step(ScrollPhase::Began, 0, .2);
    check(result.overview && matching(result.overview->frame, stretched), "Resuming a held pinch keeps the displayed frame");
    result = step(ScrollPhase::Changed, -.50f);
    check(result.overview && matching(result.overview->frame, halfway), "Reversing the same distance retraces the card path");
    result = step(ScrollPhase::Changed, -.60f);
    check(result.overview && result.overview->frame.w < ctx.card.w && result.overview->frame.w > .96f * ctx.card.w &&
          result.overview->backdrop == 1, "A tight inward pinch yields only slightly below the resting card");
    step(ScrollPhase::Ended, 0, .08);
    result = contacts(0);
    check(result.overview && result.overview->keepOpen && matching(result.overview->frame, ctx.card) &&
          !pinch.active(), "Lifting after a reversal settles back to the original card");

    // A split magnify sequence must not finish a live two-finger gesture.
    contacts(2);
    step(ScrollPhase::Began, 0);
    step(ScrollPhase::Changed, .01f);
    result = step(ScrollPhase::Changed, .40f);
    const float held = result.overview.value().backdrop;
    result = step(ScrollPhase::Cancelled, 0);
    check(pinch.active() && !result.overview, "Cancelling a magnify segment released a held card");
    const Rect smallerPage{0,52,960,608}, smallerCard{330,136,288,186};
    const auto resized = pinch.resizeOverview(smallerPage, smallerCard);
    check(resized && near(resized->backdrop, held) && resized->cardIndex == 2,
          "Resizing changed the held card or its progress");
    result = step(ScrollPhase::Began, 0, .08);
    check(result.overview && matching(result.overview->frame, resized->frame),
          "A new magnify segment used stale page geometry");
    step(ScrollPhase::Ended, 0, .08);
    result = contacts(0);
    check(!pinch.active() && result.overview && result.overview->stage == Stage::Finish &&
          matching(result.overview->frame, result.overview->keepOpen ? smallerCard : smallerPage),
          "The physical release did not land on the resized endpoint");

    ctx.overviewTransitioning = true;
    ctx.overviewOpenTarget = false;
    ctx.currentZoomRect = stretched;
    step(ScrollPhase::Began, 0);
    result = step(ScrollPhase::Changed, -.01f);
    check(result.overview && matching(result.overview->frame, stretched), "A new pinch catches the returning page without jumping");
    result = step(ScrollPhase::Ended, 0, .080);
    check(result.overview && !result.overview->keepOpen && near(result.overview->velocity, 0),
          "A paused stretched page returns to full size without stale velocity");
    // While the second card is expanding, the previous tab may still be
    // the selected one. Neither direction may zoom that document.
    ctx.nativePinchRouting = true;
    ctx.pageScale = 1.4f;
    for (float direction : {.025f, -.025f}) {
        result = step(ScrollPhase::Began, 0);
        check(!result.forwardToPage, "Overview regrab primed the previous tab");
        result = step(ScrollPhase::Changed, direction);
        check(!result.forwardToPage && result.overview && matching(result.overview->frame, stretched) &&
              result.overview->cardIndex == 2, "Regrabbing the expanding card zoomed the previous tab");
        step(ScrollPhase::Ended, 0, .08);
    }
    ctx.pageScale = 1.f;
    ctx.nativePinchRouting = false;
    ctx.overviewTransitioning = false;
    ctx.overviewPresented = ctx.overviewOpenTarget = false;

    // PinchAndScrollerRegressionTests: starting above 1x can never open Overview
    // on the same gesture, even after reaching Chromium's scale floor.
    ctx.pageScale = 1.4f;
    step(ScrollPhase::Began, 0);
    result = step(ScrollPhase::Changed, -.1f);
    check(result.forwardToPage && pinch.mode() == PagePinchMode::ChromiumZoom, "Pinching out while zoomed stays in Chromium");
    ctx.pageScale = 1;
    result = step(ScrollPhase::Changed, -.05f);
    check(result.overshootScale && *result.overshootScale < 1 && !result.overview && !result.forwardToPage,
          "Crossing 1x in a zoomed gesture enters cursor-anchored overshoot");
    result = step(ScrollPhase::Changed, .053f);
    check(!result.forwardToPage && result.overshootScale && near(*result.overshootScale, 1),
          "Overshoot reversal sits at 1x inside the hysteresis band");
    result = step(ScrollPhase::Changed, .03f);
    check(result.forwardToPage && pinch.mode() == PagePinchMode::ChromiumZoom && result.forwardMagnification > 0,
          "Outward reversal beyond hysteresis hands zoom back to Chromium");
    step(ScrollPhase::Ended, 0);
    check(!pinch.active(), "Gesture release clears the zoom mode");

    // Blink telemetry can lag the compositor by one or more ticks. Let the
    // crossing tick pass once, then begin overshoot even while its report lags.
    ctx.pageScale = 1.3f;
    step(ScrollPhase::Began, 0);
    step(ScrollPhase::Changed, -.04f);
    ctx.pageScale = 1.15f;
    step(ScrollPhase::Changed, -.1f);
    result = step(ScrollPhase::Changed, -.2f);
    check(result.forwardToPage && !result.overshootScale, "Estimated crossing tick is forwarded once to the compositor");
    result = step(ScrollPhase::Changed, -.03f);
    check(result.overshootScale && *result.overshootScale < 1.f, "Next inward tick enters overshoot despite plausible delayed telemetry");
    result = step(ScrollPhase::Ended, 0);
    check(result.resetPageScaleOnRelease, "Lagged scale is reset at overshoot release");
    ctx.pageScale = 1;

    // Native updates have known factors even while renderer reports lag.
    ctx.nativePinchRouting = true;
    result = step(ScrollPhase::Began, .25f);
    check(result.forwardToPage && near(result.forwardMagnification, .25f), "Forward initial pinch delta");
    result = step(ScrollPhase::Changed, -.15f);
    check(result.forwardToPage && !result.overshootScale, "Initial delta keeps a quick reversal above 1x");
    result = step(ScrollPhase::Changed, -.10f);
    check(result.overshootScale && near(*result.overshootScale,
          PagePinchCoordinator::overshootScale(1.25f * .85f * .90f - 1)),
          "Crossing accounts for the first pinch sample exactly once");
    step(ScrollPhase::Ended, 0);
    ctx.pageScale = 1.3f;
    step(ScrollPhase::Began, 0);
    step(ScrollPhase::Changed, -.04f);
    ctx.pageScale = 1.15f;
    step(ScrollPhase::Changed, -.1f);
    result = step(ScrollPhase::Changed, -.2f);
    const float remainder = 1.3f * .96f * .9f * .8f - 1.f;
    check(result.forwardToPage && near(result.forwardMagnification, -.2f) && result.overshootScale &&
          near(*result.overshootScale, PagePinchCoordinator::overshootScale(remainder)),
          "Native crossing forwards once and uses only the remainder for overshoot");
    result = step(ScrollPhase::Changed, -.03f);
    check(result.overshootScale && *result.overshootScale < 1.f, "Native routing enters overshoot without waiting for lagged telemetry");
    result = step(ScrollPhase::Ended, 0);
    check(result.resetPageScaleOnRelease, "Native lagged scale is reset at overshoot release");
    // Reverse quickly through 1x while the page still reports the peak zoom.
    ctx.pageScale = 1;
    step(ScrollPhase::Began, 0);
    step(ScrollPhase::Changed, .5f);
    step(ScrollPhase::Changed, .5f);
    ctx.pageScale = 2.25f;
    result = step(ScrollPhase::Changed, -.45f);
    check(result.forwardToPage && !result.overshootScale, "Keep native zoom above 1x");
    result = step(ScrollPhase::Changed, -.25f);
    const float residual = 2.25f * .55f * .75f - 1.f;
    check(result.overshootScale && near(*result.overshootScale, PagePinchCoordinator::overshootScale(residual)),
          "A stale high scale cannot hold the page at 1x");
    result = step(ScrollPhase::Changed, .1f);
    check(result.forwardToPage && near(result.forwardMagnification, residual + .1f - .008f),
          "Reversal spends only the unused part of the event on native zoom");
    step(ScrollPhase::Ended, 0);

    pinch.reset();
    ctx.pageScale = 1;
    ctx.currentOvershootScale = PagePinchCoordinator::overshootScale(-.08f);
    result = step(ScrollPhase::Began, .2f);
    check(result.overshootScale && near(*result.overshootScale, 1) &&
          result.forwardToPage && near(result.forwardMagnification, .2f - .08f - .008f),
          "The first sample of a spring regrab can carry the entire zoom");
    step(ScrollPhase::Ended, 0);

    // A second contact can arrive before the renderer has reported the
    // last zoom. Reversing must not open the tab grid or double-count travel.
    for (float report : {1.f, 1.1f, 1.21f}) {
        pinch.reset();
        ctx.pageScale = 1;
        ctx.currentOvershootScale = 1;
        step(ScrollPhase::Began, 0);
        step(ScrollPhase::Changed, .1f);
        step(ScrollPhase::Changed, .1f);
        step(ScrollPhase::Ended, 0);
        ctx.pageScale = report;
        step(ScrollPhase::Began, 0);
        result = step(ScrollPhase::Changed, -.15f);
        check(result.forwardToPage && !result.overview && !result.overshootScale,
              "A back-to-back pinch inherits the zoom still in flight");
        result = step(ScrollPhase::Changed, -.1f);
        check(result.overshootScale && near(*result.overshootScale,
              PagePinchCoordinator::overshootScale(1.21f * .85f * .90f - 1)),
              "Back-to-back pinches agree on the actual crossing");
        step(ScrollPhase::Ended, 0);
    }
    pinch.reset();
    ctx.nativePinchRouting = false;
    ctx.pageScale = 1;

    ctx.currentOvershootScale = .92f;
    result = step(ScrollPhase::Began, 0);
    check(result.overshootScale && near(*result.overshootScale, .92f) && !result.overview,
          "Beginning during spring catches the live overshoot scale without a jump");
    result = step(ScrollPhase::Changed, -.05f);
    check(result.overshootScale && *result.overshootScale < .92f, "Caught spring continues smoothly inward");
    result = step(ScrollPhase::Ended, 0, .080);
    check(result.overshootReleaseVelocity && near(*result.overshootReleaseVelocity, 0) && !pinch.active(),
          "A paused overshoot release discards stale velocity");
    ctx.currentOvershootScale = 1;
    PageOvershootSpring spring;
    spring.snap(.943f);
    spring.release(0);
    spring.observeViewport(1.139f, true);
    spring.step(1.f / 120);
    spring.observeViewport(1.f, true);
    spring.observeViewport(1.f, false);
    check(spring.returning && spring.value > .943f && spring.value < .95f,
          "An intermediate compositor report cannot cancel the release frame");
    spring.observeViewport(2.5f, false);
    check(!spring.returning && spring.value == 1,
          "A confirmed external zoom supersedes a returning pinch");
    spring.snap(.82f);
    spring.release(20.f);
    float current=spring.value;
    for(int i=0;i<70;++i) {
        spring.step(1.f/120);
        check(spring.value>=current&&spring.value<=1,"Source return stays monotonic and cannot overshoot 1x");
        current=spring.value;
    }
    check(near(spring.value,1),"Overshoot return must finish at identity");

    // A native .ended while both physical fingers remain down must preserve the held overshoot.
    ctx.currentOvershootScale=.91f;
    contacts(2);
    step(ScrollPhase::Began,0);step(ScrollPhase::Changed,-.04f);
    result=step(ScrollPhase::Ended,0);
    check(pinch.mode()==PagePinchMode::PageOvershoot&&!result.overshootReleaseVelocity,
          "A spurious magnify end must not return the page while the fingers remain down");
    step(ScrollPhase::Began,0);
    result=step(ScrollPhase::Changed,-.05f);
    check(result.overshootScale&&*result.overshootScale<.91f,"Resumed physical pinch retains the held displacement");
    step(ScrollPhase::Ended,0);
    result=contacts(0);
    check(result.overshootReleaseVelocity&&!pinch.active(),"Actual physical release springs to identity");
    ctx.currentOvershootScale = 1;

    ctx.pageConsumesPinchZoom = true;
    step(ScrollPhase::Began, 0);
    result = step(ScrollPhase::Changed, -.2f);
    check(result.forwardToPage && pinch.mode() == PagePinchMode::ChromiumZoom && !result.overview,
          "Web apps retaining pinch receive inward gestures at base scale");
    result = step(ScrollPhase::Changed, -.2f);
    check(result.forwardToPage && !result.overshootScale, "Page-owned gestures are never intercepted for overshoot");
    pinch.reset();
    check(!pinch.active(), "Reset cancels interrupted gesture classification");
}
