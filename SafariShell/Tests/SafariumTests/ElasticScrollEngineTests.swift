import XCTest
import AppKit
@testable import Safarium

@MainActor
final class ElasticScrollEngineTests: HermeticTestCase {

    private func makeEngine(
        scrollY: CGFloat = 0,
        contentHeight: CGFloat = 2400,
        viewportHeight: CGFloat = 800,
        canUp: Bool = false,
        canDown: Bool = false,
        reloadable: Bool = true
    ) -> ElasticScrollEngine {
        let engine = ElasticScrollEngine()
        engine.updateMetrics(
            scrollY: scrollY,
            contentHeight: contentHeight,
            viewportHeight: viewportHeight,
            canInnerScrollUp: canUp,
            canInnerScrollDown: canDown,
            isReloadableWebPage: reloadable,
            isPageLoading: false
        )
        return engine
    }

    /// The renderer's scroll telemetry reporting the page at the top, as it does a few frames after the edge flush.
    private func reportRendererAtTop(_ engine: ElasticScrollEngine, contentHeight: CGFloat, viewportHeight: CGFloat) {
        engine.updateMetrics(
            scrollY: 0,
            contentHeight: contentHeight,
            viewportHeight: viewportHeight,
            canInnerScrollUp: false,
            canInnerScrollDown: false,
            isReloadableWebPage: true,
            isPageLoading: false
        )
    }

    // MARK: - AppKit Elasticity SPI & Hyperbolic Curve

    func testAppKitHyperbolicCoefficientAndRoundTrip() {
        let c = ElasticScrollEngine.AppKitElasticity.defaultHyperbolicCoefficient
        XCTAssertEqual(c, 0.55, accuracy: 0.001)

        for force: CGFloat in [-600, -120, -25, 25, 120, 600] {
            let stretch = ElasticScrollEngine.AppKitElasticity.hyperbolicElasticDelta(
                forReboundDelta: force,
                coefficient: c,
                viewportLength: 800
            )
            XCTAssertLessThan(abs(stretch), 800)
            let reconstructed = ElasticScrollEngine.AppKitElasticity.hyperbolicReboundDelta(
                forElasticDelta: stretch,
                coefficient: c,
                viewportLength: 800
            )
            XCTAssertEqual(reconstructed, force, accuracy: 0.05)
        }
    }

    func testAppKitElasticDeltaForTimeMatchesBounceAndSnapbackShape() {
        // Momentum impact from rest: peaks near t = 80 ms and decays monotonically back to 0.
        let peak = ElasticScrollEngine.AppKitElasticity.elasticDelta(
            initialPosition: 0,
            initialVelocity: 3000,
            elapsedTime: 0.080
        )
        XCTAssertEqual(peak, -27.37, accuracy: 0.25)

        let late = ElasticScrollEngine.AppKitElasticity.elasticDelta(
            initialPosition: 0,
            initialVelocity: 3000,
            elapsedTime: 0.65
        )
        XCTAssertLessThan(abs(late), 0.25)

        // Pure release snapback from 60 pt with zero velocity.
        let mid = ElasticScrollEngine.AppKitElasticity.elasticDelta(
            initialPosition: -60,
            initialVelocity: 0,
            elapsedTime: 0.080
        )
        XCTAssertEqual(mid, -60 * exp(-1.0), accuracy: 0.25)
    }

    // MARK: - PageScrollMetrics & Predictive Estimate

    func testPageScrollMetricsEdgeDetection() {
        let top = ElasticScrollEngine.PageScrollMetrics(scrollY: 0, contentHeight: 2000, viewportHeight: 800)
        XCTAssertTrue(top.isAtTopEdge())
        XCTAssertFalse(top.isAtBottomEdge())
        XCTAssertEqual(top.maxScrollY, 1200)

        let innerUp = ElasticScrollEngine.PageScrollMetrics(
            scrollY: 0, contentHeight: 2000, viewportHeight: 800, canInnerScrollUp: true
        )
        XCTAssertFalse(innerUp.isAtTopEdge())

        let bottom = ElasticScrollEngine.PageScrollMetrics(scrollY: 1200, contentHeight: 2000, viewportHeight: 800)
        XCTAssertTrue(bottom.isAtBottomEdge())
    }

    func testStalePreEventMetricsSyncDoesNotClobberPredictiveEstimate() {
        let engine = makeEngine(scrollY: 300, contentHeight: 2400, viewportHeight: 800)
        // Scroll down by 100 pt (wheel deltaY = -100 -> estimatedScrollY = 400).
        XCTAssertFalse(engine.handleDirectTouchEvent(phase: .began, deltaX: 0, deltaY: 0, timestamp: 1.0))
        XCTAssertFalse(engine.handleDirectTouchEvent(phase: .changed, deltaX: 0, deltaY: -100, timestamp: 1.008))
        XCTAssertEqual(engine.estimatedScrollY, 400, accuracy: 0.01)

        // Pre-event sync (`resyncEstimate: false`) passing stale cached scrollY = 300 must keep 400.
        engine.updateMetrics(
            scrollY: 300,
            contentHeight: 2400,
            viewportHeight: 800,
            canInnerScrollUp: false,
            canInnerScrollDown: false,
            isReloadableWebPage: true,
            isPageLoading: false,
            resyncEstimate: false
        )
        XCTAssertEqual(engine.estimatedScrollY, 400, accuracy: 0.01)

        // Fresh renderer telemetry (`resyncEstimate: true`) resyncs estimate.
        engine.updateMetrics(
            scrollY: 396,
            contentHeight: 2400,
            viewportHeight: 800,
            canInnerScrollUp: false,
            canInnerScrollDown: false,
            isReloadableWebPage: true,
            isPageLoading: false,
            resyncEstimate: true
        )
        XCTAssertEqual(engine.estimatedScrollY, 396, accuracy: 0.01)
    }

    // MARK: - Direct-Touch Stretch, 1:1 Unwind, and Release Snapback

    func testTopAndBottomStretchSymmetryAndOneToOneUnwind() {
        let topEngine = makeEngine(scrollY: 0, contentHeight: 2400, viewportHeight: 800)
        XCTAssertFalse(topEngine.handleDirectTouchEvent(phase: .began, deltaX: 0, deltaY: 0, timestamp: 1.0))
        XCTAssertTrue(topEngine.handleDirectTouchEvent(phase: .changed, deltaX: 0, deltaY: 200, timestamp: 1.008))
        let topPull = topEngine.currentOverscrollY
        XCTAssertGreaterThan(topPull, 10)

        let bottomEngine = makeEngine(scrollY: 1600, contentHeight: 2400, viewportHeight: 800)
        XCTAssertFalse(bottomEngine.handleDirectTouchEvent(phase: .began, deltaX: 0, deltaY: 0, timestamp: 1.0))
        XCTAssertTrue(bottomEngine.handleDirectTouchEvent(phase: .changed, deltaX: 0, deltaY: -200, timestamp: 1.008))
        XCTAssertEqual(bottomEngine.currentOverscrollY, -topPull, accuracy: 0.01)

        // Partial opposing movement unwinds 1:1 in screen space and stays consumed.
        XCTAssertTrue(topEngine.handleDirectTouchEvent(phase: .changed, deltaX: 0, deltaY: -6, timestamp: 1.016))
        XCTAssertEqual(topEngine.currentOverscrollY, topPull - 6, accuracy: 0.02)
        XCTAssertNil(topEngine.takeResidualForwardDeltaY())
    }

    func testFingerReleaseSnapsBackCleanlyToZeroAndUsesNonFlippedAppKitSign() {
        let engine = makeEngine(scrollY: 0)
        let stage = NSView(frame: NSRect(x: 0, y: 0, width: 1000, height: 800)) // isFlipped == false
        let view = NSView(frame: stage.bounds)
        stage.addSubview(view)
        let spinner = PullToRefreshView(frame: NSRect(x: 0, y: 0, width: 60, height: 52))
        engine.attach(targetView: view, spinnerView: spinner)

        engine.handleDirectTouchEvent(phase: .began, deltaX: 0, deltaY: 0, timestamp: 10.0)
        engine.handleDirectTouchEvent(phase: .changed, deltaX: 0, deltaY: 140, timestamp: 10.008)
        let initial = engine.currentOverscrollY
        XCTAssertGreaterThan(initial, 40)
        // In non-flipped AppKit coordinates (`isFlipped == false`), top pull (`+overscrollY`) MUST translate `-Y` (down)!
        XCTAssertEqual(view.layer!.transform.m42, -initial, accuracy: 0.02)

        engine.handleDirectTouchEvent(phase: .ended, deltaX: 0, deltaY: 0, timestamp: 10.016)
        XCTAssertTrue(engine.isAnimatingRubberBand)

        engine.stepAnimation(at: 10.096)
        XCTAssertGreaterThan(engine.currentOverscrollY, 1)
        XCTAssertLessThan(engine.currentOverscrollY, initial)

        engine.stepAnimation(at: 10.65)
        XCTAssertFalse(engine.isAnimatingRubberBand)
        XCTAssertEqual(engine.currentOverscrollY, 0, accuracy: 0.001)
        XCTAssertTrue(CATransform3DIsIdentity(view.layer!.transform))
    }

    func testPullToRefreshTriggersHoldsAtSixtyEightPointsAndDismissesOnLoadFinish() {
        let engine = makeEngine(scrollY: 0, reloadable: true)
        let stage = NSView(frame: NSRect(x: 0, y: 0, width: 1000, height: 800))
        let view = NSView(frame: stage.bounds)
        stage.addSubview(view)
        let spinner = PullToRefreshView(frame: NSRect(x: 0, y: 0, width: 60, height: 52))
        engine.attach(targetView: view, spinnerView: spinner)

        var refreshCount = 0
        engine.onTriggerRefresh = { refreshCount += 1 }

        engine.handleDirectTouchEvent(phase: .began, deltaX: 0, deltaY: 0, timestamp: 30.0)
        // Pull past 106 pt threshold on a reloadable page -> triggers reload once!
        engine.handleDirectTouchEvent(phase: .changed, deltaX: 0, deltaY: 260, timestamp: 30.016)
        XCTAssertGreaterThanOrEqual(engine.currentOverscrollY, 106)
        XCTAssertEqual(refreshCount, 1)

        // Release fingers while loading -> settles onto +68 pt hold offset!
        engine.notifyPageLoadingStateChanged(isLoading: true)
        engine.handleDirectTouchEvent(phase: .ended, deltaX: 0, deltaY: 0, timestamp: 30.032)
        engine.stepAnimation(at: 30.65)
        XCTAssertEqual(engine.currentOverscrollY, 68, accuracy: 0.25)

        // Finish loading after minimum 0.40s spin -> smoothly retracts back to 0!
        engine.notifyPageLoadingStateChanged(isLoading: false)
        engine.stepAnimation(at: 30.70)
        engine.stepAnimation(at: 31.35)
        XCTAssertEqual(engine.currentOverscrollY, 0, accuracy: 0.01)
        XCTAssertTrue(CATransform3DIsIdentity(view.layer!.transform))
    }

    // MARK: - Momentum Edge Bounce & Mid-Bounce Catch

    func testMomentumCrossingTopEdgeForwardsUntilRendererReachesTopAndBouncesOnce() {
        let engine = makeEngine(scrollY: 25, contentHeight: 2400, viewportHeight: 800)
        // Crossing from scrollY = 25 with wheel deltaY = +60 -> forwards the full event while waiting for the
        // renderer to confirm y = 0 so virtualized shifts or drift never strand Chromium shy of the edge.
        let consumedFirst = engine.handleMomentumEvent(momentumPhase: .began, deltaY: 60, timestamp: 20.000)
        XCTAssertFalse(consumedFirst, "crossing frame must forward to Chromium while renderer has not yet reached top")
        XCTAssertNil(engine.takeResidualForwardDeltaY(), "do not truncate the crossing delta before renderer confirms edge")
        XCTAssertEqual(engine.estimatedScrollY, 0, accuracy: 0.01)
        XCTAssertTrue(engine.isAnimatingRubberBand)

        // While the renderer has not yet reported y = 0, momentum keeps forwarding so Chromium always reaches 0.
        XCTAssertFalse(engine.handleMomentumEvent(momentumPhase: .changed, deltaY: 55, timestamp: 20.008))
        XCTAssertNil(engine.takeResidualForwardDeltaY())

        // Once the renderer reports the top, subsequent OS momentum frames are swallowed and the bounce launches.
        reportRendererAtTop(engine, contentHeight: 2400, viewportHeight: 800)
        XCTAssertTrue(engine.handleMomentumEvent(momentumPhase: .changed, deltaY: 50, timestamp: 20.012))
        engine.stepAnimation(at: 20.010)
        engine.stepAnimation(at: 20.018)
        engine.stepAnimation(at: 20.080)
        let peak = engine.currentOverscrollY
        XCTAssertGreaterThan(peak, 40)

        // Touching the trackpad mid-bounce catches the page with zero visual jump, while forwarding
        // zero-delta `.began` so Chromium opens its gesture cleanly if the user immediately scrolls down.
        XCTAssertFalse(engine.handleDirectTouchEvent(phase: .began, deltaX: 0, deltaY: 0, timestamp: 20.088))
        XCTAssertFalse(engine.isAnimatingRubberBand)
        XCTAssertEqual(engine.currentOverscrollY, peak, accuracy: 0.01)

        // Pulling slightly further continues along the hyperbolic curve seamlessly.
        XCTAssertTrue(engine.handleDirectTouchEvent(phase: .changed, deltaX: 0, deltaY: 40, timestamp: 20.096))
        XCTAssertGreaterThan(engine.currentOverscrollY, peak)
    }

    func testInnerScrollerLatchPreventsMidGestureOuterRubberBand() {
        let engine = makeEngine(scrollY: 0, contentHeight: 2400, viewportHeight: 800, canUp: true)
        XCTAssertFalse(engine.handleDirectTouchEvent(phase: .began, deltaX: 0, deltaY: 0, timestamp: 5.0))
        // Inner scroller hits its top mid-gesture (`canInnerScrollUp` becomes false).
        engine.updateMetrics(
            scrollY: 0, contentHeight: 2400, viewportHeight: 800,
            canInnerScrollUp: false, canInnerScrollDown: true,
            isReloadableWebPage: true, isPageLoading: false
        )
        XCTAssertFalse(engine.handleDirectTouchEvent(phase: .changed, deltaX: 0, deltaY: 80, timestamp: 5.008))
        XCTAssertEqual(engine.currentOverscrollY, 0, accuracy: 0.001)

        // Starting a fresh gesture now rubber-bands the outer page.
        XCTAssertFalse(engine.handleDirectTouchEvent(phase: .began, deltaX: 0, deltaY: 0, timestamp: 5.200))
        XCTAssertTrue(engine.handleDirectTouchEvent(phase: .changed, deltaX: 0, deltaY: 80, timestamp: 5.208))
        XCTAssertGreaterThan(engine.currentOverscrollY, 4)
    }

    func testPredominantHorizontalGestureSuppressesVerticalStretchInitiation() {
        let engine = makeEngine(scrollY: 0)
        engine.handleDirectTouchEvent(phase: .began, deltaX: 0, deltaY: 0, timestamp: 1.0)
        XCTAssertFalse(engine.handleDirectTouchEvent(phase: .changed, deltaX: -90, deltaY: 12, timestamp: 1.008))
        XCTAssertEqual(engine.currentOverscrollY, 0, accuracy: 0.001)
    }

    // MARK: - Keyboard Space / Shift+Space Paging

    func testSpaceScrollTravelsExactWebKitPageStepAndEmitsMomentumPhases() {
        let engine = makeEngine(scrollY: 0, contentHeight: 3000, viewportHeight: 800)
        engine.obscuredTopInset = 48 // visible = 752 -> max(752 * 0.875, 752 - 40) = 712 pt
        XCTAssertEqual(engine.pageStepDistance(isStartPage: false), 712, accuracy: 0.01)

        var phases: [ElasticScrollEngine.SyntheticScrollPhase] = []
        var totalWheelDY: CGFloat = 0
        var peakScrollY: CGFloat = 0
        engine.onSyntheticScroll = { dy, phase in
            phases.append(phase)
            totalWheelDY += dy
        }

        let t0: CFTimeInterval = 10.0
        engine.triggerSpaceScroll(direction: -1, isRepeat: false, timestamp: t0)
        XCTAssertTrue(engine.isAnimatingKeyboardScroll)

        var t = t0
        for _ in 0..<140 where engine.isAnimatingKeyboardScroll {
            t += 1.0 / 120.0
            engine.stepAnimation(at: t)
            peakScrollY = max(peakScrollY, engine.estimatedScrollY)
        }

        XCTAssertFalse(engine.isAnimatingKeyboardScroll)
        XCTAssertEqual(phases.first, .began)
        XCTAssertEqual(phases.last, .ended)
        // Must settle monotonically to exact 712 pt without overshooting or bouncing back when stopped!
        XCTAssertLessThanOrEqual(peakScrollY, 712.0 + 0.5)
        XCTAssertEqual(totalWheelDY, -712, accuracy: 0.5)
        XCTAssertEqual(engine.estimatedScrollY, 712, accuracy: 0.5)
    }

    func testConsecutiveDiscreteSpaceTapsDoNotBuildMomentum() {
        // Measure the natural peak speed of a single discrete Space tap first.
        let baseline = makeEngine(scrollY: 0, contentHeight: 16_000, viewportHeight: 800)
        baseline.obscuredTopInset = 48 // step = 712 pt
        var bt: CFTimeInterval = 10.0
        baseline.triggerSpaceScroll(direction: -1, isRepeat: false, timestamp: bt)
        var singleTapPeak: CGFloat = baseline.currentKeyboardVelocityForTesting
        for _ in 0..<120 where baseline.isAnimatingKeyboardScroll {
            bt += 1.0 / 120.0
            baseline.stepAnimation(at: bt)
            singleTapPeak = max(singleTapPeak, baseline.currentKeyboardVelocityForTesting)
        }

        let engine = makeEngine(scrollY: 0, contentHeight: 16_000, viewportHeight: 800)
        engine.obscuredTopInset = 48 // step = 712 pt

        var t: CFTimeInterval = 20.0
        engine.triggerSpaceScroll(direction: -1, isRepeat: false, timestamp: t)
        var peakAcrossRepeatedTaps: CGFloat = engine.currentKeyboardVelocityForTesting
        for _ in 0..<12 {
            t += 1.0 / 120.0
            engine.stepAnimation(at: t)
            peakAcrossRepeatedTaps = max(peakAcrossRepeatedTaps, engine.currentKeyboardVelocityForTesting)
        }

        // 2nd discrete Space tap mid-glide must NOT escalate momentum chain or peak velocity above single-tap peak.
        engine.triggerSpaceScroll(direction: -1, isRepeat: false, timestamp: t)
        XCTAssertEqual(engine.currentSpaceMomentumChainForTesting, 0.0, accuracy: 0.001)
        peakAcrossRepeatedTaps = max(peakAcrossRepeatedTaps, engine.currentKeyboardVelocityForTesting)

        for _ in 0..<12 {
            t += 1.0 / 120.0
            engine.stepAnimation(at: t)
            peakAcrossRepeatedTaps = max(peakAcrossRepeatedTaps, engine.currentKeyboardVelocityForTesting)
        }

        // 3rd discrete Space tap stays at steady single-page pace (no compounding chain).
        engine.triggerSpaceScroll(direction: -1, isRepeat: false, timestamp: t)
        XCTAssertEqual(engine.currentSpaceMomentumChainForTesting, 0.0, accuracy: 0.001)
        peakAcrossRepeatedTaps = max(peakAcrossRepeatedTaps, engine.currentKeyboardVelocityForTesting)

        for _ in 0..<240 where engine.isAnimatingKeyboardScroll {
            t += 1.0 / 120.0
            engine.stepAnimation(at: t)
            peakAcrossRepeatedTaps = max(peakAcrossRepeatedTaps, engine.currentKeyboardVelocityForTesting)
        }
        XCTAssertLessThanOrEqual(peakAcrossRepeatedTaps, singleTapPeak + 5.0)
        // Exactly 3 discrete page steps (3 * 712 = 2136 pt), with zero compounding multiplier.
        XCTAssertEqual(engine.estimatedScrollY, 712.0 * 3.0, accuracy: 1.5)
    }

    func testHoldingSpaceKeyRepeatAcceleratesMomentumAndSettlesWithoutBounceOnRelease() {
        let engine = makeEngine(scrollY: 0, contentHeight: 20_000, viewportHeight: 800)
        engine.obscuredTopInset = 48

        var t: CFTimeInterval = 40.0
        engine.triggerSpaceScroll(direction: -1, isRepeat: false, timestamp: t)

        // Simulate initial 0.30s delay before macOS key-repeat starts
        for _ in 0..<36 {
            t += 1.0 / 120.0
            engine.stepAnimation(at: t)
        }
        engine.triggerSpaceScroll(direction: -1, isRepeat: true, timestamp: t)
        let earlyHoldSpeed = engine.currentKeyboardVelocityForTesting

        // Hold Space for 0.8s (~24 repeat ticks at 30 Hz)
        for rep in 0..<24 {
            for _ in 0..<4 {
                t += 1.0 / 120.0
                engine.stepAnimation(at: t)
            }
            if rep < 23 {
                engine.triggerSpaceScroll(direction: -1, isRepeat: true, timestamp: t)
            }
        }
        let lateHoldSpeed = engine.currentKeyboardVelocityForTesting
        XCTAssertGreaterThan(lateHoldSpeed, earlyHoldSpeed * 1.5, "holding Space must ramp momentum upward")

        let scrollAtRelease = engine.estimatedScrollY
        var peakAfterRelease = scrollAtRelease
        for _ in 0..<150 where engine.isAnimatingKeyboardScroll {
            t += 1.0 / 120.0
            engine.stepAnimation(at: t)
            peakAfterRelease = max(peakAfterRelease, engine.estimatedScrollY)
        }
        let settledScroll = engine.estimatedScrollY
        XCTAssertGreaterThan(settledScroll - scrollAtRelease, 600.0, "releasing Space must coast forward with touchpad inertia")
        XCTAssertLessThanOrEqual(peakAfterRelease, settledScroll + 0.5, "coast must settle smoothly without bouncing back")
    }

    func testSpaceAtPinnedBottomAndTopEdgesProducesRubberBandOvershoot() {
        let bottomEngine = makeEngine(scrollY: 2200, contentHeight: 3000, viewportHeight: 800)
        bottomEngine.triggerSpaceScroll(direction: -1, isRepeat: false, timestamp: 50.0)
        XCTAssertTrue(bottomEngine.isAnimatingRubberBand)
        bottomEngine.stepAnimation(at: 50.080)
        XCTAssertLessThan(bottomEngine.currentOverscrollY, -10.0)

        let topEngine = makeEngine(scrollY: 0, contentHeight: 3000, viewportHeight: 800)
        var triggeredRefresh = false
        topEngine.onTriggerRefresh = { triggeredRefresh = true }
        topEngine.triggerSpaceScroll(direction: 1, isRepeat: false, timestamp: 60.0)
        XCTAssertTrue(topEngine.isAnimatingRubberBand)
        topEngine.stepAnimation(at: 60.080)
        XCTAssertGreaterThan(topEngine.currentOverscrollY, 10.0)
        XCTAssertFalse(triggeredRefresh, "Shift+Space top bounce must never trigger Pull-to-Refresh")
    }

    func testHoldingSpaceStopsRepeatingOnceEdgeIsHit() {
        // Start 900 pt from bottom (`scrollY = 1300`, `maxScrollY = 2200`) and hold Space (`isRepeat = true` every 33ms)
        let engine = makeEngine(scrollY: 1300, contentHeight: 3000, viewportHeight: 800)
        engine.obscuredTopInset = 48

        var t: CFTimeInterval = 100.0
        engine.triggerSpaceScroll(direction: -1, isRepeat: false, timestamp: t)

        var bouncedOnce = false
        // Keep holding Space (`isRepeat: true` every 4 frames = 30 Hz) for a full 1.5 seconds well past hitting bottom!
        for _ in 0..<45 {
            for _ in 0..<4 {
                t += 1.0 / 120.0
                engine.stepAnimation(at: t)
                if engine.isAnimatingRubberBand {
                    bouncedOnce = true
                }
            }
            engine.triggerSpaceScroll(direction: -1, isRepeat: true, timestamp: t)
        }

        XCTAssertTrue(bouncedOnce, "hitting bottom edge must perform its single arrival overshoot bounce")
        XCTAssertEqual(engine.estimatedScrollY, 2200, accuracy: 0.01)
        // Despite still receiving 30 Hz Space repeats at the bottom edge, the bounce must have completely settled
        // instead of repeating/re-triggering at the edge!
        XCTAssertFalse(engine.isAnimatingKeyboardScroll)
        XCTAssertFalse(engine.isAnimatingRubberBand)
        XCTAssertEqual(engine.currentOverscrollY, 0, accuracy: 0.01)

        // Pressing Shift+Space (opposite direction) immediately scrolls back up from the edge
        engine.triggerSpaceScroll(direction: 1, isRepeat: false, timestamp: t + 0.033)
        XCTAssertTrue(engine.isAnimatingKeyboardScroll)
    }

    func testSpaceScrollIntoPinnedEdgeHandsOffToRubberBandBounce() {
        let engine = makeEngine(scrollY: 120, contentHeight: 2400, viewportHeight: 800)
        engine.obscuredTopInset = 48
        var endedCount = 0
        engine.onSyntheticScroll = { _, phase in
            if phase == .ended { endedCount += 1 }
        }

        // Shift+Space (`direction = +1`) from 120 pt hits top edge with remaining velocity and bounces!
        engine.triggerSpaceScroll(direction: 1, isRepeat: false)
        var t = CACurrentMediaTime()
        for _ in 0..<25 where engine.isAnimatingKeyboardScroll {
            t += 1.0 / 120.0
            engine.stepAnimation(at: t)
        }
        XCTAssertEqual(endedCount, 1)
        XCTAssertEqual(engine.estimatedScrollY, 0, accuracy: 0.01)
        XCTAssertTrue(engine.isAnimatingRubberBand)

        engine.stepAnimation(at: t + 0.080)
        XCTAssertGreaterThan(engine.currentOverscrollY, 5)
    }

    // MARK: - Middle-Click / TabOpenDisposition Routing

    func testTabOpenDispositionMiddleClickOpensBackgroundTabWhileTargetBlankActivates() throws {
        BrowserSettings.shared.set(false, forKey: BrowserSettings.Key.activateNewTabs)
        BrowserSettings.shared.set(0, forKey: BrowserSettings.Key.openPagesInTabs)

        let wc = SafariWindowController(engine: MockBrowserEngine())
        let win = try XCTUnwrap(wc.window)
        defer { win.close() }
        wc.openInitialTabsIfNeeded()
        spinRunLoop(0.05)

        wc.openURLInActiveOrNewTab(URL(string: "https://example.com")!)
        let initialTab = try XCTUnwrap(t8Tabs(wc).first)
        XCTAssertEqual(t8Tabs(wc).count, 1)
        XCTAssertEqual(t8ActiveIndex(wc), 0)

        // 1. Middle-click (`newBackgroundTab`) opens tab 2 in background without changing activeTabIndex or source URL!
        wc.tabEngine(initialTab, didRequestOpenURL: URL(string: "https://www.iana.org/help/example-domains")!, disposition: .newBackgroundTab)
        XCTAssertEqual(t8Tabs(wc).count, 2)
        XCTAssertEqual(t8ActiveIndex(wc), 0, "middle-click must keep the originating tab active")
        XCTAssertEqual(t8Tabs(wc)[0].currentURL?.absoluteString, "https://example.com")
        XCTAssertEqual(t8Tabs(wc)[1].currentURL?.absoluteString, "https://www.iana.org/help/example-domains")

        // 2. Shift+Middle-click (`newForegroundTab`) opens tab 3 and activates it!
        wc.tabEngine(initialTab, didRequestOpenURL: URL(string: "https://webkit.org")!, disposition: .newForegroundTab)
        XCTAssertEqual(t8Tabs(wc).count, 3)
        XCTAssertEqual(t8ActiveIndex(wc), 2, "Shift+middle-click must activate the new tab")

        // 3. A tab the page opens itself (`target=_blank` / window.open → `newTabDefault`) comes to the front like
        //    Safari, right after the tab it came from (2026-11-30: it used to stay in the background).
        wc.selectTab(at: 0)
        wc.tabEngine(initialTab, didRequestOpenURL: URL(string: "https://apple.com")!, disposition: .newTabDefault)
        XCTAssertEqual(t8Tabs(wc).count, 4)
        XCTAssertEqual(t8ActiveIndex(wc), 1, "a target=_blank tab must become active, next to its opener")
        XCTAssertEqual(t8Tabs(wc)[1].currentURL?.absoluteString, "https://apple.com")
    }

    func testHTMLFullscreenHidesAndRestoresWindowChromeCleanly() throws {
        let wc = SafariWindowController(engine: MockBrowserEngine())
        let win = try XCTUnwrap(wc.window)
        defer { win.close() }
        wc.openInitialTabsIfNeeded()
        spinRunLoop(0.05)

        wc.openURLInActiveOrNewTab(URL(string: "https://www.youtube.com/watch?v=test")!)
        let tab = try XCTUnwrap(t8Tabs(wc).first)
        let toolbarBar: NSView = try XCTUnwrap(uiPrivate(wc, "toolbarBarView"))
        let toolbarFrost: NSView = try XCTUnwrap(uiPrivate(wc, "toolbarFrostView"))

        XCTAssertFalse(toolbarBar.isHidden)
        XCTAssertFalse(toolbarFrost.isHidden)
        XCTAssertEqual(win.toolbar?.isVisible, true)

        wc.tabEngine(tab, didChangeFullscreenMode: true)
        XCTAssertTrue(toolbarBar.isHidden, "HTML fullscreen must hide the toolbar")
        XCTAssertTrue(toolbarFrost.isHidden, "HTML fullscreen must hide the toolbar frost")
        XCTAssertEqual(win.toolbar?.isVisible, false, "HTML fullscreen must hide the native unified NSToolbar")
        XCTAssertEqual(win.backgroundColor, .black, "HTML fullscreen must use cinema-black backdrop to prevent white flash")
        let opts = wc.window(win, willUseFullScreenPresentationOptions: [.fullScreen])
        XCTAssertTrue(opts.contains(.autoHideMenuBar), "HTML fullscreen should auto-hide menu bar")
        XCTAssertTrue(opts.contains(.autoHideDock), "HTML fullscreen should auto-hide dock")

        wc.tabEngine(tab, didChangeFullscreenMode: false)
        XCTAssertFalse(toolbarBar.isHidden, "exiting HTML fullscreen must restore the toolbar")
        XCTAssertFalse(toolbarFrost.isHidden, "exiting HTML fullscreen must restore the toolbar frost")
        XCTAssertEqual(win.toolbar?.isVisible, true, "exiting HTML fullscreen must restore the native unified NSToolbar")
        XCTAssertNotEqual(win.backgroundColor, .black, "exiting HTML fullscreen must restore original window background color")
    }

    func testHTMLFullscreenDefersChromeRestoreUntilWindowDidExitFullScreenAndHandlesTabSwitch() throws {
        let wc = SafariWindowController(engine: MockBrowserEngine())
        let win = try XCTUnwrap(wc.window)
        defer { win.close() }
        wc.openInitialTabsIfNeeded()
        spinRunLoop(0.05)

        wc.openURLInActiveOrNewTab(URL(string: "https://www.youtube.com/watch?v=test1")!)
        let tab1 = try XCTUnwrap(t8Tabs(wc).first)
        wc.tabEngine(tab1, didRequestOpenURL: URL(string: "https://example.com/")!, disposition: .newBackgroundTab)
        let toolbarBar: NSView = try XCTUnwrap(uiPrivate(wc, "toolbarBarView"))

        // Enter fullscreen, then simulate macOS windowWillExitFullScreen -> chrome must stay hidden until windowDidExitFullScreen.
        wc.tabEngine(tab1, didChangeFullscreenMode: true)
        XCTAssertTrue(toolbarBar.isHidden)
        wc.windowWillExitFullScreen(Notification(name: NSWindow.willExitFullScreenNotification, object: win))
        XCTAssertTrue(toolbarBar.isHidden, "chrome must remain hidden during fullscreen exit animation")
        wc.windowDidExitFullScreen(Notification(name: NSWindow.didExitFullScreenNotification, object: win))
        XCTAssertFalse(toolbarBar.isHidden, "chrome must restore smoothly once windowDidExitFullScreen fires")
        XCTAssertEqual(win.toolbar?.isVisible, true)

        // Switching away from the fullscreen tab must cleanly exit HTML fullscreen and restore chrome.
        wc.tabEngine(tab1, didChangeFullscreenMode: true)
        XCTAssertTrue(toolbarBar.isHidden)
        wc.selectTab(at: 1)
        XCTAssertFalse(toolbarBar.isHidden, "switching tabs must exit HTML fullscreen and restore chrome")
    }

    func testMomentumEdgeBounceWaitsForRendererToReachTheTop() {
        // YouTube: momentum reached the top on the shell's estimate while the renderer still painted the page
        // scrolled; a bounce launched at once slid the content over the fixed masthead.
        let engine = makeEngine(scrollY: 300, contentHeight: 6000, viewportHeight: 800)
        XCTAssertFalse(engine.handleMomentumEvent(momentumPhase: .began, deltaY: 200, timestamp: 50.000))
        XCTAssertFalse(engine.handleMomentumEvent(momentumPhase: .changed, deltaY: 200, timestamp: 50.008))
        XCTAssertTrue(engine.isAnimatingRubberBand)
        engine.stepAnimation(at: 50.016)
        engine.stepAnimation(at: 50.025)
        XCTAssertEqual(engine.currentOverscrollY, 0, accuracy: 0.01, "no bounce while the renderer still reports a scrolled page")

        reportRendererAtTop(engine, contentHeight: 6000, viewportHeight: 800)
        engine.stepAnimation(at: 50.033)
        XCTAssertEqual(engine.currentOverscrollY, 0, accuracy: 0.01, "the reported frame is not on screen yet")
        engine.stepAnimation(at: 50.041)
        XCTAssertGreaterThan(engine.currentOverscrollY, 5, "bounce starts one frame after the renderer reports the top")
        engine.stepAnimation(at: 50.110)
        XCTAssertGreaterThan(engine.currentOverscrollY, 40)

        // A renderer that stalls silently without reaching the edge cancels cleanly after the short silent window
        // instead of firing a delayed ghost bounce 350 ms after the page stopped moving.
        let late = makeEngine(scrollY: 300, contentHeight: 6000, viewportHeight: 800)
        let spinner = PullToRefreshView(frame: NSRect(x: 0, y: 0, width: 60, height: 52))
        let stage = NSView(frame: NSRect(x: 0, y: 0, width: 1000, height: 800))
        let view = NSView(frame: stage.bounds)
        stage.addSubview(view)
        late.attach(targetView: view, spinnerView: spinner)
        _ = late.handleMomentumEvent(momentumPhase: .began, deltaY: 200, timestamp: 60.000)
        _ = late.handleMomentumEvent(momentumPhase: .changed, deltaY: 200, timestamp: 60.008)
        late.stepAnimation(at: 60.070)
        XCTAssertEqual(late.currentOverscrollY, 0, accuracy: 0.01)
        late.stepAnimation(at: 60.120)
        XCTAssertFalse(late.isAnimatingRubberBand, "stalled edge hold must cancel cleanly instead of launching a delayed bounce")
        XCTAssertEqual(late.currentOverscrollY, 0, accuracy: 0.01)
        // Trailing momentum events from the same stalled fling must NOT re-arm a fresh edge hold and bounce 300 ms late.
        XCTAssertFalse(late.handleMomentumEvent(momentumPhase: .changed, deltaY: 120, timestamp: 60.130))
        XCTAssertFalse(late.isAnimatingRubberBand)
        reportRendererAtTop(late, contentHeight: 6000, viewportHeight: 800)
        late.stepAnimation(at: 60.350)
        late.stepAnimation(at: 60.400)
        XCTAssertEqual(late.currentOverscrollY, 0, accuracy: 0.01)

        // Virtualized feed expansion (e.g. Reddit): estimatedScrollY hits 0 while real scrollY is still 400.
        // Momentum must keep forwarding to Chromium, telemetry progress slides the hold deadline forward, and the
        // bounce launches cleanly right when the renderer actually reaches y = 0.
        let shifted = makeEngine(scrollY: 300, contentHeight: 6000, viewportHeight: 800)
        XCTAssertFalse(shifted.handleMomentumEvent(momentumPhase: .began, deltaY: 180, timestamp: 80.000))
        XCTAssertFalse(shifted.handleMomentumEvent(momentumPhase: .changed, deltaY: 180, timestamp: 80.008))
        // Virtualized content prepended above shifts real scrollY back to 420.
        shifted.updateMetrics(
            scrollY: 420, contentHeight: 6420, viewportHeight: 800,
            canInnerScrollUp: false, canInnerScrollDown: false,
            isReloadableWebPage: true, isPageLoading: false, now: 80.020
        )
        // Subsequent momentum events continue forwarding so Chromium scrolls 420 -> 260 -> 110 -> 0.
        for (i, realY) in [CGFloat(260), 110, 0].enumerated() {
            let t = 80.030 + Double(i) * 0.045
            XCTAssertFalse(shifted.handleMomentumEvent(momentumPhase: .changed, deltaY: 90, timestamp: t))
            shifted.updateMetrics(
                scrollY: realY, contentHeight: 6420, viewportHeight: 800,
                canInnerScrollUp: false, canInnerScrollDown: false,
                isReloadableWebPage: true, isPageLoading: false, now: t + 0.010
            )
            shifted.stepAnimation(at: t + 0.015)
            if realY > 0 {
                XCTAssertEqual(shifted.currentOverscrollY, 0, accuracy: 0.01, "must not bounce while page is still at scrollY=\(realY)")
            }
        }
        // One more tick presents the y = 0 frame and launches the bounce smoothly right on impact.
        shifted.stepAnimation(at: 80.145)
        XCTAssertGreaterThan(shifted.currentOverscrollY, 3.0, "bounce must launch immediately once renderer reaches y = 0")
        shifted.stepAnimation(at: 80.215)
        XCTAssertGreaterThan(shifted.currentOverscrollY, 15.0, "bounce peaks smoothly after impact")
        XCTAssertTrue(shifted.handleMomentumEvent(momentumPhase: .changed, deltaY: 60, timestamp: 80.220),
                      "once at top, trailing same-direction momentum is consumed")

        // Scrolling away from the edge while the bounce waits reaches the page at once.
        let away = makeEngine(scrollY: 300, contentHeight: 6000, viewportHeight: 800)
        _ = away.handleMomentumEvent(momentumPhase: .began, deltaY: 200, timestamp: 70.000)
        _ = away.handleMomentumEvent(momentumPhase: .changed, deltaY: 200, timestamp: 70.008)
        away.stepAnimation(at: 70.016)
        XCTAssertFalse(away.handleDirectTouchEvent(phase: .began, deltaX: 0, deltaY: 0, timestamp: 70.020))
        XCTAssertFalse(away.handleDirectTouchEvent(phase: .changed, deltaX: 0, deltaY: -18, timestamp: 70.028))
        XCTAssertFalse(away.handleDirectTouchEvent(phase: .changed, deltaX: -20, deltaY: 0, timestamp: 70.036))
        away.stepAnimation(at: 70.400)
        XCTAssertEqual(away.currentOverscrollY, 0, accuracy: 0.01, "a caught bounce must not fire later")
    }

    func testStrongTopFlingBounceIsNotClobberedByWeakTrailingMomentumEvent() {
        let engine = makeEngine(scrollY: 120, contentHeight: 5000, viewportHeight: 800)
        var t: TimeInterval = 100.0

        // High-velocity upward momentum crosses y = 0 and launches a strong top bounce (~90+ pt peak).
        _ = engine.handleMomentumEvent(momentumPhase: .began, deltaY: 90, timestamp: t)
        t += 1.0 / 120.0
        _ = engine.handleMomentumEvent(momentumPhase: .changed, deltaY: 90, timestamp: t)
        XCTAssertTrue(engine.isAnimatingRubberBand)
        reportRendererAtTop(engine, contentHeight: 5000, viewportHeight: 800)
        engine.stepAnimation(at: t)
        t += 1.0 / 120.0
        engine.stepAnimation(at: t)

        // End first stream and advance 1 frame so stretchY > 0.01, then deliver a weak trailing momentum event.
        t += 1.0 / 120.0
        _ = engine.handleMomentumEvent(momentumPhase: .ended, deltaY: 0, timestamp: t)
        t += 1.0 / 120.0
        engine.stepAnimation(at: t)
        XCTAssertGreaterThan(engine.currentOverscrollY, 5.0)

        let weakStart = t + 0.11
        _ = engine.handleMomentumEvent(momentumPhase: .began, deltaY: 1.5, timestamp: weakStart)
        engine.stepAnimation(at: weakStart + 0.010)
        XCTAssertGreaterThan(engine.currentOverscrollY, 35.0, "weak trailing momentum must not flatten an active high-velocity top bounce")
    }

    func testInnerScrollerWheelDoesNotCorruptMainPageEstimatedScrollYOrBlockSubsequentMainScroll() {
        let engine = makeEngine(scrollY: 2000, contentHeight: 12000, viewportHeight: 900)
        engine.updateMetrics(
            scrollY: 2000,
            contentHeight: 12000,
            viewportHeight: 900,
            canInnerScrollUp: true,
            canInnerScrollDown: true,
            isReloadableWebPage: true,
            isPageLoading: false,
            resyncEstimate: true
        )

        var t: TimeInterval = 50.0
        // Scroll up 2500 pt inside an inner scroller while main page stays at scrollY = 2000.
        _ = engine.handleDirectTouchEvent(phase: .began, deltaX: 0, deltaY: 80, timestamp: t)
        for _ in 0..<10 {
            t += 1.0 / 120.0
            let consumed = engine.handleDirectTouchEvent(phase: .changed, deltaX: 0, deltaY: 80, timestamp: t)
            XCTAssertFalse(consumed)
        }
        t += 1.0 / 120.0
        _ = engine.handleDirectTouchEvent(phase: .ended, deltaX: 0, deltaY: 0, timestamp: t)
        for _ in 0..<20 {
            t += 1.0 / 120.0
            let consumed = engine.handleMomentumEvent(momentumPhase: .changed, deltaY: 90, timestamp: t)
            XCTAssertFalse(consumed)
        }
        t += 1.0 / 120.0
        _ = engine.handleMomentumEvent(momentumPhase: .ended, deltaY: 0, timestamp: t)

        XCTAssertEqual(engine.estimatedScrollY, 2000, accuracy: 0.5, "inner scroller deltas must never corrupt main-page estimatedScrollY")

        // Now move to main feed (or inner scroller has no more scroll up -> canInnerScrollUp = false) with cached sync (`resyncEstimate: false`).
        engine.updateMetrics(
            scrollY: 2000,
            contentHeight: 12000,
            viewportHeight: 900,
            canInnerScrollUp: false,
            canInnerScrollDown: true,
            isReloadableWebPage: true,
            isPageLoading: false,
            resyncEstimate: false
        )
        t += 0.05
        XCTAssertFalse(engine.handleDirectTouchEvent(phase: .began, deltaX: 0, deltaY: 60, timestamp: t))
        t += 1.0 / 120.0
        let consumedMain = engine.handleDirectTouchEvent(phase: .changed, deltaX: 0, deltaY: 60, timestamp: t)
        XCTAssertFalse(consumedMain, "upward scroll on main page at scrollY=2000 must pass through to Chromium, never get swallowed as top overscroll")
        XCTAssertEqual(engine.currentOverscrollY, 0, accuracy: 0.01)
    }

    func testVeryLongShiftSpaceScrollUpTriggersTopOvershootAcrossVirtualizedHeightChanges() {
        let engine = makeEngine(scrollY: 20_000, contentHeight: 35_000, viewportHeight: 900)
        engine.obscuredTopInset = 52

        var realScrollY: CGFloat = 20_000
        var contentH: CGFloat = 35_000
        engine.onSyntheticScroll = { deltaY, phase in
            guard phase != .ended else { return }
            realScrollY = max(0, min(contentH - 900, realScrollY - deltaY))
        }

        var t: CFTimeInterval = 200.0
        engine.triggerSpaceScroll(direction: 1, isRepeat: false, timestamp: t)

        var bouncedMidPage = false
        var bouncedAtTop = false
        var peakTopOverscroll: CGFloat = 0

        for step in 0..<420 {
            t += 1.0 / 120.0
            engine.stepAnimation(at: t)

            // Simulate virtualized feed height expansion (+900 pt) on the way up, then collapse (-700 pt) near top.
            if step == 90 && realScrollY > 2_000 {
                realScrollY += 900
                contentH += 900
            } else if step == 180 && realScrollY > 900 {
                realScrollY = max(0, realScrollY - 700)
            }

            // Renderer scroll telemetry every 2 frames (~60 Hz)
            if step % 2 == 0 {
                engine.updateMetrics(
                    scrollY: realScrollY,
                    contentHeight: contentH,
                    viewportHeight: 900,
                    canInnerScrollUp: false,
                    canInnerScrollDown: true,
                    isReloadableWebPage: true,
                    isPageLoading: false,
                    resyncEstimate: true
                )
            }

            if engine.isAnimatingRubberBand {
                if realScrollY > 5.0 {
                    bouncedMidPage = true
                } else {
                    bouncedAtTop = true
                }
            }
            peakTopOverscroll = max(peakTopOverscroll, engine.currentOverscrollY)

            // Held Shift+Space repeat every 4 frames (30 Hz) while realScrollY > 0.5 (matching SXHelperMain.mm)
            if step % 4 == 3 && realScrollY > 0.5 {
                engine.triggerSpaceScroll(direction: 1, isRepeat: true, timestamp: t)
            }
        }

        XCTAssertFalse(bouncedMidPage, "long Shift+Space scroll-up must never bounce prematurely before real scrollY reaches 0")
        XCTAssertEqual(realScrollY, 0, accuracy: 1.0)
        XCTAssertTrue(bouncedAtTop, "very long Shift+Space scroll-up must trigger top rubber-band overshoot on reaching 0")
        XCTAssertGreaterThan(peakTopOverscroll, 15.0, "long Shift+Space scroll-up must produce visible top overshoot")
    }

    func testScrollDownDuringTopOvershootIsNeverBlockedOrSnappedBack() {
        let engine = makeEngine(scrollY: 25, contentHeight: 4000, viewportHeight: 800)
        var syntheticPullbacks: [(CGFloat, ElasticScrollEngine.SyntheticScrollPhase)] = []
        engine.onSyntheticScroll = { dy, phase in
            syntheticPullbacks.append((dy, phase))
        }

        // 1. Fling upward across y = 0 -> enters top rubber-band overshoot.
        XCTAssertFalse(engine.handleMomentumEvent(momentumPhase: .began, deltaY: 80, timestamp: 300.000))
        reportRendererAtTop(engine, contentHeight: 4000, viewportHeight: 800)
        engine.stepAnimation(at: 300.002)
        engine.stepAnimation(at: 300.010)
        engine.stepAnimation(at: 300.060)
        let peakOvershoot = engine.currentOverscrollY
        XCTAssertGreaterThan(peakOvershoot, 30.0)
        XCTAssertTrue(engine.isAnimatingRubberBand)

        // 2. Immediately touch trackpad and scroll DOWN (`deltaY = -18`) during top overshoot:
        //    NONE of `.mayBegin`, `.began`, `.changed`, `.ended`, or downward momentum may be blocked!
        XCTAssertFalse(engine.handleDirectTouchEvent(phase: .mayBegin, deltaX: 0, deltaY: 0, timestamp: 300.068))
        XCTAssertFalse(engine.handleDirectTouchEvent(phase: .began, deltaX: 0, deltaY: 0, timestamp: 300.072))
        XCTAssertFalse(engine.handleDirectTouchEvent(phase: .changed, deltaX: 0, deltaY: -18, timestamp: 300.080))
        XCTAssertEqual(engine.estimatedScrollY, 18.0, accuracy: 0.01)
        XCTAssertTrue(engine.isAnimatingRubberBand, "top overhang must recoil smoothly to 0 in parallel")

        XCTAssertFalse(engine.handleDirectTouchEvent(phase: .changed, deltaX: 0, deltaY: -22, timestamp: 300.088))
        XCTAssertEqual(engine.estimatedScrollY, 40.0, accuracy: 0.01)
        XCTAssertFalse(engine.handleDirectTouchEvent(phase: .ended, deltaX: 0, deltaY: 0, timestamp: 300.096))

        // 3. Renderer reports scrollY = 40 while top overhang is still recoiling:
        //    updateMetrics must NEVER send synthetic scroll-up back to 0!
        engine.updateMetrics(
            scrollY: 40, contentHeight: 4000, viewportHeight: 800,
            canInnerScrollUp: false, canInnerScrollDown: false,
            isReloadableWebPage: true, isPageLoading: false,
            resyncEstimate: true
        )
        XCTAssertTrue(syntheticPullbacks.isEmpty, "updateMetrics must never pull scrollY back to 0 during overshoot")
        XCTAssertEqual(engine.estimatedScrollY, 40.0, accuracy: 0.01)

        // 4. Downward momentum immediately after lifting fingers must also pass straight through!
        XCTAssertFalse(engine.handleMomentumEvent(momentumPhase: .began, deltaY: -35, timestamp: 300.104))
        XCTAssertEqual(engine.estimatedScrollY, 75.0, accuracy: 0.01)
        XCTAssertFalse(engine.handleMomentumEvent(momentumPhase: .changed, deltaY: -30, timestamp: 300.112))
        XCTAssertEqual(engine.estimatedScrollY, 105.0, accuracy: 0.01)
        XCTAssertFalse(engine.handleMomentumEvent(momentumPhase: .ended, deltaY: 0, timestamp: 300.120))

        // 5. Scrolling UP mid-page while the old top overhang is still finishing its recoil must NOT
        //    re-trigger top rubber-banding — it must scroll normally toward 0!
        engine.stepAnimation(at: 300.140)
        XCTAssertGreaterThan(engine.currentOverscrollY, 1.0, "overhang should still be recoiling visually")
        XCTAssertFalse(engine.handleDirectTouchEvent(phase: .began, deltaX: 0, deltaY: 0, timestamp: 300.144))
        XCTAssertFalse(engine.handleDirectTouchEvent(phase: .changed, deltaX: 0, deltaY: 30, timestamp: 300.152))
        XCTAssertEqual(engine.estimatedScrollY, 75.0, accuracy: 0.01)

        // 6. Recoil settles cleanly back to 0 without disturbing scrollY.
        engine.stepAnimation(at: 300.80)
        XCTAssertEqual(engine.currentOverscrollY, 0, accuracy: 0.01)
        XCTAssertEqual(engine.estimatedScrollY, 75.0, accuracy: 0.01)
    }

    func testOpposingMomentumAndSpaceRepeatBreakTopOvershootImmediately() {
        let engine = makeEngine(scrollY: 0, contentHeight: 4000, viewportHeight: 800)
        // Lock top upward momentum (`ignoredMomentumSign = -1`) and launch top overshoot.
        XCTAssertTrue(engine.handleMomentumEvent(momentumPhase: .began, deltaY: 90, timestamp: 400.000))
        engine.stepAnimation(at: 400.050)
        XCTAssertGreaterThan(engine.currentOverscrollY, 20.0)

        // Same-direction upward tail is still consumed, but downward momentum breaks the lock immediately!
        XCTAssertTrue(engine.handleMomentumEvent(momentumPhase: .changed, deltaY: 15, timestamp: 400.058))
        XCTAssertFalse(engine.handleMomentumEvent(momentumPhase: .changed, deltaY: -25, timestamp: 400.066))
        XCTAssertEqual(engine.estimatedScrollY, 25.0, accuracy: 0.01)

        // Space-down repeat during top overshoot must also never be blocked.
        let spaceEngine = makeEngine(scrollY: 0, contentHeight: 4000, viewportHeight: 800)
        spaceEngine.triggerSpaceScroll(direction: 1, isRepeat: false, timestamp: 500.0)
        spaceEngine.stepAnimation(at: 500.060)
        XCTAssertGreaterThan(spaceEngine.currentOverscrollY, 10.0)
        spaceEngine.triggerSpaceScroll(direction: -1, isRepeat: true, timestamp: 500.070)
        XCTAssertTrue(spaceEngine.isAnimatingKeyboardScroll, "Space-down repeat during top overshoot must not be blocked")
    }

    func testFastPullReverseAndOrphanedMayBeginKeepChromiumWheelStreamBalanced() {
        // 1. S6: `.mayBegin` forwarded, non-zero `.began` + `.changed` pull up into top overshoot (swallowed),
        //    then fingers reverse downward past zero without lifting -> must flag synthesized `.began`.
        let engine = makeEngine(scrollY: 0, contentHeight: 4000, viewportHeight: 800)
        XCTAssertFalse(engine.handleDirectTouchEvent(phase: .mayBegin, deltaX: 0, deltaY: 0, timestamp: 600.000))
        XCTAssertTrue(engine.handleDirectTouchEvent(phase: .began, deltaX: 0, deltaY: 25, timestamp: 600.008))
        XCTAssertTrue(engine.handleDirectTouchEvent(phase: .changed, deltaX: 0, deltaY: 25, timestamp: 600.016))
        XCTAssertGreaterThan(engine.currentOverscrollY, 10)

        var brokeOut = false
        for i in 0..<8 {
            if !engine.handleDirectTouchEvent(phase: .changed, deltaX: 0, deltaY: -25, timestamp: 600.024 + Double(i) * 0.008) {
                brokeOut = true
                XCTAssertTrue(engine.takeNeedsSynthesizedBeganBeforeForward(), "first forwarded .changed after swallowed .began must promote to .began")
                break
            }
        }
        XCTAssertTrue(brokeOut)
        XCTAssertFalse(engine.takeShouldCloseOrphanedMayBegin())
        XCTAssertFalse(engine.handleDirectTouchEvent(phase: .ended, deltaX: 0, deltaY: 0, timestamp: 600.120))

        // 2. S4: `.mayBegin` forwarded, non-zero `.began` swallowed at top, then finger lifts while stretched -> must flag `.mayBegin` close.
        let orphanEngine = makeEngine(scrollY: 0, contentHeight: 4000, viewportHeight: 800)
        XCTAssertFalse(orphanEngine.handleDirectTouchEvent(phase: .mayBegin, deltaX: 0, deltaY: 0, timestamp: 610.000))
        XCTAssertTrue(orphanEngine.handleDirectTouchEvent(phase: .began, deltaX: 0, deltaY: 15, timestamp: 610.008))
        XCTAssertTrue(orphanEngine.handleDirectTouchEvent(phase: .ended, deltaX: 0, deltaY: 0, timestamp: 610.016))
        XCTAssertTrue(orphanEngine.takeShouldCloseOrphanedMayBegin())
    }

    func testLandingTremorDuringRecoilNeverHijacksOpposingScroll() {
        let engine = makeEngine(scrollY: 20, contentHeight: 4000, viewportHeight: 800)
        XCTAssertFalse(engine.handleMomentumEvent(momentumPhase: .began, deltaY: 90, timestamp: 700.000))
        reportRendererAtTop(engine, contentHeight: 4000, viewportHeight: 800)
        engine.stepAnimation(at: 700.008)
        engine.stepAnimation(at: 700.016)
        engine.stepAnimation(at: 700.050)
        let peak = engine.currentOverscrollY
        XCTAssertGreaterThan(peak, 25.0)

        // New touch catches recoil cleanly, then a tiny +2pt same-direction tremor before swiping down (-20pt)
        // must not stretch further or latch direct drag onto the overshoot.
        XCTAssertFalse(engine.handleDirectTouchEvent(phase: .began, deltaX: 0, deltaY: 0, timestamp: 700.060))
        XCTAssertFalse(engine.isAnimatingRubberBand)
        XCTAssertTrue(engine.handleDirectTouchEvent(phase: .changed, deltaX: 0, deltaY: 2.0, timestamp: 700.068))
        XCTAssertEqual(engine.currentOverscrollY, peak, accuracy: 0.01, "sub-4pt tremor must not latch direct pull")
        XCTAssertFalse(engine.handleDirectTouchEvent(phase: .changed, deltaX: 0, deltaY: -20.0, timestamp: 700.076))
        XCTAssertTrue(engine.isAnimatingRubberBand, "opposing swipe must resume recoil smoothly")
        XCTAssertEqual(engine.estimatedScrollY, 20.0, accuracy: 0.01, "opposing downward scroll must immediately advance page instead of being eaten")

        // Exact-zero unwind consumes the unwind step cleanly without forwarding an unmodified delta.
        let exactEngine = makeEngine(scrollY: 0, contentHeight: 4000, viewportHeight: 800)
        XCTAssertFalse(exactEngine.handleDirectTouchEvent(phase: .began, deltaX: 0, deltaY: 0, timestamp: 710.000))
        XCTAssertTrue(exactEngine.handleDirectTouchEvent(phase: .changed, deltaX: 0, deltaY: 40.0, timestamp: 710.008))
        let pull = exactEngine.currentOverscrollY
        XCTAssertGreaterThan(pull, 5.0)
        XCTAssertTrue(exactEngine.handleDirectTouchEvent(phase: .changed, deltaX: 0, deltaY: -pull, timestamp: 710.016))
        XCTAssertEqual(exactEngine.currentOverscrollY, 0, accuracy: 0.001)
        XCTAssertNil(exactEngine.takeResidualForwardDeltaY())
    }

    func testEdgeCrossingMomentumForwardsEndedAndOpposingMomentumSynthesizesBegan() {
        // 1. Edge-crossing fling: momentumPhase == .began crosses scrollY = 0 -> forwards full delta until renderer
        //    confirms top, then consumes trailing .changed and STILL forwards .ended to Chromium!
        let crossEngine = makeEngine(scrollY: 30, contentHeight: 4000, viewportHeight: 800)
        XCTAssertFalse(crossEngine.handleMomentumEvent(momentumPhase: .began, deltaY: 80, timestamp: 800.000))
        XCTAssertNil(crossEngine.takeResidualForwardDeltaY())
        reportRendererAtTop(crossEngine, contentHeight: 4000, viewportHeight: 800)
        XCTAssertTrue(crossEngine.handleMomentumEvent(momentumPhase: .changed, deltaY: 30, timestamp: 800.008))
        XCTAssertFalse(crossEngine.handleMomentumEvent(momentumPhase: .ended, deltaY: 0, timestamp: 800.016))

        // 2. Momentum starts pinned at 0 (began swallowed), then opposing momentum breaks lock -> must promote to .began.
        let oppEngine = makeEngine(scrollY: 0, contentHeight: 4000, viewportHeight: 800)
        XCTAssertTrue(oppEngine.handleMomentumEvent(momentumPhase: .began, deltaY: 50, timestamp: 810.000))
        XCTAssertFalse(oppEngine.handleMomentumEvent(momentumPhase: .changed, deltaY: -25, timestamp: 810.008))
        XCTAssertTrue(oppEngine.takeNeedsSynthesizedMomentumBeganBeforeForward())
        XCTAssertFalse(oppEngine.handleMomentumEvent(momentumPhase: .ended, deltaY: 0, timestamp: 810.016))
    }

    func testPullToRefreshStaysHeldUntilReloadActuallyStartsAndFinishes() {
        let engine = makeEngine(scrollY: 0, contentHeight: 4000, viewportHeight: 800, reloadable: true)
        var refreshCount = 0
        engine.onTriggerRefresh = { refreshCount += 1 }

        // Pull past refreshTriggerOffset (106pt) while page is idle.
        _ = engine.handleDirectTouchEvent(phase: .began, deltaX: 0, deltaY: 0, timestamp: 900.000)
        _ = engine.handleDirectTouchEvent(phase: .changed, deltaX: 0, deltaY: 420, timestamp: 900.016)
        XCTAssertEqual(refreshCount, 1)
        _ = engine.handleDirectTouchEvent(phase: .ended, deltaX: 0, deltaY: 0, timestamp: 900.032)

        // A stale `isLoading: false` before the reload starts must NOT dismiss the spinner!
        engine.notifyPageLoadingStateChanged(isLoading: false)
        engine.stepAnimation(at: 901.000)
        XCTAssertGreaterThan(engine.currentOverscrollY, 40.0, "Spinner must remain held before reload begins")

        // Reload actually begins (`isLoading: true`) and is still loading after 1.5s -> stays held.
        engine.notifyPageLoadingStateChanged(isLoading: true)
        engine.stepAnimation(at: 901.500)
        XCTAssertGreaterThan(engine.currentOverscrollY, 40.0, "Spinner must remain held while reload is in progress")

        // Reload completes (`isLoading: false`) -> now transitions to dismissing and recoils to 0.
        engine.notifyPageLoadingStateChanged(isLoading: false)
        engine.stepAnimation(at: 901.600)
        engine.stepAnimation(at: 902.500)
        XCTAssertEqual(engine.currentOverscrollY, 0.0, accuracy: 0.5)
    }

    func testScrollEventForceCancelledPhaseUsesCoreGraphicsConstantEight() {
        guard let cg = CGEvent(
            scrollWheelEvent2Source: nil,
            units: .pixel,
            wheelCount: 2,
            wheel1: 0,
            wheel2: 0,
            wheel3: 0
        ), let base = NSEvent(cgEvent: cg) else {
            XCTFail("Failed to construct synthetic scroll NSEvent")
            return
        }
        let cancelled = SafariWindowController.scrollEvent(base, withVerticalPointDelta: 0, forceScrollPhase: 8)
        XCTAssertEqual(cancelled.phase, .cancelled, "CGScrollPhase cancelled must be 8 so AppKit decodes .cancelled")
    }

    func testNonScrollablePageOpposingScrollInterruptsSnapBackImmediately() {
        // Repro: non-scrollable page (`contentHeight == viewportHeight`, e.g. Speedometer 3.1 `#summary`).
        let engine = makeEngine(scrollY: 0, contentHeight: 800, viewportHeight: 800)

        // 1. Trigger top elastic scroll, lift fingers so snap-back animation runs.
        XCTAssertFalse(engine.handleDirectTouchEvent(phase: .began, deltaX: 0, deltaY: 0, timestamp: 1000.000))
        XCTAssertTrue(engine.handleDirectTouchEvent(phase: .changed, deltaX: 0, deltaY: 120, timestamp: 1000.008))
        let topPull = engine.currentOverscrollY
        XCTAssertGreaterThan(topPull, 30.0)
        XCTAssertFalse(engine.handleDirectTouchEvent(phase: .ended, deltaX: 0, deltaY: 0, timestamp: 1000.016))
        XCTAssertTrue(engine.isAnimatingRubberBand)

        engine.stepAnimation(at: 1000.040)
        let midSnap = engine.currentOverscrollY
        XCTAssertGreaterThan(midSnap, 10.0)

        // 2. Before snap-back settles, scroll in the opposite direction (downward, deltaY < 0):
        //    must cancel snap-back immediately, unwind 1:1, and cross into bottom overscroll.
        XCTAssertFalse(engine.handleDirectTouchEvent(phase: .mayBegin, deltaX: 0, deltaY: 0, timestamp: 1000.044))
        XCTAssertFalse(engine.handleDirectTouchEvent(phase: .began, deltaX: 0, deltaY: 0, timestamp: 1000.048))
        XCTAssertTrue(engine.handleDirectTouchEvent(phase: .changed, deltaX: 0, deltaY: -10, timestamp: 1000.056))
        XCTAssertFalse(engine.isAnimatingRubberBand, "opposing scroll on non-scrollable page must cancel snap-back")
        XCTAssertEqual(engine.currentOverscrollY, midSnap - 10, accuracy: 0.05)

        XCTAssertTrue(engine.handleDirectTouchEvent(phase: .changed, deltaX: 0, deltaY: -(midSnap + 60), timestamp: 1000.064))
        XCTAssertLessThan(engine.currentOverscrollY, -15.0, "opposing scroll must immediately stretch into bottom overscroll")
        XCTAssertFalse(engine.handleDirectTouchEvent(phase: .ended, deltaX: 0, deltaY: 0, timestamp: 1000.072))
        XCTAssertTrue(engine.isAnimatingRubberBand)

        // 3. Symmetric: mid bottom snap-back, scroll upward (deltaY > 0) immediately stretches into top overscroll.
        engine.stepAnimation(at: 1000.096)
        let bottomMid = engine.currentOverscrollY
        XCTAssertLessThan(bottomMid, -5.0)
        XCTAssertTrue(engine.handleDirectTouchEvent(phase: .began, deltaX: 0, deltaY: abs(bottomMid) + 80, timestamp: 1000.104))
        XCTAssertFalse(engine.isAnimatingRubberBand)
        XCTAssertGreaterThan(engine.currentOverscrollY, 15.0, "opposing upward scroll must immediately stretch into top overscroll")
    }

    func testNonScrollablePageOpposingMomentumCrossesIntoOppositeOverscroll() {
        let engine = makeEngine(scrollY: 0, contentHeight: 800, viewportHeight: 800)
        // Start top bounce via upward momentum.
        XCTAssertTrue(engine.handleMomentumEvent(momentumPhase: .began, deltaY: 80, timestamp: 1100.000))
        engine.stepAnimation(at: 1100.050)
        XCTAssertGreaterThan(engine.currentOverscrollY, 15.0)

        // Strong opposing downward momentum on a non-scrollable page must drive the bounce across 0 into bottom overscroll.
        XCTAssertTrue(engine.handleMomentumEvent(momentumPhase: .changed, deltaY: -90, timestamp: 1100.058))
        XCTAssertTrue(engine.isAnimatingRubberBand)
        engine.stepAnimation(at: 1100.130)
        XCTAssertLessThan(engine.currentOverscrollY, -5.0)
    }

    func testNonScrollableOuterPageWithInnerScrollerStillForwardsOpposingScroll() {
        let engine = makeEngine(scrollY: 0, contentHeight: 800, viewportHeight: 800, canUp: false, canDown: true)
        XCTAssertFalse(engine.handleDirectTouchEvent(phase: .began, deltaX: 0, deltaY: 0, timestamp: 1200.000))
        XCTAssertTrue(engine.handleDirectTouchEvent(phase: .changed, deltaX: 0, deltaY: 90, timestamp: 1200.008))
        XCTAssertFalse(engine.handleDirectTouchEvent(phase: .ended, deltaX: 0, deltaY: 0, timestamp: 1200.016))
        engine.stepAnimation(at: 1200.040)
        XCTAssertGreaterThan(engine.currentOverscrollY, 10.0)

        // Inner scroller can scroll down, so opposing downward scroll must forward to Chromium while recoiling.
        XCTAssertFalse(engine.handleDirectTouchEvent(phase: .began, deltaX: 0, deltaY: 0, timestamp: 1200.048))
        XCTAssertFalse(engine.handleDirectTouchEvent(phase: .changed, deltaX: 0, deltaY: -25, timestamp: 1200.056))
        XCTAssertTrue(engine.isAnimatingRubberBand)
    }

    func testPinchZoomedRubberBandsAtTrueTopAndBottomWithoutMidPageTrigger() {
        // Page height 4556 CSS px, layout viewport 1153 pt, pinch-zoom 2.5x ->
        // visual viewport height = 461.2 CSS px, max CSS scrollY = 4094.8, screen maxScrollY = 10237 pt.
        let engine = makeEngine(scrollY: 0, contentHeight: 4556, viewportHeight: 1153)
        engine.updateMetrics(
            scrollY: 0,
            contentHeight: 4556,
            viewportHeight: 1153,
            canInnerScrollUp: false,
            canInnerScrollDown: false,
            isReloadableWebPage: false,
            isPageLoading: false,
            pageScale: 2.5,
            resyncEstimate: true
        )
        XCTAssertEqual(engine.metrics.maxScrollY, 4556 * 2.5 - 1153, accuracy: 0.1)

        // 1. Pulling down at zoomed top (0) rubber-bands immediately.
        XCTAssertFalse(engine.handleDirectTouchEvent(phase: .began, deltaX: 0, deltaY: 0, timestamp: 1300.000))
        XCTAssertTrue(engine.handleDirectTouchEvent(phase: .changed, deltaX: 0, deltaY: 60, timestamp: 1300.008))
        XCTAssertGreaterThan(engine.currentOverscrollY, 20.0)
        XCTAssertFalse(engine.handleDirectTouchEvent(phase: .ended, deltaX: 0, deltaY: 0, timestamp: 1300.016))
        engine.resetImmediately()

        // 2. Mid-page upward scroll from CSS y=100 (screen y=250) by 100 screen pt must NOT trigger premature top rubber-band.
        engine.updateMetrics(
            scrollY: 100,
            contentHeight: 4556,
            viewportHeight: 1153,
            canInnerScrollUp: false,
            canInnerScrollDown: false,
            isReloadableWebPage: false,
            isPageLoading: false,
            pageScale: 2.5,
            resyncEstimate: true
        )
        XCTAssertEqual(engine.estimatedScrollY, 250, accuracy: 0.1)
        XCTAssertFalse(engine.handleDirectTouchEvent(phase: .began, deltaX: 0, deltaY: 0, timestamp: 1301.000))
        XCTAssertFalse(engine.handleDirectTouchEvent(phase: .changed, deltaX: 0, deltaY: 100, timestamp: 1301.008))
        XCTAssertEqual(engine.currentOverscrollY, 0, accuracy: 0.01)
        XCTAssertEqual(engine.estimatedScrollY, 150, accuracy: 0.1)
        XCTAssertFalse(engine.handleDirectTouchEvent(phase: .ended, deltaX: 0, deltaY: 0, timestamp: 1301.016))

        // 3. At true zoomed bottom (even 0.5 CSS px = 1.25 pt shy due to visualViewport.height rounding),
        //    pulling up rubber-bands smoothly and stays attached across telemetry resyncs.
        engine.updateMetrics(
            scrollY: 4094.3,
            contentHeight: 4556,
            viewportHeight: 1153,
            canInnerScrollUp: false,
            canInnerScrollDown: false,
            isReloadableWebPage: false,
            isPageLoading: false,
            pageScale: 2.5,
            resyncEstimate: true
        )
        XCTAssertFalse(engine.handleDirectTouchEvent(phase: .began, deltaX: 0, deltaY: 0, timestamp: 1302.000))
        XCTAssertTrue(engine.handleDirectTouchEvent(phase: .changed, deltaX: 0, deltaY: -60, timestamp: 1302.008))
        XCTAssertLessThan(engine.currentOverscrollY, -20.0)
        // Fresh telemetry 0.5 CSS px shy of exact max must not detach the active bottom stretch.
        engine.updateMetrics(
            scrollY: 4094.3,
            contentHeight: 4556,
            viewportHeight: 1153,
            canInnerScrollUp: false,
            canInnerScrollDown: false,
            isReloadableWebPage: false,
            isPageLoading: false,
            pageScale: 2.5,
            resyncEstimate: true
        )
        XCTAssertTrue(engine.handleDirectTouchEvent(phase: .changed, deltaX: 0, deltaY: -40, timestamp: 1302.016))
        XCTAssertLessThan(engine.currentOverscrollY, -40.0)
    }

    func testDelayedTelemetryMidFlingNeverSnapsEstimateBackwards() {
        let engine = makeEngine(scrollY: 1000, contentHeight: 4000, viewportHeight: 800)
        // Fast upward momentum fling toward y = 0.
        XCTAssertFalse(engine.handleMomentumEvent(momentumPhase: .began, deltaY: 140, timestamp: 1400.000))
        XCTAssertEqual(engine.estimatedScrollY, 860, accuracy: 0.1)
        XCTAssertFalse(engine.handleMomentumEvent(momentumPhase: .changed, deltaY: 130, timestamp: 1400.008))
        XCTAssertEqual(engine.estimatedScrollY, 730, accuracy: 0.1)
        XCTAssertFalse(engine.handleMomentumEvent(momentumPhase: .changed, deltaY: 120, timestamp: 1400.016))
        XCTAssertEqual(engine.estimatedScrollY, 610, accuracy: 0.1)

        // Delayed renderer telemetry from earlier frames arrives (`sy = 860`, progressing from 1000 -> 860):
        // must NOT snap `estimatedScrollY` backwards from 610 to 860!
        engine.updateMetrics(
            scrollY: 860, contentHeight: 4000, viewportHeight: 800,
            canInnerScrollUp: false, canInnerScrollDown: false,
            isReloadableWebPage: true, isPageLoading: false,
            resyncEstimate: true, now: 1400.020
        )
        XCTAssertEqual(engine.estimatedScrollY, 610, accuracy: 0.1)

        // If the renderer catches up ahead of estimate (e.g. jumps to 200), accept immediately.
        engine.updateMetrics(
            scrollY: 200, contentHeight: 4000, viewportHeight: 800,
            canInnerScrollUp: false, canInnerScrollDown: false,
            isReloadableWebPage: true, isPageLoading: false,
            resyncEstimate: true, now: 1400.024
        )
        XCTAssertEqual(engine.estimatedScrollY, 200, accuracy: 0.1)

        // If telemetry remains completely stationary for >180 ms (e.g. wheel `preventDefault()`), reconcile.
        XCTAssertFalse(engine.handleMomentumEvent(momentumPhase: .changed, deltaY: 80, timestamp: 1400.032))
        XCTAssertEqual(engine.estimatedScrollY, 120, accuracy: 0.1)
        engine.updateMetrics(
            scrollY: 200, contentHeight: 4000, viewportHeight: 800,
            canInnerScrollUp: false, canInnerScrollDown: false,
            isReloadableWebPage: true, isPageLoading: false,
            resyncEstimate: true, now: 1400.250
        )
        XCTAssertEqual(engine.estimatedScrollY, 200, accuracy: 0.1)
    }

    func testPageZoomFactorMapsCSSScrollOneToOneWithScreenDeltas() {
        let engine = ElasticScrollEngine()
        // 80% browser zoom (`pageZoomFactor = 0.8`), viewport = 1000 CSS px (= 800 pt), content = 4000 CSS px (= 3200 pt).
        // Starting at CSS scrollY = 250 (= 200 pt): a 200 pt upward scroll reaches exact top (0) without leaking excess deltas.
        engine.updateMetrics(
            scrollY: 250, contentHeight: 4000, viewportHeight: 1000,
            canInnerScrollUp: false, canInnerScrollDown: false,
            isReloadableWebPage: true, isPageLoading: false,
            pageScale: 1.0, pageZoomFactor: 0.8, resyncEstimate: true
        )
        XCTAssertEqual(engine.metrics.viewportHeight, 800, accuracy: 0.1)
        XCTAssertEqual(engine.metrics.maxScrollY, 2400, accuracy: 0.1)
        XCTAssertEqual(engine.estimatedScrollY, 200, accuracy: 0.1)

        XCTAssertFalse(engine.handleMomentumEvent(momentumPhase: .began, deltaY: 120, timestamp: 1500.000))
        XCTAssertEqual(engine.estimatedScrollY, 80, accuracy: 0.1)
        XCTAssertFalse(engine.handleMomentumEvent(momentumPhase: .changed, deltaY: 120, timestamp: 1500.008))
        XCTAssertNil(engine.takeResidualForwardDeltaY())
        XCTAssertEqual(engine.estimatedScrollY, 0, accuracy: 0.1)
        XCTAssertTrue(engine.isAnimatingRubberBand)
    }

    func testDiagonalSameDirectionMomentumDoesNotRepumpRubberBand() {
        let engine = makeEngine(scrollY: 0, contentHeight: 4000, viewportHeight: 800)
        // Upward fling at top edge launches a single critically damped bounce and locks `ignoredMomentumSign = -1`.
        XCTAssertTrue(engine.handleMomentumEvent(momentumPhase: .began, deltaX: 0, deltaY: 120, timestamp: 1600.000))
        XCTAssertTrue(engine.isAnimatingRubberBand)
        engine.stepAnimation(at: 1600.050)
        let peakBeforeDiagonal = engine.currentOverscrollY
        XCTAssertGreaterThan(peakBeforeDiagonal, 20.0)

        // Subsequent diagonal upward momentum ticks (`|dx| > |dy|`) must forward sideways scroll without
        // clearing the vertical edge lock or re-pumping the rubber band past its normal peak.
        var maxOverscroll = peakBeforeDiagonal
        for i in 1...15 {
            let t = 1600.050 + Double(i) * 0.016
            XCTAssertFalse(engine.handleMomentumEvent(momentumPhase: .changed, deltaX: 160, deltaY: 120, timestamp: t))
            engine.stepAnimation(at: t + 0.008)
            maxOverscroll = max(maxOverscroll, engine.currentOverscrollY)
        }
        XCTAssertLessThan(maxOverscroll, 130.0, "Diagonal momentum must not re-pump rubber band to 200+ pt")
    }

    func testArrowKeyLineScrollGlidesExactLineStepAndBouncesAtPinnedEdges() {
        let engine = makeEngine(scrollY: 500, contentHeight: 4000, viewportHeight: 800)
        var totalWheelDelta: CGFloat = 0
        var phases: [ElasticScrollEngine.SyntheticScrollPhase] = []
        engine.onSyntheticScroll = { deltaY, phase in
            totalWheelDelta += deltaY
            phases.append(phase)
        }

        let t0: CFTimeInterval = 1700.0
        engine.triggerSpaceScroll(direction: -1, isRepeat: false, isLine: true, timestamp: t0)
        XCTAssertTrue(engine.isAnimatingKeyboardScroll)

        var t = t0
        for _ in 0..<180 {
            t += 1.0 / 120.0
            engine.stepAnimation(at: t)
            if !engine.isAnimatingKeyboardScroll { break }
        }
        XCTAssertFalse(engine.isAnimatingKeyboardScroll)
        XCTAssertEqual(-totalWheelDelta, 56.0, accuracy: 0.5)
        XCTAssertEqual(phases.first, .began)
        XCTAssertEqual(phases.last, .ended)

        // Up arrow while pinned at top triggers a single clean elastic bounce and latches repeat.
        let topEngine = makeEngine(scrollY: 0, contentHeight: 4000, viewportHeight: 800)
        topEngine.triggerSpaceScroll(direction: 1, isRepeat: false, isLine: true, timestamp: 1710.0)
        XCTAssertTrue(topEngine.isAnimatingRubberBand)
        topEngine.stepAnimation(at: 1710.050)
        XCTAssertGreaterThan(topEngine.currentOverscrollY, 5.0)
        XCTAssertLessThan(topEngine.currentOverscrollY, 45.0, "Arrow edge bounce should be gentler than a full page bounce")

        // Down arrow while pinned at bottom triggers bottom elastic bounce.
        let bottomEngine = makeEngine(scrollY: 3200, contentHeight: 4000, viewportHeight: 800)
        bottomEngine.triggerSpaceScroll(direction: -1, isRepeat: false, isLine: true, timestamp: 1720.0)
        XCTAssertTrue(bottomEngine.isAnimatingRubberBand)
        bottomEngine.stepAnimation(at: 1720.050)
        XCTAssertLessThan(bottomEngine.currentOverscrollY, -5.0)
    }
}
